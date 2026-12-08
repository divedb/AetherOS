#include <aether/vmalloc.h>
#include <aether/ktest/ktest.h>
#include <aether/ktest/suites.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <aether/binfmts.h>
#include <aether/fs.h>
#include <aether/net/sock.h>
#include <aether/pipe_fs_i.h>
#include <aether/slab.h>
#include <aether/mm.h>
#include <aether/pmm.h>
#include <asm/vmm.h>
#include <aether/fdtable.h>
#include <aether/sched/task.h>
#include <aether/sched/task.h>

/// \brief Must match MAX_PROCS in kernel/pid.c, which does not export it.
#define MAX_PROCS_TEST 64

extern const uint8_t hello_elf_start[];
extern const uint8_t hello_elf_end[];

/// \brief Process-lifetime invariants that sys_waitpid depends on: a parent is recorded
/// at creation time, and process_reap frees the struct exactly once however many
/// callers reach it.
///
/// \return No value.
void test_proc_run(void)
{
    ktest_suite("proc");

    uint64_t size = (uint64_t)(hello_elf_end - hello_elf_start);
    elf_load_result_t r;
    bool loaded = elf_load(hello_elf_start, size, &r);
    KTEST_ASSERT(loaded);
    if (!loaded) return;

    struct task_struct *p = process_create_from_result(&r);
    KTEST_ASSERT(p != NULL);
    if (!p) return;

    uint32_t pid = p->pid;
    struct task_struct *t = p;

    KTEST_ASSERT(pid != 0);
    /// \brief Created from a kernel thread, which owns no process, so there is no
    /// parent to record.  sys_waitpid rejects every caller whose pid does not
    /// match this field, so a stale or wrong ppid would let one process wait on
    /// — and via the Ctrl+C path kill — an unrelated one.
    KTEST_ASSERT(p->ppid == 0);
    /// \brief find_ref returns the same struct and takes a reference; drop it straight
    /// away so the reap below is not deferred.
    struct task_struct *found = process_find_ref(pid);
    KTEST_ASSERT(found == p);
    process_put(found);
    /// \brief process_start() was not called, so the thread is parked off the runqueue
    /// and the scheduler's deferred reaper will never see it.
    KTEST_ASSERT(t != NULL);
    KTEST_ASSERT(t->mm != NULL);

    /// \brief First reap releases the table slot and frees the struct.
    process_reap(p);
    KTEST_ASSERT(!process_exists(pid));

    /// \brief A second reap of the same (now dangling) pointer must be a no-op.  Before
    /// the table slot was claimed under proc_table_lock, both callers reached
    /// kfree and the second free tripped the heap magic check and panicked.
    /// process_reap compares the pointer without dereferencing it, so passing
    /// the freed pointer here is exactly the race being guarded.
    process_reap(p);
    KTEST_ASSERT(!process_exists(pid));

    /// \brief A reference must outlive a concurrent reap
    /// process_find_ref is what stops kill(2) and waitpid dereferencing a struct
    /// the other one has already freed, so check the deferral directly: reap
    /// while a reference is held, then confirm the pid is gone from the table but
    /// the struct is still readable, and only the final put releases it.
    {
        elf_load_result_t r2;
        KTEST_ASSERT(elf_load(hello_elf_start, size, &r2));
        struct task_struct *p2 = process_create_from_result(&r2);
        KTEST_ASSERT(p2 != NULL);
        uint32_t pid2 = p2->pid;
        struct task_struct *t2 = p2;

        struct task_struct *held = process_find_ref(pid2);
        KTEST_ASSERT(held == p2);

        /// \brief Reap while the reference is outstanding: the slot goes, the memory
        /// must not.
        process_reap(p2);
        KTEST_ASSERT(!process_exists(pid2));
        KTEST_ASSERT(held->pid == pid2);   ///< \brief would be freed memory before

        /// \brief Last reference alone does not free it: this task is parked, so
        /// the scheduler reaper will never release its stack and the merged
        /// struct waits for TASK_F_STACK_FREED too.  Drop the ref, then do the
        /// reaper's half by hand.
        process_put(held);
        KTEST_ASSERT(!process_exists(pid2));

        /// \brief Release what the parked task owns, since nothing else will.
        mm_put(t2->mm);
        vfree_unpublished(t2->kstack);
        task_release_stack(t2);   ///< \brief frees the struct: reaped && refs==0
    }

    /// \brief Release what the parked task owns, since nothing else will.
    /// task_release_stack performs the reaper's half: STACK_FREED makes the
    /// struct freeable, and task_free drops files/fs before the kfree.
    mm_put(t->mm);
    vfree_unpublished(t->kstack);
    task_release_stack(t);

    /// \brief Exiting must release descriptors, not leak them.  Descriptions are
    /// heap-allocated and refcounted now, so a teardown that skipped the close
    /// would leak both the description and its inode reference until the heap
    /// ran dry.  Loop well past the old global-table size: if process teardown
    /// leaks, the heap steadily drains and this starts failing.
    if (vfs_file_size("/hello.txt", NULL) != UINT64_MAX) {
        bool all_opened = true;
        for (int i = 0; i < 64; i++) {
            struct task_struct holder = { 0 };
            holder.files = files_alloc();
            KTEST_ASSERT(holder.files != NULL);
            vfs_file_t *f = NULL;
            if (vfs_open_file("/hello.txt", VFS_O_RDONLY, NULL, &f) != 0) {
                all_opened = false;
                break;
            }
            if (fd_install(&holder.files->table, f) < 0) {
                vfs_file_put(f);
                all_opened = false;
                break;
            }
            process_close_all_fds(&holder);   ///< \brief what exit and kill both call
        }
        KTEST_ASSERT(all_opened);
    }

    /// \brief Every allocator must reserve 0/1/2 for stdio.  fd_alloc_socket used to
    /// start at 0, so the first socket in a fresh process landed on stdin and
    /// read() served it keyboard input instead of the network (wget read the
    /// keyboard).  Assert the floor for all three kinds.
    {
        struct task_struct holder = { 0 };
        holder.files = files_alloc();
        KTEST_ASSERT(holder.files != NULL);
        vfs_file_t *sfd_f = sock_file_create();
        KTEST_ASSERT(sfd_f != NULL);
        int sfd = fd_install(&holder.files->table, sfd_f);
        vfs_file_t *ffd_f = NULL;
        KTEST_ASSERT(vfs_open_file("/hello.txt", VFS_O_RDONLY, NULL, &ffd_f) == 0);
        int ffd = fd_install(&holder.files->table, ffd_f);
        vfs_file_t *pfd_r = NULL, *pfd_w = NULL;
        KTEST_ASSERT(vfs_pipe_pair(&pfd_r, &pfd_w) == 0);
        int pfd = fd_install(&holder.files->table, pfd_r);
        KTEST_ASSERT(sfd >= 3 && ffd >= 3 && pfd >= 3);
        /// \brief Distinct slots, and stdio still untouched in this bare table.
        KTEST_ASSERT(sfd != ffd && ffd != pfd && sfd != pfd);
        KTEST_ASSERT(fd_get(&holder.files->table, 0) == NULL);
        KTEST_ASSERT(fd_get(&holder.files->table, 1) == NULL);
        KTEST_ASSERT(fd_get(&holder.files->table, 2) == NULL);
        KTEST_ASSERT(sock_file_is(fd_get(&holder.files->table, sfd)));
        vfs_file_put(fd_get(&holder.files->table, sfd));
        process_close_all_fds(&holder);   ///< \brief drops the rest, incl. pipe write end
        KTEST_ASSERT(holder.files == NULL);
    }

    /// \brief A process must never exist unpublished.  With the table full,
    /// process_create_from_result used to skip the insert but return the process
    /// anyway, so it ran while invisible to ps, unwaitable and never reaped.  Fill
    /// every slot, then check the next creation is refused outright — and that it
    /// does not leak the address space it was handed.
    {
        struct task_struct *filler[MAX_PROCS_TEST];
        int made = 0;
        for (; made < MAX_PROCS_TEST; ++made) {
            elf_load_result_t fr;
            if (!elf_load(hello_elf_start, size, &fr)) break;
            struct task_struct *fp = process_create_from_result(&fr);
            if (fp == NULL) break;
            filler[made] = fp;
        }
        /// \brief The table is full now (or we ran out of heap first, which is also a
        /// refusal rather than a silent success — either way nothing started
        /// unpublished).
        /// \brief Refuse repeatedly.  The first attempt may grow the kernel heap (which
        /// never returns pages to the PMM), so measure from the second: once the
        /// high-water mark is reached, any further drop in free pages means a
        /// refused attempt leaked the address space it was handed.
        uint64_t after_first = 0;
        for (int attempt = 0; attempt < 4; ++attempt) {
            elf_load_result_t xr;
            if (!elf_load(hello_elf_start, size, &xr)) break;
            struct task_struct *extra = process_create_from_result(&xr);
            KTEST_ASSERT(extra == NULL);
            if (extra != NULL) {
                /// \brief Would-be regression: clean up so later suites still run.
                process_mark_exited(extra, 0);
                process_reap(extra);
                break;
            }
            if (attempt == 0) {
                after_first = pmm_free_pages();
            } else {
                KTEST_ASSERT(pmm_free_pages() == after_first);
            }
        }
        for (int i = 0; i < made; ++i) {
            struct task_struct *ft = filler[i];
            mm_put(ft->mm);
            process_mark_exited(filler[i], 0);
            process_reap(filler[i]);
            vfree_unpublished(ft->kstack);
            task_release_stack(ft);
        }
    }
}
