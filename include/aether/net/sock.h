#ifndef _AETHER_NET_SOCK_H
#define _AETHER_NET_SOCK_H

#include <stdbool.h>
#include <stdint.h>

#include <aether/fs.h>

#define MAX_SOCKETS 8

/// \brief Allocate a socket as an open file description (one reference for the
/// caller), or NULL when the socket table is full.
///
/// \return Result of type vfs_file_t *.
vfs_file_t *sock_file_create(void);

/// \brief Which socket slot a socket description wraps, and whether a description is
/// a socket at all (connect() only accepts these).
///
/// \param f F.
/// \return Result of type bool.
bool sock_file_is(vfs_file_t *f);
int  sock_file_idx(vfs_file_t *f);

/// \brief Initiate a TCP connection. Returns 0 on success, -1 on failure.
///
/// \param idx Index of the element.
/// \param ip Ip.
/// \param port Port number.
/// \return 0 on success, -1 on failure.
int  sock_connect(int idx, uint32_t ip, uint16_t port);

/// \brief True if the socket has a live TCP connection.
///
/// \param idx Index of the element.
/// \return True if the socket has a live TCP connection.
bool sock_is_connected(int idx);

#endif
