#ifndef KERNEL_TASK_TASK_H
#define KERNEL_TASK_TASK_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/exec.h"
#include "fs/file.h"
#include "core/cred.h"

/// \file kernel/task/task.h
///
/// \brief The schedulable entity and the user-facing process object —
/// today's `struct thread` and `struct process`, co-located ahead of
/// their Stage-1 merge into `struct task_struct`
/// (docs/task-struct-design.md).  Include this header for anything that
/// used to need core/sched/thread.h or core/process.h.

struct mm;
struct user_ctx;   ///< \brief defined in arch/x86_64/process.h

typedef void (*thread_fn_t)(void *arg);

typedef enum {
	THREAD_READY   = 0,
	THREAD_RUNNING = 1,
	THREAD_BLOCKED = 2,
	THREAD_DEAD    = 3,
} thread_state_t;

struct thread {
	uint64_t       rsp;        ///< \brief saved kernel stack pointer
	void          *kstack;     ///< \brief bottom of stack allocation (NULL for BSP)
	uint64_t       kstack_size;
	uint64_t       kstack_top; ///< \brief = (uint64_t)kstack + kstack_size; for tss rsp0
	thread_state_t state;
	uint32_t       tid;
	bool           is_idle;    ///< \brief never add to run queue
	bool           is_user;    ///< \brief ring-3 thread; mm/cr3 are valid
	volatile bool  on_cpu;     ///< \brief executing on a CPU now; gates cross-CPU wakeups
	/// \brief Owning reference to the address space.  The thread (not the
	/// process struct) holds it because the scheduler's reaper frees the
	/// space from the thread, after CR3 has switched away — reading
	/// t->process there was a use-after-free (see schedule()).
	struct mm    *mm;
	uint64_t       cr3;        ///< \brief PML4 phys mirror of mm->pgd (0 = kernel)
	struct thread *run_next;     ///< \brief run queue linkage
	struct thread *wait_next;    ///< \brief process wait_queue linkage
	/// \brief Mutex waiter-list linkage.  Deliberately NOT wait_next: that field is the
	/// process wait queue's, and sharing one pointer between the two lists means
	/// a thread linked into both has its link overwritten by whichever came
	/// second -- truncating the other list and losing every entry behind it.  A
	/// mutex whose waiter list is truncated releases with waiters it can no
	/// longer see, and those threads stay THREAD_BLOCKED forever while the mutex
	/// sits free.
	struct thread *mutex_next;

	/// \brief True while linked into a process wait_queue via wait_next.  Such a thread
	/// is also on the sleep list (process_wait_timeout blocks on both), so
	/// sched_kill cannot free it on the strength of sleep-list membership alone —
	/// the wait queue would be left pointing at freed memory.
	bool           on_waitq;
	/// \brief Number of mutexes this thread currently holds.  sched_kill refuses to
	/// terminate a thread with any held, because the lock would never be released
	/// (wedging every other user of it) and releasing it on the thread's behalf
	/// would publish half-finished state.
	uint32_t       locks_held;
	/// \brief Set when such a kill was deferred; the thread dies at the next syscall
	/// return, by which point it holds nothing.
	bool           kill_pending;
	/// \brief x87/SSE state, saved and restored by the context switch.  Before this
	/// existed the switch saved 15 GP registers and nothing else, so two user
	/// processes sharing a CPU silently corrupted each other's XMM registers --
	/// masked only by building everything -mgeneral-regs-only.
	/// FXSAVE64/FXRSTOR64 need a 16-byte-aligned operand. Keep explicit
	/// slack and alignment so this member remains correct independently of
	/// the enclosing object's layout; slab allocations are also aligned.
	uint8_t  fpu_area[512 + 16];
	uint8_t *fpu;
	struct thread *sleep_next;   ///< \brief sleep queue linkage
	uint64_t       sleep_deadline; ///< \brief tick at which to wake (0 = not sleeping)
	void          *process;      ///< \brief owning struct process, or NULL
};

struct process {
    uint32_t      pid;
    /// \brief pid of the spawning process, or 0 for processes created directly by the
    /// kernel (e.g. /bin/login).  sys_waitpid only accepts a caller's own
    /// children, so this is what stops one user waiting on — and, via the
    /// Ctrl+C path, killing or reaping — an unrelated process.
    uint32_t      ppid;
    struct thread *thread;
    /// \brief Borrowed address-space handle: the thread owns the reference and
    /// the reaper drops it, so this pointer is valid for the process's whole
    /// lifetime.  sys_mmap/brk/#PF policy all operate through it.
    struct mm    *mm;
    uint64_t      cr3;
    /// \brief Data pages resident in this process's address space (seeded from the
    /// ELF load; page-table pages excluded).  Per-process page accounting,
    /// audit P6's "no page budget" -- the enforced cap comes with the VMA
    /// layer, which can refuse a mapping; this is the count it will police.
    uint64_t      resident_pages;
    fd_table_t    fds;
    cred_t        cred;
    volatile bool    exited;
    volatile int32_t exit_status;
    /// \brief Outstanding process_find_ref references, and whether the table slot has
    /// been released.  The struct is freed by whichever of process_reap and the
    /// last process_put runs last, so a lookup result can never be freed under a
    /// caller that is still holding it.  Both are protected by proc_table_lock.
    uint32_t         refs;
    bool             reaped;
    struct thread   *wait_queue;  ///< \brief threads blocked in sys_waitpid
    /// \brief Which end of the console this process is currently sitting on.  Ctrl+C is
    /// polled by every sys_waitpid caller, so in a login -> shell -> job chain
    /// several processes watch the same console at once; without these, whichever
    /// waiter peeked first won and login could kill the shell instead of the job.
    /// A waiter only claims a Ctrl+C when its target is doing neither — i.e. the
    /// target is the foreground job rather than an intermediate shell.
    volatile bool    in_waitpid;
    volatile bool    in_console_read;
    char             cwd[256];
    char             name[32];    ///< \brief basename of spawned ELF path
};

/* ---- task creation (task/fork.c) ---- */

/// \brief Create a new kernel thread. Added to run queue automatically.
///
/// \param fn Thread entry function.
/// \param arg Argument passed to the entry function.
/// \return Result of type struct thread *.
struct thread *thread_create(thread_fn_t fn, void *arg);

/// \brief Create a user-mode thread. NOT added to the run queue — the owning process
/// makes it runnable via process_start() once credentials/fds are initialized.
/// entry_rip and user_rsp are the ring-3 RIP/RSP; the thread takes ownership
/// of `mm` (it mirrors mm->pgd into cr3 for the context switch).
///
/// \param entry_rip Initial instruction pointer in user mode.
/// \param user_rsp Initial stack pointer in user mode.
/// \param mm Owning address-space handle; freed with the thread.
/// \return Result of type struct thread *.
struct thread *thread_create_user(uint64_t entry_rip, uint64_t user_rsp,
	struct mm *mm);

/// \brief Create a user-mode thread resuming in an explicit context — the
/// fork path, whose child continues at the parent's post-syscall RIP with
/// rax=0.  NOT added to the run queue (same contract as
/// thread_create_user); the thread takes ownership of `mm`.
///
/// \param mm Owning address-space handle; freed with the thread.
/// \param ctx Full user register state (rip/rflags/rsp plus all GP regs).
/// \return Result of type struct thread *.
struct thread *thread_create_user_ctx(struct mm *mm,
	const struct user_ctx *ctx);

/// \brief Register the current execution context as a scheduler thread (BSP).
///
/// \return Result of type struct thread *.
struct thread *thread_create_current(void);

/// \brief Create an idle thread (is_idle=true, NOT added to run queue).
///
/// \return Result of type struct thread *.
struct thread *thread_create_idle(void);

/// \brief Create a process from an already-loaded ELF result (entry/user_sp/cr3).
/// The process thread is created parked; call process_start() to run it.
///
/// \param r R.
/// \return Result of type struct process *.
struct process *process_create_from_result(const elf_load_result_t *r);

/// \brief fork()'s half of the clone: a parked child process sharing `parent`'s
/// credentials, cwd, name and descriptor table (fresh references on each
/// open file), whose thread resumes in `ctx` — the parent's saved user
/// context with rax=0.  `child_mm` is the already-duplicated address space;
/// the new thread takes its reference.  Returns the parked child — make it
/// runnable with process_start().
///
/// \param parent The process being cloned.
/// \param child_mm Duplicated address space (mm_fork result).
/// \param ctx Child's initial user register state.
/// \return the parked child process, or NULL on allocation failure (child_mm
///         is released on every failure path).
struct process *process_create_fork(struct process *parent,
	struct mm *child_mm, const struct user_ctx *ctx);

/// \brief Load an ELF binary and create a user-mode thread. Returns NULL on failure.
///
/// \param elf_data Elf data.
/// \param size Size in bytes.
/// \return NULL on failure.
struct process *process_create_from_elf(const void *elf_data, uint64_t size);

/// \brief Make a fully-initialized process runnable (adds its thread to the run queue).
/// Call only after credentials, fds, and name are set.
///
/// \param proc Process to operate on.
/// \return No value.
void process_start(struct process *proc);

/* ---- exit and reap (task/exit.c) ---- */

void thread_exit(void);

/// \brief Block the current thread until `proc` exits (used by sys_waitpid).
///
/// \param proc Process to operate on.
/// \param ms Duration in milliseconds.
/// \return Result of type bool.
bool process_wait_timeout(struct process *proc, uint64_t ms);

/// \brief Mark `proc` exited with `status` and wake all waiters (lock-protected).
///
/// \param proc Process to operate on.
/// \param status Status.
/// \return No value.
void process_mark_exited(struct process *proc, int32_t status);

/// \brief Forcibly terminate a process (SIGKILL semantics). Safe to call from kernel.
///
/// \param proc Process to operate on.
/// \return No value.
void process_kill(struct process *proc);

/// \brief Release every fd the process holds (pipes, files, sockets).
///
/// \param proc Process to operate on.
/// \return No value.
void process_close_all_fds(struct process *proc);

/// \brief Called when `parent` exits: collect its zombie children and orphan the rest
/// so nothing is left waiting on a parent that will never call waitpid.
///
/// \param parent Parent object.
/// \return No value.
void process_orphan_children(struct process *parent);

/// \brief Reap `proc` if it has exited and no live parent can ever wait on it.
///
/// \param proc Process to operate on.
/// \return No value.
void process_reap_if_orphaned(struct process *proc);

void thread_yield(void);

/* ---- pid table (task/pid.c) ---- */

/// \brief Claim a pid and a process-table slot for a fully built process.
/// Used by the create paths: a process without a slot could never be
/// waited on or reaped.
///
/// \param proc Process to operate on.
/// \return true if published, false if the table is full.
bool process_publish(struct process *proc);

/// \brief Look a process up by pid and take a reference, so the struct cannot be freed
/// while the caller still holds the pointer.  Release it with process_put.
/// This replaces a process_find that returned a raw pointer after dropping
/// proc_table_lock: a parent's waitpid could reap and kfree the struct between
/// the lookup and the caller's first dereference, a use-after-free reachable
/// from kill(2) and made worse by pid reuse handing the same number to a
/// different process.
///
/// \param pid Pid.
/// \return Result of type struct process *.
struct process *process_find_ref(uint32_t pid);

/// \brief Drop a reference taken by process_find_ref, freeing the struct if it has
/// already been reaped and this was the last reference.
///
/// \param proc Process to operate on.
/// \return No value.
void process_put(struct process *proc);

/// \brief Existence check that never hands out a pointer, for callers that only need to
/// know whether a pid is still live.
///
/// \param pid Pid.
/// \return Result of type bool.
bool process_exists(uint32_t pid);

/// \brief Free an exited process's struct and release its table slot.  Idempotent:
/// only the caller that removes the table entry frees the struct, so a racing
/// second reap of the same process is a no-op rather than a double free.  If
/// references are outstanding the free is deferred to the last process_put.
///
/// \param proc Process to operate on.
/// \return No value.
void process_reap(struct process *proc);

/// \brief Fill buf with a human-readable process table (null-terminated).
/// Returns the number of bytes written, including the NUL terminator.
///
/// \param buf Data buffer.
/// \param bufsz Bufsz.
/// \return the number of bytes written, including the NUL terminator.
uint32_t process_ps(char *buf, uint32_t bufsz);

#endif
