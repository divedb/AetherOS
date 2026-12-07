#include "mm/vmalloc.h"
#include "core/sched/thread.h"

#include <stddef.h>
#include <stdint.h>

#include "core/panic.h"
#include "mm/heap.h"
#include "mm/mm.h"
#include "core/sched/sched.h"
#include "test/ktrace.h"

#define THREAD_KSTACK_SIZE 65536ULL

static uint32_t next_tid;
static struct kmem_cache *thread_cache; ///< \brief first created by BSP sched_init

/// \brief Initial kernel stack frame layout (20 qwords, growing downward from
/// stack_top). Pushed order matches apic_timer_isr in sched_asm.asm:
/// rax, rbx, rcx, rdx, rbp, rdi, rsi, r8..r15  (15 GP regs)
/// + hardware iretq frame: RIP, CS, RFLAGS, RSP, SS
/// After apic_timer_isr pops r15..rax and executes iretq, the CPU restores
/// RIP/CS/RFLAGS and RSP/SS from the hardware frame.
#define FRAME_QWORDS 20   ///< \brief 15 GP + 5 hardware

/// \brief Indices within the 20-qword frame (from lowest address = index 0).
#define IDX_R15  0
#define IDX_R14  1
#define IDX_R13  2
#define IDX_R12  3
#define IDX_R11  4
#define IDX_R10  5
#define IDX_R9   6
#define IDX_R8   7
#define IDX_RSI  8   ///< \brief fn
#define IDX_RDI  9   ///< \brief arg
#define IDX_RBP  10
#define IDX_RDX  11
#define IDX_RCX  12
#define IDX_RBX  13
#define IDX_RAX  14
#define IDX_RIP  15
#define IDX_CS   16
#define IDX_RFLAGS 17
#define IDX_RSP  18   ///< \brief restored RSP after iretq
#define IDX_SS   19

static struct thread *alloc_thread(void)
{
	/// \brief Returns NULL rather than panicking: a user process can drive this from a
	/// spawn loop, and halting the machine on a failed allocation turned an
	/// unprivileged out-of-memory condition into a denial of service.  Every
	/// caller propagates the NULL up to the syscall, which fails with -ENOMEM.
	if (!thread_cache) thread_cache = kmem_cache_create("thread", sizeof(struct thread));
	struct thread *t = kmem_cache_alloc(thread_cache);
	if (t == NULL) {
		return NULL;
	}
	t->rsp        = 0;
	t->kstack     = NULL;
	t->kstack_size = 0;
	t->kstack_top  = 0;
	t->state      = THREAD_READY;
	t->tid        = next_tid++;
	t->is_idle    = false;
	t->is_user    = false;
	t->cr3        = 0;
	t->mm         = NULL;
	t->run_next   = NULL;
	t->wait_next  = NULL;
	t->mutex_next = NULL;
	t->on_waitq   = false;
	t->locks_held = 0;
	t->kill_pending = false;
	t->on_cpu     = false;
	/// \brief kmalloc does not zero, so these must be set explicitly.  `process` in
	/// particular is read by sched_current_process() on every kernel thread;
	/// left uninitialized it is a heap-garbage pointer that callers treat as a
	/// live process (permission checks and vfs_resolve both dereference it).
	t->process        = NULL;
	t->sleep_next     = NULL;
	t->sleep_deadline = 0;

	/// \brief Point fpu at the first 16-byte-aligned byte of the slack buffer; see the
	/// note in struct thread about independent member alignment.
	t->fpu = (uint8_t *)(((uintptr_t)t->fpu_area + 15U) & ~(uintptr_t)15U);

	/// \brief A valid "freshly initialised FPU" FXSAVE image: all zero except the x87
	/// control word and MXCSR, which must hold their architectural defaults.
	/// FXRSTOR #GPs if MXCSR has reserved bits set, so this cannot just be
	/// zeroed.  (MXCSR_MASK is ignored on restore, so leaving it 0 is fine.)
	for (uint32_t i = 0; i < 512U; ++i) t->fpu[i] = 0;
	t->fpu[0] = 0x7f; t->fpu[1] = 0x03;          ///< \brief FCW   = 0x037f
	t->fpu[24] = 0x80; t->fpu[25] = 0x1f;        ///< \brief MXCSR = 0x1f80
	return t;
}

struct thread *thread_create(thread_fn_t fn, void *arg)
{
	struct thread *t = alloc_thread();
	if (t == NULL) {
		return NULL;
	}

	t->kstack_size = THREAD_KSTACK_SIZE;
	t->kstack      = vmalloc_guarded(THREAD_KSTACK_SIZE);
	if (t->kstack == NULL) {
		kfree(t);
		return NULL;
	}
	t->kstack_top = (uint64_t)(uintptr_t)t->kstack + THREAD_KSTACK_SIZE;

	/// \brief Set up the initial stack frame at the top of the stack.
	uint64_t *stack_top =
		(uint64_t *)((char *)t->kstack + THREAD_KSTACK_SIZE);
	uint64_t *frame = stack_top - FRAME_QWORDS;

	for (int i = 0; i < FRAME_QWORDS; ++i) {
		frame[i] = 0;
	}

	frame[IDX_RSI]   = (uint64_t)(uintptr_t)fn;
	frame[IDX_RDI]   = (uint64_t)(uintptr_t)arg;
	frame[IDX_RIP]   = (uint64_t)(uintptr_t)thread_run_trampoline;
	frame[IDX_CS]    = 0x08ULL;              ///< \brief kernel code selector
	frame[IDX_RFLAGS] = 0x202ULL;            ///< \brief IF=1, reserved bit 1
	frame[IDX_RSP]   = (uint64_t)(uintptr_t)stack_top;
	frame[IDX_SS]    = 0x10ULL;              ///< \brief kernel data selector

	t->rsp = (uint64_t)(uintptr_t)frame;

	sched_add(t);
	return t;
}

struct thread *thread_create_current(void)
{
	/// \brief Boot-time only (registering the running CPU as a thread), and there is no
	/// way to continue without it.
	struct thread *t = alloc_thread();
	if (t == NULL) {
		panic("thread: current-thread kmalloc failed");
	}
	t->state = THREAD_RUNNING;
	/// \brief rsp will be filled in by the first sched_tick invocation.
	return t;
}

struct thread *thread_create_idle(void)
{
	/// \brief Boot-time only, and the scheduler cannot run without an idle thread, so
	/// failing here really is unrecoverable — unlike the user-driven paths.
	struct thread *t = alloc_thread();
	if (t == NULL) {
		panic("thread: idle thread kmalloc failed");
	}
	t->kstack_size = THREAD_KSTACK_SIZE;
	t->kstack      = vmalloc_guarded(THREAD_KSTACK_SIZE);
	if (t->kstack == NULL) {
		panic("thread: idle stack kmalloc failed");
	}
	t->kstack_top = (uint64_t)(uintptr_t)t->kstack + THREAD_KSTACK_SIZE;
	t->is_idle = true;
	t->state   = THREAD_RUNNING;

	/// \brief Give the idle thread a real initial frame instead of leaving rsp at 0 to
	/// be "set on first preemption".  That held only while an idle thread could
	/// never be *dispatched* before it had first been switched away from: the
	/// run queue always contained the current thread, so rq_take never came back
	/// empty.  It does now -- every queued thread can be momentarily unavailable
	/// while it finishes switching off another CPU -- and dispatching an idle
	/// thread with rsp == 0 makes the scheduler stub load RSP=0 and double-fault.
	/// Entering here simply runs the idle loop, which is what the CPU would be
	/// doing anyway.
	uint64_t *stack_top =
		(uint64_t *)((char *)t->kstack + THREAD_KSTACK_SIZE);
	uint64_t *frame = stack_top - FRAME_QWORDS;

	for (int i = 0; i < FRAME_QWORDS; ++i) {
		frame[i] = 0;
	}

	frame[IDX_RSI]    = (uint64_t)(uintptr_t)sched_idle_loop;  ///< \brief fn
	frame[IDX_RDI]    = 0;                                     ///< \brief arg
	frame[IDX_RIP]    = (uint64_t)(uintptr_t)thread_run_trampoline;
	frame[IDX_CS]     = 0x08ULL;
	frame[IDX_RFLAGS] = 0x202ULL;            ///< \brief IF=1
	frame[IDX_RSP]    = (uint64_t)(uintptr_t)stack_top;
	frame[IDX_SS]     = 0x10ULL;

	t->rsp = (uint64_t)(uintptr_t)frame;
	return t;
}

struct thread *thread_create_user_ctx(struct mm *mm, const struct user_ctx *ctx)
{
	struct thread *t = alloc_thread();
	if (t == NULL) {
		return NULL;
	}

	t->kstack_size = THREAD_KSTACK_SIZE;
	t->kstack      = vmalloc_guarded(THREAD_KSTACK_SIZE);
	if (t->kstack == NULL) {
		kfree(t);
		return NULL;
	}
	t->kstack_top = (uint64_t)(uintptr_t)t->kstack + THREAD_KSTACK_SIZE;
	t->is_user    = true;
	t->mm         = mm;
	t->cr3        = mm->pgd;

	/// \brief Same 20-qword iretq frame as kernel threads, but with user
	/// selectors and every GP register the resumed context carries.
	uint64_t *stack_top = (uint64_t *)(uintptr_t)t->kstack_top;
	uint64_t *frame     = stack_top - FRAME_QWORDS;

	for (int i = 0; i < FRAME_QWORDS; ++i) {
		frame[i] = 0;
	}

	frame[IDX_R15] = ctx->r15;
	frame[IDX_R14] = ctx->r14;
	frame[IDX_R13] = ctx->r13;
	frame[IDX_R12] = ctx->r12;
	frame[IDX_R11] = ctx->r11;
	frame[IDX_R10] = ctx->r10;
	frame[IDX_R9]  = ctx->r9;
	frame[IDX_R8]  = ctx->r8;
	frame[IDX_RSI] = ctx->rsi;
	frame[IDX_RDI] = ctx->rdi;
	frame[IDX_RBP] = ctx->rbp;
	frame[IDX_RDX] = ctx->rdx;
	frame[IDX_RCX] = ctx->rcx;
	frame[IDX_RBX] = ctx->rbx;
	frame[IDX_RAX] = ctx->rax;
	frame[IDX_RIP]    = ctx->rip;
	frame[IDX_CS]     = 0x33ULL;   ///< \brief GDT_USER_CODE_64, RPL=3
	frame[IDX_RFLAGS] = ctx->rflags;
	frame[IDX_RSP]    = ctx->rsp;
	frame[IDX_SS]     = 0x2bULL;   ///< \brief GDT_USER_DATA, RPL=3

	t->rsp = (uint64_t)(uintptr_t)frame;

	/// \brief NOT added to the run queue here.  The owning process must finish
	/// initializing credentials/fds before making the thread runnable via
	/// process_start(); otherwise the child can be scheduled on another CPU
	/// and run with stale (root) credentials and no inherited fds.
	return t;
}

struct thread *thread_create_user(uint64_t entry_rip, uint64_t user_rsp,
	struct mm *mm)
{
	struct user_ctx ctx = { 0 };
	ctx.rip    = entry_rip;
	ctx.rsp    = user_rsp;
	ctx.rflags = 0x202ULL;   ///< \brief IF=1
	return thread_create_user_ctx(mm, &ctx);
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

void thread_yield(void)
{
	SCHED_YIELD();
}
