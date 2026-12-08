#include "task/task.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sched/sched.h"
#include "core/spinlock.h"
#include "fs/file.h"
#include "test/ktrace.h"

/// \file kernel/task/exit.c
///
/// \brief Task teardown: fd cleanup, exit notification, the wait-queue
/// protocol waitpid blocks on, kill, reparent-on-exit helpers, and the
/// kernel-thread exit path — kernel/exit.c's analog in the
/// docs/task-struct-design.md layout.

/// \brief Protects every process's wait_queue and exited flag.  Acquired by waiters
/// (process_wait) and by exit notifiers (process_mark_exited) so a wakeup can
/// never be lost between a waiter's exited-check and its enqueue.
static spinlock_t proc_wait_lock = SPINLOCK_INIT;

/// \brief Remove t from target's wait queue if it is still linked there.
/// Caller holds proc_wait_lock.
///
/// \param target Target.
/// \param t T.
/// \return No value.
static void waitq_remove_locked(struct process *target, struct thread *t)
{
    struct thread **p = &target->wait_queue;
    while (*p) {
        if (*p == t) {
            *p = t->wait_next;
            t->wait_next = NULL;
            return;
        }
        p = &(*p)->wait_next;
    }
}

/// \brief Block the current thread until `target` exits or `ms` elapses; returns whether
/// it has exited.  Returning periodically is the point: sys_waitpid has to watch
/// the console for Ctrl+C, and a parent blocked until its child exits can never
/// look — so the check ran exactly once per spawn and Ctrl+C did nothing.
/// Enqueueing on the wait queue *and* taking a sleep deadline means two wakeup
/// sources race, which is safe because sched_wake and the sleeper loop both
/// promote only a BLOCKED thread, so the loser cannot enqueue a second time.
/// Registering on the queue before sleeping also keeps the wakeup from being lost
/// between the exited-check and the sleep.
///
/// \param target Target.
/// \param ms Duration in milliseconds.
/// \return whether it has exited.
bool process_wait_timeout(struct process *target, uint64_t ms)
{
    struct thread *t = sched_current();

    spinlock_acquire(&proc_wait_lock);
    if (target->exited) {
        spinlock_release(&proc_wait_lock);
        return true;
    }
    t->wait_next       = target->wait_queue;
    target->wait_queue = t;
    /// \brief Tells sched_kill that sleep-list membership alone does not make this thread
    /// safe to free while we are also linked here.
    t->on_waitq        = true;
    spinlock_release(&proc_wait_lock);

    sched_sleep_ms(ms);

    spinlock_acquire(&proc_wait_lock);
    /// \brief Unlink unless process_mark_exited already drained us.  wait_next is shared
    /// with the mutex wait list, so leaving a stale link here would let the next
    /// mutex_lock overwrite it and corrupt this queue.
    waitq_remove_locked(target, t);
    t->on_waitq = false;
    bool exited = target->exited;
    spinlock_release(&proc_wait_lock);
    return exited;
}

/// \brief Mark a process exited and wake all sys_waitpid waiters.  Setting `exited`
/// and draining wait_queue under proc_wait_lock closes the lost-wakeup race.
///
/// \param proc Process to operate on.
/// \param status Status.
/// \return No value.
void process_mark_exited(struct process *proc, int32_t status)
{
    spinlock_acquire(&proc_wait_lock);
    proc->exit_status = status;
    proc->exited      = true;
    struct thread *w  = proc->wait_queue;
    proc->wait_queue  = NULL;
    spinlock_release(&proc_wait_lock);

    while (w) {
        struct thread *nxt = w->wait_next;
        w->wait_next = NULL;
        /// \brief No longer linked here, so sleep-list membership alone is once again
        /// enough for sched_kill to free it.
        w->on_waitq  = false;
        sched_wake(w);
        w = nxt;
    }
}

/// \brief Release every descriptor the process holds.  Pipe ends propagate EOF to the
/// other side; sockets and inode references are returned through their close
/// ops.  Refcounted descriptions mean shared pipe ends survive a close while
/// any other holder (a spawned child) still uses them.
///
/// \param proc Process to operate on.
/// \return No value.
void process_close_all_fds(struct process *proc)
{
    if (!proc) return;
    for (int i = 0; i < MAX_FDS; i++) {
        if (!proc->fds.fds[i]) continue;
        fd_close(&proc->fds, i);
    }
}

/// \brief A process whose parent is gone can never be collected by waitpid — sys_waitpid
/// only accepts the recorded parent — so it is safe to free unilaterally.  Called
/// from the scheduler's deferred reaper, once the thread is off its own stack.
///
/// \param proc Process to operate on.
/// \return No value.
void process_reap_if_orphaned(struct process *proc)
{
    if (!proc || !proc->exited) return;
    if (proc->ppid != 0 && process_exists(proc->ppid)) return;
    process_reap(proc);
}

void process_kill(struct process *proc)
{
    if (!proc || proc->exited) return;

    /// \brief Killing ourselves -- a user fault (idt.c) or kill(getpid()) -- must tear the
    /// process down BEFORE the thread is marked dead, exactly as sys_exit does.
    /// sched_kill sets THREAD_DEAD on the *running* thread and returns true, and
    /// from that instant the next timer tick hands it to the reaper and never
    /// resumes it.  Everything after the call would then be abandoned mid-flight:
    /// process_close_all_fds takes vfs_lock and does block I/O, so a segfault timed
    /// inside it left the filesystem mutex held forever, wedging every other
    /// process on the machine.  Do the teardown while still runnable, then die.
    if (proc->thread && proc->thread == sched_current()) {
        struct thread *self = proc->thread;
        process_close_all_fds(proc);
        process_orphan_children(proc);
        proc->thread = NULL;
        process_mark_exited(proc, 130);   ///< \brief 128 + SIGINT
        process_reap_if_orphaned(proc);

        /// \brief The address space is freed by the scheduler reaper once we are off our
        /// own CR3; destroying it here would unmap the page tables still in CR3.
        ///
        /// \param memory Memory region to operate on.
        /// \return Result of type __asm__.
        __asm__ volatile("cli" ::: "memory");
        self->state = THREAD_DEAD;
        SCHED_YIELD();
        for (;;) __asm__ volatile("hlt");   ///< \brief not reached
    }

    /// \brief If the victim is inside the kernel holding a lock, sched_kill only flags it
    /// and it dies at its next syscall return.  Leave the process completely alone
    /// in that case: publishing the exit status here would let the parent's waitpid
    /// reap and free this struct while the thread is still running with a pointer
    /// to it.  The thread performs the whole teardown itself when it unwinds.
    if (proc->thread && !sched_kill(proc->thread)) return;

    process_close_all_fds(proc);
    /// \brief The thread is already dead (sched_kill above ran before anything else, so
    /// the parent's waitpid could not free this struct under a live thread).
    /// Forget it: sched_kill may have handed it straight to the reaper, so the
    /// pointer can dangle from here on, and clearing it makes a second racing
    /// process_kill a no-op rather than a use-after-free.
    proc->thread = NULL;
    /// \brief Record exit status and wake any sys_waitpid callers (lock-protected).
    process_mark_exited(proc, 130);   ///< \brief 128 + SIGINT
    /// \brief Nothing may ever waitpid an orphan, so collect it here while `proc` is
    /// still known to be live.  The thread reaper used to do this from
    /// t->process, which the parent's waitpid could have freed first.
    process_reap_if_orphaned(proc);
}

void thread_exit(void)
{
    /// \brief Stabilize the CPU before reading its current-thread slot. Migration
    /// between the CPU lookup and slot load can otherwise mark another
    /// thread dead and leave this one halted with interrupts disabled.
    ///
    /// \param memory Memory region to operate on.
    /// \return Result of type __asm__.
    __asm__ volatile("cli" ::: "memory");
    struct thread *t = sched_current();
    if (t) ktrace(KTRACE_TEXIT, t->tid, 0);
    t->state = THREAD_DEAD;
    SCHED_YIELD();
    /// \brief Never reached.
    for (;;) {
        __asm__ volatile("hlt");
    }
}
