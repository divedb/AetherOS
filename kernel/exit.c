#include <aether/sched/task.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <aether/sched.h>
#include <aether/spinlock.h>
#include <aether/fdtable.h>
#include <aether/ktrace.h>

/// \file kernel/exit.c
///
/// \brief Task teardown: fd cleanup, exit notification, the wait-queue
/// protocol waitpid blocks on, kill, reparent-on-exit helpers, and the
/// task exit path — kernel/exit.c's analog in the
/// docs/task-struct-design.md layout.

/// \brief Protects every task's wait_queue and exited flag.  Acquired by waiters
/// (process_wait) and by exit notifiers (process_mark_exited) so a wakeup can
/// never be lost between a waiter's exited-check and its enqueue.
static spinlock_t proc_wait_lock = SPINLOCK_INIT;

/// \brief Remove t from target's wait queue if it is still linked there.
/// Caller holds proc_wait_lock.
///
/// \param target Target.
/// \param t T.
/// \return No value.
static void waitq_remove_locked(struct task_struct *target, struct task_struct *t)
{
    struct task_struct **p = &target->wait_queue;
    while (*p) {
        if (*p == t) {
            *p = t->wait_next;
            t->wait_next = NULL;
            return;
        }
        p = &(*p)->wait_next;
    }
}

/// \brief Block the current task until `target` exits or `ms` elapses; returns whether
/// it has exited.  Returning periodically is the point: sys_waitpid has to watch
/// the console for Ctrl+C, and a parent blocked until its child exits can never
/// look — so the check ran exactly once per spawn and Ctrl+C did nothing.
/// Enqueueing on the wait queue *and* taking a sleep deadline means two wakeup
/// sources race, which is safe because sched_wake and the sleeper loop both
/// promote only a BLOCKED task, so the loser cannot enqueue a second time.
/// Registering on the queue before sleeping also keeps the wakeup from being lost
/// between the exited-check and the sleep.
///
/// \param target Target.
/// \param ms Duration in milliseconds.
/// \return whether it has exited.
bool process_wait_timeout(struct task_struct *target, uint64_t ms)
{
    struct task_struct *t = task_current();

    spinlock_acquire(&proc_wait_lock);
    if (target->exited) {
        spinlock_release(&proc_wait_lock);
        return true;
    }
    t->wait_next       = target->wait_queue;
    target->wait_queue = t;
    /// \brief Tells sched_kill that sleep-list membership alone does not make this task
    /// safe to free while we are also linked here.
    t->flags          |= TASK_F_ON_WAITQ;
    spinlock_release(&proc_wait_lock);

    sched_sleep_ms(ms);

    spinlock_acquire(&proc_wait_lock);
    /// \brief Unlink unless process_mark_exited already drained us.  wait_next is shared
    /// with the mutex wait list, so leaving a stale link here would let the next
    /// mutex_lock overwrite it and corrupt this queue.
    waitq_remove_locked(target, t);
    t->flags &= ~TASK_F_ON_WAITQ;
    bool exited = target->exited;
    spinlock_release(&proc_wait_lock);
    return exited;
}

/// \brief Mark a task exited and wake all sys_waitpid waiters.  Setting `exited`
/// and draining wait_queue under proc_wait_lock closes the lost-wakeup race.
///
/// \param proc Process to operate on.
/// \param status Status.
/// \return No value.
void process_mark_exited(struct task_struct *proc, int32_t status)
{
    spinlock_acquire(&proc_wait_lock);
    proc->exit_status = status;
    proc->exited      = true;
    struct task_struct *w = proc->wait_queue;
    proc->wait_queue  = NULL;
    spinlock_release(&proc_wait_lock);

    while (w) {
        struct task_struct *nxt = w->wait_next;
        w->wait_next = NULL;
        /// \brief No longer linked here, so sleep-list membership alone is once again
        /// enough for sched_kill to free it.
        w->flags   &= ~TASK_F_ON_WAITQ;
        sched_wake(w);
        w = nxt;
    }
}

/// \brief Release the task's descriptor table — exit_files' analog.  The
/// atomic swap means a racing second call sees NULL, not the same
/// files_struct twice; files_put then closes every descriptor (pipe ends
/// propagate EOF, sockets and inode references go back through their close
/// ops) when the refcount drops.  Refcounted descriptions mean shared pipe
/// ends survive a close while any other holder (a spawned child) still
/// uses them.
///
/// \param proc Process to operate on.
/// \return No value.
void process_close_all_fds(struct task_struct *proc)
{
    if (!proc) return;
    files_struct_t *f = __atomic_exchange_n(&proc->files, NULL, __ATOMIC_SEQ_CST);
    files_put(f);
}

/// \brief Drop the task's filesystem context — do_exit's exit_fs.  Same
/// atomic-swap rule as process_close_all_fds: a second caller sees NULL.
/// Runs on the exiting task itself (or on an already-dead victim from
/// process_kill — the swap means it can never run again).
///
/// \param proc Process to operate on.
/// \return No value.
static void task_drop_fs(struct task_struct *proc)
{
    if (!proc) return;
    fs_struct_t *fs = __atomic_exchange_n(&proc->fs, NULL, __ATOMIC_SEQ_CST);
    fs_put(fs);
}

/// \brief A process whose parent is gone can never be collected by waitpid — sys_waitpid
/// only accepts the recorded parent — so it is safe to free unilaterally.  Called
/// from the scheduler's deferred reaper, once the task is off its own stack.
///
/// \param proc Process to operate on.
/// \return No value.
void process_reap_if_orphaned(struct task_struct *proc)
{
    if (!proc || !proc->exited) return;
    if (proc->ppid != 0 && process_exists(proc->ppid)) return;
    process_reap(proc);
}

void process_kill(struct task_struct *proc)
{
    if (!proc || proc->exited) return;

    /// \brief Killing ourselves -- a user fault (idt.c) or kill(getpid()) -- must tear the
    /// process down BEFORE the task is marked dead, exactly as sys_exit does.
    /// sched_kill sets THREAD_DEAD on the *running* task and returns true, and
    /// from that instant the next timer tick hands it to the reaper and never
    /// resumes it.  Everything after the call would then be abandoned mid-flight:
    /// process_close_all_fds takes vfs_lock and does block I/O, so a segfault timed
    /// inside it left the filesystem mutex held forever, wedging every other
    /// process on the machine.  Do the teardown while still runnable, then die.
    if (proc == task_current()) {
        task_exit(130);   ///< \brief 128 + SIGINT; never returns
    }

    /// \brief If the victim is inside the kernel holding a lock, sched_kill only flags it
    /// and it dies at its next syscall return.  Leave the process completely alone
    /// in that case: publishing the exit status here would let the parent's waitpid
    /// reap and free this struct while the task is still running.
    /// The task performs the whole teardown itself when it unwinds.
    if (!sched_kill(proc)) return;

    process_close_all_fds(proc);
    task_drop_fs(proc);
    /// \brief Record exit status and wake any sys_waitpid callers (lock-protected).
    /// A second racing process_kill is a no-op: `exited` is already set.
    process_mark_exited(proc, 130);   ///< \brief 128 + SIGINT
    /// \brief Nothing may ever waitpid an orphan, so collect it here while `proc` is
    /// still known to be live.
    process_reap_if_orphaned(proc);
}

void task_exit(int32_t status)
{
    /// \brief do_exit order: files -> fs -> reparent -> mark -> self-reap.
    /// All of it runs with interrupts ON — process_close_all_fds takes
    /// vfs_lock and does block I/O, and cli'd teardown would wait forever
    /// on disk completions that can no longer arrive.
    struct task_struct *t = task_current();
    if (t && t->mm != NULL && !(t->flags & TASK_F_KTHREAD)) {
        /// \brief Release every fd: pipe peers see EOF, and file/socket slots go
        /// back to their (small, global) tables instead of leaking.  Then the
        /// filesystem context — the cwd reference is dead weight past here.
        process_close_all_fds(t);
        task_drop_fs(t);
        /// \brief Collect our zombies and orphan the survivors before we become
        /// unwaitable ourselves.
        process_orphan_children(t);
        /// \brief Record exit status and wake sys_waitpid callers (lock-protected).
        process_mark_exited(t, status);
        /// \brief Collect ourselves if no one can ever waitpid us (no parent, or it is
        /// gone), while `t` is still known to be live.  The reaper used to do
        /// this via t->mm, which a parent's waitpid could already have freed.
        process_reap_if_orphaned(t);
    }

    /// \brief The address space is destroyed by the scheduler reaper once this task
    /// has been switched off its own CR3; freeing it here would tear down the
    /// page tables still loaded in CR3 (a use-after-free on SMP).

    /// \brief Stabilize the CPU before reading its current-task slot. Migration
    /// between the CPU lookup and slot load can otherwise mark another
    /// task dead and leave this one halted with interrupts disabled.
    __asm__ volatile("cli" ::: "memory");
    t = task_current();
    if (t) ktrace(KTRACE_TEXIT, t->pid, 0);
    t->state = THREAD_DEAD;
    SCHED_YIELD();
    /// \brief Never reached.
    for (;;) {
        __asm__ volatile("hlt");
    }
}
