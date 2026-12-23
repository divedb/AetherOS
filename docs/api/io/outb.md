# outb(3)

## NAME

outb — write a byte to an x86 I/O port

## SYNOPSIS

```c
#include <asm/io.h>

void outb(uint16_t port, uint8_t value);
```

Declared and defined (as a `static inline` function) in
`arch/x86/include/asm/io.h`.

## DESCRIPTION

`outb` writes the byte `value` to the I/O port `port` in the x86 port
I/O address space — a flat 64 KiB space (`0x0000`–`0xFFFF`) separate
from physical memory, reachable only through the `in`/`out`
instructions. The value travels in `%al` and the port number either as
an immediate (ports 0–255) or through `%dx`, per the `"Nd"` constraint.

The inline assembly is marked `volatile`, so the compiler may not
reorder, merge, or elide the access: every call emits exactly one `out`
instruction. No additional barrier is emitted — x86 executes I/O
instructions in program order relative to other I/O instructions, but
`outb` does not order surrounding memory accesses.

`outb` is kernel-only. Port I/O is a privileged operation: AetherOS runs
all ring-3 code with IOPL 0, so a user program executing `out` faults
with `#GP`. Drivers use it for the classic port-mapped devices — the
COM1 UART (`drivers/tty/serial/serial.c`), the 8259 PIC remap and the
PIT channel-0 counter (`arch/x86/kernel/apic/apic.c`), and the `0xCF9`
reset register (`drivers/acpi/acpi.c`).

Ports are a global resource with no ownership or locking: two drivers
touching the same port interleave however the scheduler runs them.

## NOTES

There is no failure path — an `out` to a nonexistent port is simply
ignored by the hardware (or trapped by a hypervisor). Some legacy
devices need a delay after a write; that is the caller's problem, not
`outb`'s.

## SEE ALSO

`inb`, `outw`, `inw` — same header, for reads and 16-bit accesses.
Intel SDM Vol. 1, "Input/Output".
