#ifndef UDPFS_CORE_H
#define UDPFS_CORE_H

/* UDPFS block reads over UDPRDMA. */

#include <stdint.h>

/* Creates the socket on the first call and finds the server. Returns 0 when connected. */
int udpfs_core_init(void);

/* 1 while the session to the server is up. */
int udpfs_core_is_connected(void);

/* Gets count sectors of sector_size bytes of a server handle. Returns count, or a negative errno. */
int udpfs_core_bread(int32_t handle, uint64_t sector, void *buffer, uint32_t count, uint32_t sector_size);

#endif /* UDPFS_CORE_H */
