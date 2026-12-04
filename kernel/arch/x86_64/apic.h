#ifndef KERNEL_ARCH_X86_64_APIC_H
#define KERNEL_ARCH_X86_64_APIC_H

#include <stdint.h>

/// \brief Vector assigned to the periodic APIC timer interrupt.
#define APIC_TIMER_VECTOR 0x20

void lapic_init(uint64_t lapic_phys, uint64_t direct_map_base);
void lapic_ap_init(void);     ///< \brief called by each AP to enable its own LAPIC
void lapic_eoi(void);
uint32_t lapic_id(void);

/// \brief Raw LAPIC MMIO access, exported for the NMI watchdog probe (kernel/arch/
/// x86_64/nmi_probe.c), which reads the interrupt-request and in-service
/// registers from NMI context to classify a CPU that stopped scheduling.
/// `reg` is the register's byte offset (e.g. 0x100 + 0x10*n for ISRn).
///
/// \param reg Register offset.
/// \return Result of type uint32_t.
uint32_t lapic_read(uint32_t reg);
void lapic_write(uint32_t reg, uint32_t val);

/// \brief In-service and interrupt-request bitmaps: 256 bits as eight 32-bit
/// registers at 0x10 spacing.  ISRn/IRRn cover vectors [32n, 32n+31].
#define LAPIC_ISR_BASE 0x100U
#define LAPIC_IRR_BASE 0x200U

/// \brief Calibrate and arm the APIC timer in periodic mode.
/// Returns the measured frequency in Hz.
///
/// \return the measured frequency in Hz.
uint64_t apic_timer_init(void);

/// \brief Send an IPI to the target LAPIC ID.
///
/// \param target_lapic_id Target lapic id.
/// \param icr_lo Icr lo.
/// \return No value.
void lapic_send_ipi(uint8_t target_lapic_id, uint32_t icr_lo);

/// \brief Fixed-delivery IPI to all CPUs except the caller.
///
/// \param vector Interrupt vector.
/// \return No value.
void lapic_broadcast_ipi(uint8_t vector);

/// \brief Monotonic clock for timeouts: a raw TSC reading, and the measured number of
/// TSC ticks per millisecond (calibrated against the PIT in apic_timer_init).
/// Timer-interrupt counts are not a clock — the same handler runs on every CPU and
/// on every software yield — so anything measuring elapsed time uses these.
///
/// \return Result of type uint64_t.
uint64_t apic_now_tsc(void);
uint64_t apic_tsc_per_ms(void);

#endif
