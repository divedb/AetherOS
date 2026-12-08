#include <aether/pagemap.h>

#include <stddef.h>
#include <stdint.h>

#include <aether/string.h>
#include <aether/slab.h>
#include <aether/mm.h>
#include <aether/page.h>
#include <aether/pmm.h>
#include <asm/vmm.h>

/// \brief Global LRU of cached pages, most recently used at the head.  All clean
/// outside an in-progress write (write-through), so eviction from the tail
/// only ever frees pages whose content already matches disk.
#define PAGE_CACHE_MAX 1024u   ///< \brief 4 MiB of cached data

static struct kmem_cache *page_cache; ///< \brief initialized under the VFS mutex
static vfs_page_t *lru_head;
static vfs_page_t *lru_tail;
static uint32_t    lru_count;

static void lru_unlink(vfs_page_t *p)
{
    if (p->lru_prev) p->lru_prev->lru_next = p->lru_next;
    else             lru_head = p->lru_next;
    if (p->lru_next) p->lru_next->lru_prev = p->lru_prev;
    else             lru_tail = p->lru_prev;
    p->lru_prev = p->lru_next = NULL;
    lru_count--;
}

static void lru_push_front(vfs_page_t *p)
{
    p->lru_prev = NULL;
    p->lru_next = lru_head;
    if (lru_head) lru_head->lru_prev = p;
    lru_head = p;
    if (!lru_tail) lru_tail = p;
    lru_count++;
}

static void lru_touch(vfs_page_t *p)
{
    lru_unlink(p);
    lru_push_front(p);
}

static uint32_t page_hash(uint64_t index)
{
    return (uint32_t)((index * 2654435761u) & 31u);
}

static vfs_page_t *mapping_find(vfs_mapping_t *m, uint64_t index)
{
    for (vfs_page_t *p = m->buckets[page_hash(index)]; p; p = p->hnext) {
        if (p->index == index) {
            lru_touch(p);
            return p;
        }
    }
    return NULL;
}

static void mapping_unlink_page(vfs_mapping_t *m, vfs_page_t *p)
{
    vfs_page_t **pp = &m->buckets[page_hash(p->index)];
    while (*pp && *pp != p) pp = &(*pp)->hnext;
    if (*pp) {
        *pp = p->hnext;
        m->nr_pages--;
    }
    lru_unlink(p);
    pmm_free_page(p->phys);
    kfree(p);
}

/// \brief Free the least recently used pages until under the cap.  Never touches a
/// page with a pending dirty range: those exist only inside a write, whose
/// page is written through before the next allocation can run.  A page
/// mapped into an address space (pagecache refcount above the cache's own
/// one) is skipped — mmap'd pages leave the eviction candidate set until
/// unmapped, so a mapping can never observe a page the cache already gave
/// away (the PTE's extra reference keeps the bytes valid, but a second
/// mapper or a read() must not resurrect a divergent copy).
///
/// \return No value.
static void cache_shrink(void)
{
    while (lru_count > PAGE_CACHE_MAX) {
        vfs_page_t *p = lru_tail;
        while (p && (p->dirty_from != UINT32_MAX ||
                     page_refcount(p->phys) > 1)) {
            p = p->lru_prev;   ///< \brief dirty or mapped: not evictable
        }
        if (!p) return;
        mapping_unlink_page(p->mapping, p);
    }
}

/// \brief Get-or-create the page at `index`, filled from disk unless the caller
/// promises to overwrite all of it.
///
/// \param m M.
/// \param index Index.
/// \param fill Fill.
/// \return Result of type vfs_page_t *.
static vfs_page_t *page_get(vfs_mapping_t *m, uint64_t index, bool fill)
{
    vfs_page_t *p = mapping_find(m, index);
    if (p) return p;

    if (!page_cache) page_cache = kmem_cache_create("vfs_page", sizeof(*p));
    p = kmem_cache_alloc(page_cache);
    if (!p) return NULL;
    uint64_t phys = pmm_alloc_page();
    if (phys == PMM_ALLOC_FAILED) {
        kfree(p);
        return NULL;
    }
    p->index     = index;
    p->phys      = phys;
    p->addr      = (uint8_t *)(uintptr_t)(vmm_direct_map_base() + phys);
    p->uptodate  = false;
    p->dirty_from = UINT32_MAX;
    p->dirty_to  = 0;
    p->mapping   = m;
    p->hnext     = m->buckets[page_hash(index)];
    m->buckets[page_hash(index)] = p;
    m->nr_pages++;

    lru_push_front(p);
    cache_shrink();

    if (fill) {
        if (m->a_ops->readpage(m, p) != 0) {
            mapping_unlink_page(m, p);
            return NULL;
        }
        /// \brief Zero the tail past EOF, like filemap_fault: a page straddling
        /// the file's end carries stale block bytes beyond the size, and a
        /// mapped reader must see zeros there.  Reads through filecache_read
        /// never reach past the size, so this only matters for mmap.
        uint64_t size = m->node->size;
        uint64_t page_start = p->index * VFS_PAGE_SIZE;
        if (page_start < size &&
            size - page_start < VFS_PAGE_SIZE) {
            memset(p->addr + (size - page_start), 0,
                   VFS_PAGE_SIZE - (uint32_t)(size - page_start));
        } else if (page_start >= size) {
            memset(p->addr, 0, VFS_PAGE_SIZE);
        }
    }
    return p;
}

/// \brief Fault-path entry: get-or-fill the cache page at `index` (caller
/// holds the VFS mutex), and take a reference for the caller's mapping.
///
/// The returned page's `phys`/`addr` are stable until the caller drops
/// the taken reference with pmm_free_page (put_page semantics), even if
/// the cache later evicts its own copy of the page.
///
/// \param node Node owning the mapping.
/// \param index Page index in the file.
/// \return the cached page with one reference taken, or NULL.
vfs_page_t *filecache_page_get(vfs_node_t *node, uint64_t index)
{
    if (!node || !node->mapping || !node->mapping->a_ops) return NULL;
    vfs_page_t *p = page_get(node->mapping, index, true);
    if (p) page_ref_get(p->phys);
    return p;
}

/// \brief Whether the cache already holds the page at `index` (no I/O).
/// Used by the fault path to detect a miss for readahead.
///
/// \param node Node owning the mapping.
/// \param index Page index in the file.
/// \return Result of type bool.
bool filecache_page_present(vfs_node_t *node, uint64_t index)
{
    if (!node || !node->mapping) return false;
    return mapping_find(node->mapping, index) != NULL;
}

/// \brief Look up the cached page at `index` without I/O and without a
/// reference.  Caller holds the VFS mutex and must not free the page.
///
/// \param node Node owning the mapping.
/// \param index Page index in the file.
/// \return Result of type vfs_page_t *.
vfs_page_t *filecache_page_find(vfs_node_t *node, uint64_t index)
{
    if (!node || !node->mapping) return NULL;
    return mapping_find(node->mapping, index);
}

/// \brief Warm the next `n` pages after `index` into the cache (no
/// references, no mappings — pure readahead for a fault miss).  Caller
/// holds the VFS mutex; pages past EOF fill as holes (zeros).
///
/// \param node Node owning the mapping.
/// \param index Page index whose successors to prefetch.
/// \param n Number of pages to prefetch.
/// \return No value.
void filecache_prefetch(vfs_node_t *node, uint64_t index, unsigned n)
{
    if (!node || !node->mapping || !node->mapping->a_ops) return;
    for (unsigned i = 1; i <= n; ++i) {
        if (page_get(node->mapping, index + i, true) == NULL) break;
    }
}

/// \brief generic block helpers
///
/// \param m M.
/// \param page Page descriptor.
/// \param inode Inode to operate on.
/// \param get_block Get block.
/// \return Result of type int.

int block_read_full_page(vfs_mapping_t *m, vfs_page_t *page,
                         void *inode, vfs_get_block_t get_block)
{
    uint32_t bs = m->fs_block_size;
    blkdev_t *dev = m->node->sb->dev;
    uint64_t lba0 = m->node->sb->part_lba;

    for (uint32_t off = 0; off < VFS_PAGE_SIZE; off += bs) {
        uint32_t file_blk = (uint32_t)(page->index * (VFS_PAGE_SIZE / bs)) +
                            off / bs;
        uint32_t bno = 0;
        if (!get_block(m, inode, file_blk, &bno, false)) return -VFS_EIO;
        if (bno == 0) {
            memset(page->addr + off, 0, bs);   ///< \brief hole: implicit zeros
        } else {
            uint32_t secs = bs / 512u;
            if (!blkdev_read(dev, lba0 + (uint64_t)bno * secs, secs,
                             page->addr + off))
                return -VFS_EIO;
        }
    }
    page->uptodate = true;
    return 0;
}

int64_t filecache_read(vfs_node_t *node, uint64_t off, void *buf, uint32_t size)
{
    if (!node->mapping || !node->mapping->a_ops) return -VFS_EIO;
    if (off >= node->size) return 0;
    if (off + size > node->size) size = (uint32_t)(node->size - off);

    vfs_mapping_t *m = node->mapping;
    uint8_t *dst = (uint8_t *)buf;
    uint64_t done = 0;

    while (done < size) {
        uint64_t cur = off + done;
        uint64_t idx = cur >> VFS_PAGE_SHIFT;
        uint32_t pin = (uint32_t)(cur & (VFS_PAGE_SIZE - 1));
        uint32_t n = VFS_PAGE_SIZE - pin;
        if (n > size - done) n = size - done;

        vfs_page_t *p = page_get(m, idx, true);
        if (!p) return done ? (int64_t)done : -VFS_EIO;
        memcpy(dst + done, p->addr + pin, n);
        done += n;
    }
    return (int64_t)done;
}

int64_t filecache_write(vfs_node_t *node, uint64_t off, const void *buf,
                        uint32_t size)
{
    if (!node->mapping || !node->mapping->a_ops) return -VFS_EIO;
    vfs_mapping_t *m = node->mapping;
    const uint8_t *src = (const uint8_t *)buf;
    uint64_t done = 0;
    /// \brief The node's size after this write is the end of the last span the
    /// filesystem persisted, never simply what was asked for: a write that
    /// stops part-way (full disk) must not advertise bytes the disk never
    /// took, in the returned count or in the node.
    uint64_t persisted = node->size;

    while (done < size) {
        uint64_t cur = off + done;
        uint64_t idx = cur >> VFS_PAGE_SHIFT;
        uint32_t pin = (uint32_t)(cur & (VFS_PAGE_SIZE - 1));
        uint32_t n = VFS_PAGE_SIZE - pin;
        if (n > size - done) n = size - done;

        /// \brief write_begin's rule: a partial overwrite must see what it does not
        /// replace, so the page is filled first unless fully covered.
        bool full = (pin == 0 && n == VFS_PAGE_SIZE);
        vfs_page_t *p = page_get(m, idx, !full);
        if (!p) return done ? (int64_t)done : -VFS_EIO;

        memcpy(p->addr + pin, src + done, n);
        if (p->dirty_from == UINT32_MAX) {
            p->dirty_from = pin;
            p->dirty_to   = pin + n;
        } else {
            if (pin < p->dirty_from) p->dirty_from = pin;
            if (pin + n > p->dirty_to) p->dirty_to = pin + n;
        }

        /// \brief Write-through: persist before the next page_get can evict.  On
        /// failure writepage lowers dirty_to to what it kept of the span.
        int err = m->a_ops->writepage(m, p);
        uint64_t end = ((uint64_t)idx << VFS_PAGE_SHIFT) + p->dirty_to;
        p->dirty_from = UINT32_MAX;
        p->dirty_to   = 0;
        /// \brief Only the part of the page inside this write's span counts, and only
        /// ahead of where the span started: a page whose first block failed
        /// contributes nothing, however far into the file it sits.
        if (end > cur) {
            if (end - cur > n) end = cur + n;
            if (end > persisted) persisted = end;
        }

        if (err != 0) {
            /// \brief Report what the filesystem actually kept: a short write must
            /// not advertise bytes the disk never took, in the returned count
            /// or in the node's size.
            node->size = persisted;
            if (end > cur) done += end - cur;
            return done ? (int64_t)done : err;
        }
        done += n;
    }
    node->size = persisted;
    return (int64_t)done;
}

/// \brief directory blocks through the cache
///
/// \param node Filesystem node.
/// \param blk Blk.
/// \return Result of type uint8_t *.

uint8_t *dir_block_data(vfs_node_t *node, uint32_t blk)
{
    if (!node->mapping) return NULL;
    uint64_t off = (uint64_t)blk * node->mapping->fs_block_size;
    vfs_page_t *p = page_get(node->mapping, off >> VFS_PAGE_SHIFT, true);
    if (!p) return NULL;
    return p->addr + (uint32_t)(off & (VFS_PAGE_SIZE - 1));
}

int dir_block_dirty(vfs_node_t *node, uint32_t blk)
{
    if (!node->mapping) return -VFS_EIO;
    uint64_t off = (uint64_t)blk * node->mapping->fs_block_size;
    vfs_page_t *p = mapping_find(node->mapping, off >> VFS_PAGE_SHIFT);
    if (!p) return -VFS_EIO;
    uint32_t bpin = (uint32_t)(off & (VFS_PAGE_SIZE - 1));
    p->dirty_from = bpin;
    p->dirty_to   = bpin + node->mapping->fs_block_size;
    int r = node->mapping->a_ops->writepage(node->mapping, p);
    p->dirty_from = UINT32_MAX;
    p->dirty_to   = 0;
    return r;
}

/// \brief mapping lifecycle
///
/// \param node Filesystem node.
/// \return No value.

void vfs_mapping_invalidate(vfs_node_t *node)
{
    if (!node->mapping) return;
    vfs_mapping_t *m = node->mapping;
    /// \brief unmap_mapping_range first: every user PTE pointing at one of
    /// these pages is cleared, flushed and dereferenced while the cache
    /// still owns them — private CoW copies keep their own pages.  Only
    /// then can the cache's references go, or a mapping would keep stale
    /// bytes the file no longer has.
    mm_unmap_node_pages(node);
    for (uint32_t i = 0; i < 32; i++) {
        while (m->buckets[i]) {
            vfs_page_t *p = m->buckets[i];
            m->buckets[i] = p->hnext;
            m->nr_pages--;
            lru_unlink(p);
            pmm_free_page(p->phys);
            kfree(p);
        }
    }
}

void vfs_mapping_release(vfs_mapping_t *mapping)
{
    if (!mapping) return;
    for (uint32_t i = 0; i < 32; i++) {
        while (mapping->buckets[i]) {
            vfs_page_t *p = mapping->buckets[i];
            mapping->buckets[i] = p->hnext;
            mapping->nr_pages--;
            lru_unlink(p);
            pmm_free_page(p->phys);
            kfree(p);
        }
    }
    kfree(mapping);
}
