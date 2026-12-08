#include "task/task.h"

#include <stddef.h>
#include <stdint.h>

#include "arch/x86_64/process.h"
#include "drivers/tty/console.h"
#include "drivers/tty/serial.h"
#include "fs/exec.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/mm.h"
#include "mm/vmalloc.h"
#include "core/panic.h"
#include "sched/sched.h"

/// \file kernel/task/fork.c
///
/// \brief Task creation: the slab-cached task struct, kernel and user
/// stack-frame setup (through the arch/x86_64/process.c builders), the
/// kernel-thread, idle and BSP-registration paths, and the process
/// creation bodies — kernel/fork.c's analog in the
/// docs/task-struct-design.md layout.

#define THREAD_KSTACK_SIZE 65536ULL

static uint32_t next_tid;
static struct kmem_cache *thread_cache; ///< \brief first created by BSP sched_init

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

/// \brief Allocate the vmalloc'd kernel stack for a task, recording
/// kstack/kstack_size/kstack_top.
///
/// \param t Freshly allocated thread to grow a stack on.
/// \return true on success.
static bool thread_alloc_kstack(struct thread *t)
{
	t->kstack_size = THREAD_KSTACK_SIZE;
	t->kstack      = vmalloc_guarded(THREAD_KSTACK_SIZE);
	if (t->kstack == NULL) {
		return false;
	}
	t->kstack_top = (uint64_t)(uintptr_t)t->kstack + THREAD_KSTACK_SIZE;
	return true;
}

struct thread *thread_create(thread_fn_t fn, void *arg)
{
	struct thread *t = alloc_thread();
	if (t == NULL) {
		return NULL;
	}
	if (!thread_alloc_kstack(t)) {
		kfree(t);
		return NULL;
	}

	/// \brief The kernel frame enters thread_run_trampoline(fn, arg).
	t->rsp = arch_init_kernel_frame((void *)(uintptr_t)t->kstack_top,
		fn, arg);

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
	if (!thread_alloc_kstack(t)) {
		panic("thread: idle stack kmalloc failed");
	}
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
	t->rsp = arch_init_kernel_frame((void *)(uintptr_t)t->kstack_top,
		(void (*)(void *))(uintptr_t)sched_idle_loop, NULL);
	return t;
}

struct thread *thread_create_user_ctx(struct mm *mm, const struct user_ctx *ctx)
{
	struct thread *t = alloc_thread();
	if (t == NULL) {
		return NULL;
	}
	if (!thread_alloc_kstack(t)) {
		kfree(t);
		return NULL;
	}
	t->is_user    = true;
	t->mm         = mm;
	t->cr3        = mm->pgd;

	/// \brief Same 20-qword iretq frame as kernel threads, but with user
	/// selectors and every GP register the resumed context carries.
	t->rsp = arch_init_user_frame((void *)(uintptr_t)t->kstack_top, ctx);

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

void thread_yield(void)
{
	SCHED_YIELD();
}

/// \brief Make a fully-initialized process runnable.  Called only after credentials,
/// fds, and name are set, so the thread never runs with stale state.
///
/// \param proc Process to operate on.
/// \return No value.
void process_start(struct process *proc)
{
    if (proc && proc->thread) sched_add(proc->thread);
}

struct process *process_create_from_result(const elf_load_result_t *r)
{
    struct process *proc = (struct process *)kmalloc(sizeof(struct process));
    if (proc == NULL) {
        serial_write("process: kmalloc failed\n");
        mm_put(r->mm);
        return NULL;
    }

    proc->cr3         = r->cr3;
    proc->mm          = r->mm;   ///< \brief borrowed: the thread below owns the reference
    proc->resident_pages = r->pages;
    proc->exited      = false;
    proc->refs        = 0;
    proc->reaped      = false;
    proc->exit_status = 0;
    proc->wait_queue  = NULL;
    proc->in_waitpid      = false;
    proc->in_console_read = false;
    proc->name[0]     = '\0';
    struct process *parent = sched_current_process();
    proc->ppid        = parent ? parent->pid : 0;   ///< \brief 0 = spawned by the kernel
    if (parent && parent->cwd[0]) {
        strncpy(proc->cwd, parent->cwd, sizeof(proc->cwd) - 1);
        proc->cwd[sizeof(proc->cwd) - 1] = '\0';
    } else {
        proc->cwd[0] = '/'; proc->cwd[1] = '\0';
    }
    fd_table_init(&proc->fds);
    /// \brief stdio: every process starts on the shared console.  A spawning parent
    /// replaces fd 0/1 with pipe ends after this (fd_install_at).  The console
    /// description is immortal, so installing and closing it is free.
    fd_install_at(&proc->fds, 0, console_file());
    fd_install_at(&proc->fds, 1, console_file());
    fd_install_at(&proc->fds, 2, console_file());
    cred_init(&proc->cred, 0, 0);
    proc->thread = thread_create_user(r->entry, r->user_sp, r->mm);
    if (proc->thread == NULL) {
        serial_write("process: no memory for a thread\n");
        mm_put(r->mm);
        kfree(proc);
        return NULL;
    }
    proc->thread->process = proc;

    /// \brief Assign the pid and publish into the table atomically.  Publishing must
    /// succeed: a process that was started without a table slot was invisible to
    /// ps, could never be waited on, and was never reaped — so refuse to create
    /// it at all rather than leaving a running orphan behind.
    if (!process_publish(proc)) {
        serial_write("process: table full\n");
        /// \brief The thread was never made runnable, so nothing else can reach it.
        /// The thread owns the address-space reference, so dropping it here
        /// releases the space and every VMA, page table and mapped page.
        mm_put(proc->thread->mm);
        proc->thread->mm = NULL;
        vfree_unpublished(proc->thread->kstack);
        kfree(proc->thread);
        kfree(proc);
        return NULL;
    }

    serial_write("process: created pid=");
    serial_write_dec(proc->pid);
    serial_write(" entry=");
    serial_write_hex(r->entry);
    serial_write("\n");

    return proc;
}

struct process *process_create_fork(struct process *parent,
	struct mm *child_mm, const struct user_ctx *ctx)
{
    struct process *proc = (struct process *)kmalloc(sizeof(struct process));
    if (proc == NULL) {
        serial_write("process: fork kmalloc failed\n");
        mm_put(child_mm);
        return NULL;
    }

    proc->cr3         = child_mm->pgd;
    proc->mm          = child_mm;   ///< \brief borrowed: the thread owns the reference
    proc->resident_pages = child_mm->resident;
    proc->exited      = false;
    proc->refs        = 0;
    proc->reaped      = false;
    proc->exit_status = 0;
    proc->wait_queue  = NULL;
    proc->in_waitpid      = false;
    proc->in_console_read = false;
    proc->ppid        = parent->pid;
    proc->cred        = parent->cred;
    strncpy(proc->cwd, parent->cwd, sizeof(proc->cwd) - 1);
    proc->cwd[sizeof(proc->cwd) - 1] = '\0';
    strncpy(proc->name, parent->name, sizeof(proc->name) - 1);
    proc->name[sizeof(proc->name) - 1] = '\0';

    fd_table_init(&proc->fds);
    /// \brief Shared descriptions, not just numbers: the child gets a fresh
    /// reference on every open file, so a close in either process leaves the
    /// other's descriptor — and a shared pipe end — alive.
    fd_table_clone(&proc->fds, &parent->fds);

    proc->thread = thread_create_user_ctx(child_mm, ctx);
    if (proc->thread == NULL) {
        serial_write("process: fork: no memory for a thread\n");
        process_close_all_fds(proc);
        mm_put(child_mm);
        kfree(proc);
        return NULL;
    }
    proc->thread->process = proc;

    /// \brief Same publication contract as process_create_from_result: a
    /// process without a table slot could never be waited on or reaped, so
    /// the failure unwinds the whole clone.
    if (!process_publish(proc)) {
        serial_write("process: fork: table full\n");
        process_close_all_fds(proc);
        mm_put(proc->thread->mm);
        proc->thread->mm = NULL;
        vfree_unpublished(proc->thread->kstack);
        kfree(proc->thread);
        kfree(proc);
        return NULL;
    }

    serial_write("process: fork pid=");
    serial_write_dec(proc->pid);
    serial_write(" of=");
    serial_write_dec(parent->pid);
    serial_write("\n");

    return proc;
}

struct process *process_create_from_elf(const void *elf_data, uint64_t size)
{
    elf_load_result_t result;
    if (!elf_load(elf_data, size, &result)) {
        serial_write("process: elf_load failed\n");
        return NULL;
    }
    struct process *proc = process_create_from_result(&result);
    if (proc) process_start(proc);
    return proc;
}
