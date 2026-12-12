# Serial UART initialization and x86 port I/O

How `serial_init` configures the 16550 UART, what `outb` does at the
instruction level, and how an `out` instruction reaches the device on the
bus.

## serial_init: programming the 16550 at COM1

`serial_init` (`drivers/tty/serial/serial.c`) writes a fixed sequence of
bytes to the 16550 UART's registers. The chip decodes I/O ports
`0x3F8`–`0x3FF` (COM1); `COM1 + n` selects the register at offset `n`:

| Write          | Register | Effect                                            |
| -------------- | -------- | ------------------------------------------------- |
| `+1, 0x00`     | IER      | Disable all interrupts (polling mode)             |
| `+3, 0x80`     | LCR      | Set DLAB so the next two writes hit the baud latch |
| `+0, 0x03`     | DLL      | Divisor low = 3 → 115200/3 = **38400 baud**        |
| `+1, 0x00`     | DLH      | Divisor high = 0                                  |
| `+3, 0x03`     | LCR      | Clear DLAB, set **8N1** (8 data, no parity, 1 stop) |
| `+2, 0xC7`     | FCR      | Enable FIFO, clear RX/TX FIFOs, 14-byte trigger    |
| `+4, 0x0B`     | MCR      | DTR + RTS + OUT2                                  |

After init, `serial_write_char` polls LSR (`inb(COM1+5)`) until the
transmitter holding register is empty, then writes the byte with
`outb(COM1, c)`.

## outb: writing a byte to an I/O port

`outb` (`arch/x86/include/asm/io.h`) is an inline wrapper around the x86
`out` instruction:

```c
__asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
```

This assembles to roughly `out dx, al`: the value goes in `al`, the port
number in `dx`. On x86 the I/O port space is a **separate 16-bit address
space** (`0x0000`–`0xFFFF`), distinct from physical memory — `0x3F8` is a
port number, not a memory address. The `out` instruction triggers an I/O
write bus cycle; the UART decodes the port address and latches the byte
into the register selected by the low address bits.

Contrast with MMIO, where device registers are mapped into the physical
address space and accessed with ordinary load/store instructions. In this
kernel the APIC uses MMIO while the serial port uses port I/O; the `outb`
in `drivers/acpi/acpi.c` writes SLP_EN to the PM1a control block to power
off, same mechanism.

`out`/`in` are privileged: the execution stage checks CPL and the TSS I/O
permission bitmap (the kernel passes unconditionally).

## How an `out` reaches the device

A bus is not a single data wire. Classically it is three groups of lines
plus a protocol: **address**, **data**, and **control**.

**1. Decode: tag the transaction type.** The decoder recognizes `out` and
the execute stage produces an *I/O write* transaction rather than a memory
store. "This is an I/O operation" is known before anything goes on the
bus and travels with the transaction.

**2. Drive the bus cycle.** On classic x86 (8086 through the front-side
bus era), the CPU simultaneously drives:

```text
Address bus:  0x03FB        ← port number (dx)
Data bus:     0x80          ← byte to write (al)
Control bus:  M/IO# = IO    ← I/O space, not memory
              WR#   = low   ← write cycle
```

`M/IO#` is what keeps the two spaces unambiguous: address `0x3FB` with
`M/IO#=MEM` targets physical memory, with `M/IO#=IO` it targets a port.

**3. Everyone decodes, one responds.** Every agent on the bus snoops the
address and control lines:

- The **memory controller** sees `M/IO#=IO` and ignores the cycle.
- The **southbridge / LPC bridge** sees an I/O write whose address falls
  in its range (`0x3F8`–`0x3FF` for COM1) and forwards it to the Super
  I/O chip.
- The **UART** sees its chip select, uses the low 3 address bits to pick
  the internal register (`+0`–`+7`: THR/IER/FCR/LCR/MCR/LSR/…), and the
  write strobe latches the data byte into it.

The bus therefore behaves like a shared broadcast line: everyone hears
every cycle, but only the agent whose *transaction type* and *address
range* both match acts on it — the hardware equivalent of a broadcast
packet that only the addressed recipient accepts.

**4. Modern machines have no literal wire bundle.** Inside a current CPU
an on-chip fabric carries the same abstraction as a message:
`{type: IO_WRITE, addr: 0x3FB, data: 0x80}`, routed to the PCH and onward
over eSPI/LPC to the UART. Under QEMU the access is trapped and delivered
to an emulated 16550. The model is unchanged: **address + data +
transaction type**, routed by address.
