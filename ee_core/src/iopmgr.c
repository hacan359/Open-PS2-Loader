/*
  Copyright 2009-2010, Ifcaro, jimmikaelkael & Polo
  Copyright 2006-2008 Polo
  Licenced under Academic Free License version 3.0
  Review OpenUsbLd README & LICENSE files for further details.

  Some parts of the code are taken from HD Project by Polo
*/

#include <iopcontrol.h>

#include "ee_core.h"
#include "iopmgr.h"
#include "modules.h"
#include "modmgr.h"
#include "util.h"
#include "syshook.h"
#include "coreconfig.h"
#include "../../modules/network/common/ra_snap.h"
#include "ra.h"
#include "ra_overlay.h"

extern int _iop_reboot_count;

/* Snapshot buffer in IOP RAM. The EE allocates it so it knows the address
   and can DMA straight into it without touching the SIF command table,
   which the game shares. Zero means the allocation failed. */
unsigned int ra_snap_iop = 0;

/* Set with ra_snap_iop, for ra.c: the slots in the buffer and the bytes
   between them. */
unsigned int ra_snap_slots = 1;
unsigned int ra_snap_stride = 0;

/* Eight hex digits, no sprintf in ee_core. The address travels to the
   module as a load argument string. */
static void ra_hex32(unsigned int v, char *out)
{
    int i;

    for (i = 7; i >= 0; i--) {
        out[i] = "0123456789ABCDEF"[v & 0xF];
        v >>= 4;
    }
    out[8] = '\0';
}

/* 1 after a reset that loaded only our modules, 0 once the game's IOPRP
   image went in. */
static int iop_has_our_modules = 0;

static u32 ra_marks[RA_MARKS];

/* Stores the EE Count register as the time of one start step. */
void ra_mark(int step)
{
    u32 count;

    __asm__ volatile("mfc0 %0, $9"
                     : "=r"(count));
    ra_marks[step] = count;
}

static int imgdrv_offset_ioprpimg = 0;
static int imgdrv_offset_ioprpsiz = 0;

/* Returns 0 with the IOP untouched when its heap has no room for our image
   or for imgdrv. */
static int ResetIopSpecial(const char *args, unsigned int arglen)
{
    USE_LOCAL_EECORE_CONFIG;
    int i;
    void *pIOP_buffer, *IOPRP_img, *imgdrv_irx;
    unsigned int length_rounded, CommandLen, size_IOPRP_img, size_imgdrv_irx;
    char command[RESET_ARG_MAX + 1];

    if (arglen > 0) {
        strncpy(command, args, arglen);
        command[arglen] = '\0'; /* In a normal IOP reset process, the IOP reset command line will be NULL-terminated properly somewhere.
                        Since we're now taking things into our own hands, NULL terminate it here.
                        Some games like SOCOM3 will use a command line that isn't NULL terminated, resulting in things like "cdrom0:\RUN\IRX\DNAS300.IMGG;1" */
        _strcpy(&command[arglen + 1], "host0:");
        CommandLen = arglen + 7;
    } else {
        _strcpy(command, "host0:");
        CommandLen = 6;
    }

    GetOPLModInfo(OPL_MODULE_ID_IOPRP, &IOPRP_img, &size_IOPRP_img);
    GetOPLModInfo(OPL_MODULE_ID_IMGDRV, &imgdrv_irx, &size_imgdrv_irx);

    length_rounded = (size_IOPRP_img + 0xF) & ~0xF;
    pIOP_buffer = SifAllocIopHeap(length_rounded);
    if (pIOP_buffer == NULL)
        return 0;

    CopyToIop(IOPRP_img, length_rounded, pIOP_buffer);

    if (imgdrv_offset_ioprpimg == 0 || imgdrv_offset_ioprpsiz == 0) {
        for (i = 0; i < size_imgdrv_irx; i += 4) {
            if (*(u32 *)((&((unsigned char *)imgdrv_irx)[i])) == 0xDEC1DEC1) {
                imgdrv_offset_ioprpimg = i;
            }
            if (*(u32 *)((&((unsigned char *)imgdrv_irx)[i])) == 0xDEC2DEC2) {
                imgdrv_offset_ioprpsiz = i;
            }
        }
    }

    *(void **)(UNCACHED_SEG(&((unsigned char *)imgdrv_irx)[imgdrv_offset_ioprpimg])) = pIOP_buffer;
    *(u32 *)(UNCACHED_SEG(&((unsigned char *)imgdrv_irx)[imgdrv_offset_ioprpsiz])) = size_IOPRP_img;

    if (LoadMemModule(0, imgdrv_irx, size_imgdrv_irx, 0, NULL) < 1)
        return 0;

    DIntr();
    ee_kmode_enter();
    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_BOOTEND);
    ee_kmode_exit();
    EIntr();

    LoadOPLModule(OPL_MODULE_ID_UDNL, SIF_RPC_M_NOWAIT, CommandLen, command);

    DIntr();
    ee_kmode_enter();
    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_SIFINIT);
    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_CMDINIT);
    Old_SifSetReg(SIF_SYSREG_RPCINIT, 0);
    Old_SifSetReg(SIF_SYSREG_SUBADDR, (int)NULL);
    ee_kmode_exit();
    EIntr();

    LoadFileExit(); // OPL's integrated LOADFILE RPC does not automatically unbind itself after IOP resets.

    _iop_reboot_count++; // increment reboot counter to allow RPC clients to detect unbinding!

    while (!SifIopSync()) {
        ;
    }

    ra_mark(RA_MARK_REBOOTED);

    SifInitRpc(0);
    SifInitIopHeap();
    LoadFileInit();
    sbv_patch_enable_lmb();

    DPRINTF("Loading extra IOP modules...\n");

#ifdef __LOAD_DEBUG_MODULES
#if !defined(TTY_PPC)
    LoadOPLModule(OPL_MODULE_ID_SMSTCPIP, 0, 0, NULL);
    LoadOPLModule(OPL_MODULE_ID_SMAP, 0, g_ipconfig_len, g_ipconfig);
#endif
#ifdef __DECI2_DEBUG
    LoadOPLModule(OPL_MODULE_ID_DRVTIF, 0, 0, NULL);
    LoadOPLModule(OPL_MODULE_ID_TIFINET, 0, 0, NULL);
#elif defined(TTY_UDP)
    LoadOPLModule(OPL_MODULE_ID_UDPTTY, 0, 0, NULL);
    LoadOPLModule(OPL_MODULE_ID_IOPTRAP, 0, 0, NULL);
#elif defined(TTY_PPC)
    LoadOPLModule(OPL_MODULE_ID_PPCTTY, 0, 0, NULL);
    LoadOPLModule(OPL_MODULE_ID_IOPTRAP, 0, 0, NULL);
#endif
#endif

#ifdef PADEMU
#define PADEMU_ARG || config->EnablePadEmuOp == 1
/* The pad emulator reads the gamepad from the network. */
#define RA_NETPAD  (config->EnablePadEmuOp == 2)
#else
#define PADEMU_ARG
#define RA_NETPAD 0
#endif
    if (config->GameMode == BDM_USB_MODE PADEMU_ARG) {
        LoadOPLModule(OPL_MODULE_ID_USBD, 0, 11, "thpri=2,3");
    }

    /* RetroAchievements telemetry needs the network in every mode,
       including games running from USB. ETH mode loads these modules
       in its own branch below; every other mode loads them here. */
#ifndef __LOAD_DEBUG_MODULES
    /* An empty watch list means RetroAchievements knows nothing about
       this game, so there is nothing to read and nothing to send. Load
       none of it: the game gets the IOP it would have got without us. */
    if (config->raWatchCount > 0 || RA_NETPAD) {
        /* RA disc mode: no OPL cdvdman, hence no built-in DEV9; SMAP
           needs it loaded first. */
        if (config->GameMode == DISC_MODE) {
            LoadOPLModule(OPL_MODULE_ID_DEV9, 0, 0, NULL);
            LoadOPLModule(OPL_MODULE_ID_SMSUTILS, 0, 0, NULL);
        }

        if (config->GameMode != ETH_MODE && config->GameMode != UDPFS_MODE) {
            LoadOPLModule(OPL_MODULE_ID_SMSTCPIP, 0, 0, NULL);
            LoadOPLModule(OPL_MODULE_ID_SMAP, 0, g_ipconfig_len, g_ipconfig);
        }
    }
#endif

    switch (config->GameMode) {
        case BDM_USB_MODE:
            LoadOPLModule(OPL_MODULE_ID_USBMASSBD, 0, 0, NULL);
            break;
        case ETH_MODE:
#ifndef __LOAD_DEBUG_MODULES
            LoadOPLModule(OPL_MODULE_ID_SMSTCPIP, 0, 0, NULL);
            LoadOPLModule(OPL_MODULE_ID_SMAP, 0, g_ipconfig_len, g_ipconfig);
#endif
            LoadOPLModule(OPL_MODULE_ID_SMBINIT, 0, 0, NULL);
            break;
        case HDD_MODE:
            break;
        case BDM_ILK_MODE:
            LoadOPLModule(OPL_MODULE_ID_ILINK, 0, 0, NULL);
            LoadOPLModule(OPL_MODULE_ID_ILINKBD, 0, 0, NULL);
            break;
        case BDM_M4S_MODE:
            // mx4sio_bd imports sio2man; without it the driver cannot link.
            if (LoadOPLModule(OPL_MODULE_ID_SIO2MAN, 0, 0, NULL) > 0)
                LoadOPLModule(OPL_MODULE_ID_MX4SIOBD, 0, 0, NULL);
            break;
        case BDM_HDD_MODE:
            break;
        case DISC_MODE:
            /* RA: nothing to load. The disc is served by the console's
               own CDVDMAN, which the IOPRP left in place. */
            break;
        case MMCE_MODE:
            LoadOPLModule(OPL_MODULE_ID_MMCEDRV, 0, 0, NULL);
            break;
        case UDPFS_MODE: {
            /* The network driver, the UDP stack with the console's own
               address, and the reader. Each needs the one before it;
               dev9 comes from cdvdman. */
            char ipArg[3 + sizeof(config->g_ps2_ip)];

            _strcpy(ipArg, "ip=");
            _strcpy(&ipArg[3], config->g_ps2_ip);
            if (LoadOPLModule(OPL_MODULE_ID_UDPFS_SMAP, 0, 0, NULL) > 0 &&
                LoadOPLModule(OPL_MODULE_ID_UDPFS_MINISTACK, 0, strlen(ipArg) + 1, ipArg) > 0)
                LoadOPLModule(OPL_MODULE_ID_UDPFS_FHI, 0, 0, NULL);
            break;
        }
    };

    /* RetroAchievements telemetry module, loaded last because it imports
       SMAPSendPacket from the SMAP driver. The snapshot buffer is
       allocated in the IOP heap here, while the heap is up and the game
       has not started, and its address is passed as a load argument.
       RA_SNAP_TOTAL covers the header plus the values of the largest
       supported watch list. Skipped with no watch list, as above. */
    if (config->raWatchCount > 0 || RA_NETPAD) {
        /* Without a watch list raudp gets no buffer and only serves the
           gamepad. With one it gets up to RA_SNAP_SLOTS slots sized for this
           game's snapshot, fewer when the heap is short. */
        void *snap = NULL;

        if (config->raWatchCount > 0) {
            unsigned int bound = (unsigned int)config->raSnapBytes;
            if (config->raNodeCount > 0 && config->raNodeCount <= RA_NODE_MAX)
                bound += (unsigned int)config->raNodeCount * RA_NODE_PAIR_BYTES;
            if (bound > RA_SNAP_MAX_BYTES)
                bound = RA_SNAP_MAX_BYTES;
            ra_snap_stride = RA_SNAP_TOTAL_FOR(bound);
            for (ra_snap_slots = RA_SNAP_SLOTS; ra_snap_slots > 1; ra_snap_slots--) {
                if (ra_snap_slots > 2 && ra_snap_stride * ra_snap_slots > RA_SNAP_SLOTS_BYTES)
                    continue;
                if ((snap = SifAllocIopHeap(ra_snap_stride * ra_snap_slots)) != NULL)
                    break;
            }
            if (snap == NULL) {
                ra_snap_slots = 1;
                ra_snap_stride = RA_SNAP_TOTAL;
                snap = SifAllocIopHeap(RA_SNAP_TOTAL);
            }
        }

        if (snap != NULL || config->raWatchCount <= 0) {
            /* argv[1] laid out by the RA_ARG_* offsets in ra_snap.h,
               then SMAP's ipconfig strings. raudp finds the PC
               itself. */
            char args[RA_ARG_MAX + 1 + IPCONFIG_MAX_LEN];
            int k, n;

            ra_mark(RA_MARK_MODULES);

            ra_snap_iop = (unsigned int)snap;
            ra_hex32(ra_snap_iop, &args[RA_ARG_SNAP]);
            args[RA_ARG_EVENT - 1] = ',';
            ra_hex32((unsigned int)RA_OverlayEventBuffer(), &args[RA_ARG_EVENT]);

            /* Both roads to the PC take what the game needs when it runs
               from a share: the raw one frees SMAP receive descriptors
               the disc stream arrives in, the lwIP one queues on the
               mailbox the SMB client waits on. A game from a share loads
               for ever with either. Sending is unaffected and stays on. */
            args[RA_ARG_RX - 1] = ',';
            args[RA_ARG_RX] = config->GameMode == ETH_MODE ? '0' : '1';

            args[RA_ARG_PC - 1] = ',';
            ra_hex32(config->raPcIp, &args[RA_ARG_PC]);

            args[RA_ARG_HASH - 1] = ',';
            for (n = 0; n < RA_HASH_LEN; n++)
                args[RA_ARG_HASH + n] = config->raHash[0] != '\0' ? config->raHash[n] : '0';

            args[RA_ARG_MODS - 1] = ',';
            args[RA_ARG_MODS] = "0123456789abcdef"[(config->raMods >> 4) & 15];
            args[RA_ARG_MODS + 1] = "0123456789abcdef"[config->raMods & 15];
            args[RA_ARG_PROOF - 1] = ',';
            for (n = 0; n < RA_HASH_LEN; n++)
                args[RA_ARG_PROOF + n] = config->raProof[0] != '\0' ? config->raProof[n] : '0';

            args[RA_ARG_MARKS - 1] = ',';
            for (n = 0; n < RA_MARKS; n++)
                ra_hex32(ra_marks[n], &args[RA_ARG_MARKS + n * 8]);
            args[RA_ARG_ID - 1] = ',';
            for (n = 0; n < RA_ARG_ID_MAX && config->GameID[n] != '\0'; n++)
                args[RA_ARG_ID + n] = config->GameID[n];
            args[RA_ARG_ID + n] = '\0';
            n = RA_ARG_ID + n + 1;

            for (k = 0; k < g_ipconfig_len && k < IPCONFIG_MAX_LEN; k++)
                args[n + k] = g_ipconfig[k];

            LoadOPLModule(OPL_MODULE_ID_RAUDP, 0, n + k, args);
        } else {
            ra_snap_iop = 0;
            LoadOPLModule(OPL_MODULE_ID_RAUDP, 0, 0, NULL);
        }
    }

    return 1;
}

/*----------------------------------------------------------------*/
/* Reset IOP to include our modules.                              */
/*----------------------------------------------------------------*/
int New_Reset_Iop(const char *arg, int arglen)
{
    USE_LOCAL_EECORE_CONFIG;
    int done = 0;

    DPRINTF("New_Reset_Iop start!\n");
    if (EnableDebug)
        DBGCOL(0xFF00FF, IOPMGR, "New_Reset_Iop()");

    SifInitRpc(0);

    iop_reboot_count++;

    /* RetroAchievements: the snapshot buffer lives in IOP RAM and dies
       with the reboot. Stop the per-frame DMA until LoadModules() has
       allocated a new one, otherwise it would write over whatever the
       rebooted IOP puts at the old address. */
    ra_snap_iop = 0;

    /* The short way keeps the IOP as it is: the menu's for an ELF load,
       the ELF load's for a game's reset. It needs room in the IOP heap. */
    if (arglen <= 0 || iop_has_our_modules) {
        SifInitIopHeap();
        LoadFileInit();
        done = arglen > 0 ? ResetIopSpecial(&arg[10], arglen - 10) : ResetIopSpecial(NULL, 0);
        if (!done)
            LoadFileExit();
    }

    /* The full way: a reboot to the base state, our modules, then the
       game's IOPRP image when there is one. */
    if (!done) {
        while (!Reset_Iop("", 0)) {
            ;
        }
        while (!SifIopSync()) {
            ;
        }

        SifInitRpc(0);
        SifInitIopHeap();
        LoadFileInit();
        sbv_patch_enable_lmb();

        ResetIopSpecial(NULL, 0);
        if (arglen > 0)
            ResetIopSpecial(&arg[10], arglen - 10);
    }
    if (EnableDebug)
        DBGCOL(0x00FFFF, IOPMGR, "ResetIopSpecial finished!");
    iop_has_our_modules = arglen <= 0;

    if (iop_reboot_count >= 2) {
#ifdef PADEMU
        config->PadEmuSettings |= (LoadOPLModule(OPL_MODULE_ID_MCEMU, 0, 0, NULL) > 0) << 24;
#else
        LoadOPLModule(OPL_MODULE_ID_MCEMU, 0, 0, NULL);
#endif
    }

#ifdef PADEMU
    if (iop_reboot_count >= 2 && config->EnablePadEmuOp) {
        char args_for_pademu[8];
        memcpy(args_for_pademu, &config->PadEmuSettings, 4);
        memcpy(args_for_pademu + 4, &config->PadMacroSettings, 4);
        LoadOPLModule(OPL_MODULE_ID_PADEMU, 0, sizeof(args_for_pademu), args_for_pademu);
    }
#endif

    DPRINTF("Exiting services...\n");
    SifExitIopHeap();
    LoadFileExit();
    SifExitRpc();

    DPRINTF("New_Reset_Iop complete!\n");
    // we have 4 SifSetReg calls to skip in ELF's SifResetIop, not when we use it ourselves
    if (set_reg_disabled)
        set_reg_hook = 4;

    if (EnableDebug)
        BGCOLND(0x000000);

    return 1;
}

/*----------------------------------------------------------------------------------------*/
/* Reset IOP. This function replaces SifIopReset from the PS2SDK                          */
/*----------------------------------------------------------------------------------------*/
int Reset_Iop(const char *arg, int mode)
{
    static SifCmdResetData_t reset_pkt __attribute__((aligned(64)));
    struct t_SifDmaTransfer dmat;
    int arglen;

    _iop_reboot_count++; // increment reboot counter to allow RPC clients to detect unbinding!

    /*    SifStopDma();        For the sake of IGR (Which uses this function), don't disable SIF0 (IOP -> EE)
                because some games will be still spamming DMA transfers across SIF0 when IGR is invoked.
                SCE documents that DMA transfers should be stopped before IOP resets, but has neglected
                to explain the effects of not doing so.
                So far, it seems like the SIF (at least SIF0) will stop functioning properly.

                2 commits before this one, OPL appears to have worked around this problem by preventing
                the SIF BOOTEND flag from being set,
                which allowed SifInitCmd() to run ASAP (Even before the IOP finishes rebooting.
                That caused SifSetDChain() to be run ASAP, which re-enables SIF0.
                I don't find that a good workaround because it may result in a timing problem.    */

    for (arglen = 0; arg[arglen] != '\0'; arglen++)
        reset_pkt.arg[arglen] = arg[arglen];

    reset_pkt.header.psize = sizeof reset_pkt; // dsize is not initialized (and not processed, even on the IOP).
    reset_pkt.header.cid = SIF_CMD_RESET_CMD;
    reset_pkt.arglen = arglen;
    reset_pkt.mode = mode;

    dmat.src = &reset_pkt;
    dmat.dest = (void *)SifGetReg(SIF_SYSREG_SUBADDR);
    dmat.size = sizeof(reset_pkt);
    dmat.attr = SIF_DMA_ERT | SIF_DMA_INT_O;
    SifWriteBackDCache(&reset_pkt, sizeof(reset_pkt));

    DIntr();
    ee_kmode_enter();
    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_BOOTEND);

    if (!Old_SifSetDma(&dmat, 1)) {
        ee_kmode_exit();
        EIntr();
        return 0;
    }

    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_SIFINIT);
    Old_SifSetReg(SIF_REG_SMFLAG, SIF_STAT_CMDINIT);
    Old_SifSetReg(SIF_SYSREG_RPCINIT, 0);
    Old_SifSetReg(SIF_SYSREG_SUBADDR, (int)NULL);
    ee_kmode_exit();
    EIntr();

    return 1;
}
