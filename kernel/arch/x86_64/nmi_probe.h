#ifndef KERNEL_ARCH_X86_64_NMI_PROBE_H
#define KERNEL_ARCH_X86_64_NMI_PROBE_H

#include <stdbool.h>
#include <stdint.h>

/// \brief NMI watchdog probe.  Long soaks show ~2 failures per 100 boots where one CPU
/// stops taking timer interrupts entirely (docs/audit-2026-08-14.md): its
/// threads strand, a wait deadline fires, and all the failure diagnostics can
/// say is how long since that CPU's last tick.  That cannot split the two
/// candidate causes -- a CPU spinning with interrupts disabled or stuck inside
/// a handler that never EOIs, versus a LAPIC timer that genuinely stopped --
/// because both look identical from the healthy CPU.
/// An NMI answers it: nothing in the kernel masks NMI, so one sent by the
/// healthy CPU lands no matter what state the target is in, and its handler
/// records where the CPU was executing, with what flags, and the LAPIC's
/// in-service and interrupt-request bitmaps.  A CPU stuck in ordinary code with
/// IF clear shows the timer vector pending in IRR; a CPU stuck inside a
/// handler shows that handler's vector in ISR; a dead timer shows nothing
/// pending at all; and if even the NMI does not land, the LAPIC itself can no
/// longer deliver anything.
/// The probe is diagnostic only: it is fired from failing-test paths and by
/// its own self-test, never routinely.

/// \brief Bound of the per-CPU record array.  Must match the scheduler's MAX_CPUS,
/// which every per-CPU array is sized by; LAPIC ids are validated against the
/// same number.
#define NMI_PROBE_CPUS 64

/// \brief What the handler on the target CPU wrote.  Fields are stable once `seq` has
/// advanced to an even value: it is bumped odd before the write and even after
/// (a two-phase counter is enough -- only the NMI handler writes, and hardware
/// blocks a second NMI until the first's iretq).
typedef struct {
	volatile uint64_t seq;   ///< \brief bumped twice per landing
	uint64_t tsc;            ///< \brief when the NMI landed
	uint64_t rip;            ///< \brief interrupted instruction
	uint64_t cs;
	uint64_t rflags;         ///< \brief interrupted IF is bit 9
	uint64_t rsp;            ///< \brief interrupted stack pointer
	uint32_t isr[8];         ///< \brief in-service bitmaps, vectors 0..255
	uint32_t irr[8];         ///< \brief request bitmaps, vectors 0..255
	uint32_t lvt_timer;      ///< \brief masked/unmasked, periodic, vector
	uint32_t timer_curcnt;   ///< \brief the timer's countdown at landing
	uint32_t spurious;       ///< \brief LAPIC software-enable bit lives here
} nmi_probe_record_t;

/// \brief Install the vector-2 gate on IST2.  Runs once on the BSP, before any AP is
/// started; the IDT table is shared by every CPU.
///
/// \return No value.
void nmi_probe_init(void);

/// \brief Send the NMI.  `cpu` is the per-CPU array index, which in this kernel is the
/// LAPIC id.
///
/// \param cpu CPU to operate on.
/// \return No value.
void nmi_probe_send(uint32_t cpu);

/// \brief Copy cpu's record if a landing completed after `before_seq`; returns false
/// if the probe never landed (or was still mid-write).
///
/// \param cpu CPU to operate on.
/// \param before_seq Before seq.
/// \param out Output storage for the result.
/// \return false if the probe never landed (or was still mid-write).
bool nmi_probe_read(uint32_t cpu, uint64_t before_seq,
                    nmi_probe_record_t *out);

/// \brief The current phase counter, to note before calling nmi_probe_send.
///
/// \param cpu CPU to operate on.
/// \return Result of type uint64_t.
uint64_t nmi_probe_seq(uint32_t cpu);

/// \brief Send, wait for the landing, and print the classification over serial.
/// For use in failing-test diagnostics.
///
/// \param cpu CPU to operate on.
/// \return No value.
void nmi_probe_report(uint32_t cpu);

#endif
