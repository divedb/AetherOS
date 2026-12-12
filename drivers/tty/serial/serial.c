#include <aether/serial.h>
#include <aether/spinlock.h>
#include <asm/io.h>

#define COM1 0x3f8U

/// \brief Ring buffer for desktop log window.
#define LOG_BUF_SZ 4096U
/// The ring and its guard: lock protects buf and both indices from
/// concurrent writers/readers (any CPU).
static struct {
  char buf[LOG_BUF_SZ];
  uint32_t write;
  uint32_t read;
  spinlock_t lock;
} s_log = {.lock = SPINLOCK_INIT};

/// Serializes a whole message on the wire.  s_log.lock only ever
/// protected the in-memory ring; the UART itself was written a character at a
/// time with nothing held, so once a second CPU started running threads its
/// output interleaved mid-word with the BSP's ("sahci: found at yscall:
/// SYSCALL..."). That corrupts the boot log the smoke test greps and makes any
/// SMP failure much harder to read. Order: s_tx_lock -> s_log.lock.  Nothing
/// takes them the other way.
static spinlock_t s_tx_lock = SPINLOCK_INIT;

static int serial_ready;

static int transmit_empty(void) { return (inb(COM1 + 5U) & 0x20U) != 0; }

static int receive_ready(void) { return (inb(COM1 + 5U) & 0x01U) != 0; }

char serial_read_char(void) {
  if (!serial_ready || !receive_ready()) return 0;
  return (char)inb(COM1);
}

void serial_init(void) {
  outb(COM1 + 1U, 0x00); /* IER: mask all UART interrupts; the port is polled */
  outb(COM1 + 3U, 0x80); /* LCR: set DLAB so +0/+1 address the baud divisor */
  outb(COM1 + 0U, 0x03); /* DLL: divisor 3 -> 115200 / 3 = 38400 baud */
  outb(COM1 + 1U, 0x00); /* DLH: divisor high byte */
  outb(COM1 + 3U, 0x03); /* LCR: clear DLAB; 8 data bits, no parity, 1 stop */
  outb(COM1 + 2U, 0xc7); /* FCR: enable FIFO, clear RX/TX, 14-byte trigger */
  outb(COM1 + 4U, 0x0b); /* MCR: assert DTR, RTS and OUT2 */
  serial_ready = 1;
}

void serial_write_char(char c) {
  if (!serial_ready) {
    return;
  }
  while (!transmit_empty()) {
  }
  if (c == '\n') {
    outb(COM1, '\r');
    while (!transmit_empty()) {
    }
  }
  outb(COM1, (uint8_t)c);

  /// \brief Feed into log ring buffer (skip \r). Lock only the index update —
  /// the tiny critical section keeps the serial-in-panic deadlock window
  /// minimal.
  if (c != '\r') {
    uint64_t f = spinlock_acquire_irqsave(&s_log.lock);
    s_log.buf[s_log.write % LOG_BUF_SZ] = c;
    s_log.write++;
    /// \brief If we lapped the read pointer, advance it to drop oldest data.
    if (s_log.write - s_log.read > LOG_BUF_SZ)
      s_log.read = s_log.write - LOG_BUF_SZ;
    spinlock_release_irqrestore(&s_log.lock, f);
  }
}

uint32_t serial_log_read(char* buf, uint32_t size) {
  uint64_t f = spinlock_acquire_irqsave(&s_log.lock);
  uint32_t avail = s_log.write - s_log.read;
  if (avail > size) avail = size;
  for (uint32_t i = 0; i < avail; i++)
    buf[i] = s_log.buf[(s_log.read + i) % LOG_BUF_SZ];
  s_log.read += avail;
  spinlock_release_irqrestore(&s_log.lock, f);
  return avail;
}

/// \brief Emit `text` byte by byte; the caller must already hold s_tx_lock.
///
/// The _locked suffix is the tree-wide "guard held by caller" convention.
/// Each byte still goes through serial_write_char(), so it waits on
/// LSR.THRE and is mirrored into the log ring.
///
/// \param text NUL-terminated string.
static void serial_write_locked(const char* text) {
  while (*text != '\0') {
    serial_write_char(*text++);
  }
}

void serial_write(const char* text) {
  uint64_t f = spinlock_acquire_irqsave(&s_tx_lock);
  serial_write_locked(text);
  spinlock_release_irqrestore(&s_tx_lock, f);
}

void serial_write_hex(uint64_t value) {
  static const char digits[] = "0123456789abcdef";

  uint64_t f = spinlock_acquire_irqsave(&s_tx_lock);
  serial_write_locked("0x");
  for (int shift = 60; shift >= 0; shift -= 4) {
    serial_write_char(digits[(value >> (uint32_t)shift) & 0xfU]);
  }
  spinlock_release_irqrestore(&s_tx_lock, f);
}

void serial_write_dec(uint64_t value) {
  char buffer[21];
  uint64_t index = sizeof(buffer);
  buffer[--index] = '\0';

  if (value == 0) {
    buffer[--index] = '0';
  } else {
    while (value != 0 && index != 0) {
      buffer[--index] = (char)('0' + (value % 10U));
      value /= 10U;
    }
  }

  serial_write(&buffer[index]);
}
