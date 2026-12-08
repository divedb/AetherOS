#include "task/task.h"

#include <stddef.h>
#include <stdint.h>

#include "mm/heap.h"
#include "core/spinlock.h"

/// \file kernel/task/pid.c
///
/// \brief The pid space and process table: allocation, lookup-by-pid,
/// slot release (reap), and reparenting — kernel/pid.c's analog in the
/// docs/task-struct-design.md layout.  Holds the two table locks: every
/// reader and writer of s_procs[]/next_pid goes through the functions
/// here.

#define MAX_PROCS 64
static struct process *s_procs[MAX_PROCS];
static uint32_t next_pid = 1;

/// \brief Protects s_procs[] and next_pid against concurrent spawn/reap/find on SMP.
static spinlock_t proc_table_lock = SPINLOCK_INIT;

static struct process *find_locked(uint32_t pid)
{
    for (int i = 0; i < MAX_PROCS; ++i)
        if (s_procs[i] && s_procs[i]->pid == pid) return s_procs[i];
    return NULL;
}

struct process *process_find_ref(uint32_t pid)
{
    uint64_t f = spinlock_acquire_irqsave(&proc_table_lock);
    struct process *p = find_locked(pid);
    if (p) p->refs++;
    spinlock_release_irqrestore(&proc_table_lock, f);
    return p;
}

void process_put(struct process *proc)
{
    if (!proc) return;
    bool freeit = false;
    uint64_t f = spinlock_acquire_irqsave(&proc_table_lock);
    if (proc->refs > 0) proc->refs--;
    /// \brief Only the reaper that claimed the table slot sets `reaped`, so exactly one
    /// path frees, and it is whichever of the two finishes last.
    if (proc->refs == 0 && proc->reaped) freeit = true;
    spinlock_release_irqrestore(&proc_table_lock, f);
    if (freeit) kfree(proc);
}

bool process_exists(uint32_t pid)
{
    uint64_t f = spinlock_acquire_irqsave(&proc_table_lock);
    bool found = (find_locked(pid) != NULL);
    spinlock_release_irqrestore(&proc_table_lock, f);
    return found;
}

/// \brief Allocate a pid not currently in use. next_pid advances monotonically but
/// wraps and skips live pids, so freed pids are eventually reused instead of
/// leaking the id space. Bounded: at most MAX_PROCS are live.
/// Caller must hold proc_table_lock.
///
/// \return Result of type uint32_t.
static uint32_t alloc_pid_locked(void)
{
    for (int i = 0; i < 2 * MAX_PROCS + 2; ++i) {
        uint32_t cand = next_pid++;
        if (next_pid == 0) next_pid = 1;          ///< \brief skip 0 on wrap
        if (cand != 0 && !find_locked(cand)) return cand;
    }
    return next_pid++; ///< \brief unreachable in practice (only MAX_PROCS live)
}

/// \brief Assign the pid and publish into the table atomically.  Publishing must
/// succeed: a process that was started without a table slot was invisible to
/// ps, could never be waited on, and was never reaped — so refuse to create
/// it at all rather than leaving a running orphan behind.
///
/// \param proc Fully built, still parked process.
/// \return true if a table slot was claimed (proc->pid set), false if full.
bool process_publish(struct process *proc)
{
    bool published = false;
    uint64_t f = spinlock_acquire_irqsave(&proc_table_lock);
    proc->pid = alloc_pid_locked();
    for (int i = 0; i < MAX_PROCS; ++i) {
        if (!s_procs[i]) { s_procs[i] = proc; published = true; break; }
    }
    spinlock_release_irqrestore(&proc_table_lock, f);
    return published;
}

/// \brief Free an exited process's struct and release its table slot. Caller must
/// have already collected exit_status (e.g. from sys_waitpid). The associated
/// thread struct is freed independently by the scheduler's deferred reaper.
///
/// \param proc Process to operate on.
/// \return No value.
void process_reap(struct process *proc)
{
    if (!proc) return;
    /// \brief Claim the table slot under the lock and free only if we won.  Two callers
    /// racing on the same process would otherwise both reach kfree.
    bool claimed = false, freeit = false;
    uint64_t f = spinlock_acquire_irqsave(&proc_table_lock);
    for (int i = 0; i < MAX_PROCS; ++i) {
        if (s_procs[i] == proc) {
            s_procs[i] = NULL;
            claimed = true;
            proc->reaped = true;
            break;
        }
    }
    /// \brief Defer the free while anyone still holds a reference from
    /// process_find_ref; their process_put does it instead.
    if (claimed && proc->refs == 0) freeit = true;
    spinlock_release_irqrestore(&proc_table_lock, f);
    if (freeit) kfree(proc);
}

/// \brief Called when `parent` exits.  Any child of its that is already a zombie will
/// never be collected, so free it now; any child still running is re-parented to
/// 0 (no parent) so it self-reaps on exit instead of sitting in the table
/// forever.  Without this a shell that launched background jobs left one dead
/// entry per job, and MAX_PROCS entries in, nothing could spawn again.
///
/// \param parent Parent object.
/// \return No value.
void process_orphan_children(struct process *parent)
{
    if (!parent) return;
    for (;;) {
        struct process *zombie = NULL;
        uint64_t f = spinlock_acquire_irqsave(&proc_table_lock);
        for (int i = 0; i < MAX_PROCS; ++i) {
            struct process *c = s_procs[i];
            if (!c || c->ppid != parent->pid || c == parent) continue;
            if (c->exited) { zombie = c; break; }
            c->ppid = 0;    ///< \brief orphan: reaped by the scheduler when it dies
        }
        spinlock_release_irqrestore(&proc_table_lock, f);
        if (!zombie) return;
        /// \brief Outside the lock: process_reap takes it and kfree may too.
        process_reap(zombie);
    }
}

static uint32_t ps_fmt_uint(char *out, uint32_t val, uint32_t width)
{
    char tmp[12];
    uint32_t len = 0;
    if (val == 0) { tmp[len++] = '0'; }
    else { while (val) { tmp[len++] = (char)('0' + val % 10); val /= 10; } }
    /// \brief reverse
    for (uint32_t i = 0, j = len - 1; i < j; i++, j--) {
        char c = tmp[i]; tmp[i] = tmp[j]; tmp[j] = c;
    }
    uint32_t off = 0;
    while (off + len < width) out[off++] = ' ';
    for (uint32_t k = 0; k < len; k++) out[off++] = tmp[k];
    return off;
}

uint32_t process_ps(char *buf, uint32_t bufsz)
{
    if (bufsz == 0) return 0;
    static const char hdr[] = "  PID   UID  NAME\n";
    uint32_t off = 0;
    for (uint32_t i = 0; hdr[i] && off + 1 < bufsz; i++)
        buf[off++] = hdr[i];

    /// \brief Hold the table lock across the walk: without it this read a struct that
    /// another CPU was freeing in process_reap.  Formatting into a kernel buffer
    /// takes no further locks and is bounded by MAX_PROCS, so the critical
    /// section stays short.
    uint64_t f = spinlock_acquire_irqsave(&proc_table_lock);
    for (int i = 0; i < MAX_PROCS; ++i) {
        struct process *p = s_procs[i];
        if (!p || p->exited) continue;
        if (off + 48 >= bufsz) break;

        off += ps_fmt_uint(buf + off, p->pid, 5);
        buf[off++] = ' ';
        off += ps_fmt_uint(buf + off, p->cred.uid, 5);
        buf[off++] = ' ';
        buf[off++] = ' ';

        const char *nm = p->name[0] ? p->name : "?";
        for (uint32_t k = 0; nm[k] && off + 1 < bufsz; k++)
            buf[off++] = nm[k];
        buf[off++] = '\n';
    }
    spinlock_release_irqrestore(&proc_table_lock, f);
    /// \brief NUL-terminate and return the number of valid bytes (including the
    /// terminator).  The caller must copy only this many bytes to userspace so
    /// it never exposes the uninitialized remainder of the heap buffer.
    if (off < bufsz) {
        buf[off] = '\0';
        return off + 1;
    }
    buf[bufsz - 1] = '\0';
    return bufsz;
}
