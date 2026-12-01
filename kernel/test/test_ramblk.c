#include "test/tests.h"

#include <stddef.h>
#include <stdint.h>

#include "drivers/block/ramblk.h"
#include "drivers/tty/serial.h"
#include "lib/string.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "test/ktest.h"

/* Phase 0 of the storage roadmap (docs/fs.md §11): device-level tests for
   the memory-backed block device.  Everything here is hermetic — no real
   disk, no filesystem — and later suites (test_ext2oracle) build on the
   guarantees checked here: bounds rejection, exact counters, journal
   fidelity, and fault injection that fails before touching the image. */

/* Raw-sector test buffer: the blkdev contract requires direct-map memory
   (PMM-backed), like every driver path uses. */
static uint8_t *bounce;

static uint8_t *bounce_get(void)
{
    if (bounce) return bounce;
    uint64_t p = pmm_alloc_page();
    if (p == PMM_ALLOC_FAILED) return NULL;
    bounce = (uint8_t *)(uintptr_t)(vmm_direct_map_base() + p);
    return bounce;
}

void test_ramblk_run(void)
{
    ktest_suite("ramblk");

    uint8_t *b = bounce_get();
    KTEST_ASSERT(b != NULL);

    /* ---- creation, zero image, geometry ------------------------------- */
    ramblk_t *rk = ramblk_create(2048);   /* 1 MiB */
    KTEST_ASSERT(rk != NULL);
    KTEST_ASSERT(rk->dev.sector_size == 512u);
    KTEST_ASSERT(rk->dev.sector_count == 2048u);
    KTEST_ASSERT(ramblk_read_count(rk) == 0);
    KTEST_ASSERT(ramblk_write_count(rk) == 0);

    /* Zeroed on creation: first and last sector must read back as zeros. */
    memset(b, 0xAB, 512);
    KTEST_ASSERT(blkdev_read(&rk->dev, 0, 1, b));
    for (uint32_t i = 0; i < 512; i++) KTEST_ASSERT(b[i] == 0);
    KTEST_ASSERT(blkdev_read(&rk->dev, 2047, 1, b));
    for (uint32_t i = 0; i < 512; i++) KTEST_ASSERT(b[i] == 0);
    KTEST_ASSERT(ramblk_read_count(rk) == 2u);

    /* ---- write/read round trip across a page boundary ------------------ */
    /* Sector 7 starts at byte 3584; an 8-sector write from there spans the
       4 KiB page boundary between image pages 0 and 1. */
    for (uint32_t i = 0; i < 8 * 512; i++) b[i] = (uint8_t)(i * 7u);
    KTEST_ASSERT(blkdev_write(&rk->dev, 7, 8, b));
    for (uint32_t s = 0; s < 8; s++) {
        KTEST_ASSERT(blkdev_read(&rk->dev, 7 + s, 1, b));
        for (uint32_t i = 0; i < 512; i++) {
            KTEST_ASSERT(b[i] == (uint8_t)((s * 512u + i) * 7u));
        }
    }

    /* ---- bounds rejection ------------------------------------------------ */
    KTEST_ASSERT(!blkdev_read(&rk->dev, 2048, 1, b));   /* first OOB lba */
    KTEST_ASSERT(!blkdev_read(&rk->dev, 2047, 2, b));   /* runs off end */
    KTEST_ASSERT(!blkdev_write(&rk->dev, 2047, 2, b));
    KTEST_ASSERT(!blkdev_read(&rk->dev, 0, 0, b));      /* zero count */
    /* Failed calls are not counted. */
    KTEST_ASSERT(ramblk_read_count(rk) == 10u);
    KTEST_ASSERT(ramblk_write_count(rk) == 1u);

    /* ---- journal ---------------------------------------------------------- */
    KTEST_ASSERT(ramblk_journal_len(rk) == 1u);
    const ramblk_write_rec_t *w = ramblk_journal_at(rk, 0);
    KTEST_ASSERT(w != NULL);
    KTEST_ASSERT(w->lba == 7u);
    KTEST_ASSERT(w->count == 8u);
    KTEST_ASSERT(ramblk_journal_at(rk, 1) == NULL);

    /* ---- fault injection: write ------------------------------------------ */
    /* The next write call (the 2nd) fails, leaves the image alone, and is
       neither journaled nor counted. */
    ramblk_fail_write_at(rk, 2);
    memset(b, 0x5A, 512);
    KTEST_ASSERT(!blkdev_write(&rk->dev, 100, 1, b));
    KTEST_ASSERT(blkdev_read(&rk->dev, 100, 1, b));
    for (uint32_t i = 0; i < 512; i++) KTEST_ASSERT(b[i] == 0);
    KTEST_ASSERT(ramblk_write_count(rk) == 1u);
    KTEST_ASSERT(ramblk_journal_len(rk) == 1u);
    /* The hook fired once and cleared itself. */
    KTEST_ASSERT(blkdev_write(&rk->dev, 100, 1, b));
    KTEST_ASSERT(ramblk_write_count(rk) == 2u);
    KTEST_ASSERT(ramblk_journal_len(rk) == 2u);
    w = ramblk_journal_at(rk, 1);
    KTEST_ASSERT(w != NULL && w->lba == 100u && w->count == 1u);

    /* ---- fault injection: read ------------------------------------------- */
    ramblk_fail_read_at(rk, ramblk_read_count(rk) + 1);
    KTEST_ASSERT(!blkdev_read(&rk->dev, 0, 1, b));
    /* Counter unchanged by the failed attempt. */
    ramblk_clear_faults(rk);
    KTEST_ASSERT(blkdev_read(&rk->dev, 0, 1, b));

    ramblk_destroy(rk);
    KTEST_ASSERT(ramblk_create(0) == NULL);
}
