#ifndef KERNEL_TEST_KTRACE_H
#define KERNEL_TEST_KTRACE_H

#include <stdint.h>

/// \file include/aether/ktrace.h
///
/// \brief Lock-free event ring recording scheduler and mutex transitions,
/// dumped over serial only when a test detects a failure.
///
/// Built to diagnose the lost-mutex-wakeup bug (docs/audit-2026-08-14.md)
/// and kept as permanent failure-path diagnostics: sampling state after the
/// fact had eliminated every mechanism it could reach, while this ring
/// records what the scheduler actually did.  Events are written from ISR
/// and thread context on any CPU; the common path is one atomic increment
/// and a handful of stores.  Writers reserve a slot with a fetch-add, so
/// records never share slots, and the dump skips a trailing record whose
/// seq shows it was still being written.
///
/// \note The high-frequency scheduler events (DISPATCH, REQUEUE, RQADD,
/// RQTAKE, OFFCPU, SLEEPWAKE, REAPSET, SLEEP) are recorded only while
/// scheduler tracing is enabled — they flood the ring in microseconds
/// under load and their cacheline traffic perturbs the timing under test.
/// Mutex and lifecycle events stay always-on: they are low-volume and are
/// what diagnosed the bug.

/// \brief Event kinds recorded in the ring.
///
/// Every event carries two payload words whose meaning is per event and
/// noted on each enumerator; `tN` in those notes is a thread id.
enum ktrace_ev {
    KTRACE_DISPATCH = 1,   ///< Context switch: a = cur pid, b = next pid.
    KTRACE_REQUEUE = 2,    ///< Preempted while RUNNING: a = pid, re-enqueued READY.
    KTRACE_REAPSET = 3,    ///< Dead cur parked for the reaper: a = pid.
    KTRACE_SLEEPWAKE = 4,  ///< Sleep deadline promoted a sleeper: a = pid.
    KTRACE_OFFCPU = 5,     ///< sched_finish_switch cleared on_cpu: a = prev pid.
    KTRACE_WAKE = 6,       ///< sched_wake result: a = pid, b = 1 promoted / 0 not.
    KTRACE_KILL = 7,       ///< sched_kill began on: a = pid.
    KTRACE_MENQ = 8,       ///< Linked onto a mutex waiter list: a = pid.
    KTRACE_MTAKEN = 9,     ///< Acquired a mutex: a = owner pid.
    KTRACE_MREL = 10,      ///< Released a mutex: a = releasing owner pid.
    KTRACE_MPOP = 11,      ///< Popped from a mutex waiter list: a = pid.
    KTRACE_TEXIT = 12,     ///< task_exit entered: a = pid.
    KTRACE_SLEEP = 13,     ///< sched_sleep_ms began: a = pid, b = ms.
    KTRACE_RQTAKE = 14,    ///< Popped from the run queue: a = pid.
    KTRACE_RQADD = 15,     ///< Pushed to the run queue: a = pid.
};

/// \brief Record one event.
///
/// Safe from any context (ISR with IF clear, or thread on any CPU); the
/// always-on events are cheap enough to leave enabled in every boot, and
/// the gated scheduler events are dropped unless ktrace_set_sched() is on.
/// \param ev  event kind.
/// \param a   first payload word (per-event meaning, see enum ktrace_ev).
/// \param b   second payload word.
void ktrace(enum ktrace_ev ev, uint32_t a, uint32_t b);

/// \brief Enable or disable recording of the high-frequency scheduler events.
///
/// The [sched] ktest suite enables them for its own window so its failure
/// dump has data; everywhere else they stay off.
/// \param on  1 to record scheduler events, 0 to drop them.
void ktrace_set_sched(int on);

/// \brief Dump the last events over serial, oldest first.
///
/// Failure-path only: the lines are `kt:<seq> cpu<N> <EVENT> t<a> [b<b>]`.
/// A record whose seq does not match its slot (still being written, or the
/// ring wrapped past it) is skipped.
/// \param n  number of trailing events to dump.
void ktrace_dump_tail(uint32_t n);

#endif
