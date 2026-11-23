#ifndef KERNEL_NET_SOCKET_H
#define KERNEL_NET_SOCKET_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/vfs.h"

#define MAX_SOCKETS 8

/* Allocate a socket as an open file description (one reference for the
   caller), or NULL when the socket table is full. */
vfs_file_t *sock_file_create(void);

/* Which socket slot a socket description wraps, and whether a description is
   a socket at all (connect() only accepts these). */
bool sock_file_is(vfs_file_t *f);
int  sock_file_idx(vfs_file_t *f);

/* Initiate a TCP connection. Returns 0 on success, -1 on failure. */
int  sock_connect(int idx, uint32_t ip, uint16_t port);

/* True if the socket has a live TCP connection. */
bool sock_is_connected(int idx);

#endif
