#ifndef KERNEL_NET_NET_H
#define KERNEL_NET_NET_H

#include <stdbool.h>
#include <stdint.h>

/// \brief Initialise networking: discover NIC, run DHCP, start polling thread.
/// Returns true if a NIC was found (DHCP success optional).
///
/// \return true if a NIC was found (DHCP success optional).
bool net_init(void);

/// \brief Process one incoming frame (called from the polling thread).
///
/// \return No value.
void net_poll(void);

#endif
