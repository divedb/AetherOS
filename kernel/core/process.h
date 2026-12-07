#ifndef KERNEL_PROC_PROCESS_H
#define KERNEL_PROC_PROCESS_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/exec.h"
#include "fs/fd.h"
#include "core/cred.h"

struct mm;

struct thread;
struct user_ctx;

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

/// \brief Make a fully-initialized process runnable (adds its thread to the run queue).
/// Call only after credentials, fds, and name are set.
///
/// \param proc Process to operate on.
/// \return No value.
void process_start(struct process *proc);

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

/// \brief Load an ELF binary and create a user-mode thread. Returns NULL on failure.
///
/// \param elf_data Elf data.
/// \param size Size in bytes.
/// \return NULL on failure.
struct process *process_create_from_elf(const void *elf_data, uint64_t size);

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

/// \brief Fill buf with a human-readable process table (null-terminated).
/// Returns the number of bytes written, including the NUL terminator.
///
/// \param buf Data buffer.
/// \param bufsz Bufsz.
/// \return the number of bytes written, including the NUL terminator.
uint32_t process_ps(char *buf, uint32_t bufsz);

#endif
