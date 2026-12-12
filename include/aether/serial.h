#ifndef _AETHER_SERIAL_H
#define _AETHER_SERIAL_H

#include <stdint.h>

/// \brief Program the COM1 16550 UART for 38400 8N1 polled operation.
///
/// UART interrupts are left disabled: transmit waits on LSR.THRE and
/// receive checks LSR.DR, so the port is usable before the IDT exists.
void serial_init(void);

void serial_write(const char* text);
void serial_write_char(char c);
void serial_write_hex(uint64_t value);
void serial_write_dec(uint64_t value);

/// \brief Non-blocking read from COM1 RX.  Returns 0 if no data available.
///
/// \return 0 if no data available.
char serial_read_char(void);

/// \brief Copy up to `size` bytes of recent serial output (since last call)
/// into `buf`. Returns number of bytes written. Used by the desktop log window.
///
/// \param buf Data buffer.
/// \param size Size in bytes.
/// \return number of bytes written.
uint32_t serial_log_read(char* buf, uint32_t size);

#endif
