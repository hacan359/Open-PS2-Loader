/* Gets sectors of a disc image the PC holds open, for the in-game cdvdman.
 * Adapted from Neutrino, iop/udpfs/src/udpfs_fhi.c: the handle is a call argument, the
 * export library is "udpfsfhi", and a thread finds the server again when the session is down. */

#include <errno.h>
#include <stdint.h>
#include <thbase.h>
#include <thsemap.h>
#include <loadcore.h>

#include "main.h"
#include "udpfs_core.h"

/* One request at a time; the search for the server takes the same lock. */
static int g_sema = -1;
static int g_tid = -1;

/* [5] 1 while the session to the server is up. */
int udpfs_fhi_connected(void)
{
    return udpfs_core_is_connected();
}

/* [4] Gets count 512-byte sectors of handle from sector. Returns count, or a negative errno. */
int udpfs_fhi_read(int32_t handle, void *buffer, uint32_t sector, uint32_t count)
{
    int ret;

    if (handle < 0)
        return -EBADF;
    if (count == 0)
        return 0;

    WaitSema(g_sema);
    ret = udpfs_core_is_connected() ? udpfs_core_bread(handle, (uint64_t)sector, buffer, count, 512) : -EIO;
    SignalSema(g_sema);

    if (ret < 0)
        M_DEBUG("udpfs_fhi: read handle=%d sector=%u count=%u failed: %d\n", (int)handle, (unsigned int)sector, (unsigned int)count, ret);
    return ret;
}

/* Finds the server when the session is down; takes up to five seconds without an answer. */
static void udpfs_fhi_try_connect(void)
{
    WaitSema(g_sema);
    if (!udpfs_core_is_connected())
        udpfs_core_init();
    SignalSema(g_sema);
}

static int udpfs_fhi_watchdog(void *arg)
{
    (void)arg;
    while (1) {
        if (!udpfs_core_is_connected())
            udpfs_fhi_try_connect();
        DelayThread(1000 * 1000); // 1s
    }
    return 0;
}

int udpfs_fhi_init(void)
{
    iop_sema_t sema_info;
    iop_thread_t thinfo;

    sema_info.attr = 0;
    sema_info.option = 0;
    sema_info.initial = 1;
    sema_info.max = 1;
    g_sema = CreateSema(&sema_info);
    if (g_sema < 0)
        return -1;

    thinfo.attr = TH_C;
    thinfo.option = 0;
    thinfo.thread = (void *)udpfs_fhi_watchdog;
    thinfo.stacksize = 0x1000;
    thinfo.priority = 0x20;
    g_tid = CreateThread(&thinfo);
    if (g_tid < 0) {
        DeleteSema(g_sema);
        g_sema = -1;
        return -1;
    }
    return 0;
}

/* Frees what udpfs_fhi_init made, for a module that does not stay resident. */
void udpfs_fhi_cleanup(void)
{
    if (g_tid >= 0) {
        DeleteThread(g_tid);
        g_tid = -1;
    }
    if (g_sema >= 0) {
        DeleteSema(g_sema);
        g_sema = -1;
    }
}

/* One search for the server during the module's start, then the thread. */
void udpfs_fhi_start(void)
{
    M_DEBUG("UDPFS FHI over UDPRDMA (lazy connect)\n");
    udpfs_fhi_try_connect();
    StartThread(g_tid, NULL);
}
