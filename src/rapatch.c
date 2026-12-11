/*
  RA: the "Game patches" item of the game menu. Asks the PC which kinds
  of patch it has for a game, shows them as switches and sends the
  choice back with the request for the watch list.
*/

#include <stdio.h>
#include <string.h>

#include "include/opl.h"
#include "include/ioman.h"
#include "include/gui.h"
#include "include/dia.h"
#include "include/dialogs.h"
#include "include/lang.h"
#include "include/rawatch.h"
#include "include/ranet.h"
#include "include/supportbase.h"
#include "include/rapatch.h"

#define RAP_ROWS     10
#define RAP_FIRST_ID 100

static struct
{
    char path[64];
    char startup[16];
    char hash[33];
    unsigned int crc;
    unsigned int on;
    int count;
    struct ra_patch_kind kinds[RAP_ROWS];
} g_offer;

/* Set by the I/O thread when g_offer is complete, cleared by the menu
   thread before it reads it. */
static volatile int g_offer_ready = 0;
static volatile int g_apply_busy = 0;

/* Title, splitter, four items per row, splitter, OK, break, terminator. */
static struct UIItem g_dialog[RAP_ROWS * 4 + 6];

unsigned int raPatchesStored(const char *path, const char *startup)
{
    int n = LoadWatchList(path, startup);

    if (n < 0 && strncmp(path, "smb0:", 5) != 0)
        n = LoadWatchList("smb0:", startup);

    return n > 0 ? GetPatchKinds() : 0;
}

void raPatchesOffer(const char *path, const char *startup, const char *hash, unsigned int crc)
{
    int n;

    if (g_offer_ready || g_apply_busy) {
        guiShowRANotice("The patch list is already open", NULL);
        return;
    }

    snprintf(g_offer.path, sizeof(g_offer.path), "%s", path);
    snprintf(g_offer.startup, sizeof(g_offer.startup), "%s", startup);
    snprintf(g_offer.hash, sizeof(g_offer.hash), "%s", hash);
    g_offer.crc = crc;
    g_offer.on = raPatchesStored(path, startup);

    n = raAskPatchKinds(startup, crc, g_offer.kinds, RAP_ROWS);
    if (n == -4) {
        guiShowRANotice("Patches are off in hardcore mode", "Turn hardcore off in the PC client");
        return;
    }
    if (n < 0) {
        char code[24];

        snprintf(code, sizeof(code), "Error %d", -n);
        guiShowRANotice(n == -3 ? "The PC client is too old for patches" : "The PC client did not answer", code);
        return;
    }
    if (n == 0) {
        guiShowRANotice("No patches for this game", startup);
        return;
    }

    g_offer.count = n;
    g_offer_ready = 1;
}

static void raPatchesApplyWorker(void)
{
    char info[96], info2[96];
    int q;

    q = raAskPC(g_offer.hash, g_offer.startup, g_offer.crc, g_offer.on, g_offer.path,
                info, sizeof(info), info2, sizeof(info2));
    raShowAskResult(q, "image", info, info2, g_offer.hash);
    g_apply_busy = 0;
}

static void item(struct UIItem *it, UIItemType type, int id, int width, const char *text)
{
    memset(it, 0, sizeof(*it));
    it->type = type;
    it->id = id;
    it->enabled = 1;
    it->visible = 1;
    it->hintId = -1;
    it->fixedWidth = width;
    if (type == UI_LABEL) {
        it->label.text = text;
        it->label.stringId = -1;
    } else if (type == UI_OK) {
        it->label.stringId = _STR_OK;
    }
}

void raPatchesPoll(void)
{
    struct UIItem *it = g_dialog;
    unsigned int on = 0;
    int i;

    if (!g_offer_ready)
        return;

    item(it++, UI_LABEL, 0, 0, "Available patches");
    item(it++, UI_SPLITTER, 0, 0, NULL);
    for (i = 0; i < g_offer.count; i++) {
        item(it++, UI_LABEL, 0, -60, g_offer.kinds[i].name);
        item(it++, UI_SPACER, 0, 0, NULL);
        item(it, UI_BOOL, RAP_FIRST_ID + i, 0, NULL);
        it->intvalue.current = (g_offer.on >> g_offer.kinds[i].bit) & 1;
        it++;
        item(it++, UI_BREAK, 0, 0, NULL);
    }
    item(it++, UI_SPLITTER, 0, 0, NULL);
    item(it++, UI_OK, 0, 0, NULL);
    item(it++, UI_BREAK, 0, 0, NULL);
    item(it, UI_TERMINATOR, 0, 0, NULL);

    if (diaExecuteDialog(g_dialog, -1, 1, NULL) != UIID_BTN_OK) {
        g_offer_ready = 0;
        return;
    }

    for (i = 0; i < g_offer.count; i++) {
        int value = 0;

        diaGetInt(g_dialog, RAP_FIRST_ID + i, &value);
        if (value)
            on |= 1u << g_offer.kinds[i].bit;
    }

    g_offer.on = on;
    g_apply_busy = 1;
    g_offer_ready = 0;
    guiShowRANotice("Getting the patches from the PC...", NULL);
    ioPutRequest(IO_CUSTOM_SIMPLEACTION, &raPatchesApplyWorker);
}
