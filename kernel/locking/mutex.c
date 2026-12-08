#include <aether/mutex.h>

#include <stdbool.h>
#include <stddef.h>

#include <aether/sched.h>
#include <aether/sched/task.h>
#include <aether/spinlock.h>
#include <aether/ktrace.h>

void mutex_lock(mutex_t *m)
{
	/// \brief The waiter-publication section (link onto the waiters list, store
	/// THREAD_BLOCKED) must be uninterruptible.  With a plain spinlock the
	/// timer can preempt a thread that has stored BLOCKED but not yet
	/// released m->lock: schedule() then correctly refuses to requeue it
	/// (it looks asleep) and the CPU switches away -- parking the thread
	/// off-CPU while it still holds m->lock.  Its only wakeup source is
	/// mutex_unlock, which needs that very spinlock, so nothing can ever
	/// run it again: deadlock.  This was the "intermittent loss of progress
	/// under mutex contention" bug (docs/audit-2026-08-14.md); ktrace
	/// caught it live as an unlocker spinning in spinlock_acquire while
	/// the waiter sat BLOCKED mid-publication, spinlock still in hand.
	/// IRQ-saving closes the window; the span that stays preemptible
	/// (after the release, before cli) is safe because the thread is
	/// already linked and wakeable there.
	uint64_t flags = spinlock_acquire_irqsave(&m->lock);
	while (m->locked) {
		struct task_struct *cur = task_current();
		/// \brief Add to wait list and mark blocked.  mutex_next, not wait_next: the
		/// latter belongs to the process wait queue, and one shared pointer
		/// between the two lists truncates whichever was linked first.
		/// \brief Same THREAD_DEAD hazard as sched_sleep_ms: a thread killed while
		/// entering mutex_lock must not have DEAD overwritten with BLOCKED, or
		/// a later unlock resurrects the corpse onto the run queue.
		if (cur->state == THREAD_DEAD) {
			spinlock_release_irqrestore(&m->lock, flags);
			SCHED_YIELD();
			return;
		}
		cur->mutex_next = m->waiters;
		m->waiters      = cur;
		cur->state      = THREAD_BLOCKED;
		ktrace(KTRACE_MENQ, cur->pid, 0);
		spinlock_release_irqrestore(&m->lock, flags);

		/// \brief Disable interrupts so the timer cannot preempt between here
		/// and int $SCHED_YIELD_VECTOR, preventing a double-enqueue race where a
		/// concurrent wakeup sets state=READY before we sleep.
		///
		/// \param memory Memory region to operate on.
		/// \return Result of type __asm__.
		__asm__ volatile("cli" ::: "memory");
		SCHED_YIELD();
		/// \brief iretq restored RFLAGS with IF=0 (we called cli before int).
		/// Re-enable interrupts now that we're awake.
		///
		/// \param memory Memory region to operate on.
		/// \return Result of type __asm__.
		__asm__ volatile("sti" ::: "memory");

		flags = spinlock_acquire_irqsave(&m->lock);
	}
	m->locked = true;
	m->owner  = task_current();
	if (m->owner) m->owner->locks_held++;
	ktrace(KTRACE_MTAKEN, m->owner ? m->owner->pid : 0, 0);
	spinlock_release_irqrestore(&m->lock, flags);
}

void mutex_unlock(mutex_t *m)
{
	/// \brief IRQ-save for the same reason as mutex_lock: this section publishes
	/// m->locked = false and pops waiters under the spinlock and must not be
	/// split by a preemption that parks the unlocker elsewhere.
	uint64_t flags = spinlock_acquire_irqsave(&m->lock);
	m->locked = false;
	if (m->owner && m->owner->locks_held > 0) m->owner->locks_held--;
	ktrace(KTRACE_MREL, m->owner ? m->owner->pid : 0, 0);
	m->owner  = NULL;
	/// \brief Hand the lock on to a waiter that will actually re-test it.
	/// Popping exactly one waiter and calling sched_wake was not enough:
	/// sched_wake only promotes a THREAD_BLOCKED thread and silently does
	/// nothing otherwise, so a wakeup aimed at a waiter that had already been
	/// made runnable, or had died, was simply dropped -- leaving the mutex free
	/// with the remaining waiters asleep and nothing left to wake them.  Keep
	/// going until one is genuinely made runnable, or the list is empty.
	/// Each woken thread re-tests `while (m->locked)` and re-queues itself if it
	/// loses the race, so waking more than strictly necessary is safe.
	while (m->waiters != NULL) {
		struct task_struct *woken = m->waiters;
		m->waiters        = woken->mutex_next;
		woken->mutex_next = NULL;
		ktrace(KTRACE_MPOP, woken->pid, 0);
		spinlock_release_irqrestore(&m->lock, flags);

		bool made_runnable = sched_wake(woken);

		if (made_runnable) {
			return;
		}
		/// \brief That one could not take the wakeup; try the next.
		flags = spinlock_acquire_irqsave(&m->lock);
	}
	spinlock_release_irqrestore(&m->lock, flags);
}

bool mutex_try_lock(mutex_t *m)
{
	uint64_t flags = spinlock_acquire_irqsave(&m->lock);
	if (m->locked) {
		spinlock_release_irqrestore(&m->lock, flags);
		return false;
	}
	m->locked = true;
	m->owner  = task_current();
	if (m->owner) m->owner->locks_held++;
	spinlock_release_irqrestore(&m->lock, flags);
	return true;
}
