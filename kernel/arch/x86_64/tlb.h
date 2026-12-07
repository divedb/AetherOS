#ifndef KERNEL_ARCH_X86_64_TLB_H
#define KERNEL_ARCH_X86_64_TLB_H

#include <stdint.h>

/// \brief IPI vector used for cross-CPU TLB invalidation.  Above the scheduler's 0x20
/// and 0x22 and the IOAPIC-routed device range.
#define TLB_SHOOTDOWN_VECTOR 0xfdU

/// \brief Past this many pages a shootdown target (or the local CPU, which
/// uses the same policy in mm_flush_range) reloads CR3 instead of running a
/// per-page invlpg loop — one serializing instruction beats hundreds.
#define TLB_SPAN_MAX 64U

/// \brief Install the shootdown IPI gate.  Call once, on the BSP, after idt_init.
///
/// \return No value.
void tlb_init(void);

/// \brief Tell the shootdown path how many CPUs are running; with one, it is a no-op.
///
/// \param cpus Cpus.
/// \return No value.
void tlb_set_cpu_count(uint32_t cpus);

/// \brief Invalidate `virt` on every other CPU and wait for them to acknowledge.
/// Must be called with interrupts enabled and no IRQ-disabling lock held.
///
/// \param virt Virtual address.
/// \return No value.
void tlb_shootdown_page(uint64_t virt);

/// \brief Targeted range shootdown: invalidate every page in [start, end) on
/// each CPU in `mask` (LAPIC IDs; the caller's own bit must be clear — local
/// invalidation is the caller's business) and wait for the acks.  A span wider
/// than the loop budget makes the handler reload CR3 instead of running a
/// per-page invlpg walk — still a full user-half flush either way.
/// Same interrupt discipline as tlb_shootdown_page.
///
/// \param start First virtual address (page-aligned).
/// \param end One past the last virtual address.
/// \param mask Bitmask of target LAPIC IDs.
/// \return No value.
void tlb_shootdown_mask(uint64_t start, uint64_t end, uint64_t mask);

#endif
