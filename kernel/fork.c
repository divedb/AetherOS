#include <aether/sched/task.h>

#include <stddef.h>
#include <stdint.h>

#include <asm/process.h>
#include <aether/console.h>
#include <aether/serial.h>
#include <aether/binfmts.h>
#include <aether/string.h>
#include <aether/slab.h>
#include <aether/mm.h>
#include <aether/vmalloc.h>
#include <aether/panic.h>
#include <aether/sched.h>

/// \file kernel/fork.c
///
/// \brief Task creation: the slab-cached task struct, kernel and user
/// stack-frame setup (through the arch/x86/kernel/process.c builders), the
/// kernel-thread, idle and BSP-registration paths, and the process
/// creation bodies — kernel/fork.c's analog in the
/// docs/task-struct-design.md layout.

#define THREAD_KSTACK_SIZE 65536ULL

/// \brief Kernel tasks get pids from a separate high-based counter so they
/// can never collide with a process-table pid (kernel/pid.c's
/// alloc_pid_locked, which stays below this base) — a shared space would
/// let kill(2) hit a user task that happened to reuse a kernel task's
/// number.
#define KTHREAD_PID_BASE 0x40000000u

static uint32_t next_kthread_pid = KTHREAD_PID_BASE;
static struct kmem_cache *task_cache; ///< \brief first created by BSP sched_init

static struct task_struct *alloc_task(void)
{
	/// \brief Returns NULL rather than panicking: a user process can drive this from a
	/// spawn loop, and halting the machine on a failed allocation turned an
	/// unprivileged out-of-memory condition into a denial of service.  Every
	/// caller propagates the NULL up to the syscall, which fails with -ENOMEM.
	if (!task_cache) task_cache = kmem_cache_create("task", sizeof(struct task_struct));
	struct task_struct *t = kmem_cache_alloc(task_cache);
	if (t == NULL) {
		return NULL;
	}
	t->rsp        = 0;
	t->kstack     = NULL;
	t->kstack_size = 0;
	t->kstack_top  = 0;
	t->state      = THREAD_READY;
	t->pid        = next_kthread_pid++;
	t->tgid       = t->pid;          ///< \brief singleton group: tgid == pid
	t->ppid       = 0;
	t->parent     = NULL;
	t->flags      = TASK_F_KTHREAD;
	t->cr3        = 0;
	t->mm         = NULL;
	t->active_mm  = NULL;            ///< \brief filled by the scheduler's lazy-TLB switch
	t->run_next   = NULL;
	t->wait_next  = NULL;
	t->mutex_next = NULL;
	t->locks_held = 0;
	t->on_cpu     = false;
	t->sleep_next     = NULL;
	t->sleep_deadline = 0;

	/// \brief Process-side fields: kmalloc does not zero, so these must be set
	/// explicitly even on kernel tasks — a garbage pointer in any of them
	/// (cred, cwd, the wait queue) is a live-looking object to a path that
	/// only checks the pointer, not the KTHREAD flag.
	t->resident_pages   = 0;
	t->exited           = false;
	t->exit_status      = 0;
	t->refs             = 0;
	t->reaped           = false;
	t->wait_queue       = NULL;
	t->in_waitpid       = false;
	t->in_console_read  = false;
	t->name[0]          = '\0';
	/// \brief files/fs stay NULL for kernel tasks; the user create paths
	/// allocate them below (a kernel task must never reach a VFS path that
	/// dereferences them — task_current_process() filters on mm != NULL).
	t->files            = NULL;
	t->fs               = NULL;
	cred_init(&t->cred, 0, 0);

	/// \brief Point fpu at the first 16-byte-aligned byte of the slack buffer; see the
	/// note in struct task_struct about independent member alignment.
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
/// \param t Freshly allocated task to grow a stack on.
/// \return true on success.
static bool task_alloc_kstack(struct task_struct *t)
{
	t->kstack_size = THREAD_KSTACK_SIZE;
	t->kstack      = vmalloc_guarded(THREAD_KSTACK_SIZE);
	if (t->kstack == NULL) {
		return false;
	}
	t->kstack_top = (uint64_t)(uintptr_t)t->kstack + THREAD_KSTACK_SIZE;
	return true;
}

struct task_struct *thread_create(thread_fn_t fn, void *arg)
{
	struct task_struct *t = alloc_task();
	if (t == NULL) {
		return NULL;
	}
	if (!task_alloc_kstack(t)) {
		kfree(t);
		return NULL;
	}

	/// \brief The kernel frame enters thread_run_trampoline(fn, arg).
	t->rsp = arch_init_kernel_frame((void *)(uintptr_t)t->kstack_top,
		fn, arg);

	sched_add(t);
	return t;
}

struct task_struct *thread_create_current(void)
{
	/// \brief Boot-time only (registering the running CPU as a task), and there is no
	/// way to continue without it.
	struct task_struct *t = alloc_task();
	if (t == NULL) {
		panic("task: current-task kmalloc failed");
	}
	t->state = THREAD_RUNNING;
	/// \brief rsp will be filled in by the first sched_tick invocation.
	return t;
}

struct task_struct *thread_create_idle(void)
{
	/// \brief Boot-time only, and the scheduler cannot run without an idle task, so
	/// failing here really is unrecoverable — unlike the user-driven paths.
	struct task_struct *t = alloc_task();
	if (t == NULL) {
		panic("task: idle task kmalloc failed");
	}
	if (!task_alloc_kstack(t)) {
		panic("task: idle stack kmalloc failed");
	}
	t->flags |= TASK_F_IDLE;
	t->state  = THREAD_RUNNING;

	/// \brief Give the idle task a real initial frame instead of leaving rsp at 0 to
	/// be "set on first preemption".  That held only while an idle task could
	/// never be *dispatched* before it had first been switched away from: the
	/// run queue always contained the current task, so rq_take never came back
	/// empty.  It does now -- every queued task can be momentarily unavailable
	/// while it finishes switching off another CPU -- and dispatching an idle
	/// task with rsp == 0 makes the scheduler stub load RSP=0 and double-fault.
	/// Entering here simply runs the idle loop, which is what the CPU would be
	/// doing anyway.
	t->rsp = arch_init_kernel_frame((void *)(uintptr_t)t->kstack_top,
		(void (*)(void *))(uintptr_t)sched_idle_loop, NULL);
	return t;
}

struct task_struct *thread_create_user_ctx(struct mm *mm, const struct user_ctx *ctx)
{
	struct task_struct *t = alloc_task();
	if (t == NULL) {
		return NULL;
	}
	if (!task_alloc_kstack(t)) {
		kfree(t);
		return NULL;
	}
	t->flags     &= ~TASK_F_KTHREAD;
	t->mm         = mm;
	t->active_mm  = mm;
	t->cr3        = mm->pgd;

	/// \brief Same 20-qword iretq frame as kernel tasks, but with user
	/// selectors and every GP register the resumed context carries.
	t->rsp = arch_init_user_frame((void *)(uintptr_t)t->kstack_top, ctx);

	/// \brief NOT added to the run queue here.  The caller must finish
	/// initializing credentials/fds before making the task runnable via
	/// process_start(); otherwise the child can be scheduled on another CPU
	/// and run with stale (root) credentials and no inherited fds.
	return t;
}

struct task_struct *thread_create_user(uint64_t entry_rip, uint64_t user_rsp,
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
/// fds, and name are set, so the task never runs with stale state.
///
/// \param proc Process to operate on.
/// \return No value.
void process_start(struct task_struct *proc)
{
    if (proc) sched_add(proc);
}

/// \brief Unwind a task_clone child that failed partway: put every resource
/// object that may have been taken, drop the mm reference the parked task
/// owns, and free the stack + struct.  The child was never published or
/// scheduled, so nothing else can reach it.
///
/// \param proc Partially built child task.
/// \return No value.
static void task_clone_fail(struct task_struct *proc)
{
    files_put(proc->files);
    fs_put(proc->fs);
    mm_put(proc->mm);
    proc->mm = NULL;
    vfree_unpublished(proc->kstack);
    kfree(proc);
}

struct task_struct *task_clone(struct task_struct *parent, uint32_t clone_flags,
	const struct user_ctx *ctx, struct mm *mm)
{
    /// \brief Address space: caller-supplied (spawn adopts the loaded image),
    /// shared under CLONE_VM (threads — no consumer yet), or a CoW mm_fork.
    struct mm *child_mm = mm;
    if (child_mm == NULL) {
        if (clone_flags & CLONE_VM) {
            mm_get(parent->mm);
            child_mm = parent->mm;
        } else {
            child_mm = mm_fork(parent->mm);
        }
        if (child_mm == NULL) {
            serial_write("process: clone: no memory for mm\n");
            return NULL;
        }
    }

    struct task_struct *proc = thread_create_user_ctx(child_mm, ctx);
    if (proc == NULL) {
        serial_write("process: clone: no memory for a task\n");
        mm_put(child_mm);
        return NULL;
    }

    /// \brief The task owns the mm reference (the reaper drops it after CR3
    /// has switched away); everything else below is process state on the
    /// same object.
    proc->resident_pages = child_mm->resident;
    proc->parent      = parent;
    proc->ppid        = parent ? parent->pid : 0;   ///< \brief 0 = spawned by the kernel
    if (parent && (clone_flags & CLONE_CREDS)) {
        proc->cred    = parent->cred;
        strncpy(proc->name, parent->name, sizeof(proc->name) - 1);
        proc->name[sizeof(proc->name) - 1] = '\0';
    } else {
        cred_init(&proc->cred, 0, 0);
    }

    /// \brief Resource objects: share under CLONE_FILES/CLONE_FS, per-slot-ref
    /// clone otherwise.  With no parent the child gets fresh tables — a
    /// kernel-spawned process inherits nothing (spawn installs stdio itself).
    /// An adopted image (`mm` supplied: spawn) also starts with an empty
    /// file table and inherits only the cwd; copying the parent's
    /// descriptors would leak its pipe ends into the child and keep a
    /// pipeline's reader from ever seeing EOF.
    if (parent == NULL) {
        proc->files = files_alloc();
        proc->fs    = fs_alloc();
    } else {
        if (mm != NULL) {
            proc->files = files_alloc();
        } else {
            proc->files = (clone_flags & CLONE_FILES)
                ? files_get(parent->files) : files_clone(parent->files);
        }
        proc->fs    = (clone_flags & CLONE_FS)    ? fs_get(parent->fs)
                                                : fs_clone(parent->fs);
    }
    if (!proc->files || !proc->fs) {
        serial_write("process: clone: no memory for files/fs\n");
        task_clone_fail(proc);
        return NULL;
    }

    /// \brief Assign the pid and publish into the table atomically.  Publishing must
    /// succeed: a process that was started without a table slot was invisible to
    /// ps, could never be waited on, and was never reaped — so refuse to create
    /// it at all rather than leaving a running orphan behind.
    if (!process_publish(proc)) {
        serial_write("process: clone: table full\n");
        task_clone_fail(proc);
        return NULL;
    }

    return proc;
}

struct task_struct *process_create_from_result(const elf_load_result_t *r)
{
    /// \brief Spawn adopts the freshly loaded image's mm rather than cloning
    /// the parent's; files start empty (stdio is installed below) and creds
    /// are fresh — only the cwd is inherited, through fs_clone.
    struct user_ctx ctx;
    ctx.rip    = r->entry;
    ctx.rsp    = r->user_sp;
    ctx.rflags = 0x202ULL;   ///< \brief IF=1
    ctx.rdi = ctx.rsi = ctx.rbp = 0;
    ctx.rbx = ctx.rdx = ctx.rcx = ctx.rax = 0;
    ctx.r8 = ctx.r9 = ctx.r10 = ctx.r11 = 0;
    ctx.r12 = ctx.r13 = ctx.r14 = ctx.r15 = 0;

    struct task_struct *parent = task_current_process();
    struct task_struct *proc = task_clone(parent, 0, &ctx, r->mm);
    if (proc == NULL) {
        serial_write("process: no memory for a task\n");
        return NULL;
    }
    proc->resident_pages = r->pages;

    /// \brief stdio: every process starts on the shared console.  A spawning parent
    /// replaces fd 0/1 with pipe ends after this (fd_install_at).  The console
    /// description is immortal, so installing and closing it is free.
    fd_install_at(&proc->files->table, 0, console_file());
    fd_install_at(&proc->files->table, 1, console_file());
    fd_install_at(&proc->files->table, 2, console_file());

    serial_write("process: created pid=");
    serial_write_dec(proc->pid);
    serial_write(" entry=");
    serial_write_hex(r->entry);
    serial_write("\n");

    return proc;
}

struct task_struct *process_create_fork(struct task_struct *parent,
	const struct user_ctx *ctx)
{
    /// \brief fork = task_clone with a CoW mm, per-slot-ref files, cwd copy
    /// and inherited creds — no sharing flags set.
    struct task_struct *proc = task_clone(parent, CLONE_CREDS, ctx, NULL);
    if (proc == NULL) {
        serial_write("process: fork failed\n");
        return NULL;
    }

    serial_write("process: fork pid=");
    serial_write_dec(proc->pid);
    serial_write(" of=");
    serial_write_dec(parent->pid);
    serial_write("\n");

    return proc;
}

struct task_struct *process_create_from_elf(const void *elf_data, uint64_t size)
{
    elf_load_result_t result;
    if (!elf_load(elf_data, size, &result)) {
        serial_write("process: elf_load failed\n");
        return NULL;
    }
    struct task_struct *proc = process_create_from_result(&result);
    if (proc) process_start(proc);
    return proc;
}
