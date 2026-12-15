/*
  RA: the disc in the tray as a game source.

  OPL has four sources -- USB and friends (BDM), a share (ETH), the
  internal drive (HDD) and homebrew (APP) -- and none of them is the
  optical drive: an original disc is what the console boots by itself,
  so OPL never needed to. Our telemetry, though, lives inside OPL's
  launch: ee_core hooks the game that OPL loaded. A disc started from
  the console's own browser has no hook, no raudp and no achievements.

  What makes a disc work is not new code for reading it -- OPL already
  hands the game the path "cdrom0:\<NAME>;1" (see system.c) -- but
  leaving the drive alone. Before a game starts, OPL reboots the IOP
  with an IOPRP image that replaces the console's CDVDMAN with its own,
  image-reading one. Drop that replacement and cdrom0: is the real
  drive again, while everything else -- ee_core, its IOP modules, the
  patches -- stays exactly as it is. ioprp.c builds that second image.

  Checking the disc against RetroAchievements needs no launch at all:
  in the menu the IOP still runs the console's own CDVDMAN, so the
  hasher reads sectors straight off the drive (rahash.c). That is
  cheaper than an image file, which has to be walked around the 2 GB
  offset problem.

  What the disc mode gives up, all of it living inside OPL's own
  cdvdman: in-game reset (the IGR combo), virtual memory cards, and the
  per-image compatibility patches.
*/

#include <stdio.h>
#include <string.h>

#include "include/opl.h"
#include "include/ioman.h"
#include "include/iosupport.h"
#include "include/system.h"
#include "include/supportbase.h"
#include "include/rahash.h"
#include "include/rawatch.h"
#include "include/ranet.h"
#include "include/rapatch.h"

#include <delaythread.h>
#include "include/gui.h"
#include "include/discsupport.h"

/* Where a watch list received over the network is kept, and where the
   launch looks for one. raAskPC and sbLoadWatchList both fall back to
   the share; and a list that arrived during the check is already in
   memory, so a disc needs no writable device at all. */
#define DISC_WL_PATH "mass0:"

/* Disc error codes: one per place a check or a launch can fail. The
   screen shows only the number; the hash log adds the detail value. */
#define DISC_ERR_TRAY_OPEN  1
#define DISC_ERR_NO_DISC    2
#define DISC_ERR_DISC_TYPE  3
#define DISC_ERR_SYSTEM_CNF 4
#define DISC_ERR_HASH       5

/* Polls the disc type every DISC_DETECT_PAUSE_MS while the drive
   reports it is still detecting, for at most DISC_DETECT_MS. */
#define DISC_DETECT_MS       10000
#define DISC_DETECT_PAUSE_MS 50

static int discDetecting(int type)
{
    return type == SCECdDETCT || type == SCECdDETCTCD || type == SCECdDETCTDVDS || type == SCECdDETCTDVDD;
}

/* Returns 0 when the drive holds a PS2 disc, else a disc error code.
   type receives the last disc type the drive reported. */
static int discWaitReady(int *type)
{
    int waited;

    *type = -1;

    if (sceCdStatus() == SCECdErOPENS)
        return DISC_ERR_TRAY_OPEN;

    for (waited = 0; waited < DISC_DETECT_MS; waited += DISC_DETECT_PAUSE_MS) {
        *type = sceCdGetDiskType();
        if (!discDetecting(*type))
            break;
        DelayThread(DISC_DETECT_PAUSE_MS * 1000);
    }

    *type = sceCdGetDiskType();
    if (*type == SCECdNODISC)
        return DISC_ERR_NO_DISC;

    sceCdDiskReady(0);
    *type = sceCdGetDiskType();

    if (*type != SCECdPS2DVD && *type != SCECdPS2CD && *type != SCECdPS2CDDA)
        return DISC_ERR_DISC_TYPE;

    {
        char line[48];

        snprintf(line, sizeof(line), "1-disc-ready type=%d", *type);
        raHashStep(line);
    }

    LOG("RA: disc ready, type %d\n", *type);
    return 0;
}

int discGetStartup(char *out, int max, int *detail)
{
    int ret, value;

    out[0] = '\0';

    ret = discWaitReady(&value);
    if (ret == 0) {
        value = raDiscBootFile(out, max);
        if (value != 0)
            ret = DISC_ERR_SYSTEM_CNF;
    }

    if (detail != NULL)
        *detail = value;
    return ret;
}

/* Shows a disc error as its code and writes the code and detail to the
   hash log. */
static void discShowError(int code, int detail, const char *startup)
{
    char line[48], second[24];

    LOG("RA: disc error %d, detail %d\n", code, detail);

    snprintf(line, sizeof(line), "1-disc-error %d detail=%d", code, detail);
    raHashStep(line);
    snprintf(line, sizeof(line), "error %d, detail %d", code, detail);
    raHashLogAdd("(disc)", startup[0] ? startup : "-", line);

    snprintf(second, sizeof(second), "Error %d", code);
    guiShowRANotice("The disc could not be read", second);
}

/* ------------------------------------------------------------------ */
/* "RA: check disc support"                                            */

/* One check at a time, the same rule the image check follows: the
   worker runs on the I/O thread and talks to the network. */
static volatile int disc_check_busy = 0;

static void discCheckWorker(void)
{
    char startup[16], hash[33], info[96], info2[96];
    int q, code, detail;

    raHashLogOpen(DISC_WL_PATH);
    raHashSetStepLog(&raHashStep);

    code = discGetStartup(startup, sizeof(startup), &detail);
    if (code != 0) {
        discShowError(code, detail, startup);
        goto done;
    }

    detail = raHashDisc(startup, hash);
    if (detail != 0) {
        discShowError(DISC_ERR_HASH, detail, startup);
        goto done;
    }

    raHashLogAdd("(disc)", startup, hash);
    LOG("RA: disc hash %s = %s\n", startup, hash);

    raHashStep("6-asking-pc");
    q = raAskPC(hash, startup, raHashLastCrc(), raPatchesStored(DISC_WL_PATH, startup), DISC_WL_PATH, info, sizeof(info), info2, sizeof(info2));
    raShowAskResult(q, "disc", info, info2, hash);

done:
    raHashSetStepLog(NULL);
    raHashLogClose();
    disc_check_busy = 0;
}

int discCheckSupportDeferred(void)
{
    if (disc_check_busy)
        return 0;

    disc_check_busy = 1;
    ioPutRequest(IO_CUSTOM_SIMPLEACTION, &discCheckWorker);

    return 1;
}

/* ------------------------------------------------------------------ */
/* Launch                                                              */

void discLaunch(void)
{
    char startup[16];
    int code, detail;

    code = discGetStartup(startup, sizeof(startup), &detail);
    if (code != 0) {
        discShowError(code, detail, startup);
        return;
    }

    /* The list is usually already in memory, put there by the check
       over the network; the file is only for a console restarted
       mid-game. */
    sbLoadWatchList(DISC_WL_PATH, startup);

    LOG("RA: launching %s from the disc\n", startup);

    /* No cdvdman and no mcemu: cdvdman_irx == NULL is what tells
       sendIrxKernelRAM to build the IOPRP that leaves the drive alone,
       and to ship a standalone DEV9 for the network stack.

       IGR stays on: the per-frame telemetry hook, RA_OnVblank, is
       called from the VBLANK handler that Install_IGR() sets up, so
       COMPAT_MODE_6 would silence the telemetry along with the IGR
       shutdown RPC. padhook.c skips that RPC in this mode instead; its
       server sits in OPL's cdvdman, which is not loaded. */
    sysLaunchLoaderElf(startup, "DISC_MODE", 0, NULL, 0, NULL, 0, 0);
}
