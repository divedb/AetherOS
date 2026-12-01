#include "test/ktest.h"
#include "test/tests.h"

#include <stddef.h>
#include <stdint.h>

#include "arch/x86_64/apic.h"
#include "drivers/tty/serial.h"
#include "fs/vfs.h"
#include "core/sched/sched.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "core/sched/thread.h"
#include "test/ktrace.h"

/* ---- Concurrent VFS access ------------------------------------------------ */

#define VFS_STRESS_THREADS 3
#define VFS_STRESS_ROUNDS  10

/* Generous next to the ~30 small reads the workers actually perform, but bounded
   so a genuinely stuck worker fails the assertion instead of hanging the boot. */
#define VFS_STRESS_TIMEOUT_MS 10000U

/* Per-thread slots rather than shared counters: a plain ++ from several CPUs
   loses updates, and the test would then fail for its own reasons. */
static volatile int s_stress_done[VFS_STRESS_THREADS];
static volatile int s_stress_errs[VFS_STRESS_THREADS];
static struct thread *s_stress_thr[VFS_STRESS_THREADS];

static void vfs_stress_thread(void *arg)
{
    int idx = (int)(uintptr_t)arg;
    for (int i = 0; i < VFS_STRESS_ROUNDS; ++i) {
        vfs_file_t *f = NULL;
        if (vfs_open_file("/hello.txt", VFS_O_RDONLY, NULL, &f) != 0) {
            s_stress_errs[idx]++;
            break;
        }
        char buf[32];
        int64_t n = vfs_file_read(f, buf, sizeof(buf));
        if (n <= 0) s_stress_errs[idx]++;
        vfs_file_put(f);
    }
    s_stress_done[idx] = 1;
}

/* The VFS lock is a mutex, so a contending thread blocks and is woken rather
   than spinning.  That path is untouched by the rest of the suite, which is
   single-threaded -- and a lost wakeup there would hang the whole system rather
   than fail an assertion, so drive it deliberately. */
static void test_vfs_concurrency(void)
{
    for (int i = 0; i < VFS_STRESS_THREADS; ++i) {
        s_stress_done[i] = 0;
        s_stress_errs[i] = 0;
        s_stress_thr[i]  = NULL;
    }
    for (int i = 0; i < VFS_STRESS_THREADS; ++i) {
        s_stress_thr[i] = thread_create(vfs_stress_thread, (void *)(uintptr_t)i);
    }

    /* Yield rather than spin: the workers only run once this thread gives the
       scheduler a chance, and int $SCHED_YIELD_VECTOR works with IF clear.

       The bound is wall-clock, not a yield count.  A count worked only while
       one CPU ran everything, so each yield handed a worker a turn and 100000
       yields meant 100000 turns of progress.  With the APs actually running
       threads, the workers make progress on another CPU doing real disk I/O
       while this thread burns its whole budget yielding against itself -- so
       the count stopped tracking progress at all and the assertion failed
       intermittently on a slow host.  Time is what we actually mean. */
    int finished = 0;
    uint64_t per_ms   = apic_tsc_per_ms();
    uint64_t deadline = apic_now_tsc() + per_ms * VFS_STRESS_TIMEOUT_MS;
    while (finished < VFS_STRESS_THREADS && apic_now_tsc() < deadline) {
        SCHED_YIELD();
        finished = 0;
        for (int i = 0; i < VFS_STRESS_THREADS; ++i) finished += s_stress_done[i];
    }

    if (finished != VFS_STRESS_THREADS) {
        /* Same evidence discipline as the mutex test: participant state plus
           the scheduler/mutex event tail, not just a count.  Per-CPU quiet
           time distinguishes a dead CPU from a lost wakeup. */
        for (uint32_t c = 0; c < 2u; c++) {
            serial_write("ktest:   cpu");
            serial_write_dec(c);
            serial_write(" quiet_ms=");
            serial_write_dec(sched_cpu_quiet_ms(c));
            serial_write("\n");
        }
        for (int i = 0; i < VFS_STRESS_THREADS; ++i) {
            struct thread *t = s_stress_thr[i];
            serial_write("ktest:   stress thr");
            serial_write_dec((uint64_t)i);
            if (t) {
                serial_write(" tid=");    serial_write_dec(t->tid);
                serial_write(" state=");  serial_write_dec((uint64_t)t->state);
                serial_write(" on_cpu="); serial_write_dec((uint64_t)t->on_cpu);
                serial_write(" locks=");  serial_write_dec((uint64_t)t->locks_held);
                serial_write(" done=");   serial_write_dec((uint64_t)s_stress_done[i]);
                serial_write(" errs=");   serial_write_dec((uint64_t)s_stress_errs[i]);
                /* Where the stuck thread was last interrupted: the saved
                   scheduler frame has RIP at rsp+120 (15 pushed GP regs). */
                serial_write(" rsp=");    serial_write_hex(t->rsp);
                if (t->rsp != 0) {
                    uint64_t rip = *(uint64_t *)(t->rsp + 120);
                    serial_write(" rip="); serial_write_hex(rip);
                    /* And a scan up the stack for return addresses in the
                       kernel text, to approximate a backtrace. */
                    uint64_t *sp = (uint64_t *)t->rsp;
                    for (int f = 0; f < 96 && (uint64_t)sp < t->kstack_top; f++, sp++) {
                        uint64_t v = *sp;
                        if (v >= 0xffffffff80000000ULL && v < 0xffffffff80400000ULL) {
                            serial_write(" ret="); serial_write_hex(v);
                        }
                    }
                }
            }
            serial_write("\n");
        }
        ktrace_dump_tail(96);
    }
    KTEST_ASSERT(finished == VFS_STRESS_THREADS);
    int errs = 0;
    for (int i = 0; i < VFS_STRESS_THREADS; ++i) errs += s_stress_errs[i];
    KTEST_ASSERT(errs == 0);
}

void test_vfs_run(void)
{
    ktest_suite("vfs");

    /* vfs_init must have been called before the test suite runs.
       If no disk is present the suite is skipped gracefully. */
    uint64_t sz = vfs_file_size("/hello.txt", NULL);
    if (sz == UINT64_MAX) {
        /* No filesystem mounted or file absent — skip. */
        serial_write("vfs: /hello.txt not found, skipping tests\n");
        return;
    }

    KTEST_ASSERT(sz > 0);

    /* Open the file. */
    vfs_file_t *fd = NULL;
    KTEST_ASSERT(vfs_open_file("/hello.txt", VFS_O_RDONLY, NULL, &fd) == 0);
    KTEST_ASSERT(fd != NULL);

    if (fd != NULL) {
        /* Allocate a PMM page for the read buffer (must be in the direct map). */
        uint64_t buf_phys = pmm_alloc_page();
        KTEST_ASSERT(buf_phys != PMM_ALLOC_FAILED);

        if (buf_phys != PMM_ALLOC_FAILED) {
            uint8_t *buf = (uint8_t *)(uintptr_t)(vmm_direct_map_base() + buf_phys);
            int64_t n = vfs_file_read(fd, buf, 4096);
            KTEST_ASSERT(n > 0);
            KTEST_ASSERT((uint64_t)n == sz);

            /* The file must contain the expected content. */
            const char *expect = "Hello from ext2!";
            uint32_t elen = 16;
            KTEST_ASSERT((uint64_t)n >= elen);
            bool match = true;
            for (uint32_t i = 0; i < elen; ++i) {
                if (buf[i] != (uint8_t)expect[i]) { match = false; break; }
            }
            KTEST_ASSERT(match);

            pmm_free_page(buf_phys);
        }

        vfs_file_put(fd);
    }

    /* Open a non-existent file must fail cleanly. */
    vfs_file_t *bad = (vfs_file_t *)1;
    KTEST_ASSERT(vfs_open_file("/no_such_file.txt", VFS_O_RDONLY, NULL, &bad) < 0);

    /* vfs_creat creates a file; vfs_unlink removes it. */
    int cr = vfs_create("/ktest_tmp.txt", NULL);
    KTEST_ASSERT(cr == 0);
    KTEST_ASSERT(vfs_file_size("/ktest_tmp.txt", NULL) != UINT64_MAX);
    vfs_unlink("/ktest_tmp.txt", NULL);
    KTEST_ASSERT(vfs_file_size("/ktest_tmp.txt", NULL) == UINT64_MAX);

    /* vfs_rename moves a file; old path disappears, new path appears. */
    vfs_create("/ktest_rename_src.txt", NULL);
    KTEST_ASSERT(vfs_file_size("/ktest_rename_src.txt", NULL) != UINT64_MAX);
    int rv = vfs_rename("/ktest_rename_src.txt", "/ktest_rename_dst.txt", NULL);
    KTEST_ASSERT(rv == 0);
    KTEST_ASSERT(vfs_file_size("/ktest_rename_src.txt", NULL) == UINT64_MAX);
    KTEST_ASSERT(vfs_file_size("/ktest_rename_dst.txt", NULL) != UINT64_MAX);

    /* Self-rename must be a no-op — file must survive. */
    rv = vfs_rename("/ktest_rename_dst.txt", "/ktest_rename_dst.txt", NULL);
    KTEST_ASSERT(rv == 0);
    KTEST_ASSERT(vfs_file_size("/ktest_rename_dst.txt", NULL) != UINT64_MAX);

    vfs_unlink("/ktest_rename_dst.txt", NULL);

    /* ---- Relative / normalized path resolution (Phase 1c) ------------------
       The kernel cwd is "/", so each of these must resolve to /hello.txt. */
    KTEST_ASSERT(vfs_file_size("hello.txt", NULL)        == sz);  /* relative      */
    KTEST_ASSERT(vfs_file_size("/./hello.txt", NULL)     == sz);  /* "." collapse  */
    KTEST_ASSERT(vfs_file_size("/a/../hello.txt", NULL)  == sz);  /* ".." collapse */
    KTEST_ASSERT(vfs_file_size("//hello.txt", NULL)      == sz);  /* double slash  */
    KTEST_ASSERT(vfs_file_size("/../hello.txt", NULL)    == sz);  /* ".." at root  */

    /* ---- Overlong paths must be refused, not overflow a kernel stack buffer --
       path_split() copies the parent prefix into a 256-byte stack buffer, but
       paths arrive here up to 511 bytes and the kernel is built
       -fno-stack-protector.  A ~400-character parent used to smash the stack of
       whichever thread called mkdir/creat/unlink/rename.  Each of these must
       fail cleanly and leave the system standing -- reaching the assertions
       below at all is most of the test. */
    static char longpath[480];
    longpath[0] = '/';
    for (uint32_t i = 1; i < sizeof(longpath) - 3; ++i) longpath[i] = 'a';
    longpath[sizeof(longpath) - 3] = '/';
    longpath[sizeof(longpath) - 2] = 'x';
    longpath[sizeof(longpath) - 1] = '\0';

    KTEST_ASSERT(vfs_mkdir(longpath, NULL)  != 0);
    KTEST_ASSERT(vfs_create(longpath, NULL)  != 0);
    KTEST_ASSERT(vfs_unlink(longpath, NULL) != 0);
    KTEST_ASSERT(vfs_rename(longpath, "/ktest_nope.txt", NULL) != 0);
    KTEST_ASSERT(vfs_rename("/hello.txt", longpath, NULL)      != 0);
    /* The real file must be untouched by all of that. */
    KTEST_ASSERT(vfs_file_size("/hello.txt", NULL) == sz);

    /* ---- rmdir, and unlink's refusal to eat a directory --------------------
       ext2_unlink had no directory check: it took the link count 2 -> 1, left
       "." and ".." in place, never decremented the parent, and leaked every
       block the directory owned. */
    KTEST_ASSERT(vfs_mkdir("/ktest_dir", NULL) == 0);

    /* A directory is not unlinkable. */
    KTEST_ASSERT(vfs_unlink("/ktest_dir", NULL) != 0);
    /* ...and it is still there afterwards. */
    KTEST_ASSERT(vfs_mkdir("/ktest_dir", NULL) != 0);   /* already exists */

    /* A non-empty directory cannot be rmdir'd. */
    KTEST_ASSERT(vfs_create("/ktest_dir/f.txt", NULL) == 0);
    KTEST_ASSERT(vfs_rmdir("/ktest_dir", NULL) != 0);

    /* Empty it, and rmdir succeeds. */
    KTEST_ASSERT(vfs_unlink("/ktest_dir/f.txt", NULL) == 0);
    KTEST_ASSERT(vfs_rmdir("/ktest_dir", NULL) == 0);
    /* Gone: it can be created again. */
    KTEST_ASSERT(vfs_mkdir("/ktest_dir", NULL) == 0);
    KTEST_ASSERT(vfs_rmdir("/ktest_dir", NULL) == 0);

    /* rmdir must refuse a regular file and the root directory. */
    KTEST_ASSERT(vfs_rmdir("/hello.txt", NULL) != 0);
    KTEST_ASSERT(vfs_rmdir("/", NULL) != 0);
    KTEST_ASSERT(vfs_file_size("/hello.txt", NULL) == sz);

    /* ---- A directory must work past its twelfth block ----------------------
       Directory walks used to stop at the 12 direct blocks, so once a directory
       grew past ~12 KiB new files were still created but became invisible to
       lookup and listing, and dir_add_entry started failing after freeing the
       block it had just allocated.  Long names fill blocks quickly, so this
       crosses the boundary in a couple of hundred entries rather than a
       thousand. */
    {
        /* 60-char leaf: an 8-byte dirent header plus 60 bytes of name is 68,
           so about 15 fit per 1 KiB block and ~190 entries pass 12 blocks. */
        const char *pad = "_padding_to_make_this_name_long_enough_to_fill_blocks";
        char path[128];
        const uint32_t N = 200;
        uint32_t created = 0;

        KTEST_ASSERT(vfs_mkdir("/ktest_big", NULL) == 0);

        for (uint32_t i = 0; i < N; ++i) {
            /* "/ktest_big/f<NNN>_<pad>" */
            uint32_t n = 0;
            const char *pfx = "/ktest_big/f";
            for (const char *c = pfx; *c; ++c) path[n++] = *c;
            path[n++] = (char)('0' + (i / 100) % 10);
            path[n++] = (char)('0' + (i / 10) % 10);
            path[n++] = (char)('0' + i % 10);
            for (const char *c = pad; *c; ++c) path[n++] = *c;
            path[n] = '\0';
            if (vfs_create(path, NULL) == 0) created++;
        }
        /* Every create must succeed -- the old code began failing partway. */
        KTEST_ASSERT(created == N);

        /* The last one must be findable: this is the lookup path past block 12. */
        KTEST_ASSERT(vfs_file_size(path, NULL) != UINT64_MAX);

        /* And listing must report all of them, not just the first ~180. */
        static char big[64 * 1024];
        uint32_t got = vfs_listdir("/ktest_big", NULL, big, sizeof(big), 0);
        KTEST_ASSERT(got > 0);
        uint32_t lines = 0;
        for (uint32_t k = 0; k < got; ++k) if (big[k] == '\n') lines++;
        KTEST_ASSERT(lines == N);

        /* Clean up: also exercises removing a directory that grew an indirect
           block, whose block must be freed by free_inode_blocks. */
        for (uint32_t i = 0; i < N; ++i) {
            uint32_t n = 0;
            const char *pfx = "/ktest_big/f";
            for (const char *c = pfx; *c; ++c) path[n++] = *c;
            path[n++] = (char)('0' + (i / 100) % 10);
            path[n++] = (char)('0' + (i / 10) % 10);
            path[n++] = (char)('0' + i % 10);
            for (const char *c = pad; *c; ++c) path[n++] = *c;
            path[n] = '\0';
            vfs_unlink(path, NULL);
        }
        KTEST_ASSERT(vfs_rmdir("/ktest_big", NULL) == 0);
    }

    test_vfs_concurrency();
}
