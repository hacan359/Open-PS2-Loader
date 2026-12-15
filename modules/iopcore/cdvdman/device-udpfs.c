/* A game started from the PC over UDPFS: udpfs_fhi gets 512-byte sectors of
 * the server handle in cdvdman_settings.iso_handle; a disc sector is four.
 * Adapted from RiptOPL. AFL 3.0, as the rest of OPL. */

#include <stdint.h>

#include "internal.h"

#include "device.h"
#include "ioplib_util.h"

extern struct cdvdman_settings_udpfs cdvdman_settings;

/* udpfs_fhi's "udpfsfhi" library: [4] read, [5] connected. */
static int (*fp_udpfs_fhi_read)(int handle, void *buffer, u32 sector, u32 count);
static int (*fp_udpfs_fhi_connected)(void);

static int udpfs_io_sema;
/* 1 once the session to the server was up; requests fail fast before that. */
static int udpfs_dev_ready;

/* How long to wait for the server: at start, and when a request finds the session down. */
#define UDPFS_WAIT_POLLS 300 /* 30 s of 100 ms */

#define OHCI_HcControl          (*(volatile u32 *)0xBF801604)
#define OHCI_HcCommandStatus    (*(volatile u32 *)0xBF801608)
#define OHCI_HcInterruptDisable (*(volatile u32 *)0xBF801614)

/* Stops a USB host controller the menu left running, the way USBD resets it. */
static void udpfs_usb_host_stop(void)
{
    if ((OHCI_HcControl & 0xC0) == 0x80) {
        int i;

        OHCI_HcInterruptDisable = ~0;
        OHCI_HcCommandStatus = 1;
        OHCI_HcControl = 0;
        for (i = 0; (OHCI_HcCommandStatus & 1) && i < 1000; i++)
            ;
    }
}

void DeviceInit(void)
{
    iop_sema_t sema;

    DPRINTF("%s\n", __func__);

    sema.initial = 1;
    sema.max = 1;
    sema.option = 0;
    sema.attr = SA_THPRI;
    udpfs_io_sema = CreateSema(&sema);

    udpfs_usb_host_stop();
}

void DeviceDeinit(void)
{
    DPRINTF("%s\n", __func__);
}

int DeviceReady(void)
{
    return SCECdComplete;
}

static int udpfs_wait_connected(void)
{
    int tries;

    for (tries = 0; tries < UDPFS_WAIT_POLLS; tries++) {
        if (fp_udpfs_fhi_connected())
            return 1;
        DelayThread(100 * 1000);
    }
    return 0;
}

void DeviceFSInit(void)
{
    modinfo_t info;

    DPRINTF("%s\n", __func__);

    if (!getModInfo("udpfsfhi", &info)) {
        udpfs_dev_ready = 0;
        DPRINTF("DeviceFSInit: udpfs_fhi is not loaded\n");
        return;
    }
    fp_udpfs_fhi_read = (void *)info.exports[4];
    fp_udpfs_fhi_connected = (void *)info.exports[5];

    DPRINTF("Waiting for the UDPFS server (handle %d)...\n", (int)cdvdman_settings.iso_handle);
    udpfs_dev_ready = udpfs_wait_connected();
}

void DeviceLock(void)
{
    DPRINTF("%s\n", __func__);
    WaitSema(udpfs_io_sema);
}

void DeviceUnmount(void)
{
    DPRINTF("%s\n", __func__);
}

void DeviceStop(void)
{
    DPRINTF("%s\n", __func__);
}

static u8 bounce[2048] __attribute__((aligned(64)));

/* One attempt at a run of disc sectors, through a bounce buffer when the caller's buffer is not word
 * aligned. */
static int udpfs_read_once(u32 lsn, void *buffer, unsigned int sectors)
{
    u8 *p = buffer;

    if (((u32)buffer & 3) == 0)
        return fp_udpfs_fhi_read(cdvdman_settings.iso_handle, buffer, lsn * 4, sectors * 4) == (int)(sectors * 4);

    while (sectors > 0) {
        if (fp_udpfs_fhi_read(cdvdman_settings.iso_handle, bounce, lsn * 4, 4) != 4)
            return 0;
        memcpy(p, bounce, 2048);
        p += 2048;
        lsn++;
        sectors--;
    }
    return 1;
}

int DeviceReadSectors(u64 lsn, void *buffer, unsigned int sectors)
{
    int rv = SCECdErNO;
    int attempt;

    DPRINTF("%s(%u, 0x%p, %u)\n", __func__, (unsigned int)lsn, buffer, sectors);

    if (fp_udpfs_fhi_read == NULL)
        return SCECdErREAD;

    WaitSema(udpfs_io_sema);
    if (!udpfs_dev_ready) {
        if (!fp_udpfs_fhi_connected()) {
            SignalSema(udpfs_io_sema);
            return SCECdErREAD;
        }
        udpfs_dev_ready = 1;
    }

    /* A dropped session comes back through udpfs_fhi's watchdog; the server kept the handle. */
    for (attempt = 0; attempt < 3; attempt++) {
        if (udpfs_read_once((u32)lsn, buffer, sectors))
            break;
        if (attempt < 2 && !udpfs_wait_connected())
            attempt = 3;
    }
    if (attempt >= 3) {
        DPRINTF("%s: read failed, sector: %u, count: %u\n", __func__, (unsigned int)lsn, sectors);
        rv = SCECdErREAD;
    }
    SignalSema(udpfs_io_sema);

    return rv;
}
