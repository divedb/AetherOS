#ifndef _ASM_X86_IO_H
#define _ASM_X86_IO_H

#include <stdint.h>

/// \file asm/io.h
/// \brief x86 port-I/O accessors and CPU control instructions.
///
/// These wrap the IN/OUT instruction family, which addresses the 16-bit
/// I/O port space (0x0000-0xFFFF) — a separate address space from physical
/// memory.  All are privileged: they need CPL 0 or a permissive TSS I/O
/// bitmap, and are per-CPU — nothing here affects other cores.

/// \brief Write a byte to an I/O port.
///
/// Executes `out dx, al`: the byte is latched by whichever device decodes
/// `port` in I/O space (e.g. a UART register), not written to memory.
///
/// \param port  I/O port number.
/// \param value Byte to write.
static inline void outb(uint16_t port, uint8_t value) {
  __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

/// \brief Read a byte from an I/O port.
///
/// \param port I/O port number.
/// \return     Byte latched in the device register at `port`.
static inline uint8_t inb(uint16_t port) {
  uint8_t value;
  __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));

  return value;
}

/// \brief Write a 16-bit word to an I/O port.
///
/// \param port  I/O port number.
/// \param value Word to write.
static inline void outw(uint16_t port, uint16_t value) {
  __asm__ volatile("outw %0, %1" : : "a"(value), "Nd"(port));
}

/// \brief Read a 16-bit word from an I/O port.
///
/// \param port I/O port number.
/// \return     Word latched in the device register at `port`.
static inline uint16_t inw(uint16_t port) {
  uint16_t value;
  __asm__ volatile("inw %1, %0" : "=a"(value) : "Nd"(port));

  return value;
}

/// \brief Halt this core until the next wake event.
///
/// Stops instruction execution; the core resumes on an enabled interrupt,
/// NMI, SMI, INIT or RESET.  With IF cleared (cpu_cli()) only non-maskable
/// events wake it — callers that must stay stopped should hlt in a loop.
static inline void cpu_halt(void) { __asm__ volatile("hlt"); }

/// \brief Mask interrupts on this CPU by clearing IF in RFLAGS.
///
/// Only the executing core is affected; NMI and SMI still get through.
/// The memory clobber doubles as a compiler barrier so no access is moved
/// across the cli.
static inline void cpu_cli(void) { __asm__ volatile("cli" ::: "memory"); }

#endif
