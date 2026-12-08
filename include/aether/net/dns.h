#ifndef _AETHER_NET_DNS_H
#define _AETHER_NET_DNS_H

#include <stdbool.h>
#include <stdint.h>

/// \brief Resolve `hostname` to an IPv4 address (network byte order).
/// Polls the NIC internally.  Returns true and fills `ip_out` on success.
///
/// \param hostname Hostname.
/// \param ip_out Ip out.
/// \return true and fills `ip_out` on success.
bool dns_resolve(const char *hostname, uint32_t *ip_out);

#endif
