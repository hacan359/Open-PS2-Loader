/*
  RA: layout of the game-memory snapshot that ee_core writes into IOP
  memory every frame and the raudp IOP module reads from there.

  Why DMA into a buffer instead of a SIF command: a SIF command number is
  an index into the handler table, and in-game that table belongs to the
  game (OPL's own side allocates exactly one slot, see SifSetCmdBuffer in src/system.c). An
  index past the end writes into someone else's memory, and
  sceSifAddCmdHandler returns void, so the error stays silent. The shared
  tables are left alone: ee_core allocates a buffer in the IOP heap with
  SifAllocIopHeap, passes the address to the module as a load argument,
  and writes to it directly from then on.

  Torn writes: DMA is not atomic and copies from the start of the buffer
  to the end, so seq is repeated in a trailer word placed AFTER the
  values (RA_SNAP_TRAILER_OFF). The reader takes seq from the header,
  copies the values, then compares the trailer and the header again; any
  difference means the snapshot was overwritten mid-copy and is skipped.
  The seq_end field inside the header cannot detect this: it is written
  before the values arrive.

  Slots: ee_core writes snapshot seq into slot (seq % slots) of a buffer
  of `slots` equal slots, `stride` bytes apart; both numbers ride in every
  header. raudp sends the slots in seq order. A writer that sets slots to
  0 or 1 (rapull) gets a single buffer.
*/

#ifndef __RA_SNAP_H__
#define __RA_SNAP_H__

#define RA_SNAP_MAGIC 0x52415331 /* "RAS1" */

#include "ra_watch.h"

/* Snapshot header, 72 bytes; the transfer is rounded up to 16 as SIF
   DMA requires. The values follow, packed back to back in watch list
   order. Addresses are not sent: the PC client generated the list.

   The tear check uses the trailer word after the values, not seq_end. */
struct ra_snap
{
    unsigned int magic;    /* RA_SNAP_MAGIC; tells a snapshot from garbage */
    unsigned int seq;      /* increments every frame; written first */
    unsigned int frames;   /* EE frame counter since launch */
    unsigned int dma_skip; /* frames skipped: previous DMA still in flight */
    unsigned int dma_fail; /* isceSifSetDma failures */
    unsigned int count;    /* entries in the watch list */
    unsigned int bytes;    /* bytes of values that follow */
    unsigned int seq_end;  /* copy of seq (header only; see the trailer) */
    /* Serial of the running game, e.g. "SLUS_210.65". The PC client
       uses it to pick the watch list and the image hash to report to
       RetroAchievements, so the user never names the game by hand. */
    char game_id[16];
    /* What the reads cost on the EE: COP0 Count ticks spent reading the
       values and resolving chains for this snapshot, and ticks between
       the last two VBLANKs, so the PC can turn the first into a share
       of the frame without knowing the clock. */
    unsigned int read_cycles;
    unsigned int frame_cycles;
    /* The slot layout, the same in every header: see the note at the
       top. 0 or 1 means a single buffer. */
    unsigned int slots;
    unsigned int stride;
    /* Memory patches, 0 for no list, else writes made plus one. */
    unsigned int pad[1];
    /* Frames between two whole snapshots on the wire. 2 or 3: raudp sends
       what changed in between, or leaves snapshots out. 0 or 1: every
       snapshot goes whole. */
    unsigned int whole_every;
    /* followed by bytes bytes of values, then the trailer word */
};

#define RA_SNAP_HDR ((int)sizeof(struct ra_snap))

/* Offset of the trailer word (a copy of seq) after the values, 4-aligned */
#define RA_SNAP_TRAILER_OFF(bytes) (RA_SNAP_HDR + (((bytes) + 3) & ~3))

/* Transfer size, trailer included, rounded up to 16: SIF DMA moves quadwords */
#define RA_SNAP_DMA_SIZE(bytes) ((RA_SNAP_TRAILER_OFF(bytes) + 4 + 15) & ~15)

/* Buffer size on both sides: the largest transfer, rounded up to a
   64-byte cache line so the EE buffer shares no line with other data */
#define RA_SNAP_TOTAL_FOR(bytes) ((RA_SNAP_DMA_SIZE(bytes) + 63) & ~63)
#define RA_SNAP_TOTAL            RA_SNAP_TOTAL_FOR(RA_SNAP_MAX_BYTES)

/* Slots ee_core requests; fewer when the IOP heap cannot spare them */
#define RA_SNAP_SLOTS 4

/* The most IOP memory for three or four slots. A longer snapshot gets
   two. */
#define RA_SNAP_SLOTS_BYTES (32 * 1024)

/* PC -> game side: raudp DMAs this 16-byte record into an ee_core buffer
   whose address came as a load argument; the VBLANK handler treats a new
   seq as a new event. */
#define RA_EVENT_MAGIC 0x52414531 /* "RAE1" */

#define RA_EVENT_UNLOCK 1 /* an achievement unlocked; arg is its id */
#define RA_EVENT_RESET  2 /* leave the game for the loader, as the IGR combo does */

struct ra_event
{
    unsigned int magic; /* RA_EVENT_MAGIC */
    unsigned int seq;   /* increments per event; 0 means none yet */
    unsigned int kind;  /* RA_EVENT_* */
    unsigned int arg;
};

/* Bits for what changes the game. */
#define RA_MOD_PATCHES 0x01 /* memory patches */
#define RA_MOD_GSM     0x02 /* a forced video mode */

/* Steps of a game's start that ee_core stamps with the EE Count
   register. The last two belong to the latest IOP reboot. */
#define RA_MARK_BEGIN    0 /* the ELF load begins */
#define RA_MARK_IOP      1 /* the IOP carries our modules */
#define RA_MARK_WIPED    2 /* user memory wiped */
#define RA_MARK_ELF      3 /* the ELF is in memory */
#define RA_MARK_ENTER    4 /* control goes to the ELF */
#define RA_MARK_RESET    5 /* the game requests an IOP reset */
#define RA_MARK_REBOOTED 6 /* the IOP is back */
#define RA_MARK_MODULES  7 /* our modules are loaded */
#define RA_MARKS         8

/* The load argument ee_core hands raudp as argv[1], comma separated:
     RA_ARG_SNAP   eight hex digits, the snapshot buffer in IOP RAM
     RA_ARG_EVENT  eight hex digits, the event buffer in EE RAM
     RA_ARG_RX     '1' or '0', whether raudp may read from the network
                   while the game runs
     RA_ARG_PC     eight hex digits, the PC client's IP with the first
                   octet on top; zero: find the PC by broadcast only
     RA_ARG_HASH   RA_HASH_LEN characters, the image hash of the list;
                   all '0' when the list carries none
     RA_ARG_MODS   two hex digits, RA_MOD_* bits
     RA_ARG_PROOF  RA_HASH_LEN characters, the build's proof; all '0'
                   without one
     RA_ARG_MARKS  RA_MARKS times eight hex digits, the EE Count
                   register at each RA_MARK_* step of the start
     RA_ARG_ID     the game's serial, up to RA_ARG_ID_MAX characters
   argv[2] to argv[4] are SMAP's ipconfig strings: own IP, netmask,
   gateway. Both sides build and parse the argument by these offsets. */
#define RA_ARG_SNAP   0
#define RA_ARG_EVENT  9
#define RA_ARG_RX     18
#define RA_ARG_PC     20
#define RA_ARG_HASH   29
#define RA_ARG_MODS   62
#define RA_ARG_PROOF  65
#define RA_ARG_MARKS  98
#define RA_ARG_ID     163
#define RA_ARG_ID_MAX 15
#define RA_ARG_MAX    (RA_ARG_ID + RA_ARG_ID_MAX) /* characters before the terminator */

/* The agent's version, sent with the proof: semantic, 24 characters at
   most. A release build sets it on the make line. */
#ifndef RA_AGENT_VERSION
#define RA_AGENT_VERSION "0.0.0"
#endif

#endif /* __RA_SNAP_H__ */
