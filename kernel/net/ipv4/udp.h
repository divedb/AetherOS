#ifndef KERNEL_NET_UDP_H
#define KERNEL_NET_UDP_H

#include <stdbool.h>
#include <stdint.h>

typedef void (*udp_recv_fn)(uint32_t src_ip, uint16_t src_port,
                             const void *data, uint16_t len, void *ctx);

/// \brief Bind a callback for incoming UDP on `port` (host byte order).
///
/// \param port Port number.
/// \param fn Thread entry function.
/// \param ctx Ctx.
/// \return No value.
void udp_bind(uint16_t port, udp_recv_fn fn, void *ctx);
void udp_unbind(uint16_t port);

/// \brief Send a UDP datagram.
///
/// \param dst_ip Destination IPv4 address.
/// \param src_port Src port.
/// \param dst_port Dst port.
/// \param data Data to process.
/// \param len Length in bytes.
/// \return Result of type bool.
bool udp_send(uint32_t dst_ip, uint16_t src_port, uint16_t dst_port,
              const void *data, uint16_t len);

/// \brief Called from ipv4.c.
///
/// \param src_ip Source IPv4 address.
/// \param dst_ip Destination IPv4 address.
/// \param pkt Pkt.
/// \param len Length in bytes.
/// \return No value.
void udp_recv(uint32_t src_ip, uint32_t dst_ip, const void *pkt, uint16_t len);

#endif
