#ifndef _AETHER_SCHED_TASK_H
#define _AETHER_SCHED_TASK_H

#include <stdbool.h>
#include <stdint.h>

#include <aether/binfmts.h>
#include <aether/fdtable.h>
#include <aether/fs_struct.h>
#include <aether/cred.h>

/// \file include/aether/sched/task.h
///
/// \brief struct task_struct — the merged schedulable entity and
/// user-facing process object (Stage 1 of docs/task-struct-design.md).
/// One object carries both the scheduler's context-switch state and the
/// process's resource ownership; there is no separate per-process struct
/// anymore.  Kernel tasks are never published to the process table and
/// are identified by TASK_F_KTHREAD; user tasks are tasks with an
/// address space (mm != NULL).

struct mm;
struct user_ctx;   ///< \brief defined in arch/x86/include/asm/process.h

typedef void (*thread_fn_t)(void *arg);

typedef enum {
	THREAD_READY   = 0,
	THREAD_RUNNING = 1,
	THREAD_BLOCKED = 2,
	THREAD_DEAD    = 3,
} thread_state_t;

/// \brief Task flags (task->flags).
#define TASK_F_IDLE         0x01u  ///< \brief never add to run queue
#define TASK_F_ON_WAITQ     0x02u  ///< \brief linked into a task's wait_queue
#define TASK_F_KILL_PENDING 0x04u  ///< \brief deferred kill; dies at syscall return
#define TASK_F_KTHREAD      0x08u  ///< \brief kernel task: never in the process table
#define TASK_F_STACK_FREED  0x10u  ///< \brief reaper freed kstack; struct may be freed

struct task_struct {
	uint64_t       rsp;        ///< \brief saved kernel stack pointer
	void          *kstack;     ///< \brief bottom of stack allocation (NULL for BSP)
	uint64_t       kstack_size;
	uint64_t       kstack_top; ///< \brief = (uint64_t)kstack + kstack_size; for tss rsp0
	thread_state_t state;
	/// \brief pid of the task.  User tasks get their pid from the process
	/// table's alloc_pid_locked; kernel tasks get one from a separate
	/// high-based counter (KTHREAD_PID_BASE in kernel/fork.c) so the two
	/// spaces can never collide in traces or lookups.
	uint32_t       pid;
	/// \brief Thread-group id — what getpid(2) reports.  Equals pid while
	/// every process is a singleton group; a future CLONE_THREAD child gets
	/// the leader's tgid and its own pid, matching Linux's pid/tgid split.
	uint32_t       tgid;
	/// \brief pid of the spawning process, or 0 for processes created directly by the
	/// kernel (e.g. /bin/login).  sys_waitpid only accepts a caller's own
	/// children, so this is what stops one user waiting on — and, via the
	/// Ctrl+C path, killing or reaping — an unrelated process.
	uint32_t       ppid;
	/// \brief The spawning task, or NULL for kernel-spawned processes and
	/// tasks whose parent orphaned them.  Set once at clone; used for the
	/// waitpid/reparent identity checks where a raw pid could alias a
	/// recycled slot.  Not a counted reference — the pointer is only ever
	/// compared, never dereferenced, so a freed parent can't trap it.
	struct task_struct *parent;
	uint32_t       flags;      ///< \brief TASK_F_* bits
	volatile bool  on_cpu;     ///< \brief executing on a CPU now; gates cross-CPU wakeups
	/// \brief Owning reference to the address space (user tasks only; NULL for
	/// kernel tasks).  The task itself owns it because the scheduler's reaper
	/// frees the space after CR3 has switched away — nothing else may hold
	/// the reference past exit.
	struct mm    *mm;
	/// \brief The mm actually loaded on whatever CPU last ran this task —
	/// Linux's active_mm.  For a user task this mirrors mm; for a kernel
	/// task it records the lazily-borrowed user mm (cpu_mm[] in sched/core.c)
	/// so the task always describes the address space it is running under.
	/// Borrowed, not owned: the cpu_mm slot holds the reference.
	struct mm      *active_mm;
	uint64_t       cr3;        ///< \brief PML4 phys mirror of mm->pgd (0 = kernel)
	struct task_struct *run_next;   ///< \brief run queue linkage
	struct task_struct *wait_next;  ///< \brief wait_queue linkage on the waited-on task
	/// \brief Mutex waiter-list linkage.  Deliberately NOT wait_next: that field is the
	/// exit wait queue's, and sharing one pointer between the two lists means
	/// a task linked into both has its link overwritten by whichever came
	/// second -- truncating the other list and losing every entry behind it.  A
	/// mutex whose waiter list is truncated releases with waiters it can no
	/// longer see, and those tasks stay THREAD_BLOCKED forever while the mutex
	/// sits free.
	struct task_struct *mutex_next;

	/// \brief Number of mutexes this task currently holds.  sched_kill refuses to
	/// terminate a task with any held, because the lock would never be released
	/// (wedging every other user of it) and releasing it on the task's behalf
	/// would publish half-finished state.
	uint32_t       locks_held;
	/// \brief x87/SSE state, saved and restored by the context switch.  Before this
	/// existed the switch saved 15 GP registers and nothing else, so two user
	/// processes sharing a CPU silently corrupted each other's XMM registers --
	/// masked only by building everything -mgeneral-regs-only.
	/// FXSAVE64/FXRSTOR64 need a 16-byte-aligned operand. Keep explicit
	/// slack and alignment so this member remains correct independently of
	/// the enclosing object's layout; slab allocations are also aligned.
	uint8_t  fpu_area[512 + 16];
	uint8_t *fpu;
	uint64_t       sleep_deadline; ///< \brief tick at which to wake (0 = not sleeping)
	struct task_struct *sleep_next;   ///< \brief sleep queue linkage

	/// \brief Data pages resident in this task's address space (seeded from the
	/// ELF load; page-table pages excluded).  Per-process page accounting,
	/// audit P6's "no page budget" -- the enforced cap comes with the VMA
	/// layer, which can refuse a mapping; this is the count it will police.
	uint64_t      resident_pages;
	/// \brief The task's descriptor table and filesystem context, as
	/// refcounted objects (Linux files_struct/fs_struct).  User tasks own
	/// one reference each — fork clones rather than shares — so exit's
	/// files_put is where descriptors close.  NULL on kernel tasks.
	files_struct_t *files;
	fs_struct_t    *fs;
	cred_t        cred;
	volatile bool    exited;
	volatile int32_t exit_status;
	/// \brief Outstanding process_find_ref references, and whether the table slot has
	/// been released.  The struct is freed by whichever of the three finishers
	/// — process_reap, the last process_put, the scheduler reaper setting
	/// TASK_F_STACK_FREED — runs last, under proc_table_lock.  After the
	/// process/thread merge the zombie task must outlive its own kernel stack:
	/// the reaper frees kstack + drops mm first, and only then may the struct
	/// be freed (see task_release_stack in kernel/pid.c).
	uint32_t         refs;
	bool             reaped;
	struct task_struct *wait_queue;  ///< \brief tasks blocked in sys_waitpid on us
	/// \brief Which end of the console this task is currently sitting on.  Ctrl+C is
	/// polled by every sys_waitpid caller, so in a login -> shell -> job chain
	/// several processes watch the same console at once; without these, whichever
	/// waiter peeked first won and login could kill the shell instead of the job.
	/// A waiter only claims a Ctrl+C when its target is doing neither — i.e. the
	/// target is the foreground job rather than an intermediate shell.
	volatile bool    in_waitpid;
	volatile bool    in_console_read;
	char             name[32];    ///< \brief basename of spawned ELF path
};

/* ---- task creation (kernel/fork.c) ---- */

/// \brief Create a new kernel task. Added to run queue automatically.
///
/// \param fn Thread entry function.
/// \param arg Argument passed to the entry function.
/// \return Result of type struct task_struct *.
struct task_struct *thread_create(thread_fn_t fn, void *arg);

/// \brief Create a user-mode task. NOT added to the run queue — the caller
/// makes it runnable via process_start() once credentials/fds are initialized.
/// entry_rip and user_rsp are the ring-3 RIP/RSP; the task takes ownership
/// of `mm` (it mirrors mm->pgd into cr3 for the context switch).
///
/// \param entry_rip Initial instruction pointer in user mode.
/// \param user_rsp Initial stack pointer in user mode.
/// \param mm Owning address-space handle; freed with the task.
/// \return Result of type struct task_struct *.
struct task_struct *thread_create_user(uint64_t entry_rip, uint64_t user_rsp,
	struct mm *mm);

/// \brief Create a user-mode task resuming in an explicit context — the
/// fork path, whose child continues at the parent's post-syscall RIP with
/// rax=0.  NOT added to the run queue (same contract as
/// thread_create_user); the task takes ownership of `mm`.
///
/// \param mm Owning address-space handle; freed with the task.
/// \param ctx Full user register state (rip/rflags/rsp plus all GP regs).
/// \return Result of type struct task_struct *.
struct task_struct *thread_create_user_ctx(struct mm *mm,
	const struct user_ctx *ctx);

/// \brief Register the current execution context as a scheduler task (BSP).
///
/// \return Result of type struct task_struct *.
struct task_struct *thread_create_current(void);

/// \brief Create an idle task (TASK_F_IDLE, NOT added to run queue).
///
/// \return Result of type struct task_struct *.
struct task_struct *thread_create_idle(void);

/// \brief Create a process from an already-loaded ELF result (entry/user_sp/cr3).
/// The task is created parked; call process_start() to run it.
///
/// \param r R.
/// \return Result of type struct task_struct *.
struct task_struct *process_create_from_result(const elf_load_result_t *r);

/// \brief fork()'s half of the clone: a parked child task sharing `parent`'s
/// credentials, cwd, name and descriptor table (fresh references on each
/* ---- task_clone flag surface (kernel/fork.c) ----
 * Linux's kernel_clone takes a clone_flags word deciding which resource
 * objects the child shares vs copies.  The consumers for sharing don't
 * exist yet (single-threaded processes), but the flag-driven shape is the
 * API both fork and spawn go through today. */
#define CLONE_VM     0x01u  ///< share parent's mm (thread — Stage 4)
#define CLONE_FILES  0x02u  ///< share files_struct (else per-slot-ref copy)
#define CLONE_FS     0x04u  ///< share fs_struct (else cwd copy)
#define CLONE_CREDS  0x08u  ///< inherit parent creds (else fresh uid/gid 0)

/// \brief The single Linux-style clone path: build a parked child task from
/// `parent` under `clone_flags`.  `mm` may supply a pre-built address space
/// (spawn passes the freshly loaded image's); with mm == NULL the child's
/// space comes from the flags — CLONE_VM shares parent's, otherwise a
/// CoW mm_fork.  files/fs are shared under CLONE_FILES/CLONE_FS, cloned
/// otherwise (fresh tables when parent is NULL; an empty file table when
/// `mm` is supplied, so spawn inherits only the cwd).  tgid/parent/ppid are
/// populated here; the caller finishes ABI bits (stdio, name, creds) and
/// publishes via process_start().
///
/// \param parent Task being cloned (NULL = kernel-spawned, no inheritance).
/// \param clone_flags CLONE_* bitmask.
/// \param ctx Child's initial user register state (NULL: no user frame).
/// \param mm Address space to adopt, or NULL to derive from parent/flags.
/// \return the parked child task, or NULL on failure.
struct task_struct *task_clone(struct task_struct *parent, uint32_t clone_flags,
	const struct user_ctx *ctx, struct mm *mm);

/// \brief fork(2): a CoW copy of `parent` resuming in `ctx` — the parent's
/// saved user context with rax=0.  Equivalent to
/// task_clone(parent, CLONE_CREDS, ctx, NULL).  Returns the parked child —
/// make it runnable with process_start().
///
/// \param parent The process being cloned.
/// \param ctx Child's initial user register state.
/// \return the parked child task, or NULL on allocation failure.
struct task_struct *process_create_fork(struct task_struct *parent,
	const struct user_ctx *ctx);

/// \brief Load an ELF binary and create a user-mode task. Returns NULL on failure.
///
/// \param elf_data Elf data.
/// \param size Size in bytes.
/// \return NULL on failure.
struct task_struct *process_create_from_elf(const void *elf_data, uint64_t size);

/// \brief Make a fully-initialized process runnable (adds it to the run queue).
/// Call only after credentials, fds, and name are set.
///
/// \param proc Process to operate on.
/// \return No value.
void process_start(struct task_struct *proc);

/* ---- exit and reap (kernel/exit.c) ---- */

/// \brief The Linux do_exit analog — the ONLY way a task dies voluntarily:
/// drops files, then fs, reparents children, records `status` and wakes
/// waiters, reaps itself if orphaned, then marks DEAD and reschedules.
/// User-context teardown runs with interrupts on (it may take vfs_lock and
/// block I/O); only the final state switch runs cli'd.  Never returns.
///
/// \param status Exit status (sys_exit's low byte, 130 for Ctrl+C/SIGINT).
/// \return No value.
void task_exit(int32_t status);

/// \brief Block the current task until `target` exits (used by sys_waitpid).
///
/// \param target Process to operate on.
/// \param ms Duration in milliseconds.
/// \return Result of type bool.
bool process_wait_timeout(struct task_struct *target, uint64_t ms);

/// \brief Mark `proc` exited with `status` and wake all waiters (lock-protected).
///
/// \param proc Process to operate on.
/// \param status Status.
/// \return No value.
void process_mark_exited(struct task_struct *proc, int32_t status);

/// \brief Forcibly terminate a process (SIGKILL semantics). Safe to call from kernel.
///
/// \param proc Process to operate on.
/// \return No value.
void process_kill(struct task_struct *proc);

/// \brief Release every fd the process holds (pipes, files, sockets).
///
/// \param proc Process to operate on.
/// \return No value.
void process_close_all_fds(struct task_struct *proc);

/// \brief Called when `parent` exits: collect its zombie children and orphan the rest
/// so nothing is left waiting on a parent that will never call waitpid.
///
/// \param parent Parent object.
/// \return No value.
void process_orphan_children(struct task_struct *parent);

/// \brief Reap `proc` if it has exited and no live parent can ever wait on it.
///
/// \param proc Process to operate on.
/// \return No value.
void process_reap_if_orphaned(struct task_struct *proc);

void thread_yield(void);

/* ---- pid table (kernel/pid.c) ---- */

/// \brief Claim a pid and a process-table slot for a fully built process.
/// Used by the create paths: a process without a slot could never be
/// waited on or reaped.
///
/// \param proc Process to operate on.
/// \return true if published, false if the table is full.
bool process_publish(struct task_struct *proc);

/// \brief Look a process up by pid and take a reference, so the struct cannot be freed
/// while the caller still holds the pointer.  Release it with process_put.
/// This replaces a process_find that returned a raw pointer after dropping
/// proc_table_lock: a parent's waitpid could reap and kfree the struct between
/// the lookup and the caller's first dereference, a use-after-free reachable
/// from kill(2) and made worse by pid reuse handing the same number to a
/// different process.
///
/// \param pid Pid.
/// \return Result of type struct task_struct *.
struct task_struct *process_find_ref(uint32_t pid);

/// \brief Drop a reference taken by process_find_ref, freeing the struct if it has
/// already been reaped, its stack already released, and this was the last
/// reference.
///
/// \param proc Process to operate on.
/// \return No value.
void process_put(struct task_struct *proc);

/// \brief Existence check that never hands out a pointer, for callers that only need to
/// know whether a pid is still live.
///
/// \param pid Pid.
/// \return Result of type bool.
bool process_exists(uint32_t pid);

/// \brief Free an exited process's struct and release its table slot.  Idempotent:
/// only the caller that removes the table entry frees the struct, so a racing
/// second reap of the same process is a no-op rather than a double free.  The
/// free itself waits for outstanding references AND for the scheduler reaper
/// to have released the kernel stack (TASK_F_STACK_FREED) — whichever of the
/// three finishers runs last performs the kfree.
///
/// \param proc Process to operate on.
/// \return No value.
void process_reap(struct task_struct *proc);

/// \brief Called by the scheduler's reaper after it has freed a user task's
/// kernel stack and dropped its mm: marks the struct's stack released and
/// frees it if the process table has already let go.  Kernel tasks are
/// never published, so the reaper frees them directly instead.
///
/// \param t Dead task whose stack has just been freed.
/// \return No value.
void task_release_stack(struct task_struct *t);

/// \brief Fill buf with a human-readable process table (null-terminated).
/// Returns the number of bytes written, including the NUL terminator.
///
/// \param buf Data buffer.
/// \param bufsz Bufsz.
/// \return the number of bytes written, including the NUL terminator.
uint32_t process_ps(char *buf, uint32_t bufsz);

#endif
