/*
  RA: loading the watch list for the game being launched.

  Every game watches its own set of addresses, so the list arrives as
  a file, RA/<startup>.wl, or over the network from the menu.

  The PC client builds the file from the game's achievement set on
  RetroAchievements. The format is modules/network/common/ra_watch.h.

  The list is read into a static array of the loader. At launch
  PlaceWatchBlock copies it, its chains and room for the snapshot behind
  the IOP modules in module storage, where the kernel keeps it out of
  the game's memory; ee_core uses it there.
*/

#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h> /* mkdir for the debug launch log */

#include "include/opl.h"
#include "include/ioman.h"
#include "include/rawatch.h"
#include "modules/network/common/ra_watch.h"
#include "modules/network/common/ra_snap.h"

/* The memory a game loads into, the words a node takes in the block
   and the boundary the block and its snapshot buffer start on. */
#define RA_GAME_LOW         0x00100000
#define RA_GAME_HIGH        0x02000000
#define RA_BLOCK_NODE_WORDS 5
#define RA_BLOCK_ALIGN      64

static unsigned int gWatchList[RA_WATCH_MAX];
static int gWatchCount = 0;
static int gWatchBytes = 0;
/* Pointer chains, optional: an older client sends a list without them
   and everything works as it did, minus the chains. */
static struct ra_node gNodeList[RA_NODE_MAX];
static int gNodeCount = 0;
/* Memory patches, optional: the tail after the hash. */
static struct ra_patch gPatchList[RA_PATCH_MAX];
static int gPatchCount = 0;
static unsigned int gPatchKinds = 0;
/* Which game's list is in memory. The list can arrive over the network
   (ranet.c) while still in the menu; at launch there is then no reason
   to read the file, which on USB may not even have left the driver's
   cache yet. */
static char gWatchStartup[16];
/* The image hash the list in memory was built for; empty when the list
   carries none. */
static char gWatchHash[RA_HASH_LEN + 1];

void raWatchListPath(char *out, int sz, const char *prefix, const char *serial)
{
    snprintf(out, sz, "%sRA/%s.wl", prefix, serial);
}

unsigned int *GetWatchList(void)
{
    return gWatchCount > 0 ? gWatchList : NULL;
}

int GetWatchCount(void)
{
    return gWatchCount;
}

int GetWatchBytes(void)
{
    return gWatchBytes;
}

struct ra_node *GetNodeList(void)
{
    return gNodeCount > 0 ? gNodeList : NULL;
}

int GetNodeCount(void)
{
    return gNodeCount;
}

/* Whether the entries are what the reader expects: a size of 1, 2 or 4
   bytes each, adding up to the declared snapshot size. The list arrives
   over the network and is read inside the game; anything else is
   refused here. Addresses are not checked: one outside the game's
   memory is legal and goes into the snapshot as zero. */
static int CheckEntries(const unsigned int *ents, int count, int bytes)
{
    int i, sum = 0;

    for (i = 0; i < count; i++) {
        unsigned int size = RA_WATCH_SIZE(ents[i]);

        if (size != 1 && size != 2 && size != 4) {
            LOG("RA: entry %d reads %u bytes; refusing the list\n", i, size);
            return -1;
        }
        sum += (int)size;
    }

    if (sum != bytes) {
        LOG("RA: entries add up to %d bytes, header says %d; refusing the list\n", sum, bytes);
        return -1;
    }

    return 0;
}

/* Takes the chain list if it is sound, drops all of it otherwise: a
   parent must come before its child, each size must be a supported one,
   and with ops an operation node must have its second term. */
static void TakeNodes(const struct ra_node *nodes, unsigned int count, int ops)
{
    unsigned int i, first;

    gNodeCount = 0;

    if (nodes == NULL || count == 0)
        return;

    if (count > RA_NODE_MAX) {
        LOG("RA: %u pointer chains, limit %d; dropping them\n", count, RA_NODE_MAX);
        return;
    }

    if (gWatchBytes + (int)count * RA_NODE_PAIR_BYTES > RA_SNAP_MAX_BYTES) {
        LOG("RA: chains do not fit the snapshot; dropping them\n");
        return;
    }

    for (i = 0; i < count; i++) {
        unsigned int parent = RA_NODE_PARENT(nodes[i].w);
        unsigned int size = RA_NODE_SIZE(nodes[i].w);

        first = i;
        /* Only a list with ops has operation nodes; bit 27 is never set,
           nor the bits above an operation node's own on any other node. */
        if (RA_NODE_KIND(nodes[i].w) != 0 &&
            (!ops || (RA_NODE_KIND(nodes[i].w) & 1) || ((nodes[i].w >> 31) != 0 && !RA_NODE_IS_OP(nodes[i].w)) ||
             (!RA_NODE_IS_OP(nodes[i].w) && !RA_NODE_IS_TERM2(nodes[i].w)))) {
            LOG("RA: chain %u is of a kind the list should not have; dropping the chains\n", i);
            return;
        }
        if (RA_NODE_IS_OP(nodes[i].w)) {
            if (RA_NODE_OP(nodes[i].w) > RA_OP_XOR || i + 1 >= count || !RA_NODE_IS_TERM2(nodes[i + 1].w)) {
                LOG("RA: chain %u has an operation this build does not handle; dropping the chains\n", i);
                return;
            }
        } else if (RA_NODE_IS_TERM2(nodes[i].w)) {
            if (i == 0 || !RA_NODE_IS_OP(nodes[i - 1].w)) {
                LOG("RA: chain %u belongs to no operation; dropping the chains\n", i);
                return;
            }
            if (RA_NODE_IS_CONST(nodes[i].w))
                continue;
            first = i - 1;
        }

        if (size != 1 && size != 2 && size != 4) {
            LOG("RA: chain %u reads %u bytes; dropping the chains\n", i, size);
            return;
        }

        if (RA_NODE_FROM_NODE(nodes[i].w)) {
            if (parent >= first) {
                LOG("RA: chain %u waits on chain %u; dropping the chains\n", i, parent);
                return;
            }
        } else if (parent >= (unsigned int)gWatchCount) {
            LOG("RA: chain %u points at entry %u of %d; dropping the chains\n", i, parent, gWatchCount);
            return;
        }
    }

    if (nodes != gNodeList)
        memcpy(gNodeList, nodes, count * sizeof(struct ra_node));
    gNodeCount = (int)count;
    LOG("RA: %d pointer chains\n", gNodeCount);
}

/* Takes the patch list if every entry is one ee_core can run, drops
   all of it otherwise. A write must land in the game's own memory. */
static void TakePatches(const struct ra_patch *patches, unsigned int word)
{
    unsigned int count = RA_PATCH_FILE_COUNT(word);
    unsigned int i;

    gPatchCount = 0;
    gPatchKinds = 0;

    if (patches == NULL || count == 0)
        return;

    if (count > RA_PATCH_MAX) {
        LOG("RA: %u patch entries, limit %d; dropping them\n", count, RA_PATCH_MAX);
        return;
    }

    for (i = 0; i < count; i++) {
        unsigned int op = RA_PATCH_OP(patches[i].w);
        unsigned int addr = RA_PATCH_ADDR(patches[i].w);
        unsigned int size = op == RA_PATCH_W32 ? 4 : op == RA_PATCH_W8 ? 1 :
                                                                         2;

        if (op > RA_PATCH_COND) {
            LOG("RA: patch entry %u has operation %u; dropping the patches\n", i, op);
            return;
        }

        if (op == RA_PATCH_COND && RA_PATCH_COND_KIND(patches[i].value) > RA_PATCH_AND) {
            LOG("RA: patch entry %u has an unknown comparison; dropping the patches\n", i);
            return;
        }

        if (addr < RA_GAME_LOW || addr + size > RA_GAME_HIGH) {
            LOG("RA: patch entry %u at %08X is outside the game; dropping the patches\n", i, addr);
            return;
        }
    }

    if (patches != gPatchList)
        memcpy(gPatchList, patches, count * sizeof(struct ra_patch));
    gPatchCount = (int)count;
    gPatchKinds = RA_PATCH_FILE_KINDS(word);
    LOG("RA: %d patch entries, kinds %04X\n", gPatchCount, gPatchKinds);
}

int GetPatchCount(void)
{
    return gPatchCount;
}

unsigned int GetPatchKinds(void)
{
    return gPatchKinds;
}

/* The list's home while the game runs. ee_core cannot hold it: its 77 KB
   end at 0x96E00 and a game loads its own code right behind, so two
   kilobytes of tables there are enough to stop a game from starting.
   Module storage is the one region below the game that survives the
   launch, because the IOP modules in it are reloaded at every IOP
   reset. The block follows them and is sized to the set: a few hundred
   bytes for most games, under 66 KB at the ceilings.

   Layout, in words: entries[count], then nodes as (w, offset) pairs,
   then two scratch words per node for ee_core, then one scale per
   node, then the patches as (w, value) pairs, then the snapshot buffer
   on a 64-byte boundary. */
static u32 *gBlockList = NULL;
static u32 *gBlockNodes = NULL;
static u32 *gBlockPatches = NULL;
static void *gBlockSnap = NULL;

static void *align64(const void *p)
{
    return (void *)(((u32)p + RA_BLOCK_ALIGN - 1) & ~(RA_BLOCK_ALIGN - 1));
}

void *PlaceWatchBlock(void *at)
{
    u32 *words;
    u8 *snap;
    int nwords, i;

    gBlockList = NULL;
    gBlockNodes = NULL;
    gBlockPatches = NULL;
    gBlockSnap = NULL;

    if (gWatchCount <= 0)
        return at;

    words = (u32 *)align64(at);

    /* The chains stay out when the block would reach the address a game
       loads at, or the top of memory for a block placed above it. */
    if (gNodeCount > 0) {
        u32 limit = (u32)words < RA_GAME_LOW ? RA_GAME_LOW : RA_GAME_HIGH;
        u32 need = (gWatchCount + gNodeCount * RA_BLOCK_NODE_WORDS) * sizeof(u32) + gPatchCount * sizeof(struct ra_patch) +
                   2 * RA_BLOCK_ALIGN + RA_SNAP_TOTAL_FOR(gWatchBytes + gNodeCount * RA_NODE_PAIR_BYTES);

        if ((u32)words + need > limit) {
            LOG("RA: no room for %d pointer chains below %08X; dropping them\n", gNodeCount, limit);
            gNodeCount = 0;
        }
    }

    nwords = gWatchCount + gNodeCount * RA_BLOCK_NODE_WORDS;

    memcpy(words, gWatchList, gWatchCount * sizeof(u32));
    if (gNodeCount > 0) {
        u32 *pair = &words[gWatchCount];
        u32 *scale = &words[gWatchCount + gNodeCount * 4];

        for (i = 0; i < gNodeCount; i++) {
            pair[i * 2] = gNodeList[i].w;
            pair[i * 2 + 1] = gNodeList[i].offset;
            scale[i] = gNodeList[i].scale;
        }
        memset(&words[gWatchCount + gNodeCount * 2], 0, gNodeCount * 2 * sizeof(u32));
        gBlockNodes = pair;
    }
    gBlockList = words;

    if (gPatchCount > 0) {
        memcpy(&words[nwords], gPatchList, gPatchCount * sizeof(struct ra_patch));
        gBlockPatches = &words[nwords];
        nwords += gPatchCount * 2;
    }

    snap = (u8 *)align64(&words[nwords]);
    gBlockSnap = snap;
    snap += RA_SNAP_TOTAL_FOR(gWatchBytes + gNodeCount * RA_NODE_PAIR_BYTES);

    LOG("RA: list block at %p, %d words, snapshot at %p, ends %p\n", words, nwords, gBlockSnap, snap);
    raLaunchNote("list-block", (int)((u8 *)snap - (u8 *)words), (int)(u32)words);

    return align64(snap);
}

u32 *GetWatchBlockList(void)
{
    return gBlockList;
}

u32 *GetWatchBlockNodes(void)
{
    return gBlockNodes;
}

u32 *GetWatchBlockPatches(void)
{
    return gBlockPatches;
}

void *GetWatchBlockSnap(void)
{
    return gBlockSnap;
}

void ClearWatchList(void)
{
    gWatchCount = 0;
    gWatchBytes = 0;
    gNodeCount = 0;
    gPatchCount = 0;
    gPatchKinds = 0;
    gWatchStartup[0] = '\0';
    gWatchHash[0] = '\0';
}

/* Keeps the hash when all of it is hex digits. */
static void TakeHash(const char *hash)
{
    int i;

    gWatchHash[0] = '\0';
    for (i = 0; i < RA_HASH_LEN; i++) {
        char c = hash[i];

        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return;
    }
    memcpy(gWatchHash, hash, RA_HASH_LEN);
    gWatchHash[RA_HASH_LEN] = '\0';
}

const char *GetWatchHash(void)
{
    return gWatchHash;
}

/* Debug build only: appends one line per event while a game launches.
   The share comes first -- a write to a USB stick can sit in the
   driver's cache and be lost when the console powers off, which is when
   the note matters -- but with no share mounted it falls back to the
   game's device so the note still lands. In the release build this is a
   no-op. */
void raLaunchNote(const char *what, int a, int b)
{
#ifdef RA_DEBUG
    static const char *dirs[] = {"smb0:RA", "mass0:RA", "mmce0:/RA", "hdd0:RA"};
    FILE *f = NULL;
    int i;

    for (i = 0; i < (int)(sizeof(dirs) / sizeof(dirs[0])) && f == NULL; i++) {
        char file[64];

        mkdir(dirs[i], 0777);
        snprintf(file, sizeof(file), "%s/launch.txt", dirs[i]);
        f = fopen(file, "a");
    }

    if (f == NULL)
        return;

    fprintf(f, "%-28s %6d %6d\n", what ? what : "?", a, b);
    fclose(f);
#else
    (void)what;
    (void)a;
    (void)b;
#endif
}

int SetWatchList(const void *data, int len, const char *startup)
{
    const struct ra_watch_file *hdr = (const struct ra_watch_file *)data;
    unsigned int need;

    ClearWatchList();

    if (data == NULL || startup == NULL || len < (int)sizeof(*hdr))
        return -1;

    if (hdr->magic != RA_WATCH_MAGIC)
        return -3;

    if (hdr->version != RA_WATCH_VERSION)
        return -4;

    if (hdr->count == 0 || hdr->count > RA_WATCH_MAX)
        return -5;

    if (hdr->bytes == 0 || hdr->bytes > RA_SNAP_MAX_BYTES)
        return -6;

    need = hdr->count * sizeof(unsigned int);
    if (len < (int)(sizeof(*hdr) + need))
        return -7;

    memcpy(gWatchList, (const unsigned char *)data + sizeof(*hdr), need);

    if (CheckEntries(gWatchList, (int)hdr->count, (int)hdr->bytes) != 0)
        return -8;

    gWatchCount = (int)hdr->count;
    gWatchBytes = (int)hdr->bytes;
    snprintf(gWatchStartup, sizeof(gWatchStartup), "%s", startup);

    /* Pointer chains ride after the entries. A list without them ends
       here, which is what every client before them sends. */
    {
        const unsigned char *tail = (const unsigned char *)data + sizeof(*hdr) + need;
        int left = len - (int)(sizeof(*hdr) + need);

        if (left >= (int)sizeof(struct ra_node_file)) {
            const struct ra_node_file *nf = (const struct ra_node_file *)tail;

            if ((nf->magic == RA_NODE_MAGIC || nf->magic == RA_NODE_MAGIC_OPS) && nf->count <= RA_NODE_MAX &&
                left >= (int)(sizeof(*nf) + nf->count * sizeof(struct ra_node))) {
                int used = (int)(sizeof(*nf) + nf->count * sizeof(struct ra_node));

                TakeNodes((const struct ra_node *)(nf + 1), nf->count, nf->magic == RA_NODE_MAGIC_OPS);
                tail += used;
                left -= used;
            }
        }

        /* The image hash closes the list. */
        if (left >= (int)sizeof(struct ra_hash_file)) {
            struct ra_hash_file hf;

            memcpy(&hf, tail, sizeof(hf));
            if (hf.magic == RA_HASH_MAGIC) {
                TakeHash(hf.hash);
                tail += sizeof(hf);
                left -= (int)sizeof(hf);
            }
        }

        /* Memory patches follow the hash. */
        if (left >= (int)sizeof(struct ra_patch_file)) {
            struct ra_patch_file pf;

            memcpy(&pf, tail, sizeof(pf));
            unsigned int n = RA_PATCH_FILE_COUNT(pf.count);

            if (pf.magic == RA_PATCH_MAGIC && n <= RA_PATCH_MAX &&
                left >= (int)(sizeof(pf) + n * sizeof(struct ra_patch))) {
                memcpy(gPatchList, tail + sizeof(pf), n * sizeof(struct ra_patch));
                TakePatches(gPatchList, pf.count);
            }
        }
    }

    LOG("RA: list received over the network: %d entries, %d chains, %d patch entries, snapshot %d bytes\n",
        gWatchCount, gNodeCount, gPatchCount, gWatchBytes);

    return gWatchCount;
}

/* Returns the number of entries, or negative on failure. A missing file
   is not an error: this game has no set. */
int LoadWatchList(const char *path, const char *startup)
{
    char file[128];
    struct ra_watch_file hdr;
    int fd, got;

    if (path == NULL || startup == NULL)
        return -1;

    /* This game's list is already in memory: the network brought it in
       the menu, and it is fresher than any file. Leave the file alone;
       on USB it may not have reached the medium yet. */
    if (gWatchCount > 0 &&
        strncmp(gWatchStartup, startup, sizeof(gWatchStartup) - 1) == 0) {
        LOG("RA: list for %s already in memory, %d entries\n", startup, gWatchCount);
        return gWatchCount;
    }

    ClearWatchList();

    raWatchListPath(file, sizeof(file), path, startup);
    LOG("RA: looking for watch list %s\n", file);

    fd = open(file, O_RDONLY);
    if (fd < 0) {
        LOG("RA: no list, telemetry will carry no snapshot\n");
        return -1;
    }

    got = read(fd, &hdr, sizeof(hdr));
    if (got != (int)sizeof(hdr)) {
        LOG("RA: short read on the header\n");
        close(fd);
        return -2;
    }

    if (hdr.magic != RA_WATCH_MAGIC) {
        LOG("RA: wrong file, magic %08X\n", hdr.magic);
        close(fd);
        return -3;
    }

    if (hdr.version != RA_WATCH_VERSION) {
        LOG("RA: format version %u, expected %d\n", hdr.version, RA_WATCH_VERSION);
        close(fd);
        return -4;
    }

    if (hdr.count == 0 || hdr.count > RA_WATCH_MAX) {
        LOG("RA: %u entries, limit %d\n", hdr.count, RA_WATCH_MAX);
        close(fd);
        return -5;
    }

    if (hdr.bytes == 0 || hdr.bytes > RA_SNAP_MAX_BYTES) {
        LOG("RA: snapshot %u bytes, limit %d\n", hdr.bytes, RA_SNAP_MAX_BYTES);
        close(fd);
        return -6;
    }

    got = read(fd, gWatchList, (int)(hdr.count * sizeof(unsigned int)));

    if (got != (int)(hdr.count * sizeof(unsigned int))) {
        LOG("RA: short read on the list: %d of %u\n", got, (unsigned)(hdr.count * sizeof(unsigned int)));
        close(fd);
        return -7;
    }

    if (CheckEntries(gWatchList, (int)hdr.count, (int)hdr.bytes) != 0) {
        close(fd);
        return -8;
    }

    gWatchCount = (int)hdr.count;
    gWatchBytes = (int)hdr.bytes;
    snprintf(gWatchStartup, sizeof(gWatchStartup), "%s", startup);

    /* Pointer chains, if the file has them. Read straight into the
       array; TakeNodes checks them there and leaves the count at zero
       if anything is wrong. */
    {
        struct ra_node_file nf;
        struct ra_hash_file hf;
        int have = read(fd, &nf, sizeof(nf));

        if (have == (int)sizeof(nf) && (nf.magic == RA_NODE_MAGIC || nf.magic == RA_NODE_MAGIC_OPS) &&
            nf.count > 0 && nf.count <= RA_NODE_MAX) {
            int want = (int)(nf.count * sizeof(struct ra_node));

            if (read(fd, gNodeList, want) == want)
                TakeNodes(gNodeList, nf.count, nf.magic == RA_NODE_MAGIC_OPS);
            have = read(fd, &nf, sizeof(nf));
        }

        /* The image hash closes the file; its first eight bytes are
           already in nf. */
        if (have == (int)sizeof(nf) && nf.magic == RA_HASH_MAGIC) {
            memcpy(&hf, &nf, sizeof(nf));
            if (read(fd, (char *)&hf + sizeof(nf), sizeof(hf) - sizeof(nf)) == (int)(sizeof(hf) - sizeof(nf)))
                TakeHash(hf.hash);
            have = read(fd, &nf, sizeof(nf));
        }

        /* Memory patches follow the hash; the two headers have the
           same shape, a magic and a count. */
        if (have == (int)sizeof(nf) && nf.magic == RA_PATCH_MAGIC &&
            RA_PATCH_FILE_COUNT(nf.count) > 0 && RA_PATCH_FILE_COUNT(nf.count) <= RA_PATCH_MAX) {
            int want = (int)(RA_PATCH_FILE_COUNT(nf.count) * sizeof(struct ra_patch));

            if (read(fd, gPatchList, want) == want)
                TakePatches(gPatchList, nf.count);
        }
    }

    close(fd);

    LOG("RA: list loaded: %d entries, %d chains, %d patch entries, snapshot %d bytes\n",
        gWatchCount, gNodeCount, gPatchCount, gWatchBytes);

    return gWatchCount;
}
