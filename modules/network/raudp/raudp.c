/*
  raudp: sends RetroAchievements telemetry from inside the running game.

  ee_core takes a snapshot of the watched memory addresses every frame
  and DMAs it into a buffer in this module's memory (ra_snap.h). This
  module wraps each snapshot in one or more UDP packets and hands the
  Ethernet frames straight to the SMAP driver.

  Why bypass the TCP/IP stack. lwip_sendto() posts a message to the
  tcpip thread and waits for it. That mailbox is shared with the game's
  own traffic (SMB reads when the game runs from a share), it is small,
  and 60 sends per second pushed the game's frames out of it: the game
  stalled and a send took 700 us on average with peaks of 18 ms. Building
  the frame here and calling SMAPSendPacket() directly takes about
  100 us, loses nothing, and touches no stack pools. The only shared
  resource is the transmit FIFO, protected by a mutex inside the driver.

  Polite sending. SMAPSendPacket() busy-waits while the controller is
  still transmitting the previous frame, holding the mutex the whole
  time. Waiting there starves the stack thread and the game (audio,
  loading). So before sending we look at the transmitter's busy bit and
  skip our frame when it is set. The game has priority; skipped frames
  are counted and reported in the packet header.

  Finding the PC. Bypassing the stack also means no ARP, so the
  destination MAC must come from somewhere. Once, at start-up, this
  module uses the stack the normal way: it opens a UDP socket,
  broadcasts "RAP1 <own-ip> <port>" and waits for the PC client to
  answer "RAO1". The PC's IP is the reply's source address. Its MAC is
  already in the stack's ARP table by then, because etharp_ip_input()
  records the sender of every incoming IP packet from the local subnet;
  etharp_lookup_mac() (an export added to SMSTCPIP) reads it out. From
  then on every telemetry frame is built by hand.
  When the network settings name the PC client, the request also goes
  to that address, and frames to a PC outside the own subnet carry the
  gateway's MAC, read from the same table.
  Nothing is stored between runs: the IOP is reset on every game launch,
  so a stale address cannot survive. Until the PC answers, telemetry
  stays silent and the query repeats, every second at first and then
  every 30 seconds, so the PC client may start after the game.

  The socket stays open afterwards for what travels the other way:
  "RAU1 <id> <points>" from the PC when an achievement unlocks, and
  "RAR1" when the PC asks the console to leave the game for the loader.
  It is polled without waiting once per telemetry period, and each
  message is handed to ee_core as a small record DMA'd into a buffer
  there (struct ra_event), where the VBLANK handler picks it up: a
  notice over the game, or the in-game reset.

  Built with RA_MINISTACK for a game read over UDPFS: there the network
  belongs to the ministack of the UDPFS chain, and this module sends and
  receives through it. Frames go out with udp_packet_send_ll, the PC's
  messages arrive in a port handler, and discovery needs no lwIP.

  Licenced under Academic Free License version 3.0, like ee_core.
*/

#include <tamtypes.h>
#include <loadcore.h>
#include <thbase.h>
#include <intrman.h>
#include <sifman.h>
#include <smapregs.h>
#ifdef RA_MINISTACK
#include "smap.h"
#include "mstack.h"
#else
#include "smap_tx.h"
#include "smstcpip.h" /* lwip_*: used only during discovery */
#endif
#include "ra_snap.h"

#ifdef RA_MINISTACK
#define INADDR_BROADCAST 0xFFFFFFFFu

/* Network byte order: the first octet in the low byte. */
static u32 ra_inet_addr(const char *s)
{
    u32 ip = 0, part = 0;
    int shift = 0;

    for (; *s != '\0'; s++) {
        if (*s == '.') {
            ip |= (part & 0xFF) << shift;
            shift += 8;
            part = 0;
        } else if (*s >= '0' && *s <= '9') {
            part = part * 10 + (u32)(*s - '0');
        } else {
            return 0;
        }
    }
    return shift == 24 ? ip | ((part & 0xFF) << 24) : 0;
}

static u32 ra_swap32(u32 v)
{
    return (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24);
}

#define inet_addr ra_inet_addr
#define htonl     ra_swap32
#else
/* Added to SMSTCPIP (etharp.c), export 42. Not part of smstcpip.h. */
int etharp_lookup_mac(unsigned int ipaddr, unsigned char *mac_out);
#endif

#define MODNAME "raudp"
IRX_ID(MODNAME, 15, 0);

extern struct irx_export_table _exp_raudp;

/* ---- Addresses -------------------------------------------------------
   Own IP arrives as a load argument (the same ipconfig string ee_core
   gives SMAP). The PC's IP and MAC come from discovery. Own MAC is read
   from the controller registers. All IPs are in network byte order. */
static u32 ra_src_ip = 0;
static u32 ra_mask = 0;  /* own netmask; 0 when not given */
static u32 ra_gw = 0;    /* own gateway; 0 when not given */
static u32 ra_pc_ip = 0; /* the PC client from the settings; 0 when not set */
static u32 ra_dst_ip = 0;
#ifndef RA_MINISTACK
static u8 ra_dst_mac[6];
#endif

#define RA_DST_PORT 18194 /* PC client listens here */
#define RA_SRC_PORT 18195 /* our port: discovery socket and telemetry source */

/* Hold-off after start so the game can finish loading. */
#define RA_QUIET_US      (30 * 1000 * 1000)
/* Frames waiting in the receive ring during the hold-off before this
   module reads the ring itself. */
#define RA_QUIET_BACKLOG 4
/* Sleep between two looks at whether a gamepad is wanted. */
#define RA_QUIET_STEP_US (250 * 1000)

/* The EE lands a snapshot every frame, 16.7 ms. Polling four times a
   frame and sending only a new seq catches each one; sleeping a whole
   frame plus the work per pass falls behind and misses one in twelve. */
#define RA_POLL_US         4000
#define RA_IDLE_TICKS      4    /* no snapshot: one header-only packet per frame */
#define RA_KEEPALIVE_TICKS 250  /* a second without a new snapshot: repeat the last */
#define RA_HEARTBEAT_TICKS 2500 /* every ten seconds */

/* ---- Frame layout ----------------------------------------------------
   One static Ethernet + IPv4 + UDP frame. Headers are filled once; each
   send updates only the payload. Payload is the largest that fits
   without IP fragmentation. */
#define RA_PAYLOAD   1472
#define RA_ETH_HLEN  14
#define RA_IP_HLEN   20
#define RA_UDP_HLEN  8
#define RA_HDR_LEN   (RA_ETH_HLEN + RA_IP_HLEN + RA_UDP_HLEN)
#define RA_FRAME_LEN (RA_HDR_LEN + RA_PAYLOAD)

/* Four bytes more than the frame: the drivers copy whole words to the
   FIFO and load up to three bytes past its end. */
static u8 ra_frame[RA_FRAME_LEN + 4] __attribute__((aligned(16)));
static u8 *ra_payload = &ra_frame[RA_HDR_LEN];

/* Looking for the PC while a game runs. Off on a share: both roads to
   the PC read from resources the game needs. The raw one frees every
   SMAP receive descriptor it walks, and the game streams its disc
   through that ring; the lwIP one posts to the stack mailbox the SMB
   client waits on. ee_core decides and says so in a load argument. */
static int ra_rx_in_game = 1;

/* The game's serial, from the same argument. The snapshot carries it
   too, but a game RetroAchievements does not know has no watch list and
   therefore no snapshot, and the PC would see a header of zeroes. */
static char ra_game_id[16] = {0};

/* The image hash of the game's watch list, from the same argument;
   empty when the list carries none. */
static char ra_game_hash[RA_HASH_LEN + 1] = {0};
static char ra_game_mods[3] = "00";
/* The start marks as ee_core wrote them, hex; empty without them. */
static char ra_start_marks[RA_MARKS * 8 + 1] = {0};
static char ra_game_proof[RA_HASH_LEN + 1] = {0};
#define RA_VERSION_MAX 24
static const char ra_version[] = RA_AGENT_VERSION;

/* Counters reported in every packet. */
static u32 ra_seq = 0;      /* packets sent or skipped */
static u32 ra_fail = 0;     /* SMAPSendPacket() errors */
static int ra_err = 0;      /* last error code */
static u32 ra_us = 0;       /* time spent sending the last snapshot */
static u32 ra_us_max = 0;   /* worst case */
static u32 ra_rxq = 0;      /* controller receive FIFO depth at send time */
static u32 ra_skip = 0;     /* sends deferred because the transmitter was busy */
static u32 ra_snap_bad = 0; /* torn copies detected (retried on the next poll) */
static u32 ra_sent_sq = 0;  /* seq of the last snapshot sent */
static int ra_sent_any = 0;

/* Snapshot buffer, owned by this module, written by the EE over SIF DMA.
   The address arrives as a load argument. */
static volatile struct ra_snap *ra_snap = NULL;

/* Event buffer in ee_core, written from here over SIF DMA. The address
   arrives in the same load argument, after the snapshot buffer's. 0 when
   ee_core did not give one; events are then dropped. */
static u32 ra_ee_event = 0;

/* The record being sent, in IOP RAM: SIF DMA copies from here. Aligned
   for the DMA, and kept whole between sends. */
static struct ra_event ra_event __attribute__((aligned(16)));

/* Counters for the heartbeat: what this side saw, said to the
   PC every ten seconds, because a silent link cannot be told apart
   from a dead one by staring at the screen. */
static u32 ra_hb_rx = 0;  /* datagrams that reached ra_poll_pc */
static u32 ra_hb_rau = 0; /* unlock notices among them */

#ifndef RA_MINISTACK
/* Discovery socket, kept open for the PC's messages. */
static int ra_sock = -1;
#endif

/* ---- Packet header ---------------------------------------------------
   Text header, then the raw snapshot bytes. Fields are fixed width so
   the PC client can parse them without a tokenizer, and the layout is
   computed here instead of by hand, so a field change cannot leave an
   offset stale.

     (the tag is RA1D on a packet of changes, see ra_watch.h)
     RA15 seq=000000 sz=0000 us=00000 mx=00000 rxq=000 fail=000000
          err=+000 sk=000000 lk=0000 sq=000000 ds=000000 bad=0000
          n=0000 vb=0000 pt=0 np=0 id=SLUS_210.65~~~~ <values>

   seq  packet counter            sq   snapshot number from the EE
   sz   payload size              ds   frames the EE skipped (DMA busy)
   us   last send time, us        bad  torn copies here, retried
   mx   worst send time, us       n    entries in the watch list
   rxq  receive FIFO depth        vb   value bytes in this packet
   fail send errors               pt   part index, from 0
   err  last error code           np   number of parts
   sk   sends deferred, tx busy   id   game serial, padded with '~'
   lk   link mode: speed (100/010/999) and duplex (F/H)
   rc   EE ticks the reads for this snapshot took
   fc   EE ticks between the last two VBLANKs: rc/fc is the share of a frame

   "id" must stay last: the PC client finds the binary tail as the
   offset of " id=" plus 4 plus 15 plus one space. */
struct ra_field
{
    const char *label;
    int width;
    int off; /* filled by ra_head_build() */
};

static struct ra_field ra_fields[] = {
    {"seq", 6, 0},
    {"sz", 4, 0},
    {"us", 5, 0},
    {"mx", 5, 0},
    {"rxq", 3, 0},
    {"fail", 6, 0},
    {"err", 4, 0},
    {"sk", 6, 0},
    {"lk", 4, 0},
    {"sq", 6, 0},
    {"ds", 6, 0},
    {"bad", 4, 0},
    {"n", 4, 0},
    {"vb", 4, 0},
    {"pt", 1, 0},
    {"np", 1, 0},
    {"rc", 7, 0},
    {"fc", 7, 0},
    {"w", 4, 0},
    {"id", 15, 0},
};

#define RA_FIELD_COUNT (sizeof(ra_fields) / sizeof(ra_fields[0]))

enum ra_field_id {
    RA_F_SEQ = 0,
    RA_F_SZ,
    RA_F_US,
    RA_F_MX,
    RA_F_RXQ,
    RA_F_FAIL,
    RA_F_ERR,
    RA_F_SK,
    RA_F_LK,
    RA_F_SQ,
    RA_F_DS,
    RA_F_BAD,
    RA_F_N,
    RA_F_VB,
    RA_F_PT,
    RA_F_NP,
    RA_F_RC, /* EE ticks spent reading this snapshot */
    RA_F_FC, /* EE ticks per frame, to read rc as a share of the frame */
    RA_F_W,  /* memory patches: 0 for no list, else writes made plus one */
    RA_F_ID,
};

#define RA_OFF(id) (ra_fields[id].off)

static int ra_head_len = 0;

/* Value bytes per packet. Derived from the real header length so a
   header change can never silently truncate the tail. */
static u32 ra_chunk = RA_SNAP_CHUNK_BYTES;

/* Serial as-is, padded with '~'. Not '_': serials contain underscores
   (SLUS_210.65). */
static void ra_id_put(const char *src)
{
    int i;

    for (i = 0; i < 15; i++) {
        char c = src[i];

        ra_payload[RA_OFF(RA_F_ID) + i] =
            (c >= 0x20 && c < 0x7F) ? (u8)c : (u8)'~';
    }
}

static void ra_head_build(void)
{
    static const char tag[] = "RA15";
    int pos = 0;
    unsigned int i;
    int j;

    for (j = 0; tag[j] != '\0'; j++)
        ra_payload[pos++] = (u8)tag[j];

    for (i = 0; i < RA_FIELD_COUNT; i++) {
        const char *l = ra_fields[i].label;

        ra_payload[pos++] = ' ';
        for (j = 0; l[j] != '\0'; j++)
            ra_payload[pos++] = (u8)l[j];
        ra_payload[pos++] = '=';

        ra_fields[i].off = pos;
        for (j = 0; j < ra_fields[i].width; j++)
            ra_payload[pos++] = '0';
    }

    ra_payload[pos++] = ' ';
    ra_head_len = pos;

    ra_chunk = (u32)(RA_PAYLOAD - ra_head_len);
    if (ra_chunk > RA_SNAP_CHUNK_BYTES)
        ra_chunk = RA_SNAP_CHUNK_BYTES;

    ra_id_put(ra_game_id);
}

/* ---- Formatting helpers (no libc in this module) ---------------------- */

static void ra_fmt(u8 *dst, u32 v, int width)
{
    int i;

    for (i = width - 1; i >= 0; i--) {
        dst[i] = (u8)('0' + (v % 10));
        v /= 10;
    }
}

static void ra_fmt_err(u8 *dst, int v)
{
    u32 a;

    if (v < 0) {
        dst[0] = '-';
        a = (u32)(-v);
    } else {
        dst[0] = '+';
        a = (u32)v;
    }

    ra_fmt(dst + 1, a, 3);
}

/* Parses `len` hex digits at s[off]. Returns 0 on a bad digit. */
static u32 ra_hex_at(const char *s, int off, int len)
{
    u32 v = 0;
    int i;

    for (i = 0; i < len; i++) {
        char c = s[off + i];

        v <<= 4;
        if (c >= '0' && c <= '9')
            v |= (u32)(c - '0');
        else if (c >= 'A' && c <= 'F')
            v |= (u32)(c - 'A' + 10);
        else if (c >= 'a' && c <= 'f')
            v |= (u32)(c - 'a' + 10);
        else
            return 0;
    }

    return v;
}

/* Writes "a.b.c.d" for an address in network byte order. Returns length. */
/* Eight hex digits. */
static void ra_fmt_hex8(char *dst, u32 v)
{
    static const char hex[] = "0123456789abcdef";
    int i;

    for (i = 7; i >= 0; i--) {
        dst[i] = hex[v & 0xF];
        v >>= 4;
    }
}

static int ra_fmt_ip(char *dst, u32 ip)
{
    int pos = 0, k;

    for (k = 0; k < 4; k++) {
        u32 o = (ip >> (8 * k)) & 0xFF;

        if (k > 0)
            dst[pos++] = '.';
        if (o >= 100)
            dst[pos++] = (char)('0' + o / 100);
        if (o >= 10)
            dst[pos++] = (char)('0' + (o / 10) % 10);
        dst[pos++] = (char)('0' + o % 10);
    }

    dst[pos] = '\0';

    return pos;
}

/* IPv4 header checksum: one's complement sum of 16-bit words. */
static u16 ra_ip_checksum(const u8 *hdr, int len)
{
    u32 sum = 0;
    int i;

    for (i = 0; i < len; i += 2)
        sum += ((u32)hdr[i] << 8) | hdr[i + 1];

    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);

    return (u16)(~sum);
}

static u32 ra_usec_delta(const iop_sys_clock_t *from, const iop_sys_clock_t *to)
{
    iop_sys_clock_t d;
    u32 sec = 0, usec = 0;

    d.hi = 0;
    d.lo = to->lo - from->lo;
    SysClock2USec(&d, &sec, &usec);

    return sec * 1000000 + usec;
}

/* ---- Frame headers, filled once ---------------------------------------- */

static void ra_frame_init(void)
{
    USE_SMAP_EMAC3_REGS;
#ifndef RA_MINISTACK
    u32 mac_hi, mac_lo;
    u16 total_len = RA_IP_HLEN + RA_UDP_HLEN + RA_PAYLOAD;
    u16 udp_len = RA_UDP_HLEN + RA_PAYLOAD;
    u16 csum;
    u8 *e = ra_frame;
    u8 *ip = &ra_frame[RA_ETH_HLEN];
    u8 *udp = &ra_frame[RA_ETH_HLEN + RA_IP_HLEN];
#endif
    int i;

    ra_head_build();

#ifdef RA_MINISTACK
    /* The ministack fills the Ethernet and IP headers and resolves the
       MAC; the UDP lengths are set on every send. */
    udp_packet_init((udp_packet_t *)ra_frame, ra_swap32(ra_dst_ip), RA_DST_PORT);
#else
    /* Ethernet. Own MAC from the controller, as SMAPGetMACAddress() does. */
    for (i = 0; i < 6; i++)
        e[i] = ra_dst_mac[i];

    mac_hi = SMAP_EMAC3_GET32(SMAP_R_EMAC3_ADDR_HI);
    mac_lo = SMAP_EMAC3_GET32(SMAP_R_EMAC3_ADDR_LO);
    e[6] = (u8)(mac_hi >> 8);
    e[7] = (u8)mac_hi;
    e[8] = (u8)(mac_lo >> 24);
    e[9] = (u8)(mac_lo >> 16);
    e[10] = (u8)(mac_lo >> 8);
    e[11] = (u8)mac_lo;

    e[12] = 0x08; /* EtherType IPv4 */
    e[13] = 0x00;

    /* IPv4. No fragmentation, so identification stays zero. */
    ip[0] = 0x45; /* version 4, 5 words */
    ip[1] = 0x00; /* TOS */
    ip[2] = (u8)(total_len >> 8);
    ip[3] = (u8)total_len;
    ip[4] = 0x00; /* identification */
    ip[5] = 0x00;
    ip[6] = 0x00; /* flags, fragment offset */
    ip[7] = 0x00;
    ip[8] = 64;    /* TTL */
    ip[9] = 17;    /* UDP */
    ip[10] = 0x00; /* checksum, below */
    ip[11] = 0x00;
    /* Network byte order already: the low byte in memory is the first octet. */
    ip[12] = (u8)(ra_src_ip);
    ip[13] = (u8)(ra_src_ip >> 8);
    ip[14] = (u8)(ra_src_ip >> 16);
    ip[15] = (u8)(ra_src_ip >> 24);
    ip[16] = (u8)(ra_dst_ip);
    ip[17] = (u8)(ra_dst_ip >> 8);
    ip[18] = (u8)(ra_dst_ip >> 16);
    ip[19] = (u8)(ra_dst_ip >> 24);

    csum = ra_ip_checksum(ip, RA_IP_HLEN);
    ip[10] = (u8)(csum >> 8);
    ip[11] = (u8)csum;

    /* UDP. The checksum is optional in IPv4 and left at zero. */
    udp[0] = (u8)(RA_SRC_PORT >> 8);
    udp[1] = (u8)RA_SRC_PORT;
    udp[2] = (u8)(RA_DST_PORT >> 8);
    udp[3] = (u8)RA_DST_PORT;
    udp[4] = (u8)(udp_len >> 8);
    udp[5] = (u8)udp_len;
    udp[6] = 0x00;
    udp[7] = 0x00;
#endif

    /* Payload padding. */
    for (i = ra_head_len; i < RA_PAYLOAD - 1; i++)
        ra_payload[i] = '.';
    ra_payload[RA_PAYLOAD - 1] = '\n';

    ra_fmt(&ra_payload[RA_OFF(RA_F_SZ)], RA_PAYLOAD, 4);

    /* Link mode as negotiated by the driver. 10 Mbit or half duplex
       would explain collisions with incoming traffic. */
    {
        u32 mode1 = SMAP_EMAC3_GET32(SMAP_R_EMAC3_MODE1);
        u32 media = mode1 & SMAP_E3_MEDIA_MSK;
        u8 *lk = &ra_payload[RA_OFF(RA_F_LK)];

        if (media == SMAP_E3_MEDIA_100M) {
            lk[0] = '1';
            lk[1] = '0';
            lk[2] = '0';
        } else if (media == SMAP_E3_MEDIA_10M) {
            lk[0] = '0';
            lk[1] = '1';
            lk[2] = '0';
        } else {
            lk[0] = '9';
            lk[1] = '9';
            lk[2] = '9';
        }

        lk[3] = (mode1 & SMAP_E3_FDX_ENABLE) ? 'F' : 'H';
    }
}

/* Whether the transmitter is busy. GNP_0 in TxMODE0 stays set until the
   controller has finished the previous frame; SMAPSendPacket() would
   busy-wait on it. */
static int ra_tx_busy(void)
{
#ifdef RA_MINISTACK
    /* The ministack's driver queues frames and waits for room itself. */
    return 0;
#else
    USE_SMAP_EMAC3_REGS;

    return (SMAP_EMAC3_GET(SMAP_R_EMAC3_TxMODE0) & SMAP_E3_TX_GNP_0) != 0;
#endif
}

#ifdef RA_MINISTACK
static udp_socket_t *ra_ms_sock = NULL;
#endif

/* Puts one whole frame on the wire. */
static int ra_tx(u8 *frame, int len)
{
#ifdef RA_MINISTACK
    return udp_packet_send_ll(ra_ms_sock, (udp_packet_t *)frame, (uint16_t)(len - RA_HDR_LEN), NULL, 0);
#else
    return SMAPSendPacket(frame, len);
#endif
}

/* ---- Control messages to the PC: down the raw telemetry path, not lwIP,
   which puts nothing on the wire from a running game. Headers copied from
   the telemetry frame, lengths and checksum redone. */
#define RA_CTL_MAX 128

static u8 ra_ctl_frame[RA_HDR_LEN + RA_CTL_MAX + 4] __attribute__((aligned(16)));

static void ra_ctl_send(const char *msg, int len)
{
    u8 *ip = &ra_ctl_frame[RA_ETH_HLEN];
    u8 *udp = &ra_ctl_frame[RA_ETH_HLEN + RA_IP_HLEN];
    u16 total_len, udp_len, csum;
    int i;

    if (len <= 0 || len > RA_CTL_MAX)
        return;

    /* Wait for the transmitter instead of testing it: this runs right after
       the telemetry send, when GNP is still up. Bounded spin, a frame takes
       ~120 us. */
    for (i = 0; i < 20000 && ra_tx_busy(); i++)
        ;
    if (ra_tx_busy())
        return; /* wedged; everything on this path repeats */

    for (i = 0; i < RA_HDR_LEN; i++)
        ra_ctl_frame[i] = ra_frame[i];
    for (i = 0; i < len; i++)
        ra_ctl_frame[RA_HDR_LEN + i] = (u8)msg[i];

    /* The wire minimum is 60 bytes before the FCS; pad with spaces
       rather than trust the controller to. */
    while (RA_HDR_LEN + len < 60)
        ra_ctl_frame[RA_HDR_LEN + len++] = ' ';

    total_len = RA_IP_HLEN + RA_UDP_HLEN + len;
    ip[2] = (u8)(total_len >> 8);
    ip[3] = (u8)total_len;
    ip[10] = 0;
    ip[11] = 0;
    csum = ra_ip_checksum(ip, RA_IP_HLEN);
    ip[10] = (u8)(csum >> 8);
    ip[11] = (u8)csum;

    udp_len = RA_UDP_HLEN + len;
    udp[4] = (u8)(udp_len >> 8);
    udp[5] = (u8)udp_len;
    udp[6] = 0; /* checksum optional in IPv4, and it covers the old payload */
    udp[7] = 0;

    ra_tx(ra_ctl_frame, RA_HDR_LEN + len);
}

/* ---- Sending one snapshot ---------------------------------------------- */

/* The snapshot is copied out whole before it is split into packets, so
   that all parts hold one frame. Whole words, for ra_take_changes(). */
static u8 ra_stage[(RA_SNAP_MAX_BYTES + 3) & ~3] __attribute__((aligned(4)));

/* Byte loops took the IOP most of a millisecond per snapshot; words when
   both sides share alignment, halfwords when they share parity. */
static void ra_copy(u8 *d, const u8 *src, u32 n)
{
    u32 i = 0;

    if ((((u32)d ^ (u32)src) & 3) == 0) {
        while (i < n && ((u32)(d + i) & 3) != 0) {
            d[i] = src[i];
            i++;
        }
        for (; i + 4 <= n; i += 4)
            *(u32 *)(d + i) = *(const u32 *)(src + i);
    } else if ((((u32)d ^ (u32)src) & 1) == 0) {
        if (i < n && ((u32)(d + i) & 1) != 0) {
            d[i] = src[i];
            i++;
        }
        for (; i + 2 <= n; i += 2)
            *(u16 *)(d + i) = *(const u16 *)(src + i);
    }
    for (; i < n; i++)
        d[i] = src[i];
}

/* Changes only. ra_stage keeps the last snapshot; a new one is copied
   over it block by block, and each block that differs stays marked until
   a packet with it is out. */

static int ra_chg_ok = 0;           /* the RAO1 answer carried " changes" */
static int ra_chg_based = 0;        /* ra_stage began as a whole snapshot that went out */
static volatile int ra_chg_ask = 0; /* an RAF1 came: send a whole one */
static u32 ra_chg_base = 0;         /* seq of the snapshot the PC has */
static u32 ra_chg_bytes = 0;        /* and its size */
static u32 ra_whole_sq = 0;         /* seq of the last whole one */
static int ra_whole_any = 0;
static u32 ra_chg_map[(RA_CHG_BLOCKS_MAX + 31) / 32]; /* a bit per block that differs */

/* Sets ra_chg_ok from the words after the version in the RAO1 answer. */
static void ra_parse_answer(const char *rx, int got)
{
    static const char word[] = " changes";
    int i, k;

    for (i = 0; i < got && rx[i] != '\0'; i++) {
        for (k = 0; word[k] != '\0' && i + k < got && rx[i + k] == word[k]; k++)
            ;
        if (word[k] == '\0')
            ra_chg_ok = 1;
    }
}

/* Copies a snapshot over ra_stage and marks the blocks that differ. Returns
   how many are marked, those from before included. Both sides are aligned to
   words; the last word may hold up to three bytes that mean nothing. */
static u32 ra_take_changes(const u8 *src, u32 n)
{
    const u32 *s = (const u32 *)src;
    u32 *d = (u32 *)ra_stage;
    u32 words = (n + 3) / 4, at, b, marked = 0;

    for (b = 0, at = 0; at < words; b++) {
        u32 end = at + RA_CHG_BLOCK / 4, bit = 1u << (b & 31);

        if (end > words)
            end = words;
        for (; at < end; at++) {
            u32 v = s[at];

            if (v != d[at]) {
                d[at] = v;
                ra_chg_map[b >> 5] |= bit;
            }
        }
        if (ra_chg_map[b >> 5] & bit)
            marked++;
    }
    return marked;
}

static void ra_put32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

/* Fills a packet with the marked blocks from *b on, *b being where the next
   packet goes on. Returns its value bytes. */
static u32 ra_put_changes(u8 *out, u32 nb, u32 *b)
{
    u32 blocks = (nb + RA_CHG_BLOCK - 1) / RA_CHG_BLOCK, at = RA_CHG_HEAD, n = 0;

    ra_put32(out, ra_chg_base);
    ra_put32(out + 4, nb);
    for (; *b < blocks && n < RA_CHG_PER_PART; (*b)++) {
        u32 off = *b * RA_CHG_BLOCK, len = nb - off;

        if (!(ra_chg_map[*b >> 5] & (1u << (*b & 31))))
            continue;
        if (len > RA_CHG_BLOCK)
            len = RA_CHG_BLOCK;
        out[at] = (u8)*b;
        out[at + 1] = (u8)(*b >> 8);
        ra_copy(&out[at + 2], &ra_stage[off], len);
        at += 2 + len;
        n++;
    }
    return at;
}

/* The snapshot ra_send_one() sends: picked by ra_snap_pending() among
   the slots (see "Slots" in ra_snap.h). NULL sends a header only. */
static volatile struct ra_snap *ra_cur = NULL;

static void ra_send_one(void)
{
    USE_SMAP_REGS;
    iop_sys_clock_t t0, t1;
    u32 nb = 0, parts = 1, part, sq = 0;
    u32 every = 1, marked = 0, next = 0; /* Next: ra_put_changes()'s place */
    int track = 0, whole = 1, sent = 1;  /* Track: this set goes as changes */

    ra_rxq = SMAP_REG8(SMAP_R_RXFIFO_FRAME_CNT);

    /* Game from a share: the snapshot is skipped while received frames
       are queued for the game's stream. */
    if (!ra_rx_in_game && ra_rxq != 0) {
        ra_skip++;
        return;
    }

    /* Checked once per snapshot, not per part: dropping the last part
       of three would waste the two already sent. Busy means the whole
       snapshot waits for the next poll. Pushing into a busy controller
       produced duplicate frames on the wire. */
    if (ra_tx_busy()) {
        ra_skip++;
        return;
    }

    ra_fmt(&ra_payload[RA_OFF(RA_F_US)], ra_us, 5);
    ra_fmt(&ra_payload[RA_OFF(RA_F_MX)], ra_us_max, 5);
    ra_fmt(&ra_payload[RA_OFF(RA_F_RXQ)], ra_rxq, 3);
    ra_fmt(&ra_payload[RA_OFF(RA_F_FAIL)], ra_fail, 6);
    ra_fmt_err(&ra_payload[RA_OFF(RA_F_ERR)], ra_err);
    ra_fmt(&ra_payload[RA_OFF(RA_F_SK)], ra_skip, 6);

    /* The DMA from the EE is not atomic and lands front to back. seq is
       taken from the header before the copy; the trailer word after the
       values is the last to arrive. A trailer or header that no longer
       matches after the copy means a newer snapshot overwrote part of
       what was copied: the snapshot is torn and dropped. */
    if (ra_cur != NULL) {
        sq = ra_cur->seq;

        if (ra_cur->magic == RA_SNAP_MAGIC) {
            const u8 *src = (const u8 *)ra_cur + RA_SNAP_HDR;
            u32 tail;

            nb = ra_cur->bytes;
            if (nb > RA_SNAP_MAX_BYTES)
                nb = RA_SNAP_MAX_BYTES;

            /* A set too long to go out whole every frame. */
            every = ra_cur->whole_every;
            if (every < 1 || every > RA_SNAP_PARTS)
                every = 1;
            track = every > 1 && ra_chg_ok;
            if (every > 1 && !track && ra_sent_any && sq != ra_sent_sq && sq - ra_whole_sq < every) {
                ra_sent_sq = sq; /* a PC that takes no changes: left out */
                return;
            }

            if (track)
                marked = ra_take_changes(src, nb);
            else
                ra_copy(ra_stage, src, nb);

            tail = *(volatile u32 *)((const u8 *)ra_cur + RA_SNAP_TRAILER_OFF(nb));

            if (tail != sq || ra_cur->seq != sq) {
                ra_snap_bad++;
                return; /* the next poll copies it whole */
            } else {
                ra_fmt(&ra_payload[RA_OFF(RA_F_SQ)], sq, 6);
                ra_fmt(&ra_payload[RA_OFF(RA_F_DS)], ra_cur->dma_skip, 6);
                ra_fmt(&ra_payload[RA_OFF(RA_F_N)], ra_cur->count, 4);
                ra_fmt(&ra_payload[RA_OFF(RA_F_RC)], ra_cur->read_cycles > 9999999 ? 9999999 : ra_cur->read_cycles, 7);
                ra_fmt(&ra_payload[RA_OFF(RA_F_FC)], ra_cur->frame_cycles > 9999999 ? 9999999 : ra_cur->frame_cycles, 7);
                ra_fmt(&ra_payload[RA_OFF(RA_F_W)], ra_cur->pad[0] > 9999 ? 9999 : ra_cur->pad[0], 4);

                ra_id_put((const char *)ra_cur->game_id);
            }
        } else {
            ra_snap_bad++;
        }
    }

    ra_fmt(&ra_payload[RA_OFF(RA_F_BAD)], ra_snap_bad, 4);

    /* Changes, unless there are too many or the PC has nothing to put
       them on. A repeat (the keep-alive) is whole too. */
    if (track && nb > 0) {
        whole = !ra_chg_based || ra_chg_bytes != nb || ra_chg_ask || sq == ra_chg_base ||
                sq - ra_whole_sq >= RA_CHG_WHOLE_EVERY || marked > RA_CHG_PER_PART * RA_CHG_PARTS;
        if (whole && ra_whole_any && sq != ra_whole_sq && sq - ra_whole_sq < every) {
            ra_sent_sq = sq; /* too soon after the last: with the next one */
            return;
        }
    }
    ra_payload[3] = whole ? '5' : 'D';

    if (nb > 0) {
        parts = (nb + ra_chunk - 1) / ra_chunk;
        if (!whole) /* One packet even with nothing changed */
            parts = marked > 0 ? (marked + RA_CHG_PER_PART - 1) / RA_CHG_PER_PART : 1;
        if (parts > RA_SNAP_PARTS)
            parts = RA_SNAP_PARTS;
    }

    GetSystemTime(&t0);

    for (part = 0; part < parts; part++) {
        u32 off = part * ra_chunk;
        u32 len = nb > off ? nb - off : 0;
        int ret;

        if (len > ra_chunk)
            len = ra_chunk;
        if (!whole)
            len = ra_put_changes(&ra_payload[ra_head_len], nb, &next);

        ra_fmt(&ra_payload[RA_OFF(RA_F_SEQ)], ra_seq, 6);
        ra_fmt(&ra_payload[RA_OFF(RA_F_VB)], len, 4);
        ra_fmt(&ra_payload[RA_OFF(RA_F_PT)], part, 1);
        ra_fmt(&ra_payload[RA_OFF(RA_F_NP)], parts, 1);

        if (whole)
            ra_copy(&ra_payload[ra_head_len], &ra_stage[off], len);

        ret = ra_tx(ra_frame, RA_FRAME_LEN);

        if (ret < 0) {
            ra_fail++;
            ra_err = ret;
            sent = 0;
        }

        ra_seq++;
    }

    GetSystemTime(&t1);

    ra_us = ra_usec_delta(&t0, &t1);
    if (ra_us > ra_us_max)
        ra_us_max = ra_us;

    /* The seq taken before the copy, not the buffer's current one: a
       snapshot that landed during the sends is still pending. */
    if (nb > 0) {
        ra_sent_sq = sq;
        ra_sent_any = 1;
    }

    /* What the PC has now. Changes that did not all go out stay marked
       and go with the next, on the same base. */
    if (nb > 0 && whole) {
        ra_whole_sq = sq;
        ra_whole_any = 1;
        ra_chg_based = track && sent;
        ra_chg_ask = 0;
    }
    if (track && nb > 0 && sent) {
        for (part = 0; part < sizeof(ra_chg_map) / sizeof(ra_chg_map[0]); part++)
            ra_chg_map[part] = 0;
        ra_chg_base = sq;
        ra_chg_bytes = nb;
    }
}

/* A slot whose DMA has finished: the header and the trailer agree.
   ra_send_one() checks again after its copy. */
static int ra_slot_complete(volatile struct ra_snap *s, u32 *sq)
{
    u32 nb;

    if (s->magic != RA_SNAP_MAGIC)
        return 0;
    *sq = s->seq;
    nb = s->bytes;
    if (nb > RA_SNAP_MAX_BYTES)
        return 0;
    return *(volatile u32 *)((volatile u8 *)s + RA_SNAP_TRAILER_OFF(nb)) == *sq;
}

/* Sets ra_cur to the snapshot to send: the oldest complete one newer
   than the last sent, else the newest. Returns 1 for a new one, 0 for
   one sent already, -1 for none. */
static int ra_snap_pending(void)
{
    volatile struct ra_snap *next = NULL, *latest = NULL;
    u32 slots, stride, k, sq, next_sq = 0, latest_sq = 0;

    ra_cur = ra_snap;
    if (ra_snap == NULL || ra_snap->magic != RA_SNAP_MAGIC)
        return -1;
    slots = ra_snap->slots;
    stride = ra_snap->stride;
    if (slots <= 1 || slots > RA_SNAP_SLOTS || (stride & 63) != 0 ||
        stride < (u32)RA_SNAP_TOTAL_FOR(ra_snap->bytes > RA_SNAP_MAX_BYTES ? RA_SNAP_MAX_BYTES : ra_snap->bytes))
        return (!ra_sent_any || ra_snap->seq != ra_sent_sq) ? 1 : 0;

    for (k = 0; k < slots; k++) {
        volatile struct ra_snap *s = (volatile struct ra_snap *)((volatile u8 *)ra_snap + k * stride);

        if (!ra_slot_complete(s, &sq))
            continue;
        if (latest == NULL || (int)(sq - latest_sq) > 0) {
            latest = s;
            latest_sq = sq;
        }
        if (ra_sent_any && (int)(sq - ra_sent_sq) > 0 && (next == NULL || (int)(sq - next_sq) < 0)) {
            next = s;
            next_sq = sq;
        }
    }
    if (!ra_sent_any)
        next = latest;
    ra_cur = next != NULL ? next : latest;
    return next != NULL ? 1 : 0;
}

/* ---- Discovery --------------------------------------------------------- */

#define RA_DISC_POLL_US 50000              /* poll interval for the reply */
#define RA_DISC_POLLS   20                 /* 20 * 50 ms = 1 s per attempt */
#define RA_DISC_FAST    10                 /* attempts at 1 s intervals */
#define RA_DISC_SLOW_US (30 * 1000 * 1000) /* then one attempt every 30 s */

/* Time spent in discovery. Subtracted from the start-up hold-off. */
static u32 ra_disc_us = 0;

#ifdef RA_MINISTACK
/* Messages from the PC, taken by the port handler and handled by the
   thread. One slot holds one short datagram. */
#define RA_MS_SLOTS 8
/* The PC pads its messages to 128 bytes and more; the raw road takes
   frames up to 256. */
#define RA_MS_MSG   256

struct ra_ms_msg
{
    u32 src;
    int len;
    char text[RA_MS_MSG];
};

static struct ra_ms_msg ra_ms_ring[RA_MS_SLOTS];
static volatile u32 ra_ms_head = 0, ra_ms_tail = 0;
static u8 ra_ms_buf[RA_MS_MSG + 64] __attribute__((aligned(64)));

static void ra_handle_pc(char *rx, int got);

/* The ministack calls this for every datagram to our port, with the
   first 44 bytes of the frame. The payload starts at 42; the receive
   FIFO is read in words, so the read starts at 40. */
static int ra_ms_rx(udp_socket_t *sock, void *arg, const uint8_t *hdr, uint16_t hdr_len)
{
    struct ra_ms_msg *m;
    int up, i;

    (void)sock;
    (void)arg;
    if (hdr_len < 40)
        return 0;
    up = (((int)hdr[38] << 8) | hdr[39]) - RA_UDP_HLEN;
    if (up <= 0 || up >= RA_MS_MSG || ra_ms_head - ra_ms_tail >= RA_MS_SLOTS)
        return 0;

    smap_fifo_read(40, ra_ms_buf, (u32)((2 + up + 3) & ~3));
    m = &ra_ms_ring[ra_ms_head % RA_MS_SLOTS];
    m->src = (u32)hdr[26] | ((u32)hdr[27] << 8) | ((u32)hdr[28] << 16) | ((u32)hdr[29] << 24);
    for (i = 0; i < up; i++)
        m->text[i] = (char)ra_ms_buf[2 + i];
    m->text[up] = '\0';
    m->len = up;
    ra_ms_head++;
    return 0;
}

static volatile int ra_ms_answered = 0;

/* Hands the queued messages to ra_handle_pc; "RAO1" marks the PC found
   and names its address. */
static void ra_ms_poll(void)
{
    while (ra_ms_tail != ra_ms_head) {
        struct ra_ms_msg *m = &ra_ms_ring[ra_ms_tail % RA_MS_SLOTS];

        if (m->len >= 4 && m->text[0] == 'R' && m->text[1] == 'A' && m->text[2] == 'O' && m->text[3] == '1') {
            if (!ra_ms_answered && m->src != 0 && m->src != INADDR_BROADCAST)
                ra_dst_ip = m->src;
            ra_parse_answer(m->text, m->len);
            ra_ms_answered = 1;
        } else {
            ra_handle_pc(m->text, m->len);
        }
        ra_ms_tail++;
    }
}

/* "RAP1 <own-ip> <port>" to the PC from the settings, or to everyone,
   until the PC answers. Every attempt sets up the frame again, so an
   ARP that failed is asked again. */
static int ra_discover(void)
{
    char req[48];
    int len, tries = 0, w;

    req[0] = 'R';
    req[1] = 'A';
    req[2] = 'P';
    req[3] = '1';
    req[4] = ' ';
    len = 5 + ra_fmt_ip(&req[5], ra_src_ip);
    req[len++] = ' ';
    ra_fmt((u8 *)&req[len], RA_SRC_PORT, 5);
    len += 5;
    req[len] = '\0';

    for (;;) {
        ra_dst_ip = ra_pc_ip != 0 ? ra_pc_ip : INADDR_BROADCAST;
        ra_frame_init();
        ra_ctl_send(req, len);

        for (w = 0; w < RA_DISC_POLLS; w++) {
            DelayThread(RA_DISC_POLL_US);
            ra_disc_us += RA_DISC_POLL_US;
            ra_ms_poll();
            if (ra_ms_answered) {
                ra_frame_init();
                return 1;
            }
        }

        tries++;
        if (tries >= RA_DISC_FAST) {
            DelayThread(RA_DISC_SLOW_US);
            if (ra_disc_us < 0xF0000000)
                ra_disc_us += RA_DISC_SLOW_US;
        }
    }
}
#else
/* Fills the MAC that frames to ip carry: the PC's own on the local
   subnet, the gateway's otherwise. Returns 0 while the stack does not
   know it. */
static int ra_next_hop_mac(u32 ip, u8 *mac)
{
    if (ra_mask != 0 && ra_gw != 0 && (ip & ra_mask) != (ra_src_ip & ra_mask))
        return etharp_lookup_mac(ra_gw, mac);
    return etharp_lookup_mac(ip, mac);
}

/* Broadcasts "RAP1 <own-ip> <port>" and waits for "RAO1". The same
   request also goes to the PC client from the settings, when set.

   Own address is in the text because the PC client may run inside a
   container behind NAT, which rewrites the source address; the client
   replies to the address in the packet. The port is the telemetry
   source port, so the reply lands on this socket.

   Returns 1 once both the PC's IP and MAC are known, 0 only if no
   socket could be opened. There is no timeout: while the PC is silent
   the query repeats, first every second, then every 30 seconds. */
static int ra_discover(void)
{
    struct sockaddr_in me, to, pc, from;
    socklen_t fromlen;
    char req[48], rx[64];
    int s, on = 1, len, tries = 0, w, got;

    s = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0)
        return 0;

    lwip_setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));

    me.sin_family = AF_INET;
    me.sin_port = htons(RA_SRC_PORT);
    me.sin_addr.s_addr = INADDR_ANY;
    if (lwip_bind(s, (struct sockaddr *)&me, sizeof(me)) < 0) {
        lwip_close(s);
        return 0;
    }

    to.sin_family = AF_INET;
    to.sin_port = htons(RA_DST_PORT);
    to.sin_addr.s_addr = INADDR_BROADCAST;
    pc.sin_family = AF_INET;
    pc.sin_port = htons(RA_DST_PORT);
    pc.sin_addr.s_addr = ra_pc_ip;

    req[0] = 'R';
    req[1] = 'A';
    req[2] = 'P';
    req[3] = '1';
    req[4] = ' ';
    len = 5 + ra_fmt_ip(&req[5], ra_src_ip);
    req[len++] = ' ';
    ra_fmt((u8 *)&req[len], RA_SRC_PORT, 5);
    len += 5;
    req[len] = '\0';

    for (;;) {
        lwip_sendto(s, req, len, 0, (struct sockaddr *)&to, sizeof(to));
        if (ra_pc_ip != 0)
            lwip_sendto(s, req, len, 0, (struct sockaddr *)&pc, sizeof(pc));

        for (w = 0; w < RA_DISC_POLLS; w++) {
            DelayThread(RA_DISC_POLL_US);
            ra_disc_us += RA_DISC_POLL_US;

            /* Eight arguments: SMSTCPIP's recvfrom splits an SMB header
               from the payload. We want the whole datagram in rx. */
            fromlen = sizeof(from);
            got = lwip_recvfrom(s, NULL, 0, rx, sizeof(rx), MSG_DONTWAIT,
                                (struct sockaddr *)&from, &fromlen);

            if (got >= 4 && rx[0] == 'R' && rx[1] == 'A' && rx[2] == 'O' && rx[3] == '1') {
                u32 ip = from.sin_addr.s_addr;

                /* The reply came through the stack, so the stack has
                   already recorded the sender's IP/MAC pair, or the
                   gateway's for a PC behind a router. An IP without a
                   MAC is useless: a frame with no destination would
                   vanish silently. Keep asking in that case. */
                if (ip != 0 && ip != INADDR_BROADCAST && ra_next_hop_mac(ip, ra_dst_mac)) {
                    ra_dst_ip = ip;
                    ra_parse_answer(rx, got);
                    /* Kept open for unlock notices; closed for a game
                       from a share, which receives none. */
                    if (ra_rx_in_game)
                        ra_sock = s;
                    else
                        lwip_close(s);
                    return 1;
                }
            }
        }

        tries++;
        if (tries >= RA_DISC_FAST) {
            DelayThread(RA_DISC_SLOW_US);
            if (ra_disc_us < 0xF0000000)
                ra_disc_us += RA_DISC_SLOW_US;
        }
    }
}
#endif

/* ---- Network gamepad ---------------------------------------------------
   The last "RAJ1" state from the PC, kept as the DualShock 2 report the
   pad emulator hands to the game: buttons active-low, sticks RX RY LX
   LY, twelve pressures. net_pademu reads it through export 5. */
#define RA_PAD_LEN         18
#define RA_PAD_HOLD_TICKS  750 /* 3 s without a state: the PC's pad is gone */
#define RA_PAD_FRESH_TICKS 125 /* 500 ms without a state releases every button */

static u8 ra_pad[RA_PAD_LEN];
static volatile int ra_pad_ttl = 0; /* counts down from RA_PAD_HOLD_TICKS */
static u32 ra_pad_seq = 0;

/* Set by the pad emulator's first read. Until then no gamepad state is
   taken and the hold-off reads nothing. */
static volatile int ra_pad_wanted = 0;

/* Set when the loader gave no snapshot buffer: the game has no watch
   list and this module only serves the gamepad. */
static int ra_pad_only = 0;

/* Pressure bytes 6..17 in report order, each with its button bit. */
static const u16 ra_pad_pressure_bit[12] = {
    0x0020, 0x0080, 0x0010, 0x0040, /* right, left, up, down */
    0x1000, 0x2000, 0x4000, 0x8000, /* triangle, circle, cross, square */
    0x0400, 0x0800, 0x0100, 0x0200, /* L1, R1, L2, R2 */
};

/* "RAJ1 <seq:8> <buttons:4> <lx:2><ly:2><rx:2><ry:2>", hex. Buttons
   arrive in libpad order with a set bit for a pressed button. The two
   copies of each datagram (unicast and broadcast) share a seq; the
   second is dropped. */
static void ra_pad_take(const char *rx, int got)
{
    u8 rep[RA_PAD_LEN];
    u32 seq, b;
    int i, state;

    if (got < 27 || !ra_pad_wanted)
        return;

    seq = ra_hex_at(rx, 5, 8);
    if (seq == ra_pad_seq && ra_pad_ttl > 0) {
        ra_pad_ttl = RA_PAD_HOLD_TICKS;
        return;
    }

    b = ra_hex_at(rx, 14, 4);
    rep[0] = (u8)(~b & 0xFF);
    rep[1] = (u8)((~b >> 8) & 0xFF);
    rep[2] = (u8)ra_hex_at(rx, 23, 2); /* RX */
    rep[3] = (u8)ra_hex_at(rx, 25, 2); /* RY */
    rep[4] = (u8)ra_hex_at(rx, 19, 2); /* LX */
    rep[5] = (u8)ra_hex_at(rx, 21, 2); /* LY */
    for (i = 0; i < 12; i++)
        rep[6 + i] = (b & ra_pad_pressure_bit[i]) ? 0xFF : 0x00;

    CpuSuspendIntr(&state);
    for (i = 0; i < RA_PAD_LEN; i++)
        ra_pad[i] = rep[i];
    ra_pad_seq = seq;
    ra_pad_ttl = RA_PAD_HOLD_TICKS;
    CpuResumeIntr(state);
}

/* Export 5: copies the gamepad state into dst. A neutral pad once the PC
   has been quiet for RA_PAD_FRESH_TICKS. Returns 2 while the state is
   fresh, 1 while the PC's pad is quiet but still counted as plugged in,
   0 when there is none. */
int ra_pad_read(u8 *dst, int size)
{
    int state, fresh, held, i;

    if (size > RA_PAD_LEN)
        size = RA_PAD_LEN;

    ra_pad_wanted = 1;

    CpuSuspendIntr(&state);
    held = ra_pad_ttl > 0;
    fresh = ra_pad_ttl > RA_PAD_HOLD_TICKS - RA_PAD_FRESH_TICKS;
    for (i = 0; i < size; i++) {
        if (fresh)
            dst[i] = ra_pad[i];
        else if (i < 2)
            dst[i] = 0xFF;
        else if (i < 6)
            dst[i] = 0x80;
        else
            dst[i] = 0x00;
    }
    CpuResumeIntr(state);

    return fresh ? 2 : held;
}

/* ---- Messages from the PC ---------------------------------------------- */

/* Decimal digits at s, stopping at the first non-digit. */
static u32 ra_dec_at(const char *s, int max)
{
    u32 v = 0;
    int i;

    for (i = 0; i < max && s[i] >= '0' && s[i] <= '9'; i++)
        v = v * 10 + (u32)(s[i] - '0');

    return v;
}

/* One message from the PC, whichever road it came in on. */
static void ra_handle_pc(char *rx, int got)
{
    char ack[48];
    int dma = 0, n;

    if (got < 5)
        return;

    ra_hb_rx++;

    if (rx[0] != 'R' || rx[1] != 'A' || rx[3] != '1' || rx[4] != ' ')
        return;

    if (rx[2] == 'J') {
        /* "RAJ1": stores the gamepad state; no ack. */
        ra_pad_take(rx, got);
        return;
    }

    if (rx[2] == 'F') {
        /* "RAF1": the next snapshot goes whole; no ack. */
        ra_chg_ask = 1;
        return;
    }

    if (rx[2] == 'R') {
        /* "RAR1": leave the game for the loader. The second copy of the
           datagram never matters: the first one ends this module. */
        ra_event.magic = RA_EVENT_MAGIC;
        ra_event.seq++;
        ra_event.kind = RA_EVENT_RESET;
        ra_event.arg = 0;
    } else if (rx[2] == 'U') {
        /* Every notice arrives twice, unicast and broadcast (the console
           answers no ARP in play). The same achievement within a few
           seconds is one pulse. */
        static u32 last_id = 0xFFFFFFFF;
        static u32 last_sec = 0;
        iop_sys_clock_t clk;
        u32 sec, usec, id;

        ra_hb_rau++;

        id = ra_dec_at(&rx[5], 10);
        GetSystemTime(&clk);
        SysClock2USec(&clk, &sec, &usec);

        if (id == last_id && sec - last_sec < 3)
            return;
        last_id = id;
        last_sec = sec;

        ra_event.magic = RA_EVENT_MAGIC;
        ra_event.seq++;
        ra_event.kind = RA_EVENT_UNLOCK;
        ra_event.arg = id;
    } else {
        return;
    }

    if (ra_ee_event != 0) {
        SifDmaTransfer_t dmat;

        dmat.src = &ra_event;
        dmat.dest = (void *)ra_ee_event;
        dmat.size = sizeof(ra_event);
        dmat.attr = 0;
        dma = sceSifSetDma(&dmat, 1);
    }

    /* "RAK1 <seq> <ee-buffer> <dma-id>": the PC logs it, which is how a
       notice that never showed is traced to its link. */
    n = 0;
    ack[n++] = 'R';
    ack[n++] = 'A';
    ack[n++] = 'K';
    ack[n++] = '1';
    ack[n++] = ' ';
    ra_fmt((u8 *)&ack[n], ra_event.seq, 6);
    n += 6;
    ack[n++] = ' ';
    ra_fmt_hex8(&ack[n], ra_ee_event);
    n += 8;
    ack[n++] = ' ';
    ra_fmt_err((u8 *)&ack[n], dma);
    n += 4;
    ack[n] = '\0';
    ra_ctl_send(ack, n);
}

/* The lwIP road: worked at boot, dead in play. Kept for the boot
   window; costs one non-blocking call per period. */
static void ra_poll_pc(void)
{
#ifdef RA_MINISTACK
    ra_ms_poll();
#else
    struct sockaddr_in from;
    socklen_t fromlen = sizeof(from);
    char rx[128]; /* an unlock notice is a few dozen bytes */
    int got;

    if (ra_sock < 0)
        return;

    got = lwip_recvfrom(ra_sock, NULL, 0, rx, sizeof(rx) - 1, MSG_DONTWAIT,
                        (struct sockaddr *)&from, &fromlen);
    if (got < 5)
        return;
    rx[got] = '\0';

    ra_handle_pc(rx, got);
#endif
}

/* The raw receive road. Once the game runs, the in-game SMAP driver's
   interrupt path no longer drains the receive FIFO: the frame counter
   climbs to 64 and stays there, and with it lwIP receive and ARP are
   dead. So this thread walks the receive descriptors itself, the way
   HandleRxIntr does: read the frame at the descriptor's pointer, hand a
   UDP datagram for our port to ra_handle_pc, drop everything else, mark
   the descriptor empty, decrement the counter. It must be the ring's
   only consumer while a game runs. */
/* An unlock notice is a frame of about 60 bytes; anything longer is
   not for us and is dropped unread. */
#ifndef RA_MINISTACK
static u8 ra_rxfrm[256] __attribute__((aligned(4)));
static int ra_rx_bdi = 0;
#endif

static void ra_drain_rx(void)
{
#ifdef RA_MINISTACK
    /* The ministack's driver owns the ring and hands our datagrams to
       ra_ms_rx. */
}
#else
    USE_SMAP_REGS;
    USE_SMAP_RX_BD;
    int budget;

    for (budget = 0; budget < 16; budget++) {
        volatile smap_bd_t *bd;
        u16 cs, len, ptr;

        if (SMAP_REG8(SMAP_R_RXFIFO_FRAME_CNT) == 0)
            return;

        bd = &rx_bd[ra_rx_bdi % SMAP_BD_MAX_ENTRY];
        cs = bd->ctrl_stat;
        if (cs & SMAP_BD_RX_EMPTY) {
            /* Frames somewhere in the ring, but not at this index: the
               boot-time driver consumed an unknown number before going
               quiet. Walk until the indexes line up. */
            ra_rx_bdi++;
            continue;
        }

        len = bd->length;
        ptr = bd->pointer;

        if (!(cs & SMAP_BD_RX_ERROR) && len >= 60 && len <= (u16)sizeof(ra_rxfrm)) {
            u32 *w = (u32 *)ra_rxfrm;
            int words, i, up;

            SMAP_REG16(SMAP_R_RXFIFO_RD_PTR) = ptr;
            words = ((int)len + 3) / 4;
            for (i = 0; i < words; i++)
                w[i] = SMAP_REG32(SMAP_R_RXFIFO_DATA);

            /* IPv4 without options, UDP, to our port; everything else
               in the backlog -- mDNS, SSDP, ARP, weeks of broadcast
               noise -- is dropped unread past this line. */
            if (ra_rxfrm[12] == 0x08 && ra_rxfrm[13] == 0x00 &&
                ra_rxfrm[14] == 0x45 && ra_rxfrm[23] == 17 &&
                ra_rxfrm[36] == (RA_SRC_PORT >> 8) &&
                ra_rxfrm[37] == (RA_SRC_PORT & 0xFF)) {
                up = (((int)ra_rxfrm[38] << 8) | ra_rxfrm[39]) - RA_UDP_HLEN;
                if (up > 0 && RA_HDR_LEN + up < (int)sizeof(ra_rxfrm)) {
                    char *pay = (char *)&ra_rxfrm[RA_HDR_LEN];

                    pay[up] = '\0';
                    ra_handle_pc(pay, up);
                }
            }
        }

        SMAP_REG8(SMAP_R_RXFIFO_FRAME_DEC) = 0;
        bd->ctrl_stat = SMAP_BD_RX_EMPTY;
        ra_rx_bdi++;
    }
}
#endif

/* Every ten seconds: "RAH1 <datagrams> <unlocks> 000000 00000000 0".
   No heartbeat means the send path is down; zero datagrams means nothing
   from the PC survives the trip. The last three fields belonged to the
   badge upload and stay as zeros so the client's parser keeps working. */
static void ra_heartbeat(void)
{
    char hb[48];
    int n = 0;

    hb[n++] = 'R';
    hb[n++] = 'A';
    hb[n++] = 'H';
    hb[n++] = '1';
    hb[n++] = ' ';
    ra_fmt((u8 *)&hb[n], ra_hb_rx, 6);
    n += 6;
    hb[n++] = ' ';
    ra_fmt((u8 *)&hb[n], ra_hb_rau, 6);
    n += 6;
    hb[n++] = ' ';
    ra_fmt((u8 *)&hb[n], 0, 6);
    n += 6;
    hb[n++] = ' ';
    ra_fmt_hex8(&hb[n], 0);
    n += 8;
    hb[n++] = ' ';
    hb[n++] = '0';
    hb[n] = '\0';
    ra_ctl_send(hb, n);
}

/* Every second: "RAI1 <serial> <hash>", the image the game runs from.
   Nothing without a hash. A build with a proof appends
   " <mods> <proof> <version>". */
static void ra_identify(void)
{
    char msg[RA_CTL_MAX];
    int n = 0, i;

    if (ra_game_hash[0] == '\0' || ra_game_id[0] == '\0')
        return;

    msg[n++] = 'R';
    msg[n++] = 'A';
    msg[n++] = 'I';
    msg[n++] = '1';
    msg[n++] = ' ';
    for (i = 0; i < (int)sizeof(ra_game_id) - 1 && ra_game_id[i] != '\0'; i++)
        msg[n++] = ra_game_id[i];
    msg[n++] = ' ';
    for (i = 0; i < RA_HASH_LEN; i++)
        msg[n++] = ra_game_hash[i];
    if (ra_game_proof[0] != '\0') {
        msg[n++] = ' ';
        msg[n++] = ra_game_mods[0];
        msg[n++] = ra_game_mods[1];
        msg[n++] = ' ';
        for (i = 0; i < RA_HASH_LEN; i++)
            msg[n++] = ra_game_proof[i];
        msg[n++] = ' ';
        for (i = 0; i < RA_VERSION_MAX && ra_version[i] != '\0'; i++)
            msg[n++] = ra_version[i];
    }
    ra_ctl_send(msg, n);
}

/* Every second beside "RAI1": "RAT1 <marks>", the EE Count register at
   each RA_MARK_* step of the start, eight hex digits a step. */
static void ra_send_marks(void)
{
    char msg[5 + RA_MARKS * 8];
    int n = 0, i;

    if (ra_start_marks[0] == '\0')
        return;

    msg[n++] = 'R';
    msg[n++] = 'A';
    msg[n++] = 'T';
    msg[n++] = '1';
    msg[n++] = ' ';
    for (i = 0; i < RA_MARKS * 8; i++)
        msg[n++] = ra_start_marks[i];
    ra_ctl_send(msg, n);
}

/* The thread priority: above the game's own threads and below the disc
   and network drivers; below the game's threads when the game itself
   comes over SMB. */
#define RA_THREAD_PRIORITY     0x18
#define RA_THREAD_PRIORITY_SMB 0x68

static int ra_start_thread(void (*entry)(void *), int priority)
{
    iop_thread_t thread;
    int tid;

    thread.attr = TH_C;
    thread.option = 0;
    thread.thread = entry;
    thread.stacksize = 0x1000;
    thread.priority = priority;

    tid = CreateThread(&thread);
    if (tid < 0)
        return tid;

    StartThread(tid, NULL);

    return tid;
}

/* ---- Thread and module entry ------------------------------------------- */

/* The hold-off after start: nothing is sent. Once the pad emulator has
   asked for the gamepad, the PC's messages are read: the stack's socket
   every tick, the ring by hand when frames pile up in it. */
static void ra_quiet(void)
{
    USE_SMAP_REGS;
    u32 waited;

    for (waited = ra_disc_us; waited < RA_QUIET_US; waited += RA_POLL_US) {
        if (!ra_pad_wanted) {
            DelayThread(RA_QUIET_STEP_US);
            waited += RA_QUIET_STEP_US - RA_POLL_US;
            continue;
        }
        if (ra_rx_in_game) {
            if (SMAP_REG8(SMAP_R_RXFIFO_FRAME_CNT) >= RA_QUIET_BACKLOG)
                ra_drain_rx();
            ra_poll_pc();
        }
        if (ra_pad_ttl > 0)
            ra_pad_ttl--;
        DelayThread(RA_POLL_US);
    }
}

static void ra_thread(void *arg)
{
    u32 iter = 0;
    u32 idle = 0; /* polls since the last new snapshot */

    (void)arg;

    if (!ra_discover())
        return; /* no socket: the stack is not up, stay silent */

    ra_frame_init();
    ra_quiet();

    for (;;) {
        /* Without a watch list nothing is sent but the heartbeat. */
        int pending = ra_pad_only ? 0 : ra_snap_pending();

        if (pending > 0) {
            int n = 0;

            /* Everything that is waiting, a slot's worth at most. */
            do {
                ra_send_one();
            } while (++n < RA_SNAP_SLOTS && ra_snap_pending() > 0);
            idle = 0;
        } else if (pending < 0) {
            if (iter % RA_IDLE_TICKS == 0)
                ra_send_one();
        } else if (!ra_pad_only && ++idle >= RA_KEEPALIVE_TICKS) {
            ra_send_one();
            idle = 0;
        }
        if (ra_rx_in_game && iter % RA_IDLE_TICKS == 0) {
            ra_drain_rx();
            ra_poll_pc();
        } else if (ra_rx_in_game && ra_pad_ttl > 0) {
            /* While a gamepad is live, reads the ring every tick. */
            ra_drain_rx();
        }
        if (ra_pad_ttl > 0)
            ra_pad_ttl--;
        if (iter % RA_KEEPALIVE_TICKS == 0) {
            ra_identify();
            ra_send_marks();
        }
        if (++iter % RA_HEARTBEAT_TICKS == 0)
            ra_heartbeat();
        DelayThread(RA_POLL_US);
    }
}

int _shutdown(void)
{
    return 0;
}

/* Arguments, built by ee_core (iopmgr.c) or rapops under POPS. argv[1]
   is laid out by the RA_ARG_* offsets in ra_snap.h, each field optional
   from the left. argv[2] to argv[4] are the own IP, netmask and gateway
   in dotted form. argv[0] is the module name, inserted by the IOP
   loader. */
int _start(int argc, char *argv[])
{
    if (argc >= 2 && argv[1] != NULL) {
        int len;

        for (len = 0; len < RA_ARG_MAX && argv[1][len] != '\0'; len++)
            ;

        if (len >= RA_ARG_SNAP + 8) {
            ra_snap = (volatile struct ra_snap *)ra_hex_at(argv[1], RA_ARG_SNAP, 8);
            ra_pad_only = ra_snap == NULL;
        }
        if (len >= RA_ARG_EVENT + 8 && argv[1][RA_ARG_EVENT - 1] == ',')
            ra_ee_event = ra_hex_at(argv[1], RA_ARG_EVENT, 8);
        if (len >= RA_ARG_RX + 1 && argv[1][RA_ARG_RX - 1] == ',')
            ra_rx_in_game = argv[1][RA_ARG_RX] != '0';
        if (len >= RA_ARG_PC + 8 && argv[1][RA_ARG_PC - 1] == ',')
            ra_pc_ip = htonl(ra_hex_at(argv[1], RA_ARG_PC, 8));
        if (len >= RA_ARG_HASH + RA_HASH_LEN && argv[1][RA_ARG_HASH - 1] == ',') {
            int i, zeros = 0;

            for (i = 0; i < RA_HASH_LEN; i++) {
                ra_game_hash[i] = argv[1][RA_ARG_HASH + i];
                zeros += ra_game_hash[i] == '0';
            }
            ra_game_hash[zeros == RA_HASH_LEN ? 0 : RA_HASH_LEN] = '\0';
        }
        if (len >= RA_ARG_PROOF + RA_HASH_LEN && argv[1][RA_ARG_PROOF - 1] == ',') {
            int i, zeros = 0;

            ra_game_mods[0] = argv[1][RA_ARG_MODS];
            ra_game_mods[1] = argv[1][RA_ARG_MODS + 1];
            for (i = 0; i < RA_HASH_LEN; i++) {
                ra_game_proof[i] = argv[1][RA_ARG_PROOF + i];
                zeros += ra_game_proof[i] == '0';
            }
            ra_game_proof[zeros == RA_HASH_LEN ? 0 : RA_HASH_LEN] = '\0';
        }
        if (len >= RA_ARG_MARKS + RA_MARKS * 8 && argv[1][RA_ARG_MARKS - 1] == ',') {
            int i;

            for (i = 0; i < RA_MARKS * 8; i++)
                ra_start_marks[i] = argv[1][RA_ARG_MARKS + i];
            ra_start_marks[i] = '\0';
        }
        if (len >= RA_ARG_ID + 1 && argv[1][RA_ARG_ID - 1] == ',') {
            int i;

            for (i = 0; i < RA_ARG_ID_MAX && argv[1][RA_ARG_ID + i] != '\0'; i++)
                ra_game_id[i] = argv[1][RA_ARG_ID + i];
            ra_game_id[i] = '\0';
        }
    }

    if (argc >= 3 && argv[2] != NULL)
        ra_src_ip = inet_addr(argv[2]);
    if (argc >= 5 && argv[3] != NULL && argv[4] != NULL) {
        ra_mask = inet_addr(argv[3]);
        ra_gw = inet_addr(argv[4]);
    }
    if (ra_pc_ip == INADDR_BROADCAST)
        ra_pc_ip = 0;

    /* Without an own address there is nothing to put in the discovery
       request or the IP header. Staying silent beats sending garbage. */
    if (ra_src_ip == 0 || ra_src_ip == INADDR_BROADCAST)
        return MODULE_RESIDENT_END;

#ifdef RA_MINISTACK
    ra_ms_sock = udp_bind(RA_SRC_PORT, ra_ms_rx, NULL);
    if (ra_ms_sock == NULL)
        return MODULE_NO_RESIDENT_END;
#endif

    RegisterLibraryEntries(&_exp_raudp);

    if (ra_start_thread(ra_thread, ra_rx_in_game ? RA_THREAD_PRIORITY : RA_THREAD_PRIORITY_SMB) < 0)
        return MODULE_NO_RESIDENT_END;

    return MODULE_RESIDENT_END;
}
