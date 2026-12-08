#include "test/ktest.h"

#include <stddef.h>
#include <stdint.h>

#include "arch/x86_64/apic.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/io.h"
#include "arch/x86_64/smp.h"
#include "drivers/tty/serial/serial.h"
#include "mm/heap.h"
#include "mm/page.h"
#include "mm/pmm.h"
#include "arch/x86_64/nmi_probe.h"
#include "sched/sched.h"
#include "task/task.h"
#include "core/mutex.h"
#include "core/spinlock.h"
#include "test/ktrace.h"

/// \brief Each worker owns a reference supplied before publication to the scheduler.
/// Temporary gets/puts contend on one descriptor while that owner stays live.
static uint32_t page_refs_done;
static uint32_t page_alloc_bad;

static void page_refs_worker(void *arg)
{
	struct page *page = arg;
	for (uint32_t i = 0; i < 128U; ++i) {
		get_page(page);
		unsigned order = i % 4U;
		unsigned flags = (i & 1U) ? PMM_ATOMIC | PMM_DMA32 : PMM_KERNEL;
		uint64_t phys = pmm_alloc_pages(order, flags);
		uint64_t magic = (uint64_t)(uintptr_t)page ^ phys ^ i;
		volatile uint64_t *data = NULL;
		uint64_t last = (OS_PAGE_SIZE << order) / sizeof(uint64_t) - 1U;
		if (phys == PMM_ALLOC_FAILED) {
			__atomic_fetch_add(&page_alloc_bad, 1U, __ATOMIC_RELAXED);
		} else {
			data = (volatile uint64_t *)(uintptr_t)(OS_DIRECT_MAP_BASE + phys);
			data[0] = magic;
			data[last] = ~magic;
		}
		thread_yield();
		if (data) {
			if (data[0] != magic || data[last] != ~magic) {
				__atomic_fetch_add(&page_alloc_bad, 1U, __ATOMIC_RELAXED);
			}
			/// \brief A yield may move us to another CPU: free into that CPU's PCP.
			pmm_free_contig(phys, order);
		}
		put_page(page);
	}
	put_page(page);
	__atomic_fetch_add(&page_refs_done, 1U, __ATOMIC_RELEASE);
}

/// \brief Basic thread completion test

/// \brief Every wait in this suite is bounded on the wall clock.  They used to be bare
/// `while (cond) yield;` spins, so a condition that never came true hung the boot
/// forever and CI reported only a 60-second timeout with no clue which of a dozen
/// waits was stuck.  Bounded, the same hiccup fails a named assertion instead.
#define KTEST_WAIT_MS(cond, ms) do {                                           \
	uint64_t _dl = apic_now_tsc() + apic_tsc_per_ms() * (uint64_t)(ms);    \
	while (!(cond) && apic_now_tsc() < _dl) {                              \
		thread_yield();                                                \
	}                                                                      \
} while (0)

#define KTEST_WAIT_WW 5000U   ///< \brief generous: these tests need milliseconds

#define NUM_THREADS 4

static volatile uint32_t completion_count;

static void counter_thread(void *arg)
{
	(void)arg;
	__sync_add_and_fetch(&completion_count, 1U);
	task_exit(0);
}

/// \brief Mutex-protected shared counter test

static volatile uint32_t mutex_counter;
static mutex_t test_mutex = MUTEX_INIT;
/// \brief Per-thread progress and an overlap counter.  Kept deliberately: this suite has
/// a known intermittent failure (mutex_counter == 20U, roughly 1 boot in 15-20)
/// and these are what distinguish "a worker got stuck" from "the mutex stopped
/// excluding".  See the follow-up section of docs/audit-2026-08-14.md.
static volatile uint32_t mutex_iters[2];
static volatile uint32_t mutex_inside;      ///< \brief threads inside the critical section
static volatile uint32_t mutex_overlap;     ///< \brief times that count exceeded 1
static struct task_struct *mutex_thr[2];

static void mutex_thread(void *arg)
{
	uint32_t idx = (uint32_t)(uintptr_t)arg;
	for (uint32_t i = 0; i < 10U; ++i) {
		mutex_lock(&test_mutex);
		/// \brief Catch two threads inside at once, which is the only way an increment
		/// can be lost given the read/yield/write below.
		if (__atomic_add_fetch(&mutex_inside, 1U, __ATOMIC_SEQ_CST) > 1U) {
			__atomic_add_fetch(&mutex_overlap, 1U, __ATOMIC_SEQ_CST);
		}
		uint32_t v = mutex_counter;
		thread_yield();   ///< \brief force interleaving
		mutex_counter = v + 1U;
		__atomic_sub_fetch(&mutex_inside, 1U, __ATOMIC_SEQ_CST);
		mutex_unlock(&test_mutex);
		if (idx < 2U) mutex_iters[idx] = i + 1U;
	}
	task_exit(0);
}

/// \brief Yield test: threads should interleave

static volatile uint32_t yield_counter;

static void yield_thread(void *arg)
{
	uint32_t iters = (uint32_t)(uintptr_t)arg;
	for (uint32_t i = 0; i < iters; ++i) {
		__sync_add_and_fetch(&yield_counter, 1U);
		thread_yield();
	}
	task_exit(0);
}

/// \brief Heap concurrency stress (Phase 2 IRQ-safe heap lock)

#define HEAP_STRESS_THREADS 4
#define HEAP_STRESS_ITERS   200

static volatile uint32_t heap_stress_done;
static volatile uint32_t heap_stress_bad;

static void heap_stress_thread(void *arg)
{
	(void)arg;
	for (uint32_t i = 0; i < HEAP_STRESS_ITERS; ++i) {
		uint8_t *a = (uint8_t *)kmalloc(64);
		uint8_t *b = (uint8_t *)kmalloc(256);
		if (!a || !b) {
			__sync_add_and_fetch(&heap_stress_bad, 1U);
		} else {
			uint8_t magic = (uint8_t)((uintptr_t)&a >> 4) ^ (uint8_t)i;
			a[0] = magic; a[63] = (uint8_t)~magic;
			b[0] = magic; b[255] = (uint8_t)~magic;
			/// \brief Keep objects live across migration and free into another CPU's
			/// magazine when the scheduler moves this worker.
			thread_yield();
			if (a[0] != magic || a[63] != (uint8_t)~magic ||
			    b[0] != magic || b[255] != (uint8_t)~magic)
				__sync_add_and_fetch(&heap_stress_bad, 1U);
		}
		kfree(a);
		kfree(b);
		thread_yield();
	}
	__sync_add_and_fetch(&heap_stress_done, 1U);
	task_exit(0);
}

/// \brief Killing a sleeping thread must be final

/// \brief The victim parks on a 40 ms sleep forever, counting the cycles it completes.
/// A 40 ms park is deliberate: a corpse left on the sleep list by a broken
/// unlink, or a corpse the sleeper loop requeues despite THREAD_DEAD (the bug
/// this section was written for — expiry used to set THREAD_READY
/// unconditionally), gets a visit from the expiry loop well inside the test's
/// 200 ms window, and a corpse that runs at all moves the counter.
/// The old shape — one 40 ms sleep followed by the forbidden code — raced
/// itself: the counter started when the victim set a flag, and the test had to
/// observe the flag, yield, and reach sched_kill within 40 ms of guest time.
/// On a 2-CPU TCG boot that is not guaranteed — one USB leg in ~50 booted
/// exactly once with the test thread stalled past the deadline, the victim
/// woke legitimately, ran the "unreachable" code, and the kill landed on an
/// already-dead thread.  Delaying the kill by 100 ms reproduced it on every
/// boot, so the failure was the test's window, not a scheduler resurrection.
/// A cycling victim has no window: the kill lands wherever it lands — parked,
/// mid-cycle, or about to park — and only resurrection can move the counter
/// afterwards.
static volatile uint32_t sleeper_cycles;

static void sleeper_victim(void *arg)
{
	(void)arg;
	for (;;) {
		sched_sleep_ms(40);
		__sync_add_and_fetch(&sleeper_cycles, 1U);
	}
}

/// \brief A kill must not strand a held lock

static volatile uint32_t defer_ready;
static volatile uint32_t defer_release;
static volatile uint32_t defer_done;
static mutex_t defer_mutex = MUTEX_INIT;

static void defer_victim(void *arg)
{
	(void)arg;
	mutex_lock(&defer_mutex);
	defer_ready = 1U;
	while (!defer_release) {
		thread_yield();
	}
	mutex_unlock(&defer_mutex);
	defer_done = 1U;
	task_exit(0);
}

/// \brief Test runner

/// \brief Threads must actually run on more than one CPU

#define SMP_PROBE_THREADS 4
#define SMP_PROBE_ITERS   64
#define SMP_PROBE_TIMEOUT_MS 5000U

static volatile uint32_t s_smp_seen[MAX_CPUS];
static volatile uint32_t s_smp_distinct;
static volatile uint32_t s_smp_finished;

static void smp_probe_thread(void *arg)
{
	(void)arg;
	/// \brief Run long enough to be preempted and possibly migrate, recording every CPU
	/// this thread is observed on.  Stop as soon as a second CPU has been seen by
	/// anyone: the whole point is proving work reaches more than one core, and
	/// the USB boot path is slow enough that spinning past that wastes most of
	/// the smoke test's time budget.
	for (int i = 0; i < SMP_PROBE_ITERS; ++i) {
		uint32_t id = lapic_id();
		if (id < MAX_CPUS && s_smp_seen[id] == 0U) {
			s_smp_seen[id] = 1U;
			__atomic_fetch_add(&s_smp_distinct, 1U, __ATOMIC_SEQ_CST);
		}
		if (i >= 8 && __atomic_load_n(&s_smp_distinct, __ATOMIC_SEQ_CST) > 1U) {
			break;
		}
		thread_yield();
	}
	__atomic_fetch_add(&s_smp_finished, 1U, __ATOMIC_SEQ_CST);
}

/// \brief Every AP used to arm its timer with a period read from its own (zeroed)
/// LAPIC register, which disabled the timer outright, so no AP ever ran a
/// thread and the second core was decorative.  Assert that work really does
/// land on more than one CPU when more than one is online.
///
/// \return No value.
static void test_smp_threads_run_on_all_cpus(void)
{
	uint32_t cpus = smp_cpus_online();

	/// \brief Preemption (and therefore any migration to an AP) needs interrupts.
	///
	/// \param memory Memory region to operate on.
	/// \return Result of type __asm__.
	__asm__ volatile("sti" ::: "memory");

	for (uint32_t i = 0; i < MAX_CPUS; ++i) {
		s_smp_seen[i] = 0U;
	}
	s_smp_distinct = 0U;
	s_smp_finished = 0U;

	for (int i = 0; i < SMP_PROBE_THREADS; ++i) {
		KTEST_ASSERT(thread_create(smp_probe_thread, NULL) != NULL);
	}

	/// \brief Wall-clock bound, not a yield count: with more than one CPU actually
	/// running threads, this thread can burn any fixed number of yields against
	/// itself while the probes make progress elsewhere, so a count says nothing
	/// about how much work has happened.
	uint64_t deadline = apic_now_tsc() + apic_tsc_per_ms() * SMP_PROBE_TIMEOUT_MS;
	while (__atomic_load_n(&s_smp_finished, __ATOMIC_SEQ_CST) < SMP_PROBE_THREADS
	       && apic_now_tsc() < deadline) {
		thread_yield();
	}
	KTEST_ASSERT(__atomic_load_n(&s_smp_finished, __ATOMIC_SEQ_CST) ==
		     SMP_PROBE_THREADS);

	uint32_t distinct = 0;
	for (uint32_t i = 0; i < MAX_CPUS; ++i) {
		if (s_smp_seen[i]) {
			distinct++;
		}
	}

	serial_write("ktest: threads observed on ");
	serial_write_dec(distinct);
	serial_write(" of ");
	serial_write_dec(cpus);
	serial_write(" cpus\n");

	/// \brief With a single CPU online, one is the correct answer.
	if (cpus > 1U && distinct <= 1U) {
		/// \brief Diagnose which CPUs the scheduler was actually serving during
		/// the probe window: the ktrace tail's cpu fields answer whether
		/// the AP ever entered schedule() at all, and the per-CPU quiet
		/// time says whether its timer is even firing.
		sched_report_timer_state();
		ktrace_dump_tail(96);
	}
	if (cpus > 1U) {
		KTEST_ASSERT(distinct > 1U);
	} else {
		KTEST_ASSERT(distinct == 1U);
	}

	__asm__ volatile("cli" ::: "memory");
}

void test_sched_run(void)
{
	ktest_suite("sched");
	/// \brief Scheduler-event tracing only for this suite's window: the events flood
	/// the ring in microseconds, and their failure dump (smp distribution)
	/// needs them.  The low-volume mutex/lifecycle events run always.
	ktrace_set_sched(1);

	/// \brief Thread completion
	completion_count = 0;
	for (uint32_t i = 0; i < NUM_THREADS; ++i) {
		thread_create(counter_thread, NULL);
	}

	/// \brief Enable interrupts so the APIC timer can drive scheduling.
	///
	/// \param memory Memory region to operate on.
	/// \return Result of type __asm__.
	__asm__ volatile("sti" ::: "memory");

	/// \brief Wait until all threads have exited.
	KTEST_WAIT_MS(completion_count >= NUM_THREADS, KTEST_WAIT_WW);

	__asm__ volatile("cli" ::: "memory");
	KTEST_ASSERT(completion_count == NUM_THREADS);

	/// \brief Mutex-protected counter
	mutex_counter = 0;
	mutex_iters[0] = mutex_iters[1] = 0;
	mutex_inside = 0;
	mutex_overlap = 0;

	__asm__ volatile("sti" ::: "memory");
	mutex_thr[0] = thread_create(mutex_thread, (void *)(uintptr_t)0U);
	mutex_thr[1] = thread_create(mutex_thread, (void *)(uintptr_t)1U);

	/// \brief Yield this thread so the mutex threads can run.
	KTEST_WAIT_MS(mutex_counter >= 20U, KTEST_WAIT_WW);
	__asm__ volatile("cli" ::: "memory");
	/// \brief Report what the participants were doing, so the known intermittent
	/// failure arrives with evidence rather than just a count.
	if (mutex_counter != 20U) {
		serial_write("ktest: mutex counter="); serial_write_dec(mutex_counter);
		serial_write(" iters=");  serial_write_dec(mutex_iters[0]);
		serial_write("/");        serial_write_dec(mutex_iters[1]);
		serial_write(" overlap="); serial_write_dec(mutex_overlap);
		serial_write(" inside=");  serial_write_dec(mutex_inside);
		serial_write("\n");
		for (int i = 0; i < 2; ++i) {
			struct task_struct *t = mutex_thr[i];
			serial_write("ktest:   thr"); serial_write_dec((uint64_t)i);
			if (t) {
				serial_write(" tid=");    serial_write_dec(t->pid);
				serial_write(" state=");  serial_write_dec((uint64_t)t->state);
				serial_write(" on_cpu="); serial_write_dec((uint64_t)t->on_cpu);
				serial_write(" locks=");  serial_write_dec((uint64_t)t->locks_held);
			}
			serial_write("\n");
		}
		serial_write("ktest:   mutex locked=");
		serial_write_dec(test_mutex.locked);
		serial_write(" owner_pid=");
		serial_write_dec(test_mutex.owner ? (uint64_t)test_mutex.owner->pid : 9999);
		serial_write(" waiters=");
		uint32_t nw = 0;
		for (struct task_struct *w = test_mutex.waiters; w && nw < 8; w = w->mutex_next, ++nw) {
			serial_write("tid"); serial_write_dec((uint64_t)w->pid); serial_write(" ");
		}
		if (nw == 0) serial_write("(none)");
		serial_write("\n");
		/// \brief The audit's prescribed next step: what the scheduler and mutex
		/// actually did, not a post-mortem sample.
		ktrace_dump_tail(96);
	}
	KTEST_ASSERT(mutex_counter == 20U);

	/// \brief Yield interleaving
	yield_counter = 0;

	__asm__ volatile("sti" ::: "memory");
	thread_create(yield_thread, (void *)(uintptr_t)5U);
	thread_create(yield_thread, (void *)(uintptr_t)5U);

	KTEST_WAIT_MS(yield_counter >= 10U, KTEST_WAIT_WW);
	__asm__ volatile("cli" ::: "memory");
	KTEST_ASSERT(yield_counter == 10U);

	/// \brief Heap concurrency stress
	/// Several threads hammer kmalloc/kfree while the timer ISR's deferred
	/// reaper also calls kfree. If the heap lock weren't IRQ-safe, a thread
	/// preempted mid-allocation would deadlock the ISR on the same CPU and
	/// this loop would hang (smoke test timeout).
	heap_stress_done = 0;
	heap_stress_bad  = 0;

	__asm__ volatile("sti" ::: "memory");
	for (uint32_t i = 0; i < HEAP_STRESS_THREADS; ++i) {
		thread_create(heap_stress_thread, NULL);
	}
	KTEST_WAIT_MS(heap_stress_done >= HEAP_STRESS_THREADS, KTEST_WAIT_WW);
	__asm__ volatile("cli" ::: "memory");
	if (heap_stress_done != HEAP_STRESS_THREADS) {
		sched_report_timer_state();
	}
	KTEST_ASSERT(heap_stress_done == HEAP_STRESS_THREADS);
	KTEST_ASSERT(heap_stress_bad == 0U);

	/// \brief THREAD_DEAD is terminal, even for a sleeper
	sleeper_cycles = 0;

	__asm__ volatile("sti" ::: "memory");
	struct task_struct *victim = thread_create(sleeper_victim, NULL);
	KTEST_ASSERT(victim != NULL);
	/// \brief One completed park-and-wake cycle proves the victim really sleeps.
	KTEST_WAIT_MS(sleeper_cycles >= 1U, KTEST_WAIT_WW);
	/// \brief Let it settle back onto the sleep list, so the kill usually exercises
	/// the sleeper-unlink path rather than the kill-while-running one.
	for (uint32_t i = 0; i < 8U; ++i) {
		thread_yield();
	}
	KTEST_ASSERT(sched_kill(victim) == true);
	/// \brief Sleep well past one whole cycle: a corpse resurrected by any path —
	/// expiry requeueing it, a sleep overwriting THREAD_DEAD, a kill that does
	/// nothing — keeps cycling every 40 ms.
	uint32_t snap = sleeper_cycles;
	sched_sleep_ms(200);
	__asm__ volatile("cli" ::: "memory");
	/// \brief The victim runs on the other CPU, so the kill can land mid-cycle: it
	/// then finishes the cycle it is in — at most +1 — before its next
	/// sched_sleep_ms refuses a dead thread and it never runs again.  A real
	/// resurrection manages ~5 cycles in this window; 1 is the price of
	/// shooting a running thread, 0 is the parked case.
KTEST_ASSERT(sleeper_cycles - snap <= 1U);
	/// \brief A voluntary yield is not a timer interrupt
	/// Both used to arrive on vector 0x20, so g_ticks counted yields as ticks (and
	/// every yield sent the LAPIC an end-of-interrupt for something it had never
	/// delivered).  Yields now come in on their own vector: a few thousand of them
	/// must barely move the tick count, where before each one added exactly 1.
	///
	/// \param memory Memory region to operate on.
	/// \return Result of type __asm__.
	__asm__ volatile("sti" ::: "memory");
	uint64_t ticks_before = sched_ticks();
	for (uint32_t i = 0; i < 2000U; ++i) {
		thread_yield();
	}
	uint64_t ticks_delta = sched_ticks() - ticks_before;
	__asm__ volatile("cli" ::: "memory");
	/// \brief Real interrupts in that window are on the order of tens per CPU at ~1 kHz;
	/// the bound is loose, but it fails hard (delta >= 2000) if yields are counted.
KTEST_ASSERT(ticks_delta < 500U);
	/// \brief The NMI watchdog probe lands, and reports what it landed on
	/// The probe (nmi_probe.c) exists to classify the ~2-in-100-boots failure
	/// where one CPU stops taking timer interrupts; it is only as trustworthy
	/// as its record.  Fire it at this CPU with interrupts disabled — where the
	/// timer tick must show up pending in IRR, the exact signature it must
	/// read off a stuck CPU — then with interrupts enabled, then at every
	/// other CPU, which are the ones it will actually be diagnosing.
	{
		nmi_probe_record_t rec;
		bool landed = false;
		uint64_t deadline;
		uint64_t before;
		uint32_t me = lapic_id();

		__asm__ volatile("cli" ::: "memory");
		/// \brief Latch a pending tick: burn 2 ms with IF clear, longer than the
		/// ~1 kHz period.
		deadline = apic_now_tsc() + 2U * apic_tsc_per_ms();
		while (apic_now_tsc() < deadline) { }
		before = nmi_probe_seq(me);
		nmi_probe_send(me);
		deadline = apic_now_tsc() + 3U * apic_tsc_per_ms();
		while (apic_now_tsc() < deadline &&
		       !(landed = nmi_probe_read(me, before, &rec))) { }
		KTEST_ASSERT(landed);
		KTEST_ASSERT(rec.rip != 0);
		/// \brief The NMI landed despite IF clear, and the frame says so.
		KTEST_ASSERT((rec.rflags & (1U << 9U)) == 0U);
		/// \brief The tick the burn latched is pending but undelivered.
		KTEST_ASSERT(rec.irr[APIC_TIMER_VECTOR / 32U] &
		             (1U << (APIC_TIMER_VECTOR % 32U)));

		/// \brief With interrupts enabled the probe must land too.  Where exactly
		/// the NMI finds this CPU is timing (a timer ISR may be running),
		/// so only the landing itself is asserted.
		///
		/// \param memory Memory region to operate on.
		/// \return Result of type __asm__.
		__asm__ volatile("sti" ::: "memory");
		before = nmi_probe_seq(me);
		nmi_probe_send(me);
		deadline = apic_now_tsc() + 3U * apic_tsc_per_ms();
		landed = false;
		while (apic_now_tsc() < deadline &&
		       !(landed = nmi_probe_read(me, before, &rec))) { }
		KTEST_ASSERT(landed);
		KTEST_ASSERT(rec.rip != 0);

		/// \brief And every other CPU must answer, whatever it is running.
		for (uint32_t c = 0; c < smp_cpus_online() && c < 64u; c++) {
			if (c == me) continue;
			before = nmi_probe_seq(c);
			nmi_probe_send(c);
			deadline = apic_now_tsc() + 3U * apic_tsc_per_ms();
			landed = false;
			while (apic_now_tsc() < deadline &&
			       !(landed = nmi_probe_read(c, before, &rec))) { }
			KTEST_ASSERT(landed);
			KTEST_ASSERT(rec.rip != 0);
		}
	}

	/// \brief Killing a lock holder is deferred, not immediate
	/// Stopping a thread dead while it holds a mutex left that mutex locked
	/// forever, and a victim killed inside the VFS wedged the filesystem for every
	/// other process.  sched_kill must refuse, letting the thread reach a point
	/// where it holds nothing.
	defer_ready = defer_release = defer_done = 0;

	__asm__ volatile("sti" ::: "memory");
	struct task_struct *holder = thread_create(defer_victim, NULL);
	KTEST_ASSERT(holder != NULL);
	KTEST_WAIT_MS(defer_ready, KTEST_WAIT_WW);
	/// \brief The victim is holding defer_mutex at this point.
	KTEST_ASSERT(sched_kill(holder) == false);   ///< \brief deferred
	KTEST_ASSERT((holder->flags & TASK_F_KILL_PENDING));
	KTEST_ASSERT(holder->state != THREAD_DEAD);  ///< \brief still alive to unlock

	defer_release = 1U;
	KTEST_WAIT_MS(defer_done, KTEST_WAIT_WW);
	__asm__ volatile("cli" ::: "memory");
	/// \brief It released the mutex on its way out, so the lock is usable again — this is
	/// the assertion the filesystem wedge would have failed.
	KTEST_ASSERT(mutex_try_lock(&defer_mutex));
	mutex_unlock(&defer_mutex);

	/// \brief Concurrent get/put must preserve the main thread's final reference.
	uint64_t ref_phys = pmm_alloc_page();
	KTEST_ASSERT(ref_phys != PMM_ALLOC_FAILED);
	if (ref_phys != PMM_ALLOC_FAILED) {
		struct page *ref_page = pfn_to_page(ref_phys / OS_PAGE_SIZE);
		uint32_t launched = 0;
		__atomic_store_n(&page_refs_done, 0U, __ATOMIC_RELAXED);
		__atomic_store_n(&page_alloc_bad, 0U, __ATOMIC_RELAXED);
		__asm__ volatile("sti" ::: "memory");
		for (uint32_t i = 0; i < 4U; ++i) {
			get_page(ref_page);
			struct task_struct *worker = thread_create(page_refs_worker, ref_page);
			KTEST_ASSERT(worker != NULL);
			if (worker != NULL) {
				++launched;
			} else {
				put_page(ref_page);
			}
		}
		KTEST_WAIT_MS(__atomic_load_n(&page_refs_done, __ATOMIC_ACQUIRE) ==
			      launched, KTEST_WAIT_WW);
		bool finished = __atomic_load_n(&page_refs_done, __ATOMIC_ACQUIRE) ==
				launched;
		KTEST_ASSERT(finished);
		if (finished) {
			KTEST_ASSERT(page_count(ref_page) == 1U);
			KTEST_ASSERT(__atomic_load_n(&page_alloc_bad, __ATOMIC_RELAXED) == 0U);
		}
		/// \brief Worker-owned references also make the timeout path safe.
		put_page(ref_page);
	}

	test_smp_threads_run_on_all_cpus();
	ktrace_set_sched(0);
}
