#include "arch/x86_64/apic.h"

#include <stdint.h>

#include "arch/x86_64/io.h"
#include "core/panic.h"
#include "drivers/tty/serial.h"
#include "mm/vmm.h"

/// \brief LAPIC register offsets (byte offsets from LAPIC base)
#define LAPIC_ID            0x020U
#define LAPIC_VERSION       0x030U
#define LAPIC_TPR           0x080U
#define LAPIC_EOI           0x0b0U
#define LAPIC_ICR_LO        0x300U
#define LAPIC_ICR_HI        0x310U
#define LAPIC_SPURIOUS      0x0f0U
#define LAPIC_LVT_TIMER     0x320U
#define LAPIC_TIMER_INITCNT 0x380U
#define LAPIC_TIMER_CURCNT  0x390U
#define LAPIC_TIMER_DCR     0x3e0U

/// \brief Spurious vector register bits.
#define LAPIC_SPURIOUS_ENABLE 0x100U
#define LAPIC_SPURIOUS_VECTOR 0xffU

/// \brief Timer LVT bits.
#define LAPIC_TIMER_PERIODIC  (1U << 17U)
#define LAPIC_TIMER_MASKED    (1U << 16U)

/// \brief Divide configuration: divide by 16.
#define LAPIC_DCR_DIV16 0x3U

/// \brief PIT constants for calibration
#define PIT_CHANNEL0  0x40U
#define PIT_CMD       0x43U
#define PIT_FREQ      1193182ULL   ///< \brief Hz
#define CAL_MS        10U          ///< \brief calibration window in milliseconds

/// \brief TSC ticks per millisecond, measured against the PIT in apic_timer_init.
static uint64_t s_tsc_per_ms;

/// \brief The timer period the BSP measured against the PIT, published so every AP can
/// arm its own timer with it.  An AP cannot calibrate for itself: the PIT is a
/// single shared device, and lapic_ap_init used to read LAPIC_TIMER_INITCNT
/// expecting to find this value there -- but that register is per-CPU and reads
/// as 0 after INIT, so the AP wrote 0 back, which *disables* the timer.  Every AP
/// then sat in its idle loop forever and no thread ever ran on a second core.
static uint32_t s_timer_period;

static inline uint64_t rdtsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

uint64_t apic_tsc_per_ms(void)
{
	return s_tsc_per_ms;
}

uint64_t apic_now_tsc(void)
{
	return rdtsc();
}

#define CAL_TICKS     ((uint16_t)((PIT_FREQ * CAL_MS) / 1000U))

/// \brief Module state
#define LAPIC_VIRT_BASE 0xffffa00000000000ULL

static volatile uint32_t *lapic_regs;

/// \brief Register helpers
/// \brief Not static: the NMI watchdog probe reads the ISR/IRR bitmaps from NMI
/// context through the same accessors (see apic.h).
///
/// \param reg Register offset.
/// \return Result of type uint32_t.

uint32_t lapic_read(uint32_t reg)
{
	return lapic_regs[reg / 4U];
}

void lapic_write(uint32_t reg, uint32_t val)
{
	lapic_regs[reg / 4U] = val;
}

/// \brief 8259 PIC
///
/// \return No value.

static void pic_disable(void)
{
	/// \brief Reinitialize both PICs then mask every IRQ.
	outb(0x20, 0x11);   ///< \brief ICW1: init, edge, cascade
	outb(0xa0, 0x11);
	outb(0x21, 0x20);   ///< \brief ICW2: remap master to vector 0x20
	outb(0xa1, 0x28);   ///< \brief ICW2: remap slave  to vector 0x28
	outb(0x21, 0x04);   ///< \brief ICW3: slave on IRQ2
	outb(0xa1, 0x02);
	outb(0x21, 0x01);   ///< \brief ICW4: 8086 mode
	outb(0xa1, 0x01);
	outb(0x21, 0xff);   ///< \brief OCW1: mask all master IRQs
	outb(0xa1, 0xff);   ///< \brief OCW1: mask all slave  IRQs
}

/// \brief PIT one-shot calibration
///
/// \param ticks Ticks.
/// \return No value.

static void pit_start_oneshot(uint16_t ticks)
{
	outb(PIT_CMD, 0x30);                       ///< \brief channel 0, mode 0, binary
	outb(PIT_CHANNEL0, (uint8_t)(ticks & 0xffU));
	outb(PIT_CHANNEL0, (uint8_t)(ticks >> 8U));
}

static void pit_wait_done(void)
{
	/// \brief Poll channel 0 status until OUT goes high (count expired).
	do {
		outb(PIT_CMD, 0xe2);   ///< \brief read-back: latch status of channel 0
	} while ((inb(PIT_CHANNEL0) & 0x80U) == 0U);
}

/// \brief Public API
///
/// \param lapic_phys Lapic phys.
/// \param direct_map_base Direct map base.
/// \return No value.

void lapic_init(uint64_t lapic_phys, uint64_t direct_map_base)
{
	(void)direct_map_base;

	/// \brief Map the LAPIC's 4 KiB MMIO page into a fixed virtual address.
	if (!vmm_map(LAPIC_VIRT_BASE, lapic_phys, VMM_WRITABLE)) {
		panic("lapic: failed to map MMIO page");
	}
	lapic_regs = (volatile uint32_t *)(uintptr_t)LAPIC_VIRT_BASE;

	pic_disable();

	/// \brief Enable the LAPIC: set spurious vector and software-enable bit.
	lapic_write(LAPIC_SPURIOUS,
		LAPIC_SPURIOUS_ENABLE | (LAPIC_SPURIOUS_VECTOR & 0xffU) | 0xf0U);

	/// \brief Accept all priority interrupts.
	lapic_write(LAPIC_TPR, 0);

	serial_write("lapic: id=");
	serial_write_dec(lapic_read(LAPIC_ID) >> 24U);
	serial_write(" version=");
	serial_write_hex(lapic_read(LAPIC_VERSION));
	serial_write("\n");
}

uint64_t apic_timer_init(void)
{
	/// \brief Mask timer and set divide-by-16.
	lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_MASKED | APIC_TIMER_VECTOR);
	lapic_write(LAPIC_TIMER_DCR, LAPIC_DCR_DIV16);

	/// \brief Start the PIT one-shot and APIC timer simultaneously.
	lapic_write(LAPIC_TIMER_INITCNT, 0xffffffffU);
	uint64_t tsc_start = rdtsc();
	pit_start_oneshot(CAL_TICKS);
	pit_wait_done();

	uint32_t remaining = lapic_read(LAPIC_TIMER_CURCNT);
	uint32_t ticks_elapsed = 0xffffffffU - remaining;

	/// \brief Calibrate the TSC over the same window.  The scheduler needs a real clock
	/// for sleep deadlines: counting timer interrupts does not work, because the
	/// handler is also entered by every software yield and once per CPU, so the
	/// count runs several times faster than wall time.
	s_tsc_per_ms = (rdtsc() - tsc_start) / CAL_MS;
	if (s_tsc_per_ms == 0) {
		s_tsc_per_ms = 1;
	}

	/// \brief ticks_elapsed counts in units of (bus_freq / 16).
	/// bus_freq = ticks_elapsed * 16 * (1000 / CAL_MS)
	uint64_t bus_freq = (uint64_t)ticks_elapsed * 16ULL * (1000ULL / CAL_MS);

	serial_write("lapic: tsc_per_ms=");
	serial_write_dec(s_tsc_per_ms);
	serial_write("\n");

	serial_write("lapic: timer bus_freq=");
	serial_write_dec(bus_freq / 1000000ULL);
	serial_write(" MHz\n");

	/// \brief Arm the timer in periodic mode targeting ~1000 Hz.
	uint32_t period = (uint32_t)(bus_freq / (16ULL * 1000ULL));
	if (period == 0) {
		period = 1;
	}
	s_timer_period = period;
	lapic_write(LAPIC_TIMER_INITCNT, period);
	lapic_write(LAPIC_LVT_TIMER,
		LAPIC_TIMER_PERIODIC | APIC_TIMER_VECTOR);

	serial_write("lapic: timer armed, period=");
	serial_write_dec(period);
	serial_write(" (~1000 Hz)\n");

	return bus_freq;
}

void lapic_ap_init(void)
{
	lapic_write(LAPIC_SPURIOUS,
		LAPIC_SPURIOUS_ENABLE | (LAPIC_SPURIOUS_VECTOR & 0xffU) | 0xf0U);
	lapic_write(LAPIC_TPR, 0);

	/// \brief Arm the timer with the period the BSP measured (see s_timer_period).
	/// Divider first, then the count: writing INITCNT is what starts the timer.
	uint32_t period = s_timer_period;
	if (period == 0) {
		/// \brief apic_timer_init never ran, so there is nothing to arm with.  Leave the
		/// timer masked rather than writing 0, which would silently disable it.
		serial_write("lapic: ap timer not armed (BSP period unset)\n");
		return;
	}
	lapic_write(LAPIC_TIMER_DCR, LAPIC_DCR_DIV16);
	lapic_write(LAPIC_TIMER_INITCNT, period);
	lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_PERIODIC | APIC_TIMER_VECTOR);
}

void lapic_eoi(void)
{
	lapic_write(LAPIC_EOI, 0);
}

uint32_t lapic_id(void)
{
	return lapic_read(LAPIC_ID) >> 24U;
}

/// \brief Fixed-delivery IPI to every CPU except this one, using the ICR's
/// "all excluding self" destination shorthand (bits 19:18 = 11b), which makes
/// the destination field irrelevant.
///
/// \param vector Interrupt vector.
/// \return No value.
void lapic_broadcast_ipi(uint8_t vector)
{
	lapic_write(LAPIC_ICR_LO, 0x000C4000U | (uint32_t)vector);
	while (lapic_read(LAPIC_ICR_LO) & (1U << 12U)) {
		__asm__ volatile("pause");
	}
}

void lapic_send_ipi(uint8_t target_lapic_id, uint32_t icr_lo)
{
	/// \brief Write destination first (high word), then command (low word).
	lapic_write(LAPIC_ICR_HI, (uint32_t)target_lapic_id << 24U);
	lapic_write(LAPIC_ICR_LO, icr_lo);
	/// \brief Spin until the IPI is accepted (delivery status bit clears).
	while (lapic_read(LAPIC_ICR_LO) & (1U << 12U)) {
		__asm__ volatile("pause");
	}
}
