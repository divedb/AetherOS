#ifndef _AETHER_NET_DHCP_H
#define _AETHER_NET_DHCP_H

#include <stdbool.h>
#include <stdint.h>

/// \brief Run the DHCP DISCOVER→OFFER→REQUEST→ACK sequence.
/// Polls the NIC internally.  Returns true if configuration was obtained.
///
/// \return true if configuration was obtained.
bool dhcp_discover(void);

#endif
