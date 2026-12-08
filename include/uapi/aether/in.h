#ifndef _UAPI_AETHER_IN_H
#define _UAPI_AETHER_IN_H

#include <stdint.h>

/// \file include/uapi/aether/in.h
///
/// \brief IPv4 protocol numbers and socket address layout crossing the syscall
/// boundary.

#define IPPROTO_TCP 6
#define IPPROTO_UDP 17

struct sockaddr_in {
    uint16_t sin_family;  /* AF_INET */
    uint16_t sin_port;    /* big-endian port */
    uint32_t sin_addr;    /* big-endian IPv4 address */
    uint8_t  sin_zero[8];
};

_Static_assert(sizeof(struct sockaddr_in) == 16, "struct sockaddr_in ABI size");

#endif
