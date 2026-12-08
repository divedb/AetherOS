#ifndef KERNEL_SCHED_SCHED_H
#define KERNEL_SCHED_SCHED_H

#include <stdbool.h>
#include <stdint.h>

/// \file include/aether/sched.h
///
/// \brief The round-robin preemptive scheduler: run queue, sleep list, and
/// the blocking/waking contract every other subsystem builds on.
///
/// Tasks are preempted by the per-CPU APIC timer (~1 kHz) and yield
/// voluntarily through SCHED_YIELD(); both paths enter the same C core
/// (schedule) from the entry_64_switch.asm stubs, which save the GP registers
/// and switch stacks.  A task that blocks marks itself THREAD_BLOCKED
/// and parks off the run queue; only an explicit wakeup (sched_wake, a
/// sleep deadline, or the deferred reaper) makes it runnable again.

struct task_struct;

/// \brief Initialize the scheduler on the BSP and register it as task 0.
void sched_init(void);

/// \brief Make a newly created task runnable.
///
/// Boot-time and thread_create() path only: the task must be fully
/// initialized before it can be dispatched on any CPU.
/// \param t  the task to enqueue; must not be on any queue.
void sched_add(struct task_struct *t);

/// \brief The task currently executing on this CPU.
/// \return the current task (the BSP is task 0); never NULL after
///         sched_init().
struct task_struct *task_current(void);

/// \brief The current task if it is a user process — i.e. it has an
/// address space — or NULL for kernel tasks.
/// \return the current user task, or NULL for a kernel task.
struct task_struct *task_current_process(void);

/// \brief Make a blocked task runnable again.
///
/// Only a THREAD_BLOCKED task is promoted (to READY and the run queue);
/// a task in any other state — already runnable, or dead — is left
/// alone.  DEAD is terminal precisely so that a late wakeup from a mutex,
/// a wait queue, or an exit notification cannot resurrect a corpse.
/// \param t  the task to wake.
/// \return true if this call promoted the task; false if it took no
///         effect, which a caller that must not lose the wakeup
///         (mutex_unlock) uses to try the next waiter.
bool sched_wake(struct task_struct *t);

/// \brief Terminate a task wherever it is: running, READY, sleeping,
/// or blocked.
///
/// THREAD_DEAD is terminal — the task never executes again.  A task
/// killed while holding a kernel lock is flagged instead of stopped
/// (releasing the lock on its behalf would publish half-finished state),
/// and dies at its next syscall return; the caller must not tear down
/// anything the task is still using until then.
/// \param t  the victim.
/// \return true if the task is dead on return; false if the kill was
///         deferred because it holds a kernel lock.
bool sched_kill(struct task_struct *t);

/// \brief IDT vector of the voluntary reschedule entry point.
///
/// Distinct from the APIC timer's 0x20 (and the PS/2 keyboard's 0x21): the
/// handler behind it neither advances the tick count nor signals EOI,
/// because retiring a LAPIC interrupt that was never delivered would eat a
/// real pending one.
#define SCHED_YIELD_VECTOR 0x22

/// \brief Voluntary reschedule: give the CPU to the next thread now.
///
/// Usable with interrupts disabled (mutex_lock and sched_sleep_ms rely on
/// that to make their block-then-yield sequences atomic).  Yield through
/// this macro rather than writing the vector out by hand; the literal in
/// the asm below must match SCHED_YIELD_VECTOR.
#define SCHED_YIELD() __asm__ volatile("int $0x22" ::: "memory")

/// \brief Timer interrupts taken since boot, summed across CPUs.
///
/// Not a clock — every CPU contributes its own ticks — use apic_now_tsc()
/// for elapsed time.  Exposed so a test can check that voluntary yields do
/// not inflate it.
/// \return the summed timer-interrupt count.
uint64_t sched_ticks(void);

/// \brief Milliseconds since a CPU last took a timer interrupt.
///
/// Failure diagnostics: distinguishes a CPU that stopped scheduling
/// entirely (dead LAPIC timer, or stuck in a handler with IF clear) from
/// one that is merely busy — a busy CPU's delta stays near zero at the
/// ~1 kHz tick rate.
/// \param cpu  the LAPIC-indexed CPU to inspect.
/// \return the quiet time in ms, or UINT64_MAX if that CPU has never
///         taken a timer interrupt.
uint64_t sched_cpu_quiet_ms(uint32_t cpu);

/// \brief Print per-CPU timer health, probing CPUs that went quiet.
///
/// Failure diagnostics for the class docs/audit-2026-08-14.md describes:
/// one CPU stopping taking timer interrupts entirely.  Prints each CPU's
/// quiet time, and for any CPU quiet past 200 ms (or that never ticked)
/// fires the NMI watchdog probe (arch/x86/kernel/nmi_probe.c), whose
/// report names the cause: interrupts disabled, stuck inside a handler,
/// the timer LVT masked, the timer stopped firing, or no answer at all.
/// Call it from the healthy CPU in a failing-test path.
void sched_report_timer_state(void);

/// \brief Timer-interrupt entry point called from apic_timer_isr (assembly).
/// \param old_rsp  RSP after the stub saved the GP registers on the
///                 current stack.
/// \return the RSP of the thread to resume (may belong to another thread).
uint64_t sched_tick(uint64_t old_rsp);

/// \brief Voluntary-yield entry point from sched_yield_isr (assembly),
/// with the same contract as sched_tick().
/// \param old_rsp  RSP after the stub saved the GP registers.
/// \return the RSP of the thread to resume.
uint64_t sched_yield_tick(uint64_t old_rsp);

/// \brief Pre-allocate the idle thread for an AP before the AP starts.
///
/// Must be called with interrupts disabled, from the BSP, so no
/// allocation races with the tests the AP would join mid-flight.
/// \param cpu_id  LAPIC-indexed slot of the AP being started.
void sched_ap_prepare(uint32_t cpu_id);

/// \brief Register the running AP with the scheduler after its LAPIC is up.
///
/// The AP is identified by its own LAPIC ID; the idle thread pre-allocated
/// by sched_ap_prepare() becomes its current thread.
void sched_ap_enter(void);

/// \brief Per-CPU idle loop (entry_64_switch.asm): interrupts on, halt, repeat.
void sched_idle_loop(void);

struct mm;

/// \brief exec() swapped the running thread's address space outside a
/// context switch: adopt `new_mm` as this CPU's loaded (lazy-TLB) mm,
/// releasing the previously held one.  Call with the new CR3 already
/// loaded; takes/releases mm references and cpu_mask bits itself.
/// \param new_mm  the mm now loaded on this CPU.
void sched_mm_replaced(struct mm *new_mm);

/// \brief Block the current thread for approximately `ms` milliseconds.
///
/// TIMER_DEAD-hazard safe: a thread killed after entering is never put to
/// sleep, and the deadline is on the monotonic TSC clock.
/// \param ms  how long to sleep; a sleep of 0 ms yields once.
void sched_sleep_ms(uint64_t ms);

#endif
