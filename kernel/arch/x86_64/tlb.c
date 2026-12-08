#include "arch/x86_64/tlb.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arch/x86_64/apic.h"
#include "arch/x86_64/idt.h"
#include "drivers/tty/serial/serial.h"
#include "core/spinlock.h"
#include "core/panic.h"

/// \brief Cross-CPU TLB invalidation.
/// vmm_unmap and vmm_protect used to issue invlpg on the local CPU only, and
/// nothing at all for other cores.  Kernel-half page tables are shared by every
/// address space, so another CPU could keep writing through a stale writable
/// entry for a page that had already been unmapped and handed back to the PMM.
/// That is a straightforward use-after-free; it was invisible only because no AP
/// ever ran a thread.
///
/// \return No value.

extern void tlb_shootdown_isr(void);

/// \brief The span every targeted CPU is being told to invalidate.  Written
/// under shoot_lock, read by the IPI handlers.
static volatile uint64_t s_shoot_addr;
static volatile uint64_t s_shoot_end;

/// \brief Number of CPUs that have yet to acknowledge the current shootdown.
static volatile uint32_t s_shoot_pending;

/// \brief One shootdown in flight at a time: there is a single address slot.
/// Deliberately NOT irqsave -- see the interrupt discipline note below.
static spinlock_t shoot_lock;

/// \brief CPUs actually running.  1 until smp_init reports otherwise, so every
/// shootdown before the APs are up is a no-op.
static volatile uint32_t s_cpus_online = 1U;

void tlb_init(void)
{
	idt_install_gate(TLB_SHOOTDOWN_VECTOR, tlb_shootdown_isr, 0);
}

void tlb_set_cpu_count(uint32_t cpus)
{
	s_cpus_online = (cpus == 0U) ? 1U : cpus;
}

/// \brief Called from the IPI stub on every other CPU.
///
/// \return No value.
void tlb_shootdown_handler(void)
{
	uint64_t a = s_shoot_addr;
	uint64_t e = s_shoot_end;
	if (e - a > TLB_SPAN_MAX * 4096ULL) {
		/// \brief Wide span: a CR3 reload drops every non-global entry in one
		/// instruction — kernel-half entries are global and survive, and the
		/// caller asked for a full user-half flush anyway.
		uint64_t cr3;
		__asm__ volatile("mov %%cr3, %0" : "=r"(cr3) :: "memory");
		__asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
	} else {
		for (; a < e; a += 4096ULL) {
			__asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)a) : "memory");
		}
	}
	__atomic_fetch_sub(&s_shoot_pending, 1U, __ATOMIC_SEQ_CST);
	lapic_eoi();
}

static bool interrupts_enabled(void)
{
	uint64_t flags;
	__asm__ volatile("pushfq; pop %0" : "=r"(flags));
	return (flags & 0x200ULL) != 0ULL;
}

/// \brief Wait for every target to acknowledge, with a bound: a CPU wedged
/// with interrupts off must not hang the machine.
static void await_acks(void)
{
	for (uint64_t spins = 0; spins < 100000000ULL; ++spins) {
		if (__atomic_load_n(&s_shoot_pending, __ATOMIC_SEQ_CST) == 0U) {
			return;
		}
		__asm__ volatile("pause");
	}
	panic("TLB shootdown timed out; refusing unsafe page reuse");
}

void tlb_shootdown_page(uint64_t virt)
{
	if (s_cpus_online <= 1U) {
		return;   ///< \brief uniprocessor: the local invlpg already did the job
	}

	/// \brief Interrupt discipline, and why nothing here disables interrupts:
	/// this CPU spins until the others acknowledge, and they can only do that
	/// by taking an interrupt.  If we waited with interrupts off while another
	/// CPU was doing the same, each would be waiting for an acknowledgement the
	/// other could never deliver.  Spinning for shoot_lock has the same hazard,
	/// so that acquire is not irqsave either -- a CPU queued behind the lock
	/// stays able to service the shootdown it is queued behind.
	/// Callers therefore must not hold an IRQ-disabling lock across this; the
	/// VMM releases vmm_lock before calling.
	if (!interrupts_enabled()) {
		/// \brief Cannot safely wait for acks here: the CPUs we would wait on may be
		/// waiting on us.  The caller's local invlpg still ran, so this is a
		/// missed remote flush, not a missed flush.  In-tree this is only
		/// reached from the kernel test suites, which run with IF clear and
		/// whose test pages no other CPU touches; every runtime caller
		/// (vmm_unmap/vmm_protect from thread context) has interrupts on.
		/// Warn once rather than on every call.
		static bool warned;
		if (!warned) {
			warned = true;
			serial_write("tlb: remote shootdown skipped, interrupts disabled "
				     "(expected during ktest only)\n");
		}
		return;
	}

	spinlock_acquire(&shoot_lock);

	/// \brief Pin the sending CPU only while invalidating locally and broadcasting.
	/// Restore IF before waiting, so concurrent shooters can acknowledge.
	uint64_t flags;
	__asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
	__asm__ volatile("invlpg (%0)" :: "r"(virt) : "memory");
	s_shoot_addr = virt;
	s_shoot_end  = virt + 4096ULL;
	__atomic_store_n(&s_shoot_pending, s_cpus_online - 1U, __ATOMIC_SEQ_CST);

	lapic_broadcast_ipi(TLB_SHOOTDOWN_VECTOR);
	__asm__ volatile("push %0; popfq" :: "r"(flags) : "memory", "cc");

	await_acks();
	spinlock_release(&shoot_lock);
}

void tlb_shootdown_mask(uint64_t start, uint64_t end, uint64_t mask)
{
	if (mask == 0U || s_cpus_online <= 1U) {
		return;
	}
	if (!interrupts_enabled()) {
		/// \brief Same discipline as tlb_shootdown_page — see its comment.
		static bool warned;
		if (!warned) {
			warned = true;
			serial_write("tlb: masked shootdown skipped, interrupts disabled "
				     "(expected during ktest only)\n");
		}
		return;
	}

	uint32_t targets = 0U;
	for (uint64_t m = mask; m != 0U; m &= m - 1U) {
		targets++;
	}

	spinlock_acquire(&shoot_lock);
	/// \brief Publish the span and arm the ack counter before the first IPI
	/// leaves: a target could acknowledge a shot it was never sent.
	uint64_t flags;
	__asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
	s_shoot_addr = start;
	s_shoot_end  = end;
	__atomic_store_n(&s_shoot_pending, targets, __ATOMIC_SEQ_CST);
	for (uint64_t m = mask; m != 0U; m &= m - 1U) {
		uint32_t cpu = (uint32_t)__builtin_ctzll(m);
		/// \brief Fixed delivery, level-assert — the ICR_LO encoding
		/// lapic_broadcast_ipi uses, minus the all-but-self shorthand.
		lapic_send_ipi((uint8_t)cpu, 0x00004000U | TLB_SHOOTDOWN_VECTOR);
	}
	__asm__ volatile("push %0; popfq" :: "r"(flags) : "memory", "cc");

	await_acks();
	spinlock_release(&shoot_lock);
}
