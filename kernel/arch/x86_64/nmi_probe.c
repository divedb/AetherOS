#include "arch/x86_64/nmi_probe.h"

#include <stdbool.h>
#include <stdint.h>

#include "arch/x86_64/apic.h"
#include "arch/x86_64/idt.h"
#include "drivers/tty/serial/serial.h"

/// \brief The ISR entry point; see interrupts.asm for the frame layout it passes.
///
/// \return No value.
extern void nmi_probe_isr(void);

static nmi_probe_record_t nmi_records[NMI_PROBE_CPUS];

/// \brief LAPIC register offsets not in apic.h: the timer's config registers are only
/// touched here during diagnosis.
#define LAPIC_ICR_HI         0x310U
#define LAPIC_ICR_LO         0x300U
#define LAPIC_LVT_TIMER     0x320U
#define LAPIC_TIMER_CURCNT   0x390U
#define LAPIC_SPURIOUS       0x0f0U

void nmi_probe_init(void)
{
	/// \brief IST2: the probe must run on its own stack even if the interrupted
	/// context's is corrupt, and must not share #DF's IST1.
	idt_install_gate(2U, nmi_probe_isr, 2U);
}

uint64_t nmi_probe_seq(uint32_t cpu)
{
	if (cpu >= NMI_PROBE_CPUS) return 0;
	return nmi_records[cpu].seq;
}

/// \brief Called by nmi_probe_isr on the probed CPU, on IST2, interrupting whatever
/// was executing there.  Short by construction -- a handful of MMIO reads into
/// a per-CPU record -- and it may not panic, allocate, or take any lock: it can
/// interrupt the code that owns them.  No EOI: the LAPIC does not track NMI
/// delivery in ISR, so the iretq in the stub is all there is.
///
/// \param frame Frame.
/// \return No value.
void nmi_probe_handler(uint64_t *frame)
{
	/// \brief frame[0..8] are the stub's register saves; the hardware frame follows.
	/// RIP=frame[9], CS=frame[10], RFLAGS=frame[11], RSP=frame[12].
	uint32_t id = lapic_id();
	if (id >= NMI_PROBE_CPUS) {
		return;   ///< \brief never panic from NMI context
	}
	nmi_probe_record_t *r = &nmi_records[id];

	r->seq++;   ///< \brief odd: write in progress
	r->tsc   = apic_now_tsc();
	r->rip   = frame[9];
	r->cs    = frame[10];
	r->rflags = frame[11];
	r->rsp   = frame[12];
	for (uint32_t i = 0; i < 8U; ++i) {
		r->isr[i] = lapic_read(LAPIC_ISR_BASE + 0x10U * i);
	}
	for (uint32_t i = 0; i < 8U; ++i) {
		r->irr[i] = lapic_read(LAPIC_IRR_BASE + 0x10U * i);
	}
	r->lvt_timer    = lapic_read(LAPIC_LVT_TIMER);
	r->timer_curcnt = lapic_read(LAPIC_TIMER_CURCNT);
	r->spurious     = lapic_read(LAPIC_SPURIOUS);
	r->seq++;   ///< \brief even: record complete
}

void nmi_probe_send(uint32_t cpu)
{
	/// \brief ICR: delivery mode NMI (bits 10:8 = 100b), assert (bit 14), physical
	/// destination in ICR_HI.  The vector field is ignored for NMI.
	/// Sends its own bounded ICR sequence rather than calling lapic_send_ipi,
	/// whose delivery-status spin has no limit: the probe must not hang the
	/// very diagnostics that run when a CPU has already gone quiet.  A
	/// delivery that does not clear within a generous window reports failure
	/// instead of blocking -- which is itself evidence (the target LAPIC is
	/// not accepting messages).
	lapic_write(LAPIC_ICR_HI, (uint32_t)cpu << 24U);
	lapic_write(LAPIC_ICR_LO, 0x00004400U);
	uint64_t deadline = apic_now_tsc() + apic_tsc_per_ms();
	while (lapic_read(LAPIC_ICR_LO) & (1U << 12U)) {
		if (apic_now_tsc() >= deadline) {
			serial_write("ktest:   cpu");
			serial_write_dec(cpu);
			serial_write(" nmi probe: ICR still busy after 1 ms "
			             "(LAPIC not accepting)\n");
			return;
		}
		__asm__ volatile("pause" ::: "memory");
	}
}

bool nmi_probe_read(uint32_t cpu, uint64_t before_seq,
                    nmi_probe_record_t *out)
{
	if (cpu >= NMI_PROBE_CPUS) return false;
	const nmi_probe_record_t *r = &nmi_records[cpu];
	if (r->seq == before_seq || (r->seq & 1U) != 0U) {
		return false;
	}
	/// \brief The handler cannot be re-entered, so an even seq above the noted one
	/// means every store before its second bump is visible.
	*out = *r;
	return true;
}

/// \brief Highest-set-vector helper for the classification print: the in-service
/// register word that holds the timer's vector, so a report names the exact
/// interrupt a stuck CPU was inside.
///
/// \param words Words.
/// \return Result of type int.
static int first_set_vector(const uint32_t words[8])
{
	for (int i = 7; i >= 0; --i) {
		uint32_t w = words[i];
		if (w == 0) continue;
		for (int b = 31; b >= 0; --b) {
			if (w & (1U << b)) return i * 32 + b;
		}
	}
	return -1;
}

static bool bit_for_vector(const uint32_t words[8], uint32_t vector)
{
	return (words[vector / 32U] & (1U << (vector % 32U))) != 0U;
}

void nmi_probe_report(uint32_t cpu)
{
	if (cpu >= NMI_PROBE_CPUS) return;

	uint64_t before = nmi_probe_seq(cpu);
	nmi_probe_send(cpu);

	/// \brief Wait up to 3 ms of TSC for the landing.  Normally it is immediate; the
	/// window only exists because the target CPU might be mid-MMIO itself.
	uint64_t deadline = apic_now_tsc() + 3U * apic_tsc_per_ms();
	nmi_probe_record_t rec;
	while (!nmi_probe_read(cpu, before, &rec)) {
		if (apic_now_tsc() >= deadline) break;
		__asm__ volatile("pause" ::: "memory");
	}

	serial_write("ktest:   cpu");
	serial_write_dec(cpu);
	serial_write(" nmi probe: ");
	if (!nmi_probe_read(cpu, before, &rec)) {
		/// \brief Not just the timer: the LAPIC can no longer deliver anything to
		/// this CPU, not even an NMI -- the "timer stopped" class in its
		/// strongest form, pending one alternative this report cannot rule
		/// out: that the probe's own handler never ran.
		serial_write("NO ANSWER -- NMI did not land "
		             "(LAPIC delivery dead, or the handler is broken)\n");
		return;
	}

	serial_write("landed rip=");
	serial_write_hex(rec.rip);
	serial_write(" if=");
	serial_write_dec((rec.rflags >> 9U) & 1U);
	serial_write(" rsp=");
	serial_write_hex(rec.rsp);
	serial_write(" lvt_timer=");
	serial_write_hex(rec.lvt_timer);
	serial_write(" timer_cnt=");
	serial_write_hex(rec.timer_curcnt);
	serial_write(" spurious=");
	serial_write_hex(rec.spurious);
	serial_write("\n");

	int in_service = first_set_vector(rec.isr);
	int pending    = first_set_vector(rec.irr);
	serial_write("ktest:   in-service=");
	if (in_service < 0) serial_write("none"); else serial_write_dec(in_service);
	serial_write(" pending=");
	if (pending < 0) serial_write("none"); else serial_write_dec(pending);
	serial_write(" timer_pending=");
	serial_write_dec(bit_for_vector(rec.irr, APIC_TIMER_VECTOR) ? 1U : 0U);
	serial_write("\n");

	/// \brief The classification the probe exists for.
	if (in_service >= 0) {
		serial_write("ktest:   verdict: stuck inside interrupt handler "
		             "vector 0x");
		serial_write_hex((uint32_t)in_service);
		serial_write(" (no EOI?) -- its priority blocks the timer\n");
	} else if (bit_for_vector(rec.irr, APIC_TIMER_VECTOR)) {
		serial_write("ktest:   verdict: timer pending undelivered -- "
		             "executing with interrupts disabled\n");
	} else if ((rec.lvt_timer & 0x10000U) != 0U) {
		serial_write("ktest:   verdict: timer LVT is masked -- "
		             "the timer was disabled on this CPU\n");
	} else {
		serial_write("ktest:   verdict: nothing pending and nothing "
		             "in service -- the timer stopped firing\n");
	}
}
