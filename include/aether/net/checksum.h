#ifndef _AETHER_NET_CHECKSUM_H
#define _AETHER_NET_CHECKSUM_H

#include <stdint.h>

/// \brief Standard one's-complement internet checksum.
/// Returns the checksum in network byte order (ready to store in header).
/// Pass initial=0 for a fresh computation.
///
/// \param data Data to process.
/// \param len Length in bytes.
/// \return the checksum in network byte order (ready to store in header).
uint16_t ip_checksum(const void *data, uint32_t len);

/// \brief UDP/TCP pseudo-header checksum.
/// Returns 0 if the segment is valid (checksum stored in segment is correct).
///
/// \param src_ip Source IPv4 address.
/// \param dst_ip Destination IPv4 address.
/// \param proto IP protocol number.
/// \param segment Transport segment, including its header.
/// \param seg_len Segment length in bytes.
/// \return 0 if the segment is valid (checksum stored in segment is correct).
uint16_t ip_pseudo_checksum(uint32_t src_ip, uint32_t dst_ip,
                             uint8_t proto, const void *segment, uint16_t seg_len);

#endif
