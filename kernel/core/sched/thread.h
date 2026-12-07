#ifndef KERNEL_SCHED_THREAD_H
#define KERNEL_SCHED_THREAD_H

#include <stdbool.h>
#include <stdint.h>

struct mm;

/// \brief Complete ring-3 register state for a thread that starts (or
/// restarts) in userland mid-program: a fork child's copy of its parent's
/// context, or a fresh image's clean slate.  The GP set is every register
/// user code can observe after a syscall — rax is where the fork return
/// value (0) goes.
struct user_ctx {
	uint64_t rax, rbx, rcx, rdx, rbp, rsi, rdi;
	uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
	uint64_t rip, rflags, rsp;
};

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

void thread_exit(void);
void thread_yield(void);

/// \brief Assembly trampoline that calls fn(arg) then thread_exit.
///
/// \return No value.
void thread_run_trampoline(void);

#endif
