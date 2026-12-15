/*
  RA: the image hash, computed the way RetroAchievements computes it.

  Algorithm (rc_hash_ps2 in rcheevos, hash_disc.c):
    1. open the image and read SYSTEM.CNF
    2. take the boot executable name from BOOT2, e.g. "SLUS_210.65"
    3. MD5( ASCII(name) || contents of that file )

  Half of the work already exists in OPL: ps2cnf.c parses SYSTEM.CNF and
  GetStartupExecName extracts the name and strips "cdrom0:\". What
  remains is reading the file itself and running MD5 over it.

  Hashing on the console means the images themselves decide which games
  are supported; nothing on the PC has to be prepared or kept in sync.
*/

/* The include order mirrors supportbase.c, where fileXioMount is
   already in use and its declaration arrives through the chain.
   Including <fileXio_rpc.h> directly in this port hits a #error about
   newlib. */
#include "include/opl.h"
#include "include/util.h"
#include "include/iosupport.h"
#include "include/system.h"
#include "include/supportbase.h"
#include "include/ioman.h"
#include "include/md5.h"
#include "include/rahash.h"
#include "modules/network/common/ra_snap.h"

/* NEWLIB_PORT_AWARE lifts the #error about calling fileXio directly.
   supportbase.c and hddsupport.c do the same: the calls are deliberate,
   the POSIX wrapper cannot mount images. */
#define NEWLIB_PORT_AWARE
#include <fileXio_rpc.h> // fileXioMount("iso:", ***), fileXioUmount
#include <io_common.h>   // FIO_MT_RDONLY
#include <ps2sdkapi.h>   // lseek64: images can exceed 2 GB
#include <ctype.h>       // tolower: ISO9660 names compare as rcheevos does

/* Same cap as rcheevos: no boot executable is larger */
#define RA_HASH_MAX_EXEC (64 * 1024 * 1024)
#define RA_HASH_CHUNK    (64 * 1024)

static char g_chunk[RA_HASH_CHUNK] __attribute__((aligned(64)));

/* XOR of the executable's 32-bit words, gathered while it is hashed.
   Chunks can end off a word boundary, so up to three bytes carry over;
   a tail shorter than a word is left out. */
static unsigned int g_crc = 0;
static unsigned char g_crc_carry[4];
static int g_crc_have = 0;

static void crc_start(void)
{
    g_crc = 0;
    g_crc_have = 0;
}

static void crc_add(const unsigned char *p, int len)
{
    int i;

    for (i = 0; i < len; i++) {
        g_crc_carry[g_crc_have++] = p[i];
        if (g_crc_have == 4) {
            g_crc ^= (unsigned int)g_crc_carry[0] | ((unsigned int)g_crc_carry[1] << 8) |
                     ((unsigned int)g_crc_carry[2] << 16) | ((unsigned int)g_crc_carry[3] << 24);
            g_crc_have = 0;
        }
    }
}

unsigned int raHashLastCrc(void)
{
    return g_crc;
}

/* Crumbs: where to report each step. Set by the caller. A hang on USB
   is silent, and the return code alone cannot tell mounting from
   reading. */
static ra_step_fn g_step = NULL;

void raHashSetStepLog(ra_step_fn fn)
{
    g_step = fn;
}

static void step(const char *what)
{
    if (g_step != NULL)
        g_step(what);
}

/* ------------------------------------------------------------------ */
/* Direct image read, no mounting                                      */

/*
  Mounting through "iso:" on USB hangs on the first read when the boot
  executable sits beyond the 2 GB mark of the image, past the reach of
  a signed 32-bit offset. The same image works from the share.

  So we bypass the driver: open the image as a plain file, walk the
  ISO9660 directory ourselves and seek with 64-bit lseek64.

  This also reads less than mounting does: one volume descriptor
  sector, the root directory (usually a couple of kilobytes) and the
  executable itself.
*/

#define ISO_SECTOR  2048
#define ISO_PVD_LBA 16

/* Where read_at() takes sectors from. A disc has no descriptor. */
enum ra_src_kind {
    RA_SRC_ISO,  /* image file, 2048-byte sectors */
    RA_SRC_VCD,  /* POPS image, see vcd_read_at() */
    RA_SRC_DISC, /* the drive, through sceCdRead */
};

struct ra_src
{
    int fd;
    enum ra_src_kind kind;
};

static const struct ra_src g_disc = {-1, RA_SRC_DISC};

static unsigned int le32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

/* The reads below go either to an image file or to the disc in the
   tray. One choke point, two backends: everything above it (the
   ISO9660 walk, the MD5) does not care which. A real disc is the
   cheaper source -- no mounting, no 2 GB offset problem -- and in the
   menu the IOP still runs the console's own CDVDMAN, so cdrom0: is the
   drive. */
/* A crumb with numbers in it. The drive tells us why it refused only
   through sceCdGetError, and a bare step name would hide that. */
static void step_num(const char *what, unsigned int a, unsigned int b, int c)
{
    char line[64];

    snprintf(line, sizeof(line), "%s lba=%u n=%u rv=%d", what, a, b, c);
    step(line);
}

/*
  One read off the drive, the way ps2sdk's cdfs does it -- the driver
  uLaunchELF uses to browse and copy from real game DVDs
  (src/ps2sdk-ref/iop/cdvd/cdfs/src/cdfs_iop.c, cdfs_readSect):

    - up to 32 attempts, the first 8 at SCECdSpinNom ("start at max
      speed, slow down on errors"), the rest at SCECdSpinStm;
    - trycount 32, not 0: it is the retry budget the IOP driver gets
      per call;
    - sceCdDiskReady(0) before every attempt.

  Why bother: the ROM cdvdman's own read-error recovery
  (src/ps2sdk-ref/iop/cdvd/cdvdman/src/cdvdman.c, ~3936) is skipped
  for DVDs (`!s->m_dvd_flag`), so on a DVD a single sceCdRead that
  hits a bad spot just fails. cdfs retries above the driver for that
  reason.

  We cap the attempts lower than cdfs (16, half at each speed): a truly
  unreadable spot costs seconds per attempt, and the menu is waiting.
*/
#define DISC_READ_TRIES     16
#define DISC_READ_NOM_TRIES 8

static int disc_read_sectors(unsigned int lba, unsigned int count, void *buf)
{
    sceCdRMode mode;
    int attempt, err = SCECdErNO;

    mode.trycount = 32;
    mode.datapattern = SCECdSecS2048;
    mode.pad = 0;

    for (attempt = 0; attempt < DISC_READ_TRIES; attempt++) {
        mode.spindlctrl = attempt < DISC_READ_NOM_TRIES ? SCECdSpinNom : SCECdSpinStm;

        sceCdDiskReady(0);

        if (!sceCdRead(lba, count, buf, &mode)) {
            /* Refused before it started: drive not ready or a command
               still pending. Worth another go after DiskReady. */
            err = -1;
            continue;
        }

        sceCdSync(0);

        err = sceCdGetError();
        if (err == SCECdErNO) {
            if (attempt > 0)
                step_num("cd-read-ok-after-retries", lba, count, attempt);
            return 0;
        }
    }

    step_num("cd-read-error", lba, count, err);
    return -1;
}

/*
  Whole sectors, straight into the caller's buffer.

  Every read this file makes off a disc starts on a sector boundary,
  and every destination has room for the rounded-up size: g_chunk is
  64 KB, and the volume descriptor buffer is one sector and asks for
  exactly one. So there is no need for an intermediate buffer, and the
  drive is only ever asked for whole sectors, the one shape it accepts
  reliably; a short tail read into a staging buffer is a request it can
  refuse.

  The caller gets back the length it asked for; the sectors past it sit
  in the buffer unused.
*/
static int disc_read_at(long long off, void *buf, int len)
{
    unsigned int lba, sectors;

    if (len <= 0)
        return -1;

    if ((off % ISO_SECTOR) != 0) { /* never happens; a guard, not logic */
        step_num("cd-read-unaligned", (unsigned int)off, (unsigned int)len, 0);
        return -1;
    }

    lba = (unsigned int)(off / ISO_SECTOR);
    sectors = (unsigned int)((len + ISO_SECTOR - 1) / ISO_SECTOR);

    if (disc_read_sectors(lba, sectors, buf) != 0)
        return -1;

    return len;
}

/*
  A POPS image (.VCD): a 1 MiB header, then the raw disc, 2352 bytes a
  sector, MODE2 form 1 with the 2048 data bytes 24 bytes in (cue2pops,
  HEADERSIZE). Callers keep 2048-byte offsets; this maps them.
*/
#define VCD_HEADER     0x100000
#define VCD_RAW_SECTOR 2352
#define VCD_DATA_OFF   24

static int vcd_read_at(int fd, long long off, void *buf, int len)
{
    int done = 0;

    while (done < len) {
        long long pos = off + done;
        long long lba = pos / ISO_SECTOR;
        int in = (int)(pos % ISO_SECTOR);
        int want = ISO_SECTOR - in;
        int got;

        if (want > len - done)
            want = len - done;

        if (lseek64(fd, VCD_HEADER + lba * VCD_RAW_SECTOR + VCD_DATA_OFF + in, SEEK_SET) < 0)
            return -1;

        got = read(fd, (char *)buf + done, want);
        if (got <= 0)
            return done > 0 ? done : -1;

        done += got;
        if (got < want)
            break;
    }

    return done;
}

static int read_at(const struct ra_src *src, long long off, void *buf, int len)
{
    switch (src->kind) {
        case RA_SRC_DISC:
            return disc_read_at(off, buf, len);
        case RA_SRC_VCD:
            return vcd_read_at(src->fd, off, buf, len);
        case RA_SRC_ISO:
            break;
    }

    if (lseek64(src->fd, off, SEEK_SET) < 0)
        return -1;

    return read(src->fd, buf, len);
}

/* Finds a directory entry. Returns 0 and fills lba/size. */
static int find_entry(const struct ra_src *src, unsigned int dir_lba, unsigned int dir_size,
                      const char *want, unsigned int *out_lba, unsigned int *out_size)
{
    unsigned int done = 0;

    while (done < dir_size) {
        int got = read_at(src, (long long)(dir_lba)*ISO_SECTOR + done, g_chunk, ISO_SECTOR);
        int p = 0;

        if (got != ISO_SECTOR)
            return -1;

        while (p < ISO_SECTOR) {
            unsigned char *rec = (unsigned char *)&g_chunk[p];
            int len = rec[0];
            int namelen;

            if (len == 0)
                break; /* entries never cross a sector boundary */

            namelen = rec[32];

            /* The name in the image carries a version: "SLUS_210.65;1".
               Compare up to the semicolon so the version does not
               matter. */
            if (namelen > 0) {
                int i, same = 1;

                for (i = 0; i < namelen && want[i] != '\0'; i++) {
                    if (tolower(rec[33 + i]) != tolower((unsigned char)want[i])) {
                        same = 0;
                        break;
                    }
                }

                if (same && want[i] == '\0' &&
                    (i == namelen || rec[33 + i] == ';')) {
                    *out_lba = le32(&rec[2]);
                    *out_size = le32(&rec[10]);
                    return 0;
                }
            }

            p += len;
        }

        done += ISO_SECTOR;
    }

    return -2;
}

/* Root directory of the volume. Both sources start here. */
static int read_root(const struct ra_src *src, unsigned int *root_lba, unsigned int *root_size)
{
    static unsigned char pvd[ISO_SECTOR] __attribute__((aligned(64)));

    /* Primary volume descriptor: sector 16, "CD001" at offset 1 */
    if (read_at(src, (long long)ISO_PVD_LBA * ISO_SECTOR, pvd, ISO_SECTOR) != ISO_SECTOR ||
        pvd[1] != 'C' || pvd[2] != 'D' || pvd[3] != '0' || pvd[4] != '0' || pvd[5] != '1') {
        step("2-no-cd001");
        return -1;
    }
    step("2-cd001-found");

    /* The root directory record lives inside the descriptor at offset 156 */
    *root_lba = le32(&pvd[156 + 2]);
    *root_size = le32(&pvd[156 + 10]);
    step_num("2-root", *root_lba, *root_size, 0);

    return 0;
}

/* 32 lowercase hex digits and the terminator. */
static void md5_hex(const md5_byte_t *digest, char *out33)
{
    static const char hex[] = "0123456789abcdef";
    int i;

    for (i = 0; i < 16; i++) {
        out33[i * 2] = hex[(digest[i] >> 4) & 0xF];
        out33[i * 2 + 1] = hex[digest[i] & 0xF];
    }
    out33[32] = '\0';
}

#ifndef RA_BUILD_KEY
#define RA_BUILD_KEY ""
#endif

void raHashProof(const char *serial, const char *hash, int mods, char *out33)
{
    static const char key[] = RA_BUILD_KEY;
    md5_state_t md5;
    md5_byte_t digest[16];
    char text[128];

    out33[0] = '\0';
    if (key[0] == '\0' || hash[0] == '\0')
        return;
    snprintf(text, sizeof(text), ":%s:%s:%02x:%s", serial, hash, mods & 0xff, RA_AGENT_VERSION);
    md5_init(&md5);
    md5_append(&md5, (const md5_byte_t *)key, (int)strlen(key));
    md5_append(&md5, (const md5_byte_t *)text, (int)strlen(text));
    md5_finish(&md5, digest);
    md5_hex(digest, out33);
}

/* MD5( name || contents of that file ), the way RetroAchievements does
   it. Shared by the image and the disc. */
static int hash_boot_exec(const struct ra_src *src, const char *startup, char *out33)
{
    md5_state_t md5;
    md5_byte_t digest[16];
    unsigned int root_lba, root_size, elf_lba, elf_size, left;
    long long off;

    if (read_root(src, &root_lba, &root_size) != 0)
        return -2;

    if (find_entry(src, root_lba, root_size, startup, &elf_lba, &elf_size) != 0) {
        step("3-elf-not-in-directory");
        return -3;
    }
    step("3-elf-found");

    if (elf_size == 0 || elf_size > RA_HASH_MAX_EXEC) {
        step("3-odd-elf-size");
        return -4;
    }

    md5_init(&md5);
    md5_append(&md5, (const md5_byte_t *)startup, (int)strlen(startup));

    off = (long long)elf_lba * ISO_SECTOR;
    left = elf_size;
    crc_start();
    step("4-reading-elf-directly");

    while (left > 0) {
        int want = left > RA_HASH_CHUNK ? RA_HASH_CHUNK : (int)left;
        int got = read_at(src, off, g_chunk, want);

        if (got <= 0) {
            step("4-read-broke-off");
            return -5;
        }

        md5_append(&md5, (const md5_byte_t *)g_chunk, got);
        crc_add((const unsigned char *)g_chunk, got);
        off += got;
        left -= (unsigned int)got;
    }

    md5_finish(&md5, digest);

    md5_hex(digest, out33);

    step("5-hashed-directly");
    LOG("RA: direct hash %s = %s (%u bytes)\n", startup, out33, elf_size);

    return 0;
}

/*
  RA: the disc through the console's own file system driver.

  In the menu the IOP still runs the ROM's CDVDMAN and CDVDFSV, so
  cdrom0: is an ordinary path. That is how OPL launches an app listed
  as `cdrom0:\\NAME;1`, and how neutrino and wLaunchELF read
  SYSTEM.CNF off a disc.

  Walking ISO9660 by raw sectors, the way the image hasher does, can
  point at an extent the drive refuses (SCECdErREAD) where the driver's
  own file read succeeds: the driver knows the disc's layout. So: files
  first, the raw walk only as a fallback.
*/
static int disc_open(const char *name)
{
    char path[64];
    int fd;

    snprintf(path, sizeof(path), "cdrom0:\\%s;1", name);
    fd = open(path, O_RDONLY);
    if (fd >= 0)
        return fd;

    /* Some drivers want the name without the version */
    snprintf(path, sizeof(path), "cdrom0:\\%s", name);
    return open(path, O_RDONLY);
}

/* MD5( name || the whole file ), reading to the end: an open file needs
   no directory entry and no size. */
static int hash_stream(int fd, const char *startup, char *out33)
{
    md5_state_t md5;
    md5_byte_t digest[16];
    unsigned int total = 0;

    md5_init(&md5);
    md5_append(&md5, (const md5_byte_t *)startup, (int)strlen(startup));
    crc_start();

    for (;;) {
        int got = read(fd, g_chunk, RA_HASH_CHUNK);

        if (got < 0)
            return -5;

        if (got == 0)
            break;

        md5_append(&md5, (const md5_byte_t *)g_chunk, got);
        crc_add((const unsigned char *)g_chunk, got);
        total += (unsigned int)got;

        if (total > RA_HASH_MAX_EXEC)
            return -4;
    }

    if (total == 0)
        return -4;

    md5_finish(&md5, digest);

    md5_hex(digest, out33);

    step_num("5-hashed-from-file", total, 0, 0);
    LOG("RA: hash %s = %s (%u bytes, via cdrom0:)\n", startup, out33, total);

    return 0;
}

/* BOOT2 out of a SYSTEM.CNF already in memory. */
static int parse_boot2(char *cnf, char *out, int max)
{
    char *p, *q;
    int len;

    /* BOOT2 = cdrom0:\SLUS_210.65;1 */
    p = strstr(cnf, "BOOT2");
    if (p == NULL) {
        step("2-no-boot2");
        return -5;
    }

    p = strchr(p, '=');
    if (p == NULL)
        return -6;

    p++;
    while (*p == ' ' || *p == '\t')
        p++;

    /* Strip the device part, keep the name */
    q = strchr(p, '\\');
    if (q != NULL)
        p = q + 1;
    else if ((q = strchr(p, ':')) != NULL)
        p = q + 1;

    /* Cut at the version, the end of line or trailing blanks */
    for (len = 0; p[len] != '\0'; len++) {
        if (p[len] == ';' || p[len] == '\r' || p[len] == '\n' ||
            p[len] == ' ' || p[len] == '\t')
            break;
    }

    if (len <= 0 || len >= max)
        return -7;

    memcpy(out, p, len);
    out[len] = '\0';

    LOG("RA: disc boot file %s\n", out);
    step("3-boot-file-from-disc");

    return 0;
}

/* RA: the disc in the tray. In the menu the IOP still runs the
   console's own CDVDMAN, so this reads the real drive; the same walk,
   the same hash, and none of the image-file trouble. */
int raHashDisc(const char *startup, char *out33)
{
    int fd;

    out33[0] = '\0';
    step("1-reading-disc");

    fd = disc_open(startup);
    if (fd >= 0) {
        int ret = hash_stream(fd, startup, out33);
        close(fd);

        if (ret == 0)
            return 0;

        step_num("4-file-read-broke-off", 0, 0, ret);
    } else {
        step("4-cannot-open-exec-on-disc");
    }

    /* Fallback: walk the disc ourselves. Known to point at unreadable
       extents on some discs, but costs nothing to try. */
    return hash_boot_exec(&g_disc, startup, out33);
}

/* RA: BOOT2 out of the disc's own SYSTEM.CNF, e.g. "SLUS_210.65".
   OPL's ps2cnf.c wants a path it can open; here there is no file
   system, only sectors, so the two lines of parsing live here. */
int raDiscBootFile(char *out, int max)
{
    unsigned int root_lba, root_size, cnf_lba, cnf_size;
    char cnf[1024 + 1];
    int fd, got;

    out[0] = '\0';

    /* The console's own driver first. */
    fd = disc_open("SYSTEM.CNF");
    if (fd >= 0) {
        got = read(fd, cnf, sizeof(cnf) - 1);
        close(fd);

        if (got > 0) {
            cnf[got] = '\0';
            step_num("2-system-cnf-via-file", (unsigned int)got, 0, 0);

            if (parse_boot2(cnf, out, max) == 0)
                return 0;

            return -5;
        }

        step_num("2-system-cnf-empty", 0, 0, got);
    } else {
        step("2-cannot-open-system-cnf");
    }

    /* Fallback: walk ISO9660 off the raw sectors. */
    if (read_root(&g_disc, &root_lba, &root_size) != 0)
        return -1;

    if (find_entry(&g_disc, root_lba, root_size, "SYSTEM.CNF", &cnf_lba, &cnf_size) != 0) {
        step("2-no-system-cnf");
        return -2;
    }

    if (cnf_size == 0)
        return -3;

    if (cnf_size > sizeof(cnf) - 1)
        cnf_size = sizeof(cnf) - 1;

    step_num("2-system-cnf-found", cnf_lba, cnf_size, 0);

    got = read_at(&g_disc, (long long)cnf_lba * ISO_SECTOR, g_chunk, (int)cnf_size);
    if (got <= 0) {
        step("2-system-cnf-unreadable");
        return -4;
    }

    memcpy(cnf, g_chunk, cnf_size);
    cnf[cnf_size] = '\0';

    return parse_boot2(cnf, out, max);
}

int raHashIsoDirect(const char *isopath, const char *startup, char *out33)
{
    int ret, fd;

    out33[0] = '\0';

    step("1-opening-image");
    fd = open(isopath, O_RDONLY);
    if (fd < 0) {
        /* open() always answers -1: ps2sdk's __transform_errno puts the
           IOP code in errno. On a share that code is the whole story --
           EBUSY is smbman saying an earlier run still holds the image. */
        int err = errno;
        char line[48];

        snprintf(line, sizeof(line), "1-open-failed errno=%d", err);
        step(line);
        return err == EBUSY ? -6 : -1;
    }

    {
        struct ra_src src = {fd, RA_SRC_ISO};

        ret = hash_boot_exec(&src, startup, out33);
    }
    close(fd);

    return ret;
}

/* ------------------------------------------------------------------ */
/* PS1 through POPS (rc_hash_psx in rcheevos)                         */

/* path under the root, parts split by '\', e.g. "DATA\MAIN.EXE" */
static int find_path(const struct ra_src *src, const char *path, unsigned int *out_lba, unsigned int *out_size)
{
    unsigned int lba, size;
    char part[64];

    if (read_root(src, &lba, &size) != 0)
        return -1;

    while (*path == '\\')
        path++;

    while (*path != '\0') {
        int n = 0;

        while (path[n] != '\0' && path[n] != '\\')
            n++;
        if (n >= (int)sizeof(part))
            return -2;

        memcpy(part, path, n);
        part[n] = '\0';

        if (find_entry(src, lba, size, part, &lba, &size) != 0)
            return -2;

        path += n;
        while (*path == '\\')
            path++;
    }

    *out_lba = lba;
    *out_size = size;
    return 0;
}

/* "BOOT = cdrom:\SLUS_012.15;1" -> "SLUS_012.15". As in rcheevos, only a
   line that starts with BOOT counts, and BOOT2 does not. */
static int parse_boot_psx(const char *cnf, char *out, int max)
{
    const char *p = cnf;

    while (*p != '\0') {
        if (strncmp(p, "BOOT", 4) == 0) {
            const char *q = p + 4;

            while (*q == ' ' || *q == '\t')
                q++;

            if (*q == '=') {
                int len = 0;

                q++;
                while (*q == ' ' || *q == '\t')
                    q++;
                if (strncmp(q, "cdrom:", 6) == 0)
                    q += 6;
                while (*q == '\\')
                    q++;

                while (q[len] != '\0' && q[len] != ';' && q[len] != ' ' &&
                       q[len] != '\t' && q[len] != '\r' && q[len] != '\n')
                    len++;

                if (len <= 0 || len >= max)
                    return -7;

                memcpy(out, q, len);
                out[len] = '\0';
                return 0;
            }
        }

        while (*p != '\0' && *p != '\n')
            p++;
        if (*p == '\n')
            p++;
    }

    return -5;
}

static int psx_boot_name(const struct ra_src *src, char *boot, int boot_max)
{
    char cnf[ISO_SECTOR];
    unsigned int lba, size;
    int got;

    boot[0] = '\0';

    if (find_path(src, "SYSTEM.CNF", &lba, &size) != 0 || size == 0)
        return -2;
    if (size > sizeof(cnf) - 1)
        size = sizeof(cnf) - 1;

    got = read_at(src, (long long)lba * ISO_SECTOR, cnf, (int)size);
    if (got <= 0)
        return -4;
    cnf[got] = '\0';

    return parse_boot_psx(cnf, boot, boot_max);
}

static int hash_psx(const struct ra_src *src, char *boot, int boot_max, char *out33)
{
    unsigned char head[32];
    unsigned int lba, size, left;
    md5_state_t md5;
    md5_byte_t digest[16];
    long long off;

    if (psx_boot_name(src, boot, boot_max) != 0 || find_path(src, boot, &lba, &size) != 0) {
        /* the BIOS falls back to PSX.EXE, and so does rcheevos */
        if (boot_max < (int)sizeof("PSX.EXE") || find_path(src, "PSX.EXE", &lba, &size) != 0) {
            step("3-psx-no-exe");
            return -3;
        }
        strcpy(boot, "PSX.EXE");
    }
    step("3-psx-exe-found");

    /* the size in the PS-X EXE header leaves out the 2048-byte header */
    off = (long long)lba * ISO_SECTOR;
    if (read_at(src, off, head, sizeof(head)) != sizeof(head))
        return -5;
    if (memcmp(head, "PS-X EX", 7) == 0)
        size = le32(&head[28]) + ISO_SECTOR;

    if (size == 0 || size > RA_HASH_MAX_EXEC) {
        step("3-odd-exe-size");
        return -4;
    }

    md5_init(&md5);
    md5_append(&md5, (const md5_byte_t *)boot, (int)strlen(boot));
    crc_start();

    left = size;
    while (left > 0) {
        int want = left > RA_HASH_CHUNK ? RA_HASH_CHUNK : (int)left;
        int got = read_at(src, off, g_chunk, want);

        if (got <= 0) {
            step("4-read-broke-off");
            return -5;
        }

        md5_append(&md5, (const md5_byte_t *)g_chunk, got);
        off += got;
        left -= (unsigned int)got;
    }

    md5_finish(&md5, digest);
    md5_hex(digest, out33);

    step("5-psx-hashed");
    LOG("RA: psx hash %s = %s (%u bytes)\n", boot, out33, size);

    return 0;
}

int raVcdBootName(const char *vcdpath, char *boot, int boot_max)
{
    struct ra_src src = {open(vcdpath, O_RDONLY), RA_SRC_VCD};
    int ret;

    boot[0] = '\0';
    if (src.fd < 0)
        return -1;

    ret = psx_boot_name(&src, boot, boot_max);
    close(src.fd);

    return ret;
}

int raHashVcd(const char *vcdpath, char *boot, int boot_max, char *out33)
{
    struct ra_src src = {-1, RA_SRC_VCD};
    int ret;

    out33[0] = '\0';
    boot[0] = '\0';

    step("1-opening-vcd");
    src.fd = open(vcdpath, O_RDONLY);
    if (src.fd < 0) {
        step("1-open-failed");
        return -1;
    }

    ret = hash_psx(&src, boot, boot_max, out33);
    close(src.fd);

    return ret;
}
