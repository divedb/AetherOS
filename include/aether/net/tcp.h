#ifndef _AETHER_NET_TCP_H
#define _AETHER_NET_TCP_H

#include <stdbool.h>
#include <stdint.h>

/// \brief Opaque TCP connection handle.
typedef struct tcp_conn tcp_conn_t;

/// \brief Active open (client).  Returns NULL on failure.
/// Blocks (polling) until connection established or timeout.
///
/// \param dst_ip Destination IPv4 address.
/// \param dst_port Dst port.
/// \return NULL on failure.
tcp_conn_t *tcp_connect(uint32_t dst_ip, uint16_t dst_port);

/// \brief Send data.  Blocks until sent (polling).
///
/// \param c C.
/// \param data Data to process.
/// \param len Length in bytes.
/// \return Result of type bool.
bool tcp_send(tcp_conn_t *c, const void *data, uint16_t len);

/// \brief Receive up to `max` bytes.  Returns 0 if nothing available.
///
/// \param c C.
/// \param buf Data buffer.
/// \param max Max.
/// \return 0 if nothing available.
uint16_t tcp_recv(tcp_conn_t *c, void *buf, uint16_t max);

/// \brief Close connection (sends FIN).
///
/// \param c C.
/// \return No value.
void tcp_close(tcp_conn_t *c);

/// \brief Returns true if the connection is in ESTABLISHED state.
///
/// \param c C.
/// \return true if the connection is in ESTABLISHED state.
bool tcp_is_established(tcp_conn_t *c);

/// \brief Called from ipv4.c.
///
/// \param src_ip Source IPv4 address.
/// \param dst_ip Destination IPv4 address.
/// \param pkt Pkt.
/// \param len Length in bytes.
/// \return No value.
void tcp_input(uint32_t src_ip, uint32_t dst_ip, const void *pkt, uint16_t len);

#endif
