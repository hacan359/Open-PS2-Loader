/* RA: starts a game the PC client holds open on its UDPFS server. The
   menu takes "RAL1", fetches the watch list by the hash, answers "RAL2"
   and boots the game with the UDPFS cdvdman. */

#include <stdio.h>
#include <string.h>

#include "include/opl.h"
#include "include/ioman.h"
#include "include/iosupport.h"
#include "include/system.h"
#include "include/supportbase.h"
#include "include/extern_irx.h"
#include "include/rawatch.h"
#include "include/ranet.h"
#include "modules/iopcore/common/cdvd_config.h"

#include "include/gui.h"
#include "include/pclaunch.h"

/* Where a watch list from the network is kept, as for a disc. */
#define PC_WL_PATH "mass0:"

struct pc_launch
{
    int handle;
    unsigned int sectors;
    unsigned int layer1;
    int dvd;
    char startup[GAME_STARTUP_MAX + 1];
    char hash[33];
};

/* "RAL1 <handle> <sectors> <layer1> <cd|dvd> <boot file> <hash|->". The
   client pads the datagram with spaces. Returns 1 when every field is
   there. */
static int pcParse(const char *line, struct pc_launch *l)
{
    char media[8], hash[40];

    memset(l, 0, sizeof(*l));
    if (sscanf(line, "RAL1 %d %u %u %7s %15s %39s", &l->handle, &l->sectors, &l->layer1, media, l->startup, hash) != 6)
        return 0;
    if (l->handle <= 0 || l->startup[0] == '\0')
        return 0;
    l->dvd = strcmp(media, "dvd") == 0;
    if (strlen(hash) == 32)
        snprintf(l->hash, sizeof(l->hash), "%s", hash);
    return 1;
}

static void pcAnswer(const char *startup, const char *outcome)
{
    char reply[96];

    snprintf(reply, sizeof(reply), "RAL2 %s %s", startup, outcome);
    raPcLaunchReply(reply);
}

static void pcLaunch(const struct pc_launch *l)
{
    base_game_info_t game;
    config_set_t *configSet;
    struct cdvdman_settings_udpfs *settings;
    void *irx = &udpfs_cdvdman_irx;
    int irx_size = size_udpfs_cdvdman_irx;
    int index, compatmask, q;
    char info[96], info2[96];

    memset(&game, 0, sizeof(game));
    snprintf(game.startup, sizeof(game.startup), "%s", l->startup);
    snprintf(game.name, sizeof(game.name), "%s", l->startup);
    game.parts = 1;
    game.media = l->dvd ? SCECdPS2DVD : SCECdPS2CD;
    game.sizeMB = l->sectors / 512;

    LOG("RA: launch from the PC: %s, handle %d, %u sectors, layer 1 at %u\n", l->startup, l->handle, l->sectors, l->layer1);
    guiShowRANotice("Starting a game from the PC", l->startup);

    /* The watch list, by the hash the client sent. A game the client
       has no set for still starts, without achievements. */
    ClearWatchList();
    if (l->hash[0] != '\0') {
        q = raAskPC(l->hash, l->startup, 0, 0, PC_WL_PATH, info, sizeof(info), info2, sizeof(info2));
        LOG("RA: watch list for the PC launch: %d\n", q);
        (void)q;
    }

    configSet = configAlloc(0, NULL, NULL);
    compatmask = sbPrepare(&game, configSet, irx_size, irx, &index);
    if (compatmask < 0) {
        configFree(configSet);
        pcAnswer(l->startup, "NO no-patch-zone");
        guiShowRANotice("The game could not start", "Error 21");
        return;
    }
    settings = (struct cdvdman_settings_udpfs *)((u8 *)irx + index);
    settings->common.layer1_start = l->layer1;
    settings->common.zso_cache = 0;
    settings->iso_handle = l->handle;
    /* The UDPFS chain owns the adapter in the game; the game's own
       DEV9 and SMAP are faked. */
    settings->common.fakemodule_flags |= FAKE_MODULE_FLAG_DEV9 | FAKE_MODULE_FLAG_SMAP;

    pcAnswer(l->startup, "OK");
    raNetPadMenuStop();
    configFree(configSet);

    sysLaunchLoaderElf(l->startup, "UDPFS_MODE", irx_size, irx, 0, NULL, 0, compatmask);
}

void raPcLaunchPoll(void)
{
    char line[256];
    struct pc_launch l;

    if (!raPcLaunchTake(line, sizeof(line)))
        return;

    if (!pcParse(line, &l)) {
        raPcLaunchDone();
        LOG("RA: a launch from the PC that does not parse: %s\n", line);
        return;
    }
    /* Does not return when the game boots. */
    pcLaunch(&l);
    raPcLaunchDone();
}
