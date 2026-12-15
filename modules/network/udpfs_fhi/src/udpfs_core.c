/*
 * UDPFS block reads over UDPRDMA: the request, the reply header and the data of one read.
 */

#include <errno.h>
#include <string.h>
#include <stdio.h>

#include "udpfs_core.h"
#include "udpfs_packet.h"
#include "udprdma.h"
#include "main.h"

static udprdma_socket_t *g_socket = NULL;

/* Sends a request and receives the RESULT_REPLY header with its data. Returns the bytes read, 0 at
 * the end of the file, or a negative errno. */
static int _recv_with_result(udprdma_socket_t *socket, const void *req, uint32_t req_size, void *buffer, uint32_t size, uint32_t timeout_ms)
{
    udpfs_msg_result_reply_t result __attribute__((aligned(4)));
    int ret;

    udprdma_set_rx_app_header(socket, &result, sizeof(result));
    udprdma_set_rx_buffer(socket, buffer, size);

    ret = udprdma_send(socket, req, req_size);
    if (ret != UDPRDMA_OK) {
        M_DEBUG("udpfs: send failed: %d\n", ret);
        return -EIO;
    }

    ret = udprdma_recv(socket, buffer, size, timeout_ms);
    if (ret < 0) {
        M_DEBUG("udpfs: recv failed: %d\n", ret);
        return -EIO;
    }

    if (result.msg_type != UDPFS_MSG_RESULT_REPLY) {
        M_DEBUG("udpfs: unexpected reply type 0x%02x\n", result.msg_type);
        return -EIO;
    }

    return result.result;
}

int udpfs_core_init(void)
{
    /* The socket is created once and kept: the ministack cannot release a bound port. */
    if (g_socket == NULL) {
        g_socket = udprdma_create(UDPFS_PORT, UDPRDMA_SVC_UDPFS);
        if (g_socket == NULL) {
            M_DEBUG("UDPFS: failed to create socket\n");
            return -1;
        }
    }

    if (udprdma_discover(g_socket, 5000) != UDPRDMA_OK) {
        M_DEBUG("UDPFS: server not found\n");
        return -1;
    }

    M_DEBUG("UDPFS: connected to %d.%d.%d.%d\n",
            (udprdma_get_peer_ip(g_socket) >> 24) & 0xFF,
            (udprdma_get_peer_ip(g_socket) >> 16) & 0xFF,
            (udprdma_get_peer_ip(g_socket) >> 8) & 0xFF,
            (udprdma_get_peer_ip(g_socket) >> 0) & 0xFF);
    return 0;
}

int udpfs_core_is_connected(void)
{
    return udprdma_is_connected(g_socket);
}

int udpfs_core_bread(int32_t handle, uint64_t sector, void *buffer, uint32_t count, uint32_t sector_size)
{
    uint32_t sectors_left = count;

    if (!udprdma_is_connected(g_socket))
        return -EIO;

    if (handle < 0)
        return -EBADF;

    /* One request carries up to UDPFS_MAX_SECTOR_READ sectors. */
    while (sectors_left > 0) {
        udpfs_msg_bread_req_t req;
        uint16_t chunk = sectors_left > UDPFS_MAX_SECTOR_READ ?
                             UDPFS_MAX_SECTOR_READ :
                             (uint16_t)sectors_left;
        int ret;

        req.msg_type = UDPFS_MSG_BREAD_REQ;
        req.reserved = 0;
        req.sector_count = chunk;
        req.handle = handle;
        req.sector_nr_lo = (uint32_t)(sector & 0xFFFFFFFF);
        req.sector_nr_hi = (uint32_t)(sector >> 32);

        ret = _recv_with_result(g_socket, &req, sizeof(req), buffer, chunk * sector_size, 30000);
        if (ret <= 0) {
            M_DEBUG("udpfs: bread failed: %d\n", ret);
            return -EIO;
        }
        /* A read that ends inside the chunk leaves zeros in the rest of it. */
        if ((uint32_t)ret < chunk * sector_size)
            memset((uint8_t *)buffer + ret, 0, chunk * sector_size - ret);

        sectors_left -= chunk;
        sector += chunk;
        buffer = (uint8_t *)buffer + chunk * sector_size;
    }

    return count;
}
