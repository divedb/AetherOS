#include "mm/vmalloc.h"
#include "sched/sched.h"

#include <stddef.h>
#include <stdint.h>

#include "arch/x86_64/apic.h"
#include "arch/x86_64/nmi_probe.h"
#include "arch/x86_64/smp.h"
#include "task/task.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/tss.h"
#include "core/panic.h"
#include "drivers/tty/serial/serial.h"
#include "mm/heap.h"
#include "mm/mm.h"
#include "mm/vmm.h"
#include "task/task.h"
#include "core/spinlock.h"
#include "test/ktrace.h"

#define MAX_CPUS 64

/// \brief Declared in sched_asm.asm.
///
/// \return No value.
extern void apic_timer_isr(void);
extern void sched_yield_isr(void);
extern void sched_idle_loop(void);

/// \brief Run queue

static spinlock_t rq_lock = SPINLOCK_INIT;
static struct task_struct *rq_head;
static struct task_struct *rq_tail;
/// \brief Entries currently queued, so rq_take can bound how far it rotates.
static uint32_t rq_len;

/// \brief Timer interrupts taken, summed across CPUs — so still not a wall clock, since
/// every CPU contributes its own.  Voluntary yields no longer inflate it (they come
/// in on a separate vector), but sleep deadlines use the TSC regardless.
static volatile uint64_t g_ticks;
static struct task_struct *sleep_head;  ///< \brief protected by rq_lock

/// \brief Threads killed while off-CPU, waiting to be freed by the next tick.  A thread
/// that dies while running is handled by reap_pending[cpu] instead: it is still
/// executing on its own stack, so it cannot be freed until it has switched off.
/// Protected by rq_lock.
static struct task_struct *zombie_head;

/// \brief Unlink t from the sleep list if it is on it.  Returns true if it was — the
/// caller then knows the thread was blocked in sched_sleep_ms and is therefore on
/// no other queue, which is what makes it safe to free.  Caller holds rq_lock.
///
/// \param t T.
/// \return true if it was — the caller then knows the thread was blocked in sched_sleep_ms and is therefore on no other queue, which is what makes it safe to free.
static bool sleep_unlink_locked(struct task_struct *t)
{
	for (struct task_struct **sp = &sleep_head; *sp; sp = &(*sp)->sleep_next) {
		if (*sp == t) {
			*sp = t->sleep_next;
			t->sleep_next = NULL;
			return true;
		}
	}
	return false;
}

static void rq_add(struct task_struct *t)
{
	rq_len++;
	t->run_next = NULL;
	if (rq_tail) {
		rq_tail->run_next = t;
	} else {
		rq_head = t;
	}
	rq_tail = t;
	ktrace(KTRACE_RQADD, t->pid, 0);
}

/// \brief Take the first runnable thread that is not still switching off some *other*
/// CPU.  A thread stays on_cpu until that CPU's sched_finish_switch runs, a
/// window of a few instructions; rotating it to the back is cheaper than
/// spinning, and the caller falls back to the idle thread if every entry is
/// busy.
/// `self` is the thread this CPU is switching away from.  It was just requeued
/// and still has on_cpu set, but picking it is safe -- schedule() then leaves the
/// stack untouched, because there is no switch at all when next == cur.  Without
/// this exception a single runnable thread would skip itself and drop to idle on
/// every tick.
///
/// \param self Self.
/// \return Result of type struct task_struct *.
static struct task_struct *rq_take(struct task_struct *self)
{
	uint32_t scanned = 0;
	uint32_t queued  = rq_len;

	while (rq_head != NULL && scanned < queued) {
		struct task_struct *t = rq_head;
		rq_head = t->run_next;
		if (rq_head == NULL) {
			rq_tail = NULL;
		}
		t->run_next = NULL;
		rq_len--;

		if (!t->on_cpu || t == self) {
			ktrace(KTRACE_RQTAKE, t->pid, 0);
			return t;
		}
		/// \brief Still on another CPU's stack: put it back and try the next.
		rq_add(t);
		scanned++;
	}
	return NULL;
}

/// \brief Per-CPU state

/// \brief The thread this CPU switched away from on its last pass through schedule(),
/// whose on_cpu flag may only be cleared once we are genuinely off its stack.
/// See sched_finish_switch.
static struct task_struct *prev_off_cpu[MAX_CPUS];

static struct task_struct *cpu_current[MAX_CPUS];
static struct task_struct *cpu_idle[MAX_CPUS];

/// \brief The user address space loaded on each CPU's CR3 — lazily kept while
/// kernel threads run (lazy TLB), so returning to the same user thread skips
/// the CR3 write entirely.  A reference is held for as long as the mm stays
/// loaded, which is what lets teardown never free page tables still in use:
/// the last mm_put only runs once the CPU has switched the mm out.  NULL is
/// "kernel space" — no user half was ever loaded.
static struct mm *cpu_mm[MAX_CPUS];

/// \brief TSC of the last real timer interrupt each CPU took, for failure
/// diagnostics: a CPU whose delta keeps growing is not scheduling at all
/// (timer dead, or spinning with IF clear) rather than merely busy.
static uint64_t cpu_last_tick_tsc[MAX_CPUS];

/// \brief Dead thread waiting to be freed on the next tick (we can't free a thread's
/// kstack while still running on it; deferring one tick ensures we've switched).
static struct task_struct *reap_pending[MAX_CPUS];

/// \brief The executing CPU's LAPIC ID, validated as a per-CPU array index.  smp_init
/// refuses to start an AP whose LAPIC ID is >= MAX_CPUS and sched_init rejects
/// such a BSP, so an out-of-range ID reaching here is a bug rather than normal
/// topology — fail loudly instead of corrupting memory past the arrays.
///
/// \return Result of type uint32_t.
static uint32_t current_cpu_id(void)
{
	uint32_t id = lapic_id();
	if (id >= MAX_CPUS) {
		panic("sched: LAPIC ID exceeds MAX_CPUS");
	}
	return id;
}

/// \brief Public API
///
/// \return No value.

void sched_init(void)
{
	/// \brief Install the APIC timer ISR, and the voluntary-yield entry point on its own
	/// vector so a yield is not mistaken for a delivered interrupt.
	idt_install_gate(APIC_TIMER_VECTOR, apic_timer_isr, 0);
	idt_install_gate(SCHED_YIELD_VECTOR, sched_yield_isr, 0);

	/// \brief Register the BSP as thread 0.
	struct task_struct *bsp = thread_create_current();
	uint32_t cpu = current_cpu_id();
	cpu_current[cpu] = bsp;
	bsp->on_cpu = true;

	/// \brief Create the BSP idle thread (not added to run queue).
	cpu_idle[cpu] = thread_create_idle();

	/// \brief Set up per-CPU GS-base data for SYSCALL/SYSRET.
	cpu_local_init(cpu);

	/// \brief tss_init ran before the LAPIC was mapped, so it could not record which
	/// CPU owns slot 0.  Do it now: tss_set_rsp0 looks the running CPU up in
	/// this mapping, and it must be in place before any user thread is
	/// dispatched.
	tss_bind_current(0);

	serial_write("sched: init cpu=");
	serial_write_dec(cpu);
	serial_write(" bsp_pid=");
	serial_write_dec(bsp->pid);
	serial_write("\n");
}

/// \brief rq_lock is IRQ-safe: sched_tick takes it from the APIC timer ISR, so a thread
/// preempted while holding it would deadlock the ISR on the same CPU.
///
/// \param t T.
/// \return No value.
void sched_add(struct task_struct *t)
{
	uint64_t f = spinlock_acquire_irqsave(&rq_lock);
	rq_add(t);
	spinlock_release_irqrestore(&rq_lock, f);
}

struct task_struct *task_current(void)
{
	return cpu_current[current_cpu_id()];
}

struct task_struct *task_current_process(void)
{
	struct task_struct *t = task_current();
	if (!t || t->mm == NULL) return NULL;
	return t;
}

bool sched_wake(struct task_struct *t)
{
	/// \brief Wait until the thread has left its CPU before making it runnable.  A
	/// thread blocks by setting BLOCKED, dropping its lock, then yielding via
	/// int $SCHED_YIELD_VECTOR; a waker on another CPU can run in that window.  Enqueuing the
	/// thread before it has saved its context would let a third CPU resume it on
	/// its still-live stack.  sched_tick clears on_cpu once the context is saved;
	/// callers only wake already-blocked threads, so this spins briefly.
	while (t->on_cpu) {
		__asm__ volatile("pause" ::: "memory");
	}
	uint64_t f = spinlock_acquire_irqsave(&rq_lock);
	/// \brief Only a BLOCKED thread may be made runnable, and this is the single place
	/// that decides it.  Two cases the old unconditional store got wrong:
	/// THREAD_DEAD is terminal, so a killed thread must never be resurrected by
	/// a mutex_unlock or an exit notification that still holds a pointer to it;
	/// and a thread already READY (woken by another source — a wait queue and a
	/// sleep deadline can both fire) must not be enqueued a second time.
	bool woke = false;
	if (t->state == THREAD_BLOCKED) {
		sleep_unlink_locked(t);
		t->state = THREAD_READY;
		rq_add(t);
		woke = true;
	}
	spinlock_release_irqrestore(&rq_lock, f);
	ktrace(KTRACE_WAKE, t->pid, woke ? 1u : 0u);
	/// \brief Reported so a caller that must not lose the wakeup -- mutex_unlock, which
	/// has already released the lock -- can try the next waiter rather than
	/// assume this one took it.
	return woke;
}

/// \brief Terminate a thread that may be blocked, sleeping, or running on another CPU.
/// Taking rq_lock (rather than storing THREAD_DEAD from thread context, as
/// process_kill used to) means this cannot race a state transition in sched_tick,
/// and lets us pull a sleeper off the sleep list in the same breath — otherwise
/// the deadline would later fire and hand the corpse back to the run queue.
///
/// \param t T.
/// \return Result of type bool.
bool sched_kill(struct task_struct *t)
{
	if (!t) return true;
	uint64_t f = spinlock_acquire_irqsave(&rq_lock);
	if (t->state == THREAD_DEAD) {
		spinlock_release_irqrestore(&rq_lock, f);
		return true;
	}
	ktrace(KTRACE_KILL, t->pid, 0);
	/// \brief Never kill a thread that holds a kernel lock.  Stopping it dead left the
	/// lock held forever — a victim killed inside the VFS wedged the filesystem for
	/// every other process — and releasing the lock on its behalf would be worse,
	/// publishing whatever half-finished state the operation was in.  Instead flag
	/// it: the syscall runs to completion, releases everything, and the thread dies
	/// on the way out (see syscall_dispatch).
	if (t->locks_held > 0) {
		t->flags |= TASK_F_KILL_PENDING;
		spinlock_release_irqrestore(&rq_lock, f);
		serial_write("sched: kill deferred to syscall return (holds a lock)\n");
		return false;
	}
	bool was_sleeping = sleep_unlink_locked(t);
	bool blocked      = (t->state == THREAD_BLOCKED);
	t->state = THREAD_DEAD;
	/// \brief Free it here only if it was purely asleep, i.e. on the sleep list and on no
	/// wait queue: nothing else then holds a pointer to it.  A thread linked in a
	/// mutex or process wait queue (via wait_next) stays allocated and simply never
	/// runs again — sched_wake refuses a DEAD thread, so whoever pops it later just
	/// drops it.  Freeing it instead would leave that queue pointing into freed
	/// memory.  The struct and its 64 KiB stack leak: a bounded, deliberate cost
	/// next to the use-after-free the old code produced.  A RUNNING or READY thread
	/// is reaped by sched_tick, which already handles both.
	if (was_sleeping && !(t->flags & TASK_F_ON_WAITQ) && !t->on_cpu) {
		t->sleep_next = zombie_head;
		zombie_head   = t;
	} else if (blocked) {
		serial_write("sched: killed a thread blocked in a wait queue; "
		             "struct and stack leaked\n");
	}
	spinlock_release_irqrestore(&rq_lock, f);
	return true;
}

/// \brief Shared body of both scheduler entry points.  from_timer distinguishes a real
/// APIC timer interrupt from a voluntary `int $SCHED_YIELD_VECTOR`: only the former
/// advances the tick count and owes the LAPIC an end-of-interrupt.
///
/// \param old_rsp Old rsp.
/// \param from_timer From timer.
/// \return Result of type uint64_t.
static uint64_t schedule(uint64_t old_rsp, bool from_timer)
{
	uint32_t cpu = current_cpu_id();

	/// \brief Free any thread that died during the previous tick.  We deferred this
	/// because we couldn't kfree a stack while still running on it.
	if (reap_pending[cpu] != NULL) {
		struct task_struct *dead = reap_pending[cpu];
		reap_pending[cpu] = NULL;
		/// \brief Tear down the user address space here rather than in sys_exit:
		/// by now CR3 has been switched to another thread, so the dead
		/// thread's PML4 and page tables are no longer the active CR3 and
		/// are safe to free.  Covers exit, kill, and segfault uniformly.
		if (dead->mm != NULL) {
			mm_put(dead->mm);
			dead->mm = NULL;
		}
		vfree(dead->kstack);
		/// \brief Kernel tasks are never published: free the struct outright.
		/// A user task's struct belongs to the process table — mark the
		/// stack released and let task_release_stack free it once the table
		/// slot and all find_ref references are also gone.
		if (dead->flags & TASK_F_KTHREAD) {
			kfree(dead);
		} else {
			task_release_stack(dead);
		}
	}

	/// \brief Free one thread that was killed while off-CPU (see sched_kill).  One per
	/// tick keeps this off the hot path and bounded; the list drains as ticks
	/// pass.  Plain acquire: the ISR path already runs with IF clear.
	{
		spinlock_acquire(&rq_lock);
		struct task_struct *z = zombie_head;
		if (z != NULL) {
			zombie_head   = z->sleep_next;
			z->sleep_next = NULL;
		}
		spinlock_release(&rq_lock);
		if (z != NULL) {
			if (z->mm != NULL) {
				mm_put(z->mm);
				z->mm = NULL;
			}
			vfree(z->kstack);
			if (z->flags & TASK_F_KTHREAD) {
				kfree(z);
			} else {
				task_release_stack(z);
			}
		}
	}

	struct task_struct *cur = cpu_current[cpu];
	cur->rsp = old_rsp;

	/// \brief Only a real interrupt is acknowledged.  Doing this for a software
	/// `int` would retire whatever the LAPIC actually had in service.
	if (from_timer) {
		lapic_eoi();
	}

	/// \brief Plain acquire: we are on the ISR path, so IF is already clear and the
	/// irqsave variant would only add a redundant pushfq/popfq to the hottest
	/// path in the kernel.  Every thread-context taker uses the irqsave form.
	spinlock_acquire(&rq_lock);

	/// \brief Count only real timer interrupts, and wake any sleeper whose deadline has
	/// passed on the real clock (a voluntary yield is as good a moment as any).
	if (from_timer) {
		g_ticks++;
		cpu_last_tick_tsc[cpu] = apic_now_tsc();
	}
	uint64_t now_tsc = apic_now_tsc();
	struct task_struct **sp = &sleep_head;
	while (*sp) {
		struct task_struct *st = *sp;
		if (st->sleep_deadline <= now_tsc) {
			/// \brief A thread whose deadline has already passed may still be running on
			/// another CPU.  sched_sleep_ms marks itself BLOCKED and links itself
			/// here while it is still executing, and only then yields; a sleep of
			/// 0 ms — which sys_sleep passes straight through from userspace — is
			/// already expired inside that window.  Requeueing it there would
			/// dispatch a thread that has not yet saved its context, putting two
			/// CPUs on one kernel stack.  Leave it linked and collect it on a
			/// later tick, once it has switched off.  sched_wake guards the same
			/// hazard by spinning on on_cpu before it enqueues.
			/// `st != cur` matters: when the sleeper is the thread that just
			/// yielded into this very scheduler, its context is already saved
			/// (cur->rsp was written at the top of schedule()), so requeueing it
			/// is safe and it simply continues.  Holding that case back would
			/// cost every zero-length sleep a full tick of latency.
			if (st->on_cpu && st != cur && st->state == THREAD_BLOCKED) {
				sp = &st->sleep_next;
				continue;
			}
			*sp = st->sleep_next;
			st->sleep_next = NULL;
			/// \brief Unlink unconditionally, but only a still-BLOCKED thread goes
			/// back on the run queue.  A DEAD one was killed while sleeping
			/// and must stay dead — re-queueing it used to resurrect a
			/// process whose struct the parent's waitpid had already freed,
			/// and it resumed user code through a dangling pointer.  A thread
			/// already READY was woken by another source and is queued.
			if (st->state == THREAD_BLOCKED) {
				st->state = THREAD_READY;
				rq_add(st);
				ktrace(KTRACE_SLEEPWAKE, st->pid, 0);
			} else if (st->state == THREAD_DEAD && !st->on_cpu) {
				st->sleep_next = zombie_head;
				zombie_head    = st;
			}
		} else {
			sp = &st->sleep_next;
		}
	}

	/// \brief Re-enqueue current thread only if it was preempted while RUNNING.
	if (cur->state == THREAD_RUNNING && !(cur->flags & TASK_F_IDLE)) {
		cur->state = THREAD_READY;
		rq_add(cur);
		ktrace(KTRACE_REQUEUE, cur->pid, 0);
	} else if (cur->state == THREAD_DEAD) {
		/// \brief Don't re-queue; schedule for deferred free next tick.
		reap_pending[cpu] = cur;
		ktrace(KTRACE_REAPSET, cur->pid, 0);
	}

	/// \brief Never dispatch a corpse.  A thread killed while sitting READY in the run
	/// queue is still linked here; dispatching it would iretq straight back into
	/// a process that has already been torn down.  Drop it and take the next.
	struct task_struct *next = rq_take(cur);
	while (next != NULL && next->state == THREAD_DEAD) {
		if (!next->on_cpu) {
			next->sleep_next = zombie_head;
			zombie_head      = next;
		}
		next = rq_take(cur);
	}
	if (next == NULL) {
		next = cpu_idle[cpu];
	}
	next->state      = THREAD_RUNNING;
	/// \brief Do NOT clear cur->on_cpu here.  schedule() is still executing *on cur's
	/// kernel stack* -- the switch happens when the assembly stub does
	/// `mov rsp, rax` after this returns, and the C epilogue below uses that
	/// stack until then.  Publishing cur as no longer on-CPU while another CPU
	/// can immediately dequeue and resume it put two CPUs on one kernel stack,
	/// which corrupted the frame and double-faulted.  Hand it to
	/// sched_finish_switch, which the stub calls once we are off the stack.
	if (cur != next) {
		prev_off_cpu[cpu] = cur;
	}
	next->on_cpu     = true;
	cpu_current[cpu] = next;
	ktrace(KTRACE_DISPATCH, cur->pid, next->pid);

	spinlock_release(&rq_lock);

	/// \brief Swap x87/SSE state.  Only on a real switch: fxsave/fxrstor against the
	/// same thread would be pure cost.  Done here, after rq_lock is dropped and
	/// before the stub loads the new stack, because both threads' structs are
	/// still valid at this point (a dead `cur` is not freed until the next tick).
	/// The kernel builds -mgeneral-regs-only so it never clobbers this state
	/// itself; user code does, which is what makes the swap necessary.
	if (cur != next) {
		__asm__ volatile("fxsave64 (%0)" : : "r"(cur->fpu)  : "memory");
		__asm__ volatile("fxrstor64 (%0)" : : "r"(next->fpu) : "memory");
	}

	/// \brief Update TSS rsp0 and the address space when entering a user thread.
	/// A kernel thread keeps whatever mm the CPU last ran (lazy TLB): the
	/// user half's translations stay cached and cpu_mask keeps this CPU a
	/// valid shootdown target, and the held reference keeps the page tables
	/// alive for as long as they are loaded.
	if (next->mm != NULL && next->cr3 != 0) {
		tss_set_rsp0(next->kstack_top);
		cpu_local_data[cpu].kernel_rsp = next->kstack_top;
		struct mm *want = next->mm;
		if (cpu_mm[cpu] != want) {
			struct mm *old = cpu_mm[cpu];
			if (want != NULL) {
				mm_get(want);
				/// \brief Publish membership BEFORE the load — the safe
				/// order for shootdown targeting (over-reports at worst).
				mm_cpu_enter(want, cpu);
			}
			vmm_space_switch(next->cr3);
			if (want != NULL) {
				/// \brief The fresh load already subsumes any flush a
				/// shooter requested while we were away.
				mm_flush_test_and_clear(want, cpu);
			}
			if (old != NULL) {
				mm_cpu_leave(old, cpu);
				mm_put(old);
			}
			cpu_mm[cpu] = want;
		} else if (want != NULL && mm_flush_test_and_clear(want, cpu)) {
			/// \brief Same-mm resume after a lazy kernel interlude: a
			/// shooter invalidated while we ran something else, so the
			/// stale entries the lazy path kept must go after all.
			vmm_space_switch(next->cr3);
		}
	}

	/// \brief active_mm mirrors what is actually loaded on this CPU — for a
	/// user task it equals mm; for a kernel task it records the lazily
	/// borrowed cpu_mm (Linux's active_mm semantics: borrowed, not owned —
	/// the cpu_mm slot holds the reference).
	next->active_mm = cpu_mm[cpu];

	return next->rsp;
}

/// \brief exec() swapped the running thread's address space behind the
/// scheduler's back: adopt `new_mm` as this CPU's loaded mm, retiring the
/// lazily-held previous one.  Call with the new CR3 already loaded and
/// interrupts off (the caller commits both in one window).
///
/// \param new_mm New mm.
/// \return No value.
void sched_mm_replaced(struct mm *new_mm)
{
	uint32_t cpu = current_cpu_id();
	struct mm *old = cpu_mm[cpu];
	if (old == new_mm) {
		return;
	}
	if (new_mm != NULL) {
		mm_get(new_mm);
		mm_cpu_enter(new_mm, cpu);
	}
	if (old != NULL) {
		mm_cpu_leave(old, cpu);
		mm_put(old);
	}
	cpu_mm[cpu] = new_mm;
	struct task_struct *cur = task_current();
	if (cur != NULL) cur->active_mm = new_mm;
}

uint64_t sched_ticks(void)
{
	return g_ticks;
}

/// \brief Milliseconds since CPU `cpu` last took a timer interrupt (saturating).
///
/// \param cpu CPU to operate on.
/// \return Result of type uint64_t.
uint64_t sched_cpu_quiet_ms(uint32_t cpu)
{
	if (cpu >= MAX_CPUS || cpu_last_tick_tsc[cpu] == 0) return UINT64_MAX;
	uint64_t per_ms = apic_tsc_per_ms();
	if (per_ms == 0) return UINT64_MAX;
	uint64_t delta = apic_now_tsc() - cpu_last_tick_tsc[cpu];
	return delta / per_ms;
}

/// \brief Print per-CPU timer health for the failure diagnostics, and for any CPU quiet
/// past the threshold fire the NMI watchdog probe from this (healthy) one.  The
/// ~2-in-100-boots class this exists for is described in
/// docs/audit-2026-08-14.md: one CPU stops taking timer interrupts entirely and
/// every thread it was running strands.  Quiet time alone cannot say why -- a
/// CPU spinning with interrupts disabled, a CPU stuck inside a handler that
/// never EOIs, and a dead LAPIC timer all look identical from here -- but an
/// NMI lands no matter which it is, and its report names the cause.  The
/// threshold is generous: a healthy CPU's quiet time is its tick interval, one
/// millisecond.
///
/// \return No value.
void sched_report_timer_state(void)
{
	uint32_t cpus = smp_cpus_online();
	for (uint32_t c = 0; c < cpus && c < MAX_CPUS; ++c) {
		uint64_t q = sched_cpu_quiet_ms(c);
		serial_write("ktest:   cpu");
		serial_write_dec(c);
		serial_write(" quiet_ms=");
		serial_write_dec(q);
		serial_write("\n");
		/// \brief UINT64_MAX means the CPU has never taken a tick, which past early
		/// boot is the failure in its purest form -- probe it too.
		if (q == UINT64_MAX || q > 200U) {
			nmi_probe_report(c);
		}
	}
}

uint64_t sched_tick(uint64_t old_rsp)
{
	return schedule(old_rsp, true);
}

uint64_t sched_yield_tick(uint64_t old_rsp)
{
	return schedule(old_rsp, false);
}

void sched_sleep_ms(uint64_t ms)
{
	struct task_struct *t = task_current();
	if (!t || (t->flags & TASK_F_IDLE)) return;

	uint64_t f = spinlock_acquire_irqsave(&rq_lock);
	/// \brief THREAD_DEAD is terminal, and this is one of the two places that used to
	/// quietly break that.  A thread killed after it entered this function but
	/// before it reached here had its DEAD state overwritten with BLOCKED, so it
	/// went on the sleep list, its deadline expired, the sleeper loop promoted it
	/// back to READY, and the corpse resumed and ran the code after its sleep.
	/// Don't sleep a dead thread: return and let it die at the next reschedule.
	if (t->state == THREAD_DEAD) {
		spinlock_release_irqrestore(&rq_lock, f);
		SCHED_YIELD();
		return;
	}
	/// \brief Deadline on the monotonic clock.  This used to be `g_ticks + ms`, which
	/// made every sleep expire early by however many times the scheduler happened
	/// to be entered per millisecond — `sleep 30` returned after about 10 s.
	t->sleep_deadline = apic_now_tsc() + ms * apic_tsc_per_ms();
	t->state          = THREAD_BLOCKED;
	t->sleep_next     = sleep_head;
	sleep_head        = t;
	ktrace(KTRACE_SLEEP, t->pid, (uint32_t)ms);
	/// \brief Drop the lock but stay in the irqsave window: the timer must not preempt
	/// between marking BLOCKED and yielding, and int $SCHED_YIELD_VECTOR fires with IF clear.
	/// The ISR's iretq restores IF=0, so restore the caller's flags after.
	spinlock_release(&rq_lock);
	SCHED_YIELD();
	__asm__ volatile("push %0; popfq" :: "r"(f) : "memory", "cc");
}

void sched_ap_prepare(uint32_t cpu_id)
{
	if (cpu_id >= MAX_CPUS) {
		return;
	}
	/// \brief Allocate on the BSP before the AP is started so no alloc races with tests.
	cpu_idle[cpu_id] = thread_create_idle();
}

/// \brief Called by the scheduler assembly stub immediately after `mov rsp, rax`, i.e.
/// at the first instant this CPU is provably no longer using the outgoing
/// thread's kernel stack.  Only now may that thread be advertised as free for
/// another CPU to resume; doing it earlier (inside schedule(), which still runs
/// on that very stack) let two CPUs execute on one stack and double-fault.
///
/// \return No value.
void sched_finish_switch(void)
{
	uint32_t cpu = current_cpu_id();
	struct task_struct *prev = prev_off_cpu[cpu];
	if (prev != NULL) {
		prev_off_cpu[cpu] = NULL;
		__atomic_store_n(&prev->on_cpu, false, __ATOMIC_SEQ_CST);
		ktrace(KTRACE_OFFCPU, prev->pid, 0);
	}
}

void sched_ap_enter(void)
{
	uint32_t cpu = current_cpu_id();
	/// \brief Idle thread was pre-allocated by the BSP via sched_ap_prepare.
	struct task_struct *idle = cpu_idle[cpu];
	if (idle == NULL) {
		/// \brief Fallback: should not happen if smp_init called sched_ap_prepare.
		idle = thread_create_idle();
		cpu_idle[cpu] = idle;
	}
	cpu_current[cpu] = idle;
	idle->on_cpu = true;

	/// \brief Set up per-CPU GS-base data for SYSCALL/SYSRET.
	cpu_local_init(cpu);

	serial_write("sched: ap cpu=");
	serial_write_dec(cpu);
	serial_write("\n");
}
