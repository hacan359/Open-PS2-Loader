/*
  RA: fetching the watch list from the PC client while the OPL menu is up.

  rcheevos derives the watch list from the achievement set it downloads
  from the RetroAchievements server, and rcheevos cannot run on the PS2.
  So the console asks the PC client for the list that belongs to the
  image it is about to launch.

  This runs in the menu, where the full lwIP stack is still available.
  The bypass and hand-built frames belong to the in-game side; nothing
  of that kind is needed here.

  The request is a broadcast, and whoever listens answers. When the
  network settings name the PC client (ra_pc_ip), the same request also
  goes there directly.

  Protocol, plain text:
    console -> "RAQ1 <hash32> <serial> <own-ip> <own-port> <elf-crc> <kinds> <chains> 1"
    PC      -> "RAA1 OK <bytes> <chunks> [<achievements> <title>]",
               "RAA1 WAIT" or "RAA1 NO"
    console -> "RAG1 <hash32> <chunk-index> <own-ip> <own-port>"
    PC      -> "RAC1 <index> <length> " + binary data

  The console's own address and port are part of the request because
  the PC client may run inside Docker, where NAT rewrites the source
  address. A reply sent back to the apparent source goes to the Docker
  gateway and dies. The socket is therefore bound to the fixed port
  18196 and the PC replies to that address directly.

  The list travels in chunks: it can approach two kilobytes, and IP
  fragment reassembly on this stack is nothing to rely on.

  Why the receive path looks the way it does. recv/recvfrom are not
  local calls here: libc forwards them over SIF RPC to PS2IPS.irx and
  the data comes back by a separate DMA. That layer has two delivery
  paths:

  - a packet LARGER than 64 bytes into a 64-byte-aligned buffer: the
    middle goes by direct SIF DMA into our buffer, the same reliable
    mechanism everything else in OPL uses;
  - a packet of 64 bytes or LESS (or unaligned edges): the bytes go
    into a side structure, rests_pkt, and the recv_intr callback copies
    them out at the end of the RPC. That path returns the length with a
    buffer full of zeros. The ps2sdk
    do_recvfrom also hands fromlen to lwIP uninitialised (so the sender
    address comes back as zeros: lwIP 2.2.1 copies min(fromlen, 16)
    bytes) and DMAs the 144-byte rests_pkt into a 128-byte _intr_data
    buffer.

  The rules this file follows:
  1) g_rx is 64-byte aligned, so the "middle" starts at byte zero and
     arrives by direct DMA;
  2) the PC pads EVERY reply to a multiple of 64 and to at least 128
     bytes, so there is neither head nor tail for recv_intr and the
     small-packet path is never used;
  3) one reply is at most 960 bytes: the IOP side has 1024 bytes per
     call (BUFF_SIZE in ps2ips.c), receives at offset 64 for an aligned
     buffer, and a datagram longer than 992 would overflow the stock
     lwip_buffer[1056] (ours is 1088, the ceiling keeps the margin).
     A list chunk is therefore 896 bytes:
     896 + header + padding = 960;
  4) from/fromlen are always passed even though unused: the EE recvfrom
     wrapper memcpys into from unconditionally, and NULL means a write
     to address zero.
*/

#include "include/opl.h"
#include "include/util.h"
#include "include/ioman.h"
#include "include/ranet.h"
#include "include/rahash.h"
#include "include/supportbase.h" /* raHashStep: crumbs to the hash log */
#include "include/ethsupport.h"  /* ethGetNetConfig: own IP for the request */
#include "include/rawatch.h"     /* SetWatchList: list straight into memory */
#include "include/gui.h"         /* guiWarning: the untracked-launch notice */

#include <ps2ips.h>
#include <errno.h>
#include <kernel.h>
#include <delaythread.h> /* DelayThread */

/* Non-blocking mode goes through fcntl: this port does not declare
   ioctl FIONBIO, and a blocking recvfrom with no reply would hang the
   thread for good. */
#include <fcntl.h>
#include <string.h>
#include <time.h> /* clock(): round trip of the link test */

#define RA_PORT          18194
#define RA_MY_PORT       18196 /* own port: the PC replies here directly, past NAT */
#define RA_CHUNK         896   /* agreed with the PC; rule 3 in the header */
#define RA_RECV_MAX      992   /* cap for one recvfrom; rule 3 */
#define RA_TRY           12    /* attempts per request */
#define RA_TRY_CHUNK     60    /* attempts per list chunk, after the PC said OK */
#define RA_POLL_MS       25    /* pause between polls for a reply */
/* How many times to ask again while the PC answers WAIT, and the pause
   between rounds. Identifying the image is a live request to the
   RetroAchievements server, seconds for a set with subsets. The PC
   answers WAIT at once, so without the pause the rounds would be over
   in half a second. We wait only while the PC keeps answering: if it
   goes silent, ask() gives up within its own three seconds, so "client
   not running" stays a fast failure. */
#define RA_WAIT_ROUNDS   20
#define RA_WAIT_PAUSE_MS 500
#define RA_WAIT_SILENT   4           /* unanswered rounds in a row before giving up on a PC that said WAIT */
#define RA_NETPAD_WAIT_S 8           /* link and address wait before a launch with the network gamepad */
#define RA_MAX_BYTES     (42 * 1024) /* 4096 entries, 1440 chains, the hash, 1024 patch entries and the headers */

/* Per-call non-blocking receive. The socket is also set non-blocking via
   fcntl (see open_pc_socket), but on the menu's netman lwIP stack that
   flag does not take effect: recvfrom blocks forever when no reply comes.
   In raAskPC the very first recvfrom is the drain loop that runs BEFORE
   the request is sent, so a blocking socket means the request never goes
   out at all. lwIP honours MSG_DONTWAIT per call regardless of the
   socket flag, so every receive here passes it.

   The value MUST be lwIP's 0x08, not the EE <sys/socket.h> MSG_DONTWAIT
   (0x80): the flag is forwarded verbatim over SIF RPC to lwip_recvfrom
   on the IOP, whose headers define it as 0x08. Sending 0x80 would arrive
   as an unknown flag and block. */
#define RA_MSG_DONTWAIT 0x08

/* Alignment is mandatory: rule 1 in the header. */
static char g_rx[2048] __attribute__((aligned(64)));
static unsigned char g_wl[RA_MAX_BYTES];

/* Waits for a reply, resending the request. Returns the length or -1.
   The socket is non-blocking; SO_RCVTIMEO is not to be trusted on this
   stack. With several targets the attempts take turns; the one that
   answers moves to to[0] and *nto drops to 1, so later requests are not
   answered twice. tries is the number of sends before giving up. */
static int ask(int sock, struct sockaddr_in *to, int *nto, const char *req, char *out, int outmax, int tries)
{
    int t;

    int asklen = outmax - 1;

    /* Never let the IOP side read past its own buffer: rule 3. */
    if (asklen > RA_RECV_MAX)
        asklen = RA_RECV_MAX;

    for (t = 0; t < tries; t++) {
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        int w, k = t % *nto;

        /* Drop replies to earlier retransmits: a late one would pass for
           the answer to this request. */
        while (recvfrom(sock, out, asklen, RA_MSG_DONTWAIT, (struct sockaddr *)&from, &fromlen) > 0)
            fromlen = sizeof(from);

        sendto(sock, req, strlen(req), 0, (struct sockaddr *)&to[k], sizeof(to[k]));

        /* The reply may take a moment, so poll several times before
           resending. */
        for (w = 0; w < 10; w++) {
            int got = recvfrom(sock, out, asklen, RA_MSG_DONTWAIT, (struct sockaddr *)&from, &fromlen);

            if (got > 0) {
                out[got] = '\0';
                if (*nto > 1) {
                    to[0] = to[k];
                    *nto = 1;
                }
                return got;
            }

            DelayThread(RA_POLL_MS * 1000);
        }
    }

    return -1;
}

/* Opens the UDP socket for talking to the PC: brings the network up if
   it is down, allows broadcast, makes the socket non-blocking and binds
   it to RA_MY_PORT. Fills myaddr with " <ip> <port>" for the request
   text (empty when the console has no address yet) and ip with the own
   address. Returns the socket or -1.

   The network may be down: OPL loads the network modules only when the
   ETH device is enabled, and one can play from USB alone. Bringing it
   up here is allowed because this runs on the I/O thread, like the
   network settings dialog. Non-blocking is mandatory: the first
   unanswered recvfrom would otherwise hang the thread for good. The
   fixed own port is the return path past Docker NAT (see the header). */
static int open_pc_socket(char *myaddr, int sz, u8 ip[4])
{
    struct sockaddr_in me;
    u8 mask[4], gw[4];
    int sock, on = 1, fl;

    myaddr[0] = '\0';

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        /* Record errno and what the module load answered, then retry
           regardless of that answer: a network that is already up may
           report "not zero", and giving up on that would skip a socket
           that would in fact succeed. */
        int e1 = errno, r;
        char crumb[64];

        LOG("RA: no socket (errno %d), bringing up the network\n", e1);
        snprintf(crumb, sizeof(crumb), "6b-bringing-up-network-errno-%d", e1);
        raHashStep(crumb);

        r = ethLoadInitModules();
        sock = socket(AF_INET, SOCK_DGRAM, 0);

        if (sock < 0) {
            snprintf(crumb, sizeof(crumb), "6x-no-socket-errno-%d-ethinit-%d", errno, r);
            LOG("RA: socket creation failed, errno %d, ethLoadInitModules %d\n", errno, r);
            raHashStep(crumb);
            return -1;
        }
    }

    /* Which descriptor we got, for the log. errno on a socket() failure
       is not a diagnosis here: libcglue's __ps2ipcSocketHelper reports
       ENFILE (23) for ANY failure of the IOP-side socket(). The real
       exhaustion to watch for is the UDP PCB pool (DHCP, DNS, NBNS and
       ours) -- kept from leaking by the ps2ips-ra fix (RESTS_DMA_MAX). */
    {
        char crumb[32];

        snprintf(crumb, sizeof(crumb), "6c-sock-%d", sock);
        raHashStep(crumb);
    }

    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));

    fl = fcntl(sock, F_GETFL, 0);
    if (fl >= 0)
        fcntl(sock, F_SETFL, fl | O_NONBLOCK);

    memset(&me, 0, sizeof(me));
    me.sin_family = AF_INET;
    me.sin_port = htons(RA_MY_PORT);
    me.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (struct sockaddr *)&me, sizeof(me)) < 0) {
        LOG("RA: bind failed\n");
        raHashStep("6x-bind-failed");
    }

    ethGetNetConfig(ip, mask, gw);
    if (ip[0] | ip[1] | ip[2] | ip[3])
        snprintf(myaddr, sz, " %d.%d.%d.%d %d", ip[0], ip[1], ip[2], ip[3], RA_MY_PORT);

    return sock;
}

/* Brings the network up if it is not and says whether it has a link
   and an address. */
static int ra_network_usable(void)
{
    u8 ip[4], mask[4], gw[4];
    int sock, ok;

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock >= 0) {
        /* The stack is already up: a share, or a check earlier this boot.
           The cable may still have come out since. */
        disconnect(sock);
        ok = ethGetNetIFLinkStatus();
    } else {
        ok = ethLoadInitModules() == 0;
    }

    /* A socket and a link still do not mean an address: a menu-side
       attempt that failed leaves the stack resident with none, and the
       in-game side is handed whatever the menu settled on. */
    if (ok)
        ok = ethGetNetConfig(ip, mask, gw) >= 0 &&
             (ip[0] | ip[1] | ip[2] | ip[3]) != 0 &&
             (!ps2_ip_use_dhcp || ethGetDHCPStatus() > 0);

    return ok;
}

/* A telemetry launch needs the adapter powered and addressed before the
   game takes over. The in-game DEV9 driver inside cdvdman does not power
   it up; it expects the menu to have done that. From a share the menu
   network is always up, but a launch straight from a stored watch list --
   no image check, no link test this boot -- leaves the adapter off, and
   not one packet ever reaches the PC. An image check brought the network
   up as a side effect; this does it on purpose.

   Without a usable network the list is dropped and the game runs
   untracked: there is nobody to stream to, and the loader then reserves
   no block behind the modules. */
void raLaunchNetworkUp(void)
{
    if (GetWatchCount() <= 0)
        return;

    if (!ra_network_usable()) {
        LOG("RA: no usable network, launching without telemetry\n");
        raLaunchNote("wl-no-network", 0, 0);
        ClearWatchList();
        guiWarning("No network: launching without RetroAchievements", 6);
    }
}

/* The network gamepad's check before a launch: the same test with a
   short wait, so a console without a cable is held up for seconds. */
int raLaunchNetPadUsable(void)
{
    int ok;

    ethSetWaitSeconds(RA_NETPAD_WAIT_S);
    ok = ra_network_usable();
    ethSetWaitSeconds(30);

    return ok;
}

/* The PC that sent the last launch, first octet on top; stands in for
   the RA client IP while that setting is empty. */
static u32 g_launch_pc = 0;

u32 raNetPCAddr(void)
{
    u32 ip = ((u32)ra_pc_ip[0] << 24) | ((u32)ra_pc_ip[1] << 16) | ((u32)ra_pc_ip[2] << 8) | (u32)ra_pc_ip[3];

    return ip != 0 ? ip : g_launch_pc;
}

/* Fills the places a request goes: the broadcast, and the RA client IP
   from the network settings when it is set. Returns how many. */
static int pc_targets(struct sockaddr_in to[2])
{
    u32 pc = raNetPCAddr();
    int n = 0;

    if (pc != 0) {
        memset(&to[n], 0, sizeof(to[n]));
        to[n].sin_family = AF_INET;
        to[n].sin_port = htons(RA_PORT);
        to[n].sin_addr.s_addr = htonl(pc);
        n++;
    }

    memset(&to[n], 0, sizeof(to[n]));
    to[n].sin_family = AF_INET;
    to[n].sin_port = htons(RA_PORT);
    to[n].sin_addr.s_addr = htonl(INADDR_BROADCAST);
    return n + 1;
}

/* ---- Network gamepad in the menu ---------------------------------------
   A thread listens on the port the in-game module uses, so the PC keeps
   one address for the console, and tells the PC every two seconds that
   the console is there. The last "RAJ1" state is added to the menu's
   buttons. */
#define RA_PAD_PORT        18195
#define RA_PAD_POLL_MS     16
#define RA_PAD_HELLO_MS    2000
#define RA_PAD_RETRY_MS    1000
#define RA_PAD_FRESH_MS    500
#define RA_PAD_MENU_WAIT_S 5
#define RA_PAD_STACK       0x4000

static char g_pad_rx[256] __attribute__((aligned(64)));
static u8 g_pad_stack[RA_PAD_STACK] __attribute__((aligned(16)));
static int g_pad_thread = -1;
static volatile int g_pad_stop = 0;
static volatile int g_pad_net_tried = 0;
static volatile int g_pad_closed = 1;
/* Set while another request needs a socket: the menu stack has few UDP
   sockets, so the listener closes its own until the request ends. */
static volatile int g_pad_hold = 0;
static volatile int g_pad_held = 0;
static volatile u32 g_pad_buttons = 0;
static volatile u32 g_pad_seen = 0;
static u32 g_pad_seq = 0;

/* A launch from the PC: the line, taken by the menu's frame loop, and
   the answer the listener sends back. */
static char g_launch_line[256];
static volatile int g_launch_ready = 0;
static char g_reply[96];
static struct sockaddr_in g_reply_to;
static volatile int g_reply_ready = 0;

extern void *_gp;

static u32 pad_ms(void)
{
    return (u32)(clock() / (CLOCKS_PER_SEC / 1000));
}

static u32 pad_hex(const char *s, int len)
{
    u32 v = 0;
    int i;

    for (i = 0; i < len; i++) {
        char c = s[i];

        v <<= 4;
        if (c >= '0' && c <= '9')
            v |= (u32)(c - '0');
        else if (c >= 'A' && c <= 'F')
            v |= (u32)(c - 'A' + 10);
        else if (c >= 'a' && c <= 'f')
            v |= (u32)(c - 'a' + 10);
    }

    return v;
}

/* Opens the listening socket; -1 while the network is not up. */
static int pad_menu_open(void)
{
    struct sockaddr_in me;
    int sock, on = 1;

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
        return -1;

    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));

    memset(&me, 0, sizeof(me));
    me.sin_family = AF_INET;
    me.sin_port = htons(RA_PAD_PORT);
    me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&me, sizeof(me)) < 0) {
        disconnect(sock);
        return -1;
    }

    return sock;
}

/* "RAJ1 <seq:8> <buttons:4> <lx:2><ly:2><rx:2><ry:2>": keeps the buttons,
   with the left stick as a direction. */
static void pad_menu_take(const char *rx, int got)
{
    u32 seq, b, lx, ly;

    if (got < 27 || strncmp(rx, "RAJ1 ", 5) != 0)
        return;

    seq = pad_hex(rx + 5, 8);
    g_pad_seen = pad_ms();
    if (seq == g_pad_seq)
        return;
    g_pad_seq = seq;

    b = pad_hex(rx + 14, 4);
    lx = pad_hex(rx + 19, 2);
    ly = pad_hex(rx + 21, 2);
    if (lx < 0x40)
        b |= 0x0080;
    else if (lx > 0xC0)
        b |= 0x0020;
    if (ly < 0x40)
        b |= 0x0010;
    else if (ly > 0xC0)
        b |= 0x0040;

    g_pad_buttons = b;
}

static void pad_menu_thread(void *arg)
{
    struct sockaddr_in to[2], from;
    const char hello[] = "RAM1 0";
    u32 last_hello = 0;
    int sock = -1, i, n, nto, fromlen;

    (void)arg;

    while (!g_pad_stop) {
        if (g_pad_hold) {
            if (sock >= 0) {
                disconnect(sock);
                sock = -1;
            }
            g_pad_closed = 1;
            g_pad_held = 1;
            DelayThread(RA_PAD_POLL_MS * 1000);
            continue;
        }
        if (sock < 0) {
            if (g_pad_net_tried)
                sock = pad_menu_open();
            if (sock < 0) {
                DelayThread(RA_PAD_RETRY_MS * 1000);
                continue;
            }
            g_pad_closed = 0;
        }

        for (i = 0; i < 4; i++) {
            fromlen = sizeof(from);
            n = recvfrom(sock, g_pad_rx, sizeof(g_pad_rx) - 1, RA_MSG_DONTWAIT, (struct sockaddr *)&from, &fromlen);
            if (n <= 0)
                break;
            g_pad_rx[n] = '\0';
            if (gRAPcGames && n > 5 && strncmp(g_pad_rx, "RAL1 ", 5) == 0) {
                /* Two copies arrive, unicast and broadcast; one launch. */
                if (!g_launch_ready) {
                    snprintf(g_launch_line, sizeof(g_launch_line), "%s", g_pad_rx);
                    g_reply_to = from;
                    g_reply_to.sin_port = htons(RA_PORT);
                    g_launch_pc = ntohl(from.sin_addr.s_addr);
                    g_launch_ready = 1;
                }
                continue;
            }
            pad_menu_take(g_pad_rx, n);
        }

        if (g_reply_ready) {
            sendto(sock, g_reply, strlen(g_reply), 0, (struct sockaddr *)&g_reply_to, sizeof(g_reply_to));
            g_reply_ready = 0;
        }

        if (pad_ms() - last_hello >= RA_PAD_HELLO_MS) {
            last_hello = pad_ms();
            nto = pc_targets(to);
            for (i = 0; i < nto; i++)
                sendto(sock, hello, sizeof(hello) - 1, 0, (struct sockaddr *)&to[i], sizeof(to[i]));
        }

        DelayThread(RA_PAD_POLL_MS * 1000);
    }

    if (sock >= 0)
        disconnect(sock);
    g_pad_buttons = 0;
    g_pad_closed = 1;
    ExitDeleteThread();
}

/* Runs on the I/O thread: brings the network up for the menu's gamepad
   with a short wait, so a console without a cable is held up for seconds. */
static void pad_menu_up(void)
{
    if (!g_pad_stop) {
        ethSetWaitSeconds(RA_PAD_MENU_WAIT_S);
        ra_network_usable();
        ethSetWaitSeconds(30);
    }
    g_pad_net_tried = 1;
}

void raNetPadMenuStart(void)
{
    ee_thread_t th;

    if (g_pad_thread >= 0 || !(gRANetPad || gRAPcGames))
        return;

    memset(&th, 0, sizeof(th));
    th.func = &pad_menu_thread;
    th.stack = g_pad_stack;
    th.stack_size = sizeof(g_pad_stack);
    th.gp_reg = &_gp;
    th.initial_priority = 40;

    g_pad_thread = CreateThread(&th);
    if (g_pad_thread < 0)
        return;
    StartThread(g_pad_thread, NULL);

    ioPutRequest(IO_CUSTOM_SIMPLEACTION, &pad_menu_up);
}

/* Ends the listener before a game starts and waits for its socket to
   close. */
void raNetPadMenuStop(void)
{
    int i;

    if (g_pad_thread < 0)
        return;

    g_pad_stop = 1;
    for (i = 0; i < 100 && !g_pad_closed; i++)
        DelayThread(10 * 1000);
}

int raPcLaunchTake(char *line, int size)
{
    if (!g_launch_ready)
        return 0;
    snprintf(line, size, "%s", g_launch_line);
    return 1;
}

void raPcLaunchDone(void)
{
    g_launch_ready = 0;
}

void raPcLaunchReply(const char *text)
{
    int i;

    snprintf(g_reply, sizeof(g_reply), "%s", text);
    g_reply_ready = 1;
    /* The listener sends it on its next turn. */
    for (i = 0; i < 50 && g_reply_ready; i++)
        DelayThread(10 * 1000);
}

/* The PC's buttons in libpad order, a set bit for a pressed one; 0 once
   the PC has been quiet for half a second. */
u32 raNetPadMenuButtons(void)
{
    if (!gRANetPad || g_pad_buttons == 0 || pad_ms() - g_pad_seen > RA_PAD_FRESH_MS)
        return 0;

    return g_pad_buttons;
}

static int ask_patch_kinds(const char *serial, unsigned int crc, struct ra_patch_kind *out, int max)
{
    struct sockaddr_in to[2];
    char req[96];
    char myaddr[32];
    char *line;
    u8 ip[4];
    int sock, got, nto, count = 0, n = 0;

    sock = open_pc_socket(myaddr, sizeof(myaddr), ip);
    if (sock < 0)
        return -1;

    nto = pc_targets(to);

    snprintf(req, sizeof(req), "RAW1 %s %08X%s", serial, crc, myaddr);
    got = ask(sock, to, &nto, req, g_rx, sizeof(g_rx), RA_TRY);
    disconnect(sock);
    if (got <= 0)
        return -2;

    if (sscanf(g_rx, "RAW1 OK %d", &count) != 1 || count < 0)
        return -3;

    line = strchr(g_rx, '\n');
    {
        const char *mark = strstr(g_rx, " HARDCORE");

        if (mark != NULL && (line == NULL || mark < line))
            return -4;
    }

    /* One kind per line after the first: "<bit> <entries> <name>". */
    while (line != NULL && n < max && n < count) {
        int bit = -1, entries = 0, pos = 0;
        char *end;

        line++;
        end = strchr(line, '\n');
        if (end != NULL)
            *end = '\0';

        /* Cuts the trailing spaces off the line. */
        {
            int len = (int)strlen(line);

            while (len > 0 && line[len - 1] == ' ')
                line[--len] = '\0';
        }

        if (sscanf(line, "%d %d %n", &bit, &entries, &pos) >= 2 && pos > 0 &&
            bit >= 0 && bit < RA_PATCH_KINDS_MAX && line[pos] != '\0') {
            out[n].bit = bit;
            out[n].entries = entries;
            snprintf(out[n].name, sizeof(out[n].name), "%s", line + pos);
            n++;
        }

        line = end;
    }

    LOG("RA: the PC has %d kinds of patch for %s\n", n, serial);
    return n;
}

static int ask_pc(const char *hash, const char *serial, unsigned int crc, unsigned int kinds, const char *savepath,
                  char *info, int infosz, char *info2, int info2sz)
{
    struct sockaddr_in to[2];
    char req[112];
    char myaddr[32];
    u8 ip[4];
    int sock, got, nto;
    int total = 0, chunks = 0, received = 0, i;

    if (info != NULL && infosz > 0)
        info[0] = '\0';
    if (info2 != NULL && info2sz > 0)
        info2[0] = '\0';

    sock = open_pc_socket(myaddr, sizeof(myaddr), ip);
    if (sock < 0)
        return -1;

    nto = pc_targets(to);

    /* The request ends with the checksum of the executable, the kinds
       of patch wanted, the pointer chains this build follows, and 1 for
       operation nodes. */
    snprintf(req, sizeof(req), "RAQ1 %s %s%s %08X %X %d 1", hash, serial, myaddr, crc, kinds, RA_NODE_MAX);
    LOG("RA: asking the PC about %s\n", hash);

    got = ask(sock, to, &nto, req, g_rx, sizeof(g_rx), RA_TRY);
    if (got <= 0) {
        LOG("RA: no reply from the PC\n");
        disconnect(sock);
        return -2;
    }

    /* WAIT means the PC hears us and is asking the RA server about this
       image. Keep asking while it answers that way. */
    {
        int w, silent = 0;

        for (w = 0; w < RA_WAIT_ROUNDS && strncmp(g_rx, "RAA1 WAIT", 9) == 0; w++) {
            LOG("RA: PC is asking the server, waiting (%d)\n", w + 1);

            DelayThread(RA_WAIT_PAUSE_MS * 1000);
            got = ask(sock, to, &nto, req, g_rx, sizeof(g_rx), RA_TRY);
            if (got > 0) {
                silent = 0;
                continue;
            }

            /* No reply: gives up after RA_WAIT_SILENT such rounds in a
               row, otherwise asks again as after WAIT. */
            if (++silent >= RA_WAIT_SILENT) {
                LOG("RA: PC went silent while identifying the image\n");
                disconnect(sock);
                return -2;
            }
            snprintf(g_rx, sizeof(g_rx), "RAA1 WAIT");
        }
    }

    if (strncmp(g_rx, "RAA1 WAIT", 9) == 0) {
        LOG("RA: PC is still identifying the image\n");
        disconnect(sock);
        return -7;
    }

    if (strncmp(g_rx, "RAA1 OK ", 8) != 0) {
        LOG("RA: PC does not know this image: %s\n", g_rx);
        /* "RAA1 NO <reason>": a newer PC says why (unknown game, set
           too big, server down). The sentence goes to the screen in
           place of the console's own guess. An older PC sends bare NO. */
        if (strncmp(g_rx, "RAA1 NO ", 8) == 0 && info != NULL && infosz > 0) {
            char *why = g_rx + 8;
            int len;

            while (*why == ' ')
                why++;
            len = (int)strlen(why);
            while (len > 0 && why[len - 1] == ' ')
                why[--len] = '\0';
            if (len > 0)
                snprintf(info, infosz, "%s", why);
        }
        disconnect(sock);
        return 1; /* not an error: the game is unsupported */
    }

    /* Reply body after "RAA1 OK ": "<bytes> <chunks>" then the
       achievement counts and the title. Newer clients send three counts
       (total, unlocked, unsupported); older ones send only the total.
       The title may itself begin with digits ("2 Fast 2 Furious"), so
       the five-number form is accepted only when all five parse, and the
       older three-number form is re-read otherwise -- that also puts the
       title back together correctly. */
    {
        int bytes = 0, ch = 0;
        int nach = 0, nunlocked = -1, nunsupported = -1, pos = 0;
        char *title;
        int len;

        if (sscanf(g_rx + 8, "%d %d %d %d %d %n",
                   &bytes, &ch, &nach, &nunlocked, &nunsupported, &pos) != 5) {
            nunlocked = nunsupported = -1; /* unknown: older client */
            pos = 0;
            sscanf(g_rx + 8, "%d %d %d %n", &bytes, &ch, &nach, &pos);
        }

        title = g_rx + 8 + pos;
        len = (int)strlen(title);
        while (len > 0 && title[len - 1] == ' ')
            title[--len] = '\0';

        if (info != NULL && infosz > 0)
            snprintf(info, infosz, "%s", len > 0 ? title : "Supported by RetroAchievements");

        if (info2 != NULL && info2sz > 0) {
            if (nunlocked >= 0)
                snprintf(info2, info2sz, "%d achievements: %d unlocked, %d unsupported",
                         nach, nunlocked, nunsupported);
            else
                snprintf(info2, info2sz, "%d achievements", nach);
        }
    }

    if (sscanf(g_rx + 8, "%d %d", &total, &chunks) != 2 ||
        total <= 0 || total > RA_MAX_BYTES || chunks <= 0) {
        LOG("RA: malformed reply: %s\n", g_rx);
        disconnect(sock);
        return -3;
    }

    LOG("RA: list is %d bytes in %d chunks\n", total, chunks);

    for (i = 0; i < chunks; i++) {
        int idx, len, hdr = 0;

        int attempt;

        snprintf(req, sizeof(req), "RAG1 %s %d%s", hash, i, myaddr);

        /* A reply carrying another chunk's index is a leftover from an
           earlier request: ask again rather than fail. */
        for (attempt = 0; attempt < 3; attempt++) {
            got = ask(sock, to, &nto, req, g_rx, sizeof(g_rx), RA_TRY_CHUNK);
            if (got <= 0) {
                LOG("RA: chunk %d did not arrive\n", i);
                disconnect(sock);
                return -4;
            }
            idx = -1;
            hdr = 0;
            /* The data is binary and starts right after one space. A
               space in the format before %n would also skip data bytes
               0x09..0x0D and 0x20, so the header ends at the number and
               the one space is stepped over by hand. */
            if (sscanf(g_rx, "RAC1 %d %d%n", &idx, &len, &hdr) >= 2 && idx == i && hdr > 0 &&
                g_rx[hdr] == ' ') {
                hdr++;
                break;
            }
            hdr = 0;
        }

        if (idx != i) {
            LOG("RA: chunk %d is malformed\n", i);
            disconnect(sock);
            return -5;
        }

        if (len < 0 || len > RA_CHUNK || i * RA_CHUNK + len > RA_MAX_BYTES || hdr == 0 || hdr + len > got) {
            LOG("RA: chunk %d does not fit\n", i);
            disconnect(sock);
            return -6;
        }

        memcpy(&g_wl[i * RA_CHUNK], &g_rx[hdr], len);
        received += len;
    }

    disconnect(sock);

    if (received != total) {
        LOG("RA: chunks add up to %d bytes, expected %d\n", received, total);
        return -6;
    }

    /* Into loader memory first. Launching the game then does not depend
       on whether the file reached the medium: on a USB stick writes sit
       in the USB driver's cache and the file may appear later, or never
       if the power goes off. */
    if (SetWatchList(g_wl, total, serial) > 0)
        raHashStep("8-list-in-memory");
    else
        raHashStep("8x-list-not-parsed");

    /* And as a file, for future launches and so the game gets its badge
       in the list. Two copies: next to the game (the loader reads from
       there) and on the share, if there is one, where writes are
       reliable and the loader looks second (sbLoadWatchList). Failing
       either copy is not an error: the list is already in memory. */
    {
        const char *where[2];
        char dir[128], file[192];
        FILE *f;
        int w, saved = 0;

        where[0] = savepath;
        where[1] = strncmp(savepath, "smb0:", 5) != 0 ? "smb0:" : NULL;

        for (w = 0; w < 2; w++) {
            if (where[w] == NULL)
                continue;

            snprintf(dir, sizeof(dir), "%sRA", where[w]);
            mkdir(dir, 0777);
            raWatchListPath(file, sizeof(file), where[w], serial);

            f = fopen(file, "wb");
            if (f == NULL) {
                LOG("RA: could not write %s\n", file);
                continue;
            }

            fwrite(g_wl, 1, (size_t)total, f);
            fclose(f);
            saved++;

            LOG("RA: list saved: %s (%d bytes)\n", file, total);
        }

        if (saved == 0)
            raHashStep("9x-file-not-written");
    }

    return 0;
}

/* Link test for the menu: asks every 250 ms for up to three seconds.
   The reply's source address and the version in its text tell what
   answered; the round trip is measured with clock(). */
static int test_link(char *line1, int sz1, char *line2, int sz2)
{
    struct sockaddr_in to[2], from;
    socklen_t fromlen;
    char myaddr[32], req[64];
    /* Rules 1 and 3 from the file header apply here too: a 64-byte
       aligned buffer received in a length that is a multiple of 64, so
       the reply arrives entirely by direct DMA and the ps2ips "rests"
       path (with its EE-side buffer limit) is never used. */
    static char rx[256] __attribute__((aligned(64)));
    u8 ip[4];
    int sock, got = 0, found = 0, nto, k;
    clock_t t0, deadline;
    unsigned int ms;

    sock = open_pc_socket(myaddr, sizeof(myaddr), ip);
    if (sock < 0) {
        /* Either the network is really down or the IOP refused a socket
           (pool exhausted). Name both, rather than blaming the cable. */
        snprintf(line1, sz1, "The console could not open a network socket");
        snprintf(line2, sz2, "Check the cable and ETH in settings; if the network is up, reboot the console");
        return 0;
    }

    if (myaddr[0] == '\0') {
        disconnect(sock);
        snprintf(line1, sz1, "The console has no IP address");
        snprintf(line2, sz2, "Check DHCP or the static address in Network settings");
        return 0;
    }

    nto = pc_targets(to);
    snprintf(req, sizeof(req), "RAP1%s", myaddr);

    t0 = clock();
    deadline = t0 + 3 * CLOCKS_PER_SEC;

    while (!found && clock() < deadline) {
        int w;

        for (k = 0; k < nto; k++)
            sendto(sock, req, strlen(req), 0, (struct sockaddr *)&to[k], sizeof(to[k]));

        for (w = 0; w < 10 && !found; w++) {
            memset(rx, 0, sizeof(rx));
            fromlen = sizeof(from);
            /* 192: a multiple of 64 (rule 3) that leaves room for the
               terminating zero from the memset above. */
            got = recvfrom(sock, rx, sizeof(rx) - 64, RA_MSG_DONTWAIT, (struct sockaddr *)&from, &fromlen);
            if (got >= 4 && strncmp(rx, "RAO1", 4) == 0)
                found = 1;
            else
                DelayThread(RA_POLL_MS * 1000);
        }
    }

    ms = (unsigned int)((clock() - t0) * 1000 / CLOCKS_PER_SEC);
    disconnect(sock);

    if (!found) {
        snprintf(line1, sz1, "No PC client answered within 3 seconds");
        if (nto > 1)
            snprintf(line2, sz2, "Console%s, RA client IP %d.%d.%d.%d. Is xerabora running, UDP 18194 open?",
                     myaddr, ra_pc_ip[0], ra_pc_ip[1], ra_pc_ip[2], ra_pc_ip[3]);
        else
            snprintf(line2, sz2, "Console%s. Check that xerabora runs and UDP 18194 is open", myaddr);
        return 0;
    }

    {
        const char *ver = (got > 8 && strncmp(rx, "RAO1 OK ", 8) == 0) ? rx + 8 : "";
        char *more = strchr(ver, ' '); /* the words after the version are for raudp */
        unsigned int a = ntohl(from.sin_addr.s_addr);
        char peer[24] = "";

        if (more != NULL)
            *more = '\0';
        if (a != 0)
            snprintf(peer, sizeof(peer), "%u.%u.%u.%u", (a >> 24) & 255, (a >> 16) & 255, (a >> 8) & 255, a & 255);

        snprintf(line1, sz1, "PC client found%s%s %s", peer[0] ? " at " : "", peer, ver);
        snprintf(line2, sz2, "Reply in %u ms, console%s", ms, myaddr);
    }

    return 1;
}

/* Closes the menu listener's socket and waits up to a second for it. */
static void pad_hold(void)
{
    int i;

    if (g_pad_thread < 0 || g_pad_stop)
        return;
    g_pad_held = 0;
    g_pad_hold = 1;
    for (i = 0; i < 100 && !g_pad_held && !g_pad_stop; i++)
        DelayThread(10 * 1000);
}

static void pad_release(void)
{
    g_pad_hold = 0;
}

int raAskPatchKinds(const char *serial, unsigned int crc, struct ra_patch_kind *out, int max)
{
    int r;

    pad_hold();
    r = ask_patch_kinds(serial, crc, out, max);
    pad_release();
    return r;
}

int raAskPC(const char *hash, const char *serial, unsigned int crc, unsigned int kinds, const char *savepath,
            char *info, int infosz, char *info2, int info2sz)
{
    int r;

    pad_hold();
    r = ask_pc(hash, serial, crc, kinds, savepath, info, infosz, info2, info2sz);
    pad_release();
    return r;
}

int raNetTestLink(char *line1, int sz1, char *line2, int sz2)
{
    int r;

    pad_hold();
    r = test_link(line1, sz1, line2, sz2);
    pad_release();
    return r;
}
