#include "syscall/syscall.h"

#include <stddef.h>
#include <stdint.h>

#include "drivers/acpi/acpi.h"
#include "drivers/tty/console.h"
#include "drivers/input/input.h"
#include "drivers/tty/serial.h"
#include "fs/exec.h"
#include "fs/pagecache/pagecache.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/mm.h"
#include "mm/pmm.h"
#include "mm/uaccess.h"
#include "mm/vmm.h"
#include "net/ipv4/dns.h"
#include "net/core/socket.h"
#include "fs/fd.h"
#include "fs/pipe.h"
#include "core/process.h"
#include "core/sched/sched.h"
#include "core/spinlock.h"
#include "core/sched/thread.h"
#include "os/socket.h"
#include "core/cred.h"

#define IA32_EFER  0xc0000080U
#define IA32_STAR  0xc0000081U
#define IA32_LSTAR 0xc0000082U
#define IA32_FMASK 0xc0000084U

/// \brief syscall entry point declared in syscall_entry.asm
///
/// \return No value.
extern void syscall_entry(void);

static void wrmsr(uint32_t msr, uint64_t value)
{
    uint32_t lo = (uint32_t)(value & 0xffffffffULL);
    uint32_t hi = (uint32_t)(value >> 32U);
    __asm__ volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32U) | lo;
}

void syscall_init(void)
{
    /// \brief Enable SYSCALL/SYSRET: set SCE bit in IA32_EFER.
    wrmsr(IA32_EFER, rdmsr(IA32_EFER) | 1U);

    /// \brief STAR[47:32] = kernel CS (0x08); SYSRET uses base 0x20:
    /// SYSRET SS = (0x20+8)|3 = 0x2b, CS64 = (0x20+16)|3 = 0x33.
    wrmsr(IA32_STAR, (0x0020ULL << 48U) | (0x0008ULL << 32U));

    /// \brief LSTAR = syscall entry RIP.
    wrmsr(IA32_LSTAR, (uint64_t)(uintptr_t)syscall_entry);

    /// \brief FMASK: clear IF and AC on SYSCALL entry.  Clearing AC matters for SMAP —
    /// otherwise userland could set AC itself and enter the kernel with the
    /// user-access barrier already disabled.
    wrmsr(IA32_FMASK, 0x200ULL | 0x40000ULL);

    serial_write("syscall: SYSCALL/SYSRET enabled\n");
}

/// \brief Syscall handlers

#define SYS_READ      0U
#define SYS_WRITE     1U
#define SYS_OPEN      2U
#define SYS_CLOSE     3U
/* Linux x86_64 numbers for the memory syscalls, matching the standard
   numbers above (read/write/open/...). */
#define SYS_MMAP      9U    ///< addr, len, prot, flags, fd, off
#define SYS_MPROTECT  10U   ///< addr, len, prot
#define SYS_MUNMAP    11U   ///< addr, len
#define SYS_BRK       12U   ///< addr (0 = query)
#define SYS_GETPID   39U
#define SYS_EXIT     60U
#define SYS_WAITPID  61U
#define SYS_GETUID  102U
#define SYS_GETGID  104U
#define SYS_GETEUID 107U
#define SYS_GETEGID 108U
#define SYS_STAT      4U
#define SYS_GETCWD   79U
#define SYS_CHDIR    80U
#define SYS_MKDIR    83U
#define SYS_UNLINK   87U
#define SYS_RMDIR    84U
#define SYS_SOCKET   41U
#define SYS_CONNECT  42U
#define SYS_SEND     44U
#define SYS_RECV     45U
#define SYS_PIPE      22U
#define SYS_CHOWN     92U
#define SYS_SETUID   105U
#define SYS_SETGID   106U
#define SYS_SLEEP     35U
#define SYS_KILL      62U
#define SYS_CHMOD     90U
#define SYS_RENAME    82U
#define SYS_FORK      57U   ///< \brief Linux x86_64 number
#define SYS_EXECVE    59U   ///< \brief Linux x86_64 number
#define SYS_SPAWN    500U
#define SYS_SPAWN_AS 501U
#define SYS_SETEUID  502U
#define SYS_SETEGID  503U
#define SYS_LISTDIR  600U
#define SYS_CREAT    601U
#define SYS_DNS      602U
#define SYS_PS       603U
#define SYS_MEMINFO  604U
#define SYS_DISKINFO 605U

/// \brief waitpid options (Linux value).
#define WNOHANG 1U

/// \brief How often a blocked waitpid wakes to look for Ctrl+C on the console.
#define CTRLC_POLL_MS 50U

/// \brief Ceiling on a single kernel bounce buffer sized by a user-supplied length.
/// sys_listdir and sys_ps used to kmalloc whatever the caller asked for, so any
/// unprivileged process could exhaust the kernel heap in one call.  Requests are
/// clamped rather than refused: both syscalls report how much they wrote, so a
/// caller that asks for more simply gets this much.
#define SYS_BUF_MAX (64U * 1024U)

static fd_table_t *current_fds(void)
{
    struct thread *t = sched_current();
    if (!t || !t->process) return NULL;
    struct process *p = (struct process *)t->process;
    return &p->fds;
}

/// \brief A descriptor arrives as a 64-bit register and every fd helper takes an int, so
/// narrowing it without a range check silently aliased: read(0x100000003, ...)
/// truncated to 3 and operated on that descriptor instead of reporting EBADF.
/// Reject anything that cannot name a slot before it is narrowed.
///
/// \param fd Fd.
/// \return Result of type bool.
static bool fd_in_range(uint64_t fd)
{
    return fd < (uint64_t)MAX_FDS;
}

/// \brief Map a VFS errno to the syscall ABI's negative errno.
/// The VFS_E* values are the ABI's errno numbers by construction (vfs.h), so
/// every known code passes through unchanged.  This used to be a table that
/// listed eight codes and folded the rest into EPERM, which told a caller that
/// a full disk (-ENOSPC), a broken pipe (-EPIPE) or a device fault (-EIO) was
/// a permission problem.  The switch is over the enum itself with no default,
/// so adding a VFS errno without passing it on here fails the build; anything
/// outside the enum is a code nothing should ever produce, reported as the
/// I/O failure it most plausibly is.
///
/// \param r R.
/// \return Result of type int64_t.
static int64_t sys_err(int r)
{
    if (r >= 0) return r;
    switch ((vfs_errno_t)(-r)) {
    case VFS_EPERM:
    case VFS_ENOENT:
    case VFS_EIO:
    case VFS_EBADF:
    case VFS_EAGAIN:
    case VFS_ENOMEM:
    case VFS_EACCES:
    case VFS_EEXIST:
    case VFS_ENOTDIR:
    case VFS_EISDIR:
    case VFS_EINVAL:
    case VFS_EMFILE:
    case VFS_EFBIG:
    case VFS_ENOSPC:
    case VFS_EPIPE:
    case VFS_ENAMETOOLONG:
    case VFS_ENOTEMPTY:
        return r;
    }
    return -VFS_EIO;
}

static int64_t sys_write(uint64_t fd, uint64_t buf_virt, uint64_t count)
{
    if (!fd_in_range(fd)) return -9;                 ///< \brief -EBADF
    if (!user_range_ok(buf_virt, count)) return -14; ///< \brief -EFAULT

    fd_table_t *fds = current_fds();
    vfs_file_t *f = fds ? fd_get(fds, (int)fd) : NULL;

    /// \brief Resolve by what the descriptor refers to, not by its number: the serial
    /// console is the fallback for an fd 1/2 with nothing installed on it, so
    /// a pipe or file redirected onto either one is honoured.
    if (!f) {
        if (fd != 1U && fd != 2U) return -9;
        char kbuf[512];
        uint64_t done = 0;
        while (done < count) {
            uint64_t chunk = count - done;
            if (chunk > sizeof(kbuf)) chunk = sizeof(kbuf);
            if (!copy_from_user(kbuf, (const char *)(uintptr_t)buf_virt + done, chunk))
                return done ? (int64_t)done : -14;
            for (uint64_t i = 0; i < chunk; ++i) serial_write_char(kbuf[i]);
            done += chunk;
        }
        return (int64_t)done;
    }

    /// \brief Stream user data through a kernel bounce buffer so no file op ever
    /// dereferences user memory directly (which would fault the kernel -- and
    /// the pipe op yields while holding its lock).  fd_get took a reference to
    /// `f`: every exit path below releases it.  The error paths used not to,
    /// so a description that hit EFAULT or EPIPE was never released: its
    /// memory, and the pipe end or inode reference it holds, leaked for good.
    char kbuf[512];
    uint64_t done = 0;
    while (done < count) {
        uint64_t chunk = count - done;
        if (chunk > sizeof(kbuf)) chunk = sizeof(kbuf);
        if (!copy_from_user(kbuf, (const char *)(uintptr_t)buf_virt + done, chunk)) {
            vfs_file_put(f);
            return done ? (int64_t)done : -14;
        }
        int64_t n = vfs_file_write(f, kbuf, (uint32_t)chunk);
        if (n < 0) {
            vfs_file_put(f);
            /// \brief The error code itself is reported: a full disk is ENOSPC, a
            /// pipe with no reader is EPIPE.
            return done ? (int64_t)done : sys_err((int)n);
        }
        done += (uint64_t)n;
        /// \brief A file that took less than it was offered is full -- a disk with no
        /// free blocks, a socket buffer that would not take the rest, or a pipe
        /// whose reader is gone.  Report the short count: returning `count`
        /// regardless would tell the caller dropped data was safely written.
        if ((uint64_t)n < chunk) break;
    }
    vfs_file_put(f);
    return (int64_t)done;
}

static int64_t sys_open(uint64_t path_virt, uint64_t flags, uint64_t mode)
{
    (void)mode;
    char path[512];
    if (strncpy_from_user(path, (const void *)(uintptr_t)path_virt, sizeof(path)) < 0)
        return -14; ///< \brief EFAULT

    /// \brief The VFS core checks traversal and read/write access against the
    /// caller's credentials during the walk and open.
    const cred_t *cred = vfs_cred_current();
    vfs_file_t *f = NULL;
    int64_t r = vfs_open_file(path, (int)flags, cred, &f);
    if (r) return sys_err(r);

    /// \brief Strip setuid/setgid before handing out a writable descriptor.
    /// A root-owned setuid binary that is group- or world-writable
    /// could otherwise be rewritten by an unprivileged user and would
    /// keep its bits — turning "can write this file" into "can run
    /// code as its owner".  Doing it at open time rather than on the
    /// write itself means a descriptor obtained earlier cannot be used
    /// to sneak past the check.  Act on the opened description, not a
    /// fresh path lookup, so the bits stripped are the file's own.
    if (cred) {
        vfs_stat_t st;
        uint32_t rw = (uint32_t)flags & 3u;
        if ((rw == 1u || rw == 2u) &&
            vfs_file_stat(f, &st) == 0 &&
            (st.mode & 06000u) != 0 && cred->euid != 0) {
            vfs_file_chmod(f, (uint16_t)(st.mode & (uint16_t)~06000u));
        }
    }

    fd_table_t *fds = current_fds();
    if (!fds) { vfs_file_put(f); return -9; }
    int fd = fd_install(fds, f);
    if (fd < 0) { vfs_file_put(f); return -24; } ///< \brief EMFILE
    return fd;
}

static int64_t sys_read(uint64_t fd, uint64_t buf_virt, uint64_t count)
{
    if (!fd_in_range(fd)) return -9;   ///< \brief -EBADF
    if (!user_range_ok(buf_virt, count)) return -14;
    if (count == 0) return 0;

    fd_table_t *fds = current_fds();
    char kbuf[512];
    uint32_t chunk = count > sizeof(kbuf) ? (uint32_t)sizeof(kbuf) : (uint32_t)count;

    /// \brief Resolve what the descriptor actually refers to *before* special-casing
    /// fd 0.  An open fd always reads from its own object; the console is only
    /// the fallback for an fd 0 with nothing installed on it.  Checking fd 0
    /// first instead would serve keyboard input to any socket or file that
    /// happened to land there.
    vfs_file_t *f = fds ? fd_get(fds, (int)fd) : NULL;
    if (!f) {
        if (fd != 0) return -9;
        int64_t n = vfs_file_read(console_file(), kbuf, chunk);
        if (n <= 0) return n;
        if (!copy_to_user((void *)(uintptr_t)buf_virt, kbuf, (uint64_t)n)) return -14;
        return n;
    }

    /// \brief Stream descriptors (pipes, sockets, console) serve one chunk per call:
    /// blocking only until *some* data exists, then returning what is there.
    /// Inode-backed files are seekable, so fill the whole request.
    if (!f->node) {
        int64_t n = vfs_file_read(f, kbuf, chunk);
        vfs_file_put(f);
        if (n <= 0) return n;   ///< \brief 0 = EOF; -11 = socket timeout; -1 = error
        if (!copy_to_user((void *)(uintptr_t)buf_virt, kbuf, (uint64_t)n)) return -14;
        return n;
    }

    uint64_t done = 0;
    while (done < count) {
        uint32_t part = (count - done) > sizeof(kbuf) ? (uint32_t)sizeof(kbuf)
                                                      : (uint32_t)(count - done);
        int64_t n = vfs_file_read(f, kbuf, part);
        if (n <= 0) break;
        if (!copy_to_user((void *)(uintptr_t)buf_virt + done, kbuf, (uint64_t)n)) {
            /// \brief Same discipline as sys_write: the fd_get reference goes back.
            vfs_file_put(f);
            return done ? (int64_t)done : -14;
        }
        done += (uint64_t)n;
        if ((uint32_t)n < part) break; ///< \brief EOF / short read
    }
    vfs_file_put(f);
    return (int64_t)done;
}

static int64_t sys_close(uint64_t fd)
{
    if (!fd_in_range(fd)) return -9;   ///< \brief -EBADF
    fd_table_t *fds = current_fds();
    if (!fds) return -9;
    /// \brief One path for every kind of descriptor: drop the table slot and its
    /// reference; the description's close op does the type-specific work
    /// (pipe EOF, TCP close, inode release).
    return fd_close(fds, (int)fd) ? -9 : 0;
}

static int64_t sys_exit(uint64_t status)
{
    struct thread *t = sched_current();
    struct process *proc = (struct process *)t->process;

    /// \brief Record exit status and wake any sys_waitpid callers.
    if (proc) {
        /// \brief Release every fd: pipe peers see EOF, and file/socket slots go back
        /// to their (small, global) tables instead of leaking.
        process_close_all_fds(proc);
        /// \brief Collect our zombies and orphan the survivors before we become
        /// unwaitable ourselves.
        process_orphan_children(proc);
        /// \brief Record exit status and wake sys_waitpid callers (lock-protected).
        process_mark_exited(proc, (int32_t)(status & 0xffU));
        /// \brief Collect ourselves if no one can ever waitpid us (no parent, or it is
        /// gone), while `proc` is still known to be live.  The thread reaper used
        /// to do this via t->process, which a parent's waitpid could already have
        /// freed.
        process_reap_if_orphaned(proc);
    }

    /// \brief The address space is destroyed by the scheduler reaper once this thread
    /// has been switched off its own CR3; freeing it here would tear down the
    /// page tables still loaded in CR3 (a use-after-free on SMP).

    /// \brief Disable interrupts, mark dead, and force a reschedule.
    ///
    /// \param memory Memory region to operate on.
    /// \return Result of type __asm__.
    __asm__ volatile("cli" ::: "memory");
    t->state = THREAD_DEAD;
    SCHED_YIELD();
    /// \brief Never reached.
    for (;;) {
        __asm__ volatile("hlt");
    }
    return 0;
}

static int64_t sys_waitpid(uint64_t pid, uint64_t status_virt, uint64_t options)
{
    /// \brief Referenced for the duration: this function blocks, polls the console and
    /// may kill the target, all while holding this pointer.
    struct process *target = process_find_ref((uint32_t)pid);
    if (!target) return -10;   ///< \brief ECHILD

    /// \brief Only a process's own parent may wait on it.  Without this check any user
    /// could wait on an arbitrary pid and then take the Ctrl+C path below to
    /// kill it — bypassing the uid check in sys_kill — or race a second waiter
    /// into process_reap and free a struct the other one is still holding.
    struct process *caller = sched_current_process();
    if (!caller || target->ppid != caller->pid) {
        process_put(target);
        return -10; ///< \brief ECHILD
    }

    /// \brief WNOHANG: report "still running" instead of blocking, so a shell can poll
    /// its background jobs and collect them as they finish.  Without a way to
    /// reap without blocking, every background job stayed a zombie for the
    /// lifetime of the shell.
    if ((options & WNOHANG) && !target->exited) {
        process_put(target);
        return 0;
    }

    caller->in_waitpid = true;
    while (!target->exited) {
        /// \brief Watch for Ctrl+C without consuming anything else: the child is reading
        /// the same console, and this loop used to dequeue a character per pass
        /// and throw away whatever was not 0x03 — so a keystroke that arrived
        /// while the parent was polling simply vanished (typing `ps` reached the
        /// shell as `s`).  Peek, and dequeue only the byte we act on.
        console_fill();
        /// \brief Claim a Ctrl+C only for a target that is the foreground job: one that is
        /// neither waiting on a child of its own nor reading the console itself.
        /// Otherwise, in a login -> shell -> job chain, login would race the shell
        /// for the keystroke and kill the shell out from under it.
        if (input_peek() == 0x03 && !target->in_waitpid && !target->in_console_read) {
            (void)input_getchar();
            process_kill(target);
            serial_write("^C\n");
            /// \brief Deliberately no break: if the victim was inside the kernel holding
            /// a lock, the kill is deferred and it publishes its own exit status
            /// when it unwinds.  Looping until `exited` means we never reap the
            /// struct while the thread is still using it.
        }
        /// \brief Block until the target exits, but wake often enough that the Ctrl+C
        /// check above actually gets to run while the child is alive.
        process_wait_timeout(target, CTRLC_POLL_MS);
    }
    caller->in_waitpid = false;
    if (status_virt) {
        int32_t st = target->exit_status << 8;
        copy_to_user((void *)(uintptr_t)status_virt, &st, sizeof(st)); ///< \brief best-effort
    }
    /// \brief Parent has collected the status: release the table slot, then drop our
    /// reference.  process_reap defers the kfree while this reference is held,
    /// so the order here is safe either way round.
    process_reap(target);
    process_put(target);
    return (int64_t)pid;
}

#define MAX_SPAWN_ARGS 16
#define MAX_ARG_LEN    256

/// \brief Open `path`, stat it, and check execute permission — the shared
/// first step of spawn and execve.  One held description binds the
/// permission check, the size, the bytes loaded and the credentials to the
/// same inode: resolving the path separately for each was what made the
/// binary swappable mid-load.  On success *img is an open reference and
/// the mode/uid/gid outputs describe the file actually opened.
///
/// \return 0 on success, negative errno on failure.
static int64_t open_exec_image(const char *path, vfs_file_t **img,
                               uint16_t *fmode, uint32_t *fuid, uint32_t *fgid)
{
    vfs_file_t *f = NULL;
    int64_t or = vfs_open_file(path, VFS_O_RDONLY, vfs_cred_current(), &f);
    if (or) return (or == -VFS_EACCES) ? -13 : -2;

    vfs_stat_t st;
    if (vfs_file_stat(f, &st) != 0) {
        vfs_file_put(f);
        return -2;
    }

    /// \brief Check execute permission before loading.
    struct process *cp = sched_current_process();
    if (cp && !cred_check(&cp->cred, st.uid, st.gid, st.mode, 1u)) {
        vfs_file_put(f);
        return -13; ///< \brief EACCES
    }

    if (st.size == 0) { vfs_file_put(f); return -2; }

    *fmode = st.mode;
    *fuid  = st.uid;
    *fgid  = st.gid;
    *img   = f;
    return 0;
}

/// \brief Copy argv strings, prefault the initial-stack range, and pack the
/// ABI frame (argc / argv pointers / strings) inside the target address
/// space.  result->user_sp moves to the final layout.  Shared by
/// spawn_process and sys_execve — the only difference is which mm it
/// lands in.
///
/// \return true on success; on false result->mm is still the caller's to drop.
static bool build_initial_stack(elf_load_result_t *result, uint64_t argv_virt)
{
    /// \brief Copy argv strings from user space into kernel buffers. Local (not static)
    /// so concurrent spawns don't clobber each other (4 KiB on a 64 KiB kstack).
    char arg_store[MAX_SPAWN_ARGS][MAX_ARG_LEN];
    int argc = 0;
    if (argv_virt && argv_virt < 0x800000000000ULL) {
        while (argc < MAX_SPAWN_ARGS) {
            uint64_t p = 0;
            /// \brief Read the argv[argc] pointer from user space.
            if (!copy_from_user(&p, (const void *)(uintptr_t)(argv_virt +
                                (uint64_t)argc * sizeof(uint64_t)), sizeof(p)))
                break;
            if (!p) break;
            if (strncpy_from_user(arg_store[argc], (const void *)(uintptr_t)p,
                                  MAX_ARG_LEN) < 0)
                break;
            argc++;
        }
    }

    /// \brief Dry-run the packing arithmetic below so the whole initial-stack
    /// range can be materialized before the CR3 switch.  The stack is a lazy
    /// VMA (Phase 4): its pages have no PTEs until a fault, and the writes
    /// below run in kernel mode on the child's tables, where a fault would
    /// panic instead of resolving.  mm_prefault_range is the kernel-side
    /// stack builder (Linux's setup_arg_pages analog).
    {
        uint64_t need_sp = result->user_sp;
        for (int i = argc - 1; i >= 0; i--) {
            need_sp -= strlen(arg_store[i]) + 1U;
            need_sp &= ~7ULL;
        }
        need_sp &= ~0xfULL;
        need_sp -= 8 + 8ULL * (uint64_t)argc + 8;
        if (!mm_prefault_range(result->mm, need_sp, result->user_sp)) {
            return false;
        }
    }

    /// \brief Write the ABI initial stack into the target address space.  Switch to its
    /// CR3 so its user virtual addresses are accessible (the kernel half
    /// is identical, copied at vmm_space_create time).  Interrupts must be OFF for
    /// the whole window: this manual CR3 switch does not update the calling
    /// thread's saved cr3, so a timer preemption here would resume the caller on
    /// its own CR3 and our writes would land in the wrong address space.
    __asm__ volatile("cli" ::: "memory");
    /// \brief Save the address space that is actually installed, not vmm_pml4_phys():
    /// that returns the kernel's boot-time PML4, so restoring it below put the
    /// calling user thread* on the kernel page tables.  The kernel half matches,
    /// so the rest of the syscall ran fine — but if no timer tick intervened
    /// before sysret (sched_tick reinstalls next->cr3 and silently repaired it),
    /// the caller returned to ring 3 with the bootloader's supervisor identity
    /// map in the user half, and the first instruction fetch faulted with
    /// error=0x15 at rip.  That was H23.
    uint64_t old_cr3 = vmm_current_cr3();
    vmm_space_switch(result->cr3);
    /// \brief The writes below go straight to the target's user addresses rather than
    /// through copy_to_user, so they need their own SMAP window.
    user_access_begin();

    uint64_t sp = result->user_sp;  ///< \brief 0x7ffffffffffff0

    /// \brief Pack strings from top downward.
    uint64_t str_ptrs[MAX_SPAWN_ARGS];
    for (int i = argc - 1; i >= 0; i--) {
        uint32_t len = (uint32_t)strlen(arg_store[i]) + 1U;
        sp -= len;
        sp &= ~7ULL;
        memcpy((void *)(uintptr_t)sp, arg_store[i], len);
        str_ptrs[i] = sp;
    }

    sp &= ~0xfULL;     ///< \brief 16-byte align before pointer array

    /// \brief NULL sentinel at end of argv.
    sp -= 8;
    *(uint64_t *)(uintptr_t)sp = 0;

    /// \brief argv pointers (argv[argc-1] … argv[0], so [0] is at the top).
    for (int i = argc - 1; i >= 0; i--) {
        sp -= 8;
        *(uint64_t *)(uintptr_t)sp = str_ptrs[i];
    }

    /// \brief argc value — crt0 does `pop rdi` to read it.
    sp -= 8;
    *(uint64_t *)(uintptr_t)sp = (uint64_t)argc;

    user_access_end();
    vmm_space_switch(old_cr3);
    __asm__ volatile("sti" ::: "memory");

    result->user_sp = sp;
    return true;
}

/// \brief The set-uid half of exec: a setuid image elevates euid (and egid
/// for root), then the saved ids follow the effective ones so a privileged
/// program can drop and later restore.
static void apply_image_cred(struct process *proc, uint16_t fmode,
                             uint32_t fuid)
{
    if (fmode & 04000U) {
        proc->cred.euid = fuid;
        if (fuid == 0) proc->cred.egid = 0;
    }
    proc->cred.suid = proc->cred.euid;
    proc->cred.sgid = proc->cred.egid;
}

/// \brief The saved user registers of the syscall currently in flight: the
/// 15-qword frame syscall_entry.asm leaves at the top of the thread's kernel
/// stack.  Layout, lowest first: r9, r8, r10, rdx, rsi, rdi, r15, r14, r13,
/// r12, rbx, rbp, rflags (saved r11), rip (saved rcx), user_rsp.  fork reads
/// it to seed the child's context; exec rewrites it so the sysret enters the
/// new image.
#define SYSCALL_FRAME_QWORDS 15U
static uint64_t *syscall_frame(struct thread *t)
{
    return (uint64_t *)t->kstack_top - SYSCALL_FRAME_QWORDS;
}
#define SFR_R9      0U
#define SFR_R8      1U
#define SFR_R10     2U
#define SFR_RDX     3U
#define SFR_RSI     4U
#define SFR_RDI     5U
#define SFR_R15     6U
#define SFR_R14     7U
#define SFR_R13     8U
#define SFR_R12     9U
#define SFR_RBX    10U
#define SFR_RBP    11U
#define SFR_RFLAGS 12U
#define SFR_RIP    13U
#define SFR_USP    14U

/// \brief Build a process from an ELF path and parent-inherited state, returning it
/// PARKED (thread not yet runnable) via *out_proc.  Callers must finish any
/// further setup (e.g. spawn_as uid override) and then call process_start().
/// Returns 0 on success, or a negative errno on failure.
static int64_t spawn_process(uint64_t path_virt, uint64_t argv_virt,
                             int64_t stdin_fd_parent, int64_t stdout_fd_parent,
                             struct process **out_proc)
{
    /// \brief Copy path from user space into a kernel buffer immediately, before any
    /// CR3 switches, so the string remains accessible throughout this function.
    char kern_path[512];
    if (strncpy_from_user(kern_path, (const void *)(uintptr_t)path_virt,
                          sizeof(kern_path)) < 0)
        return -14;
    const char *path = kern_path;

    vfs_file_t *img = NULL;
    uint16_t fmode;
    uint32_t fuid, fgid;
    int64_t or = open_exec_image(path, &img, &fmode, &fuid, &fgid);
    if (or) return or;

    /// \brief Demand-paged load (Phase 5): read only the ELF header and
    /// program headers through the page cache — every segment page faults
    /// in from the cache on execution, so the whole-image read, its heap
    /// buffer, and the 4 MiB cap are gone.  The VMAs hold their own node
    /// references, so the file can be closed right here.
    elf_load_result_t result;
    if (!elf_load_node(img->node, &result)) { vfs_file_put(img); return -1; }
    vfs_file_put(img);

    if (!build_initial_stack(&result, argv_virt)) {
        mm_put(result.mm);
        return -12;
    }

    struct process *proc = process_create_from_result(&result);
    /// \brief Out of memory, or the process table is full.  The new address space is
    /// freed by process_create_from_result on every failure path, so a spawn loop
    /// that keeps failing no longer leaks one per attempt.
    if (!proc) return -11;  ///< \brief EAGAIN

    /// \brief Store process name from the basename of path.
    {
        const char *base = path;
        for (const char *p = path; *p; p++)
            if (*p == '/') base = p + 1;
        uint32_t i = 0;
        while (i < 31 && base[i]) { proc->name[i] = base[i]; i++; }
        proc->name[i] = '\0';
    }

    /// \brief Inherit credentials from parent.
    {
        struct thread *ct = sched_current();
        struct process *parent = ct ? (struct process *)ct->process : NULL;
        if (parent) proc->cred = parent->cred;
    }

    /// \brief fmode/fuid come from the description the image was actually
    /// read from -- not from a fresh lookup of `path`, which is what made
    /// this swappable.
    apply_image_cred(proc, fmode, fuid);

    /// \brief Inherit pipe ends from parent into child at fd 0 (stdin) / fd 1 (stdout).
    /// The child shares the parent's description (extra reference taken by
    /// fd_get), so the parent closing its copy after the spawn leaves the end
    /// alive under the child.
    fd_table_t *parent_fds = current_fds();
    if (parent_fds) {
        if (stdin_fd_parent >= 0) {
            vfs_file_t *pf = fd_get(parent_fds, (int)stdin_fd_parent);
            if (pf) {
                if (pipe_file_is_read_end(pf)) fd_install_at(&proc->fds, 0, pf);
                else vfs_file_put(pf);
            }
        }
        if (stdout_fd_parent >= 0) {
            vfs_file_t *pf = fd_get(parent_fds, (int)stdout_fd_parent);
            if (pf) {
                if (pipe_file_is_write_end(pf)) fd_install_at(&proc->fds, 1, pf);
                else vfs_file_put(pf);
            }
        }
    }
    *out_proc = proc;
    return 0;
}

/// \brief Thin wrapper: spawn then make the child runnable once fully initialized.
static int64_t sys_spawn(uint64_t path_virt, uint64_t argv_virt,
                         int64_t stdin_fd_parent, int64_t stdout_fd_parent)
{
    struct process *proc = NULL;
    int64_t r = spawn_process(path_virt, argv_virt,
                              stdin_fd_parent, stdout_fd_parent, &proc);
    if (r < 0) return r;
    process_start(proc);
    return (int64_t)proc->pid;
}

/// \brief fork(): duplicate the address space (every page shared
/// copy-on-write), then clone credentials, descriptors, cwd and the saved
/// user context into a parked child that resumes at the instruction after
/// this syscall with rax=0.  The parent gets the child's pid.
static int64_t sys_fork(void)
{
    struct thread *t = sched_current();
    struct process *parent =
        (t && t->is_user) ? (struct process *)t->process : NULL;
    if (parent == NULL || parent->mm == NULL || t->mm == NULL) {
        return -VFS_EINVAL;
    }

    const uint64_t *sf = syscall_frame(t);

    struct mm *cmm = mm_fork(parent->mm);
    if (cmm == NULL) {
        return -VFS_ENOMEM;
    }

    /// \brief The child continues exactly where the parent returns: same
    /// post-syscall RIP, same stack, same registers — only rax differs
    /// (0 = "you are the child").  rcx/r11 carry the same values the
    /// parent's sysret would leave: the saved RIP and RFLAGS.
    struct user_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rax = 0;
    ctx.rbx = sf[SFR_RBX]; ctx.rcx = sf[SFR_RIP]; ctx.rdx = sf[SFR_RDX];
    ctx.rbp = sf[SFR_RBP]; ctx.rsi = sf[SFR_RSI]; ctx.rdi = sf[SFR_RDI];
    ctx.r8  = sf[SFR_R8];  ctx.r9  = sf[SFR_R9];  ctx.r10 = sf[SFR_R10];
    ctx.r11 = sf[SFR_RFLAGS];
    ctx.r12 = sf[SFR_R12]; ctx.r13 = sf[SFR_R13];
    ctx.r14 = sf[SFR_R14]; ctx.r15 = sf[SFR_R15];
    ctx.rip    = sf[SFR_RIP];
    ctx.rflags = sf[SFR_RFLAGS];
    ctx.rsp    = sf[SFR_USP];

    struct process *child = process_create_fork(parent, cmm, &ctx);
    if (child == NULL) {
        mm_put(cmm);
        return -VFS_ENOMEM;
    }
    process_start(child);
    return (int64_t)child->pid;
}

/// \brief execve(): replace the current image with a fresh demand-paged
/// ELF.  The thread keeps its identity (pid, thread, descriptors, creds
/// modulo setuid) but the whole address space swaps: the saved syscall
/// frame is rewritten so the sysret lands at the new entry point with a
/// clean register slate — from userland's view the syscall never returned.
static int64_t sys_execve(uint64_t path_virt, uint64_t argv_virt)
{
    struct thread *t = sched_current();
    struct process *p =
        (t && t->is_user) ? (struct process *)t->process : NULL;
    if (p == NULL || p->mm == NULL || t->mm == NULL) {
        return -VFS_EINVAL;
    }

    char kern_path[512];
    if (strncpy_from_user(kern_path, (const void *)(uintptr_t)path_virt,
                          sizeof(kern_path)) < 0)
        return -14;

    vfs_file_t *img = NULL;
    uint16_t fmode;
    uint32_t fuid, fgid;
    int64_t or = open_exec_image(kern_path, &img, &fmode, &fuid, &fgid);
    if (or) return or;

    elf_load_result_t result;
    if (!elf_load_node(img->node, &result)) { vfs_file_put(img); return -1; }
    vfs_file_put(img);

    /// \brief argv is copied and the ABI stack packed while the OLD address
    /// space is still live — the reads source from it, the writes target the
    /// new one through build_initial_stack's own CR3 window.
    if (!build_initial_stack(&result, argv_virt)) {
        mm_put(result.mm);
        return -12;
    }

    /// \brief Commit: one cli window swaps CR3, the thread's bookkeeping and
    /// the saved frame, so no preemption can observe the half-swapped state
    /// or reinstall the old CR3.  sched_mm_replaced retires this CPU's
    /// lazily-held reference on the space we are about to drop.
    uint64_t *sf = syscall_frame(t);
    struct mm *old_mm = t->mm;
    __asm__ volatile("cli" ::: "memory");
    vmm_space_switch(result.cr3);
    t->mm  = result.mm;
    t->cr3 = result.cr3;
    p->mm  = result.mm;
    p->cr3 = result.cr3;
    p->resident_pages = result.mm->resident;
    sched_mm_replaced(result.mm);
    for (unsigned i = 0; i < SFR_USP; ++i) {
        sf[i] = 0;
    }
    sf[SFR_RIP]    = result.entry;
    sf[SFR_RFLAGS] = 0x202ULL;   ///< \brief IF=1, reserved bit
    sf[SFR_USP]    = result.user_sp;
    __asm__ volatile("sti" ::: "memory");

    /// \brief The thread's own reference on the old space: the last put tears
    /// it down — every VMA, the shared CoW references, and the page tables.
    /// Nothing can be loaded on it any more (this CPU switched, and any
    /// lazy holder elsewhere keeps its own reference alive).
    mm_put(old_mm);

    /// \brief Setuid: identical to spawn's tail — effective id from the
    /// inode's setuid bit, saved ids follow.
    apply_image_cred(p, fmode, fuid);

    /// \brief Process name from the basename of the new image.
    {
        const char *base = kern_path;
        for (const char *q = kern_path; *q; q++)
            if (*q == '/') base = q + 1;
        uint32_t i = 0;
        while (i < 31 && base[i]) { p->name[i] = base[i]; i++; }
        p->name[i] = '\0';
    }
    return 0;
}

static int64_t sys_chown(uint64_t path_virt, uint64_t uid, uint64_t gid)
{
    char path[512];
    if (strncpy_from_user(path, (const void *)(uintptr_t)path_virt, sizeof(path)) < 0)
        return -14;
    struct thread *t = sched_current();
    struct process *p = t ? (struct process *)t->process : NULL;
    if (!p || p->cred.euid != 0) return -1; ///< \brief EPERM
    return sys_err(vfs_chown(path, (uint32_t)uid, (uint32_t)gid, NULL));
}

static int64_t sys_setuid(uint64_t uid)
{
    struct process *p = sched_current_process();
    if (!p) return -1;
    return cred_setuid(&p->cred, (uint32_t)uid) ? 0 : -1; ///< \brief EPERM
}

static int64_t sys_setgid(uint64_t gid)
{
    struct process *p = sched_current_process();
    if (!p) return -1;
    return cred_setgid(&p->cred, (uint32_t)gid) ? 0 : -1;
}

static int64_t sys_seteuid(uint64_t uid)
{
    struct process *p = sched_current_process();
    if (!p) return -1;
    return cred_seteuid(&p->cred, (uint32_t)uid) ? 0 : -1;
}

static int64_t sys_setegid(uint64_t gid)
{
    struct process *p = sched_current_process();
    if (!p) return -1;
    return cred_setegid(&p->cred, (uint32_t)gid) ? 0 : -1;
}

/// \brief sys_spawn_as: root-only; spawns child with specified uid/gid.
/// Login uses this to start the shell as the logged-in user without
/// dropping its own privileges.
///
/// \param path_virt Path virt.
/// \param argv_virt Argv virt.
/// \param child_uid Child uid.
/// \param child_gid Child gid.
/// \return Result of type int64_t.
static int64_t sys_spawn_as(uint64_t path_virt, uint64_t argv_virt,
                             uint64_t child_uid, uint64_t child_gid)
{
    struct thread *ct = sched_current();
    struct process *caller = ct ? (struct process *)ct->process : NULL;
    if (!caller || caller->cred.euid != 0) return -1; ///< \brief EPERM

    /// \brief Spawn parked, set the target credentials, THEN start — so the child never
    /// runs as root before being dropped to the requested uid/gid.
    struct process *child = NULL;
    int64_t r = spawn_process(path_virt, argv_virt, -1, -1, &child);
    if (r < 0) return r;

    child->cred.uid = child->cred.euid = child->cred.suid = (uint32_t)child_uid;
    child->cred.gid = child->cred.egid = child->cred.sgid = (uint32_t)child_gid;
    process_start(child);
    return (int64_t)child->pid;
}

static int64_t sys_pipe(uint64_t pipefd_virt)
{
    if (!user_range_ok(pipefd_virt, 2 * sizeof(int32_t))) return -14;
    fd_table_t *fds = current_fds();
    if (!fds) return -9;
    vfs_file_t *r = NULL, *w = NULL;
    if (vfs_pipe_pair(&r, &w)) return -24;
    int rfd = fd_install(fds, r);
    if (rfd < 0) { vfs_file_put(r); vfs_file_put(w); return -24; }
    int wfd = fd_install(fds, w);
    if (wfd < 0) { vfs_file_put(w); fd_close(fds, rfd); return -24; }
    int32_t pipefd[2] = { rfd, wfd };
    if (!copy_to_user((void *)(uintptr_t)pipefd_virt, pipefd, sizeof(pipefd))) {
        fd_close(fds, rfd); fd_close(fds, wfd);
        return -14;
    }
    return 0;
}

static int64_t sys_listdir(uint64_t path_virt, uint64_t buf_virt,
                           uint64_t bufsz, uint64_t flags)
{
    char path[512];
    if (strncpy_from_user(path, (const void *)(uintptr_t)path_virt, sizeof(path)) < 0)
        return -14;
    if (!user_range_ok(buf_virt, bufsz)) return -14;
    if (bufsz == 0) return 0;
    if (bufsz > SYS_BUF_MAX) bufsz = SYS_BUF_MAX;
    char *kbuf = (char *)kmalloc((uint32_t)bufsz);
    if (!kbuf) return -12;
    uint32_t n = vfs_listdir(path, vfs_cred_current(), kbuf, (uint32_t)bufsz, (uint32_t)flags);
    bool ok = copy_to_user((void *)(uintptr_t)buf_virt, kbuf, n);
    kfree(kbuf);
    return ok ? (int64_t)n : -14;
}

static int64_t sys_stat(uint64_t path_virt, uint64_t buf_virt)
{
    char path[512];
    if (strncpy_from_user(path, (const void *)(uintptr_t)path_virt, sizeof(path)) < 0)
        return -14;
    /// \brief Layout must match user-space struct stat in sys/stat.h
    struct stat_buf {
        uint16_t mode;
        uint16_t nlink;
        uint32_t uid;
        uint32_t gid;
        uint32_t size;
        uint32_t mtime;
    } __attribute__((packed)) kbuf;
    vfs_stat_t st;
    /// \brief Whatever went wrong is what is reported.  Every failure used to come
    /// back as ENOENT, hiding a permission denial or a device fault behind
    /// "no such file".
    int r = vfs_stat(path, &st, vfs_cred_current());
    if (r) return sys_err(r);
    kbuf.mode  = st.mode;
    kbuf.nlink = st.nlink;
    kbuf.uid   = st.uid;
    kbuf.gid   = st.gid;
    kbuf.size  = st.size;
    kbuf.mtime = st.mtime;
    if (!copy_to_user((void *)(uintptr_t)buf_virt, &kbuf, sizeof(kbuf))) return -14;
    return 0;
}

static int64_t sys_creat(uint64_t path_virt)
{
    char path[512];
    if (strncpy_from_user(path, (const void *)(uintptr_t)path_virt, sizeof(path)) < 0)
        return -14;
    return sys_err(vfs_create(path, vfs_cred_current()));
}

static int64_t sys_mkdir(uint64_t path_virt)
{
    char path[512];
    if (strncpy_from_user(path, (const void *)(uintptr_t)path_virt, sizeof(path)) < 0)
        return -14;
    return sys_err(vfs_mkdir(path, vfs_cred_current()));
}

static int64_t sys_unlink(uint64_t path_virt)
{
    char path[512];
    if (strncpy_from_user(path, (const void *)(uintptr_t)path_virt, sizeof(path)) < 0)
        return -14;
    return sys_err(vfs_unlink(path, vfs_cred_current()));
}

static int64_t sys_rmdir(uint64_t path_virt)
{
    char path[512];
    if (strncpy_from_user(path, (const void *)(uintptr_t)path_virt, sizeof(path)) < 0)
        return -14;
    return sys_err(vfs_rmdir(path, vfs_cred_current()));
}

static int64_t sys_chdir(uint64_t path_virt)
{
    char path[512];
    if (strncpy_from_user(path, (const void *)(uintptr_t)path_virt, sizeof(path)) < 0)
        return -14;
    return sys_err(vfs_chdir(path, vfs_cred_current()));
}

static int64_t sys_getcwd(uint64_t buf_virt, uint64_t size)
{
    if (size == 0) return -1;
    char kbuf[256];
    if (vfs_getcwd(kbuf, sizeof(kbuf)) != 0) return -1;
    uint32_t len = (uint32_t)strlen(kbuf) + 1U; ///< \brief include NUL
    /// \brief Don't silently truncate: report ERANGE if the full path doesn't fit.
    if ((uint64_t)len > size) return -34; ///< \brief -ERANGE
    if (!copy_to_user((void *)(uintptr_t)buf_virt, kbuf, len)) return -14;
    return (int64_t)(len - 1U);
}

/// \brief Socket syscalls
///
/// \param domain Domain.
/// \param type Type.
/// \param proto IP protocol number.
/// \return Result of type int64_t.

static int64_t sys_socket(uint64_t domain, uint64_t type, uint64_t proto)
{
    (void)domain; (void)type; (void)proto; ///< \brief TCP only
    fd_table_t *fds = current_fds();
    if (!fds) return -9;
    vfs_file_t *f = sock_file_create();
    if (!f) return -24; ///< \brief EMFILE
    int fd = fd_install(fds, f);
    if (fd < 0) { vfs_file_put(f); return -24; }
    return fd;
}

static int64_t sys_connect(uint64_t fd, uint64_t addr_virt, uint64_t addrlen)
{
    if (!fd_in_range(fd)) return -9;   ///< \brief -EBADF
    (void)addrlen;
    if (addr_virt >= 0x800000000000ULL) return -14;
    fd_table_t *fds = current_fds();
    if (!fds) return -9;
    vfs_file_t *f = fd_get(fds, (int)fd);
    if (!f || !sock_file_is(f)) { if (f) vfs_file_put(f); return -9; }
    int idx = sock_file_idx(f);
    vfs_file_put(f);

    struct sockaddr_in sa;
    if (!copy_from_user(&sa, (const void *)(uintptr_t)addr_virt, sizeof(sa))) return -14;
    uint16_t port = (uint16_t)((sa.sin_port >> 8) | (sa.sin_port << 8)); ///< \brief ntohs
    return (int64_t)sock_connect(idx, sa.sin_addr, port);
}

static int64_t sys_send(uint64_t fd, uint64_t buf_virt, uint64_t len, uint64_t flags)
{
    if (!fd_in_range(fd)) return -9;   ///< \brief -EBADF
    (void)flags;
    if (!user_range_ok(buf_virt, len)) return -14;
    fd_table_t *fds = current_fds();
    if (!fds) return -9;
    vfs_file_t *f = fd_get(fds, (int)fd);
    if (!f || !sock_file_is(f)) { if (f) vfs_file_put(f); return -9; }

    char kbuf[512];
    uint64_t done = 0;
    while (done < len) {
        uint32_t chunk = (len - done) > sizeof(kbuf) ? (uint32_t)sizeof(kbuf)
                                                     : (uint32_t)(len - done);
        if (!copy_from_user(kbuf, (const char *)(uintptr_t)buf_virt + done, chunk)) {
            vfs_file_put(f);
            return done ? (int64_t)done : -14;
        }
        int64_t n = vfs_file_write(f, kbuf, chunk);
        if (n < 0) {
            vfs_file_put(f);
            return done ? (int64_t)done : -1;
        }
        done += (uint64_t)n;
        if ((uint64_t)n < chunk) break;
    }
    vfs_file_put(f);
    return (int64_t)done;
}

static int64_t sys_recv(uint64_t fd, uint64_t buf_virt, uint64_t len, uint64_t flags)
{
    if (!fd_in_range(fd)) return -9;   ///< \brief -EBADF
    (void)flags;
    if (!user_range_ok(buf_virt, len)) return -14;
    if (len == 0) return 0;
    fd_table_t *fds = current_fds();
    if (!fds) return -9;
    vfs_file_t *f = fd_get(fds, (int)fd);
    if (!f || !sock_file_is(f)) { if (f) vfs_file_put(f); return -9; }

    char kbuf[512];
    uint32_t chunk = len > sizeof(kbuf) ? (uint32_t)sizeof(kbuf) : (uint32_t)len;
    /// \brief Bounded wait lives in the socket file op: a silent peer must not pin
    /// the caller forever.
    int64_t n = vfs_file_read(f, kbuf, chunk);
    vfs_file_put(f);
    if (n < 0) return n;          ///< \brief -11 EAGAIN on timeout
    if (n == 0) return 0;         ///< \brief EOF
    if (!copy_to_user((void *)(uintptr_t)buf_virt, kbuf, (uint64_t)n)) return -14;
    return n;
}

static int64_t sys_dns(uint64_t host_virt, uint64_t ip_out_virt)
{
    char host[256];
    if (strncpy_from_user(host, (const void *)(uintptr_t)host_virt, sizeof(host)) < 0)
        return -14;
    uint32_t ip = 0;
    if (!dns_resolve(host, &ip)) return -1;
    if (!copy_to_user((void *)(uintptr_t)ip_out_virt, &ip, sizeof(ip))) return -14;
    return 0;
}

/* ---- Memory syscalls (Phase 3: anonymous mmap/munmap/mprotect/brk) ---- */

/* Linux ABI values, kept identical so userland headers need no translation. */
#define PROT_READ    0x1U
#define PROT_WRITE   0x2U
#define PROT_EXEC    0x4U
#define MAP_SHARED   0x01U
#define MAP_PRIVATE  0x02U
#define MAP_FIXED    0x10U
#define MAP_ANON_MSK 0x20U
#define MMAP_MAX_LEN (1ULL << 30)  /* guard against eager-map DoS loops */

/// \brief prot bits to VMA flags; 0 is PROT_NONE (a VMA no access can fault on).
static uint32_t prot_to_vm(uint64_t prot)
{
    uint32_t vm = 0;
    if (prot & PROT_READ)  vm |= VM_READ;
    if (prot & PROT_WRITE) vm |= VM_WRITE;
    if (prot & PROT_EXEC)  vm |= VM_EXEC;
    return vm;
}

static int64_t sys_mmap(uint64_t addr, uint64_t len, uint64_t prot,
    uint64_t flags, uint64_t fd)
{
    struct process *p = sched_current_process();
    if (p == NULL || p->mm == NULL) return -VFS_EINVAL;

    if ((prot & ~(uint64_t)(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0)
        return -VFS_EINVAL;
    if (len == 0 || len > MMAP_MAX_LEN) return -VFS_EINVAL;

    uint32_t vm = prot_to_vm(prot);
    uint64_t base;

    if (flags & MAP_ANON_MSK) {
        /* Private anonymous mappings. */
        if ((flags & MAP_SHARED) != 0)
            return -VFS_EINVAL; /* needs a shared-memory object: later phase */
        vm |= VM_ANON;
    } else {
        /* File-backed mappings (Phase 5): private faults read the cache
         * page and copy on write; shared faults map the cache page itself
         * so every mapper and read() see the same bytes. */
        if ((flags & (MAP_SHARED | MAP_PRIVATE)) == 0)
            return -VFS_EINVAL;
        if (fd > 1024U) return -VFS_EBADF;
        vfs_file_t *f = fd_get(&p->fds, (int)fd);
        if (f == NULL || f->node == NULL) {
            if (f) vfs_file_put(f);
            return -VFS_EBADF;
        }
        vfs_node_t *node = f->node;
        if (node->mapping == NULL || node->mapping->a_ops == NULL) {
            vfs_file_put(f);
            return -VFS_EINVAL; /* not a page-cache-backed regular file */
        }
        /* The kernel has no per-fd offset for mmap: the syscall's 6th
         * argument (file offset) is not forwarded by the 5-register
         * dispatch, so mmap starts at file offset 0.  Linux compatibility
         * of the argument list is preserved; the offset feature is not. */
        if ((flags & MAP_SHARED) != 0 && (vm & VM_WRITE) != 0 &&
            (f->flags & (VFS_O_WRONLY | VFS_O_RDWR)) == 0) {
            vfs_file_put(f);
            return -VFS_EACCES; /* write-shared on a read-only descriptor */
        }
        if ((flags & MAP_SHARED) != 0) vm |= VM_SHARED;
        /* Kept for the range bookkeeping below; the file reference ends
         * here — the VMA takes its own node reference. */
        vfs_file_put(f);

        if (flags & MAP_FIXED) {
            if ((addr & 0xfffULL) != 0 || addr >= MM_USER_TOP ||
                len > MM_USER_TOP - addr)
                return -VFS_EINVAL;
            mm_unmap_range(p->mm, addr, addr + ((len + 0xfffULL) & ~0xfffULL));
            base = addr;
        } else {
            base = mm_get_unmapped_area(p->mm, len, addr);
            if (base == 0) return -VFS_ENOMEM;
        }
        if (!mm_map_file_range(p->mm, base, len, vm, node, 0))
            return -VFS_ENOMEM;
        return (int64_t)base;
    }

    if (flags & MAP_FIXED) {
        if ((addr & 0xfffULL) != 0 || addr >= MM_USER_TOP ||
            len > MM_USER_TOP - addr)
            return -VFS_EINVAL;
        /* Linux replaces overlapping mappings: punch the hole, then fill. */
        mm_unmap_range(p->mm, addr, addr + ((len + 0xfffULL) & ~0xfffULL));
        base = addr;
    } else {
        base = mm_get_unmapped_area(p->mm, len, addr);
        if (base == 0) return -VFS_ENOMEM;
    }

    if (!mm_map_anon_range(p->mm, base, len, vm)) return -VFS_ENOMEM;
    return (int64_t)base;
}

static int64_t sys_munmap(uint64_t addr, uint64_t len)
{
    struct process *p = sched_current_process();
    if (p == NULL || p->mm == NULL) return -VFS_EINVAL;
    if ((addr & 0xfffULL) != 0 || len == 0 || addr >= MM_USER_TOP ||
        len > MM_USER_TOP - addr)
        return -VFS_EINVAL;
    mm_unmap_range(p->mm, addr, addr + ((len + 0xfffULL) & ~0xfffULL));
    return 0;
}

static int64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot)
{
    struct process *p = sched_current_process();
    if (p == NULL || p->mm == NULL) return -VFS_EINVAL;
    if ((addr & 0xfffULL) != 0 || len == 0 || addr >= MM_USER_TOP ||
        len > MM_USER_TOP - addr)
        return -VFS_EINVAL;
    if ((prot & ~(uint64_t)(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0)
        return -VFS_EINVAL;
    if (!mm_protect_range(p->mm, addr, len, prot_to_vm(prot)))
        return -VFS_ENOMEM;
    return 0;
}

static int64_t sys_brk(uint64_t addr)
{
    struct process *p = sched_current_process();
    if (p == NULL || p->mm == NULL) return 0;
    return (int64_t)mm_brk(p->mm, addr);
}

#define SYS_MSYNC 26U ///< addr, len, flags (MS_SYNC semantics only)
#define SYS_MINCORE 27U ///< addr, len, vec

/// \brief Write back the dirty pages of shared file mappings in the range.
/// Only synchronous behaviour exists: MS_ASYNC/MS_INVALIDATE are accepted
/// and ignored.
static int64_t sys_msync(uint64_t addr, uint64_t len, uint64_t flags)
{
    struct process *p = sched_current_process();
    if (p == NULL || p->mm == NULL) return -VFS_EINVAL;
    if (flags & ~(uint64_t)7U) return -VFS_EINVAL;
    return mm_sync_range(p->mm, addr, len);
}

/// \brief Per-page residency: vec[i] = 1 when the page at addr+i*P is
/// present in the caller's page tables, 0 otherwise.
static int64_t sys_mincore(uint64_t addr, uint64_t len, uint64_t vec_virt)
{
    struct process *p = sched_current_process();
    if (p == NULL || p->mm == NULL) return -VFS_EINVAL;
    if ((addr & 0xfffULL) != 0 || len == 0 || addr >= MM_USER_TOP ||
        len > MM_USER_TOP - addr)
        return -VFS_EINVAL;
    uint64_t pages = ((len + 0xfffULL) & ~0xfffULL) / OS_PAGE_SIZE;
    if (!user_range_ok(vec_virt, pages))
        return -14;
    for (uint64_t i = 0; i < pages; ++i) {
        uint64_t raw = 0;
        uint8_t r = vmm_space_pte_peek(p->mm->pgd,
            addr + i * OS_PAGE_SIZE, &raw) &&
            (raw & 0x001ULL) != 0 ? 1U : 0U;
        if (!copy_to_user((void *)(uintptr_t)(vec_virt + i), &r, 1))
            return -14;
    }
    return 0;
}


/// \brief Wrapped by syscall_dispatch, which handles a kill that arrived mid-syscall.
///
/// \param nr Nr.
/// \param a0 A0.
/// \param a1 A1.
/// \param a2 A2.
/// \param a3 A3.
/// \param a4 A4.
/// \return Result of type int64_t.
static int64_t syscall_do(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4)
{
    (void)a4;
    switch (nr) {
    case SYS_READ:    return sys_read(a0, a1, a2);
    case SYS_WRITE:   return sys_write(a0, a1, a2);
    case SYS_OPEN:    return sys_open(a0, a1, a2);
    case SYS_CLOSE:   return sys_close(a0);
    case SYS_MMAP:    return sys_mmap(a0, a1, a2, a3, a4);
    case SYS_MPROTECT: return sys_mprotect(a0, a1, a2);
    case SYS_MUNMAP:  return sys_munmap(a0, a1);
    case SYS_BRK:     return sys_brk(a0);
    case SYS_MSYNC:   return sys_msync(a0, a1, a2);
    case SYS_MINCORE: return sys_mincore(a0, a1, a2);
    case SYS_GETPID:  { struct process *p = sched_current_process(); return p ? (int64_t)p->pid : 0; }
    case SYS_EXIT:    return sys_exit(a0);
    case SYS_WAITPID: return sys_waitpid(a0, a1, a2);
    case SYS_GETUID:  { struct process *p = (struct process *)sched_current()->process; return p ? (int64_t)p->cred.uid  : 0; }
    case SYS_GETGID:  { struct process *p = (struct process *)sched_current()->process; return p ? (int64_t)p->cred.gid  : 0; }
    case SYS_GETEUID: { struct process *p = (struct process *)sched_current()->process; return p ? (int64_t)p->cred.euid : 0; }
    case SYS_GETEGID: { struct process *p = (struct process *)sched_current()->process; return p ? (int64_t)p->cred.egid : 0; }
    case SYS_CHOWN:     return sys_chown(a0, a1, a2);
    case SYS_SETUID:    return sys_setuid(a0);
    case SYS_SETGID:    return sys_setgid(a0);
    case SYS_SETEUID:   return sys_seteuid(a0);
    case SYS_SETEGID:   return sys_setegid(a0);
    case SYS_PIPE:      return sys_pipe(a0);
    case SYS_FORK:      return sys_fork();
    case SYS_EXECVE:    return sys_execve(a0, a1);
    case SYS_SPAWN:     return sys_spawn(a0, a1, (int64_t)a2, (int64_t)a3);
    case SYS_SPAWN_AS:  return sys_spawn_as(a0, a1, a2, a3);
    case SYS_STAT:    return sys_stat(a0, a1);
    case SYS_LISTDIR: return sys_listdir(a0, a1, a2, a3);
    case SYS_CREAT:   return sys_creat(a0);
    case SYS_MKDIR:   return sys_mkdir(a0);
    case SYS_UNLINK:  return sys_unlink(a0);
    case SYS_RMDIR:   return sys_rmdir(a0);
    case SYS_RENAME: {
        char oldp[512], newp[512];
        if (strncpy_from_user(oldp, (const void *)(uintptr_t)a0, sizeof(oldp)) < 0 ||
            strncpy_from_user(newp, (const void *)(uintptr_t)a1, sizeof(newp)) < 0)
            return -14;
        return sys_err(vfs_rename(oldp, newp, vfs_cred_current()));
    }
    case SYS_CHDIR:   return sys_chdir(a0);
    case SYS_GETCWD:  return sys_getcwd(a0, a1);
    case SYS_SOCKET:  return sys_socket(a0, a1, a2);
    case SYS_CONNECT: return sys_connect(a0, a1, a2);
    case SYS_SEND:    return sys_send(a0, a1, a2, a3);
    case SYS_RECV:    return sys_recv(a0, a1, a2, a3);
    case SYS_DNS:     return sys_dns(a0, a1);
    case SYS_CHMOD: {
        char path[512];
        if (strncpy_from_user(path, (const void *)(uintptr_t)a0, sizeof(path)) < 0)
            return -14;
        struct process *p = sched_current_process();
        if (!p) return -1;
        vfs_stat_t st;
        int r = vfs_stat(path, &st, vfs_cred_current());
        if (r) return sys_err(r);      ///< \brief not every failure is ENOENT
        if (p->cred.euid != 0 && p->cred.euid != st.uid) return -1; ///< \brief EPERM
        uint16_t newmode = (uint16_t)(a1 & 0xfffU);
        /// \brief An unprivileged chmod may not leave setgid on a file whose group the
        /// caller is not a member of, or it would grant that group's identity to
        /// whoever runs it.  (Setuid by the owner is allowed: it can only confer
        /// the owner's own identity, which they already have.)
        if (p->cred.euid != 0 && p->cred.egid != st.gid)
            newmode &= (uint16_t)~02000u;
        return sys_err(vfs_chmod(path, newmode, NULL));
    }
    case SYS_SLEEP:   sched_sleep_ms(a0); return 0;
    case SYS_KILL: {
        struct process *caller = sched_current_process();
        if (!caller) return -1;
        /// \brief Hold a reference across the permission check and the kill: the
        /// victim's parent could otherwise waitpid-reap and free the struct
        /// between the lookup and either dereference.
        struct process *victim = process_find_ref((uint32_t)a0);
        if (!victim) return -3; ///< \brief ESRCH
        if (caller->cred.euid != 0 && caller->cred.uid != victim->cred.uid) {
            process_put(victim);
            return -1;
        }
        process_kill(victim);
        process_put(victim);
        return 0;
    }
    case SYS_PS: {
        if (!user_range_ok(a0, a1)) return -14;
        if (a1 == 0) return 0;
        if (a1 > SYS_BUF_MAX) a1 = SYS_BUF_MAX;
        char *kbuf = (char *)kmalloc((uint32_t)a1);
        if (!kbuf) return -12;
        /// \brief Copy only the bytes process_ps actually wrote (incl. NUL); copying
        /// the full allocation would leak uninitialized kernel heap memory.
        uint32_t n = process_ps(kbuf, (uint32_t)a1);
        bool ok = copy_to_user((void *)(uintptr_t)a0, kbuf, n);
        kfree(kbuf);
        return ok ? 0 : -14;
    }
    case SYS_MEMINFO: {
        uint64_t out[2];
        out[0] = pmm_total_pages() * 4096ULL;
        out[1] = pmm_free_pages()  * 4096ULL;
        if (!copy_to_user((void *)(uintptr_t)a0, out, sizeof(out))) return -14;
        return 0;
    }
    case SYS_DISKINFO: {
        uint64_t out[2];
        vfs_disk_stats(&out[0], &out[1]);
        if (!copy_to_user((void *)(uintptr_t)a0, out, sizeof(out))) return -14;
        return 0;
    }
    case 169: {   ///< \brief sys_reboot — root-only (effective uid)
        struct process *p = sched_current_process();
        if (!p || p->cred.euid != 0) return -1;
        if (a0 == 0) acpi_poweroff();
        else         acpi_reboot();
        return 0;
    }
    default:
        serial_write("syscall: unknown nr=");
        serial_write_dec(nr);
        serial_write("\n");
        return -38;   ///< \brief -ENOSYS
    }
}

int64_t syscall_dispatch(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4)
{
    int64_t ret = syscall_do(nr, a0, a1, a2, a3, a4);

    /// \brief A kill that arrived while this thread held a kernel lock was deferred to
    /// here (see sched_kill).  Killing it on the spot would have left the lock
    /// held forever — wedging the filesystem for every process — and releasing the
    /// lock on its behalf would be worse, publishing whatever half-finished state
    /// the operation was in.  Letting the syscall run to completion means every
    /// lock is released and the data structures are consistent.
    /// Note the process is *not* already marked exited: process_kill returns before
    /// process_mark_exited precisely when sched_kill defers, so that nothing can
    /// free the struct while this thread is still running with a pointer to it.
    /// That is why the teardown below has to be complete.
    struct thread *t = sched_current();
    if (t && t->kill_pending) {
        /// \brief process_kill left the process untouched so that nothing could free it
        /// while we were still running, so do the whole teardown here: fds,
        /// children, exit status.  130 = 128 + SIGINT, matching process_kill.
        sys_exit(130);   ///< \brief never returns
    }
    return ret;
}
