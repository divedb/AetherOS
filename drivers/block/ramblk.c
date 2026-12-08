#include <aether/ramblk.h>

#include <stddef.h>

#include <aether/string.h>
#include <aether/slab.h>
#include <aether/pmm.h>
#include <asm/vmm.h>

/// \brief Byte view of the image: sector `s` lives at pages[s / PAGE_SECTORS]
/// + (s % PAGE_SECTORS) * 512 through the direct map.
#define PAGE_SECTORS (4096u / 512u)

static uint8_t *page_at(const ramblk_t *rk, uint32_t page)
{
    return (uint8_t *)(uintptr_t)(vmm_direct_map_base() + rk->pages[page]);
}

static bool ramblk_read_op(blkdev_t *self, uint64_t lba, uint32_t count,
                           void *buf)
{
    ramblk_t *rk = (ramblk_t *)self;
    if (self->sector_size != 512u) return false;
    if (count == 0) return false;
    if (lba > rk->sectors || count > rk->sectors - lba) return false;

    /// \brief Fault injection fires before the image is touched, so a failed call
    /// leaves no partial state.  The attempt is not journaled or counted.
    if (rk->fail_read_at != 0 && rk->reads + 1 == rk->fail_read_at) {
        rk->fail_read_at = 0;
        return false;
    }

    uint8_t *dst = buf;
    uint64_t s   = lba;
    for (uint32_t done = 0; done < count; done++, s++) {
        uint32_t page = (uint32_t)(s / PAGE_SECTORS);
        uint32_t off  = (uint32_t)((s % PAGE_SECTORS) * 512u);
        memcpy(dst + (uint64_t)done * 512u, page_at(rk, page) + off, 512u);
    }
    rk->reads++;
    return true;
}

static bool ramblk_write_op(blkdev_t *self, uint64_t lba, uint32_t count,
                            const void *buf)
{
    ramblk_t *rk = (ramblk_t *)self;
    if (self->sector_size != 512u) return false;
    if (count == 0) return false;
    if (lba > rk->sectors || count > rk->sectors - lba) return false;

    if (rk->fail_write_at != 0 && rk->writes + 1 == rk->fail_write_at) {
        rk->fail_write_at = 0;
        return false;
    }

    /// \brief Journal first: the record stands for the attempted write even though
    /// the copy below cannot fail, so a "cut point" between journal entries
    /// keeps its meaning if the copy is ever made fallible.
    if (rk->journal_len < RAMBLK_JOURNAL_ENTRIES) {
        rk->journal[rk->journal_len].lba   = lba;
        rk->journal[rk->journal_len].count = count;
        rk->journal_len++;
    }

    const uint8_t *src = buf;
    uint64_t s         = lba;
    for (uint32_t done = 0; done < count; done++, s++) {
        uint32_t page = (uint32_t)(s / PAGE_SECTORS);
        uint32_t off  = (uint32_t)((s % PAGE_SECTORS) * 512u);
        memcpy(page_at(rk, page) + off, src + (uint64_t)done * 512u, 512u);
    }
    rk->writes++;
    return true;
}

ramblk_t *ramblk_create(uint64_t sectors)
{
    if (sectors == 0) return NULL;
    uint32_t page_count =
        (uint32_t)((sectors * 512u + 4095u) / 4096u);

    ramblk_t *rk = kmalloc(sizeof(*rk));
    if (!rk) return NULL;
    memset(rk, 0, sizeof(*rk));

    rk->pages = kmalloc((uint64_t)page_count * sizeof(uint64_t));
    if (!rk->pages) { kfree(rk); return NULL; }

    for (uint32_t i = 0; i < page_count; i++) {
        uint64_t p = pmm_alloc_page();
        if (p == PMM_ALLOC_FAILED) {
            for (uint32_t j = 0; j < i; j++) pmm_free_page(rk->pages[j]);
            kfree(rk->pages);
            kfree(rk);
            return NULL;
        }
        rk->pages[i] = p;
        memset(page_at(rk, i), 0, 4096);
    }

    rk->page_count = page_count;
    rk->sectors    = sectors;

    rk->dev.sector_size  = 512u;
    rk->dev.sector_count = sectors;
    rk->dev.read         = ramblk_read_op;
    rk->dev.write        = ramblk_write_op;
    rk->dev.priv         = NULL;
    rk->dev.stat_reads   = 0;
    return rk;
}

void ramblk_destroy(ramblk_t *rk)
{
    if (!rk) return;
    for (uint32_t i = 0; i < rk->page_count; i++) {
        pmm_free_page(rk->pages[i]);
    }
    kfree(rk->pages);
    kfree(rk);
}

uint64_t ramblk_read_count(const ramblk_t *rk)  { return rk ? rk->reads : 0; }
uint64_t ramblk_write_count(const ramblk_t *rk) { return rk ? rk->writes : 0; }

uint32_t ramblk_journal_len(const ramblk_t *rk)
{
    return rk ? rk->journal_len : 0;
}

const ramblk_write_rec_t *ramblk_journal_at(const ramblk_t *rk, uint32_t i)
{
    if (!rk || i >= rk->journal_len) return NULL;
    return &rk->journal[i];
}

void ramblk_fail_write_at(ramblk_t *rk, uint64_t write_index)
{
    if (rk) rk->fail_write_at = write_index;
}

void ramblk_fail_read_at(ramblk_t *rk, uint64_t read_index)
{
    if (rk) rk->fail_read_at = read_index;
}

void ramblk_clear_faults(ramblk_t *rk)
{
    if (!rk) return;
    rk->fail_write_at = 0;
    rk->fail_read_at  = 0;
}
