#ifndef KERNEL_FS_PAGECACHE_H
#define KERNEL_FS_PAGECACHE_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/vfs.h"

/// \file kernel/fs/pagecache/pagecache.h
///
/// \brief The page cache: 4 KiB pages cached per inode, filled through
/// address-space operations.
///
/// Mirrors Linux's address_space machinery in miniature.  Each inode that
/// has cached data owns a `vfs_mapping_t`; pages are indexed by byte offset
/// / 4096 and filled by the filesystem's `readpage` (which maps file blocks
/// through its `get_block` and reads or zero-fills each span).  Writes copy
/// into pages and are written back immediately — write-through — so a
/// returned write is on disk exactly as before the cache existed, and every
/// cached page is clean outside an in-progress write.  Eviction therefore
/// only ever frees clean pages, bounded by a global cap.
///
/// Everything here runs under the global VFS mutex; no extra locking.

#define VFS_PAGE_SIZE   4096u
#define VFS_PAGE_SHIFT  12u

typedef struct vfs_mapping vfs_mapping_t;

/// \brief One cached page.
typedef struct vfs_page {
    struct vfs_page *hnext;      ///< Mapping hash chain.
    struct vfs_page *lru_prev;   ///< Global LRU chain.
    struct vfs_page *lru_next;   ///< Global LRU chain.
    uint64_t index;              ///< Page offset in the file (bytes / 4096).
    uint64_t phys;               ///< Backing PMM page.
    uint8_t *addr;               ///< Direct-map view of `phys`.
    bool uptodate;               ///< Filled from disk (or zero-filled).
    uint32_t dirty_from;         ///< First dirtied byte, UINT32_MAX = clean.
    uint32_t dirty_to;           ///< End of dirtied range (exclusive).
    struct vfs_mapping *mapping; ///< Owning mapping (eviction back-pointer).
} vfs_page_t;

/// \brief Address-space operations: the page-cache interface of a filesystem.
///
/// Mirrors Linux's `struct address_space_operations`; `get_block` is
/// deliberately not a member — like Linux, it is a filesystem callback
/// handed to the generic helpers (block_read_full_page et al.).
typedef struct vfs_as_ops {
    /// \brief Fill one page with the file's contents at that offset.
    /// \param m     the mapping owning the page.
    /// \param page  the allocated page to fill; set uptodate on success.
    /// \return 0 on success, -VFS_EIO on device failure.
    int (*readpage)(vfs_mapping_t *m, vfs_page_t *page);

    /// \brief Write one page's dirty range back to the file.
    ///
    /// On failure the range must still tell the truth: leave `dirty_to` at
    /// the end of the part of the span that was persisted, so the caller can
    /// return a short count matching what the device took.
    /// \param m     the mapping owning the page.
    /// \param page  the page whose [dirty_from, dirty_to) range to persist.
    /// \return 0 on success, or a negative `VFS_E*` (-VFS_ENOSPC, -VFS_EFBIG,
    ///         -VFS_EIO) on failure.
    int (*writepage)(vfs_mapping_t *m, vfs_page_t *page);
} vfs_as_ops_t;

/// \brief An inode's page set — Linux's `struct address_space`.
struct vfs_mapping {
    vfs_node_t *node;                    ///< Owning inode.
    const vfs_as_ops_t *a_ops;           ///< Fill/write operations.
    uint32_t fs_block_size;              ///< Filesystem block size in bytes.
    vfs_page_t *buckets[32];             ///< index → page hash chains.
    uint32_t nr_pages;                   ///< Pages in this mapping.
};

/// \brief Map a file block to a device block for one inode.
///
/// The filesystem callback the generic helpers use; `create` allocates
/// missing blocks (and indirects), mutating the caller's inode copy which
/// the caller persists afterwards.
///
/// \param inode    filesystem-private inode the block walk operates on.
/// \param file_blk block index in units of the filesystem block size.
/// \param[out] dev_blk  receives the device block number; 0 = hole.
/// \param create   allocate the block (and indirects) when currently a hole.
/// \return true on success, false on I/O error or allocation failure.
typedef bool (*vfs_get_block_t)(vfs_mapping_t *m, void *inode,
                                uint32_t file_blk, uint32_t *dev_blk,
                                bool create);

/// \brief Fill `page` by mapping and reading (or zero-filling) each
/// filesystem block it covers — Linux's block_read_full_page.
///
/// Holes (device block 0) read as zeros, matching sparse-file semantics.
/// \param m          the mapping owning the page.
/// \param page       the page to fill.
/// \param inode      the filesystem-private inode the block walk operates on.
/// \param get_block  the filesystem's block mapper, create = false.
/// \return 0 on success, -VFS_EIO on device failure.
int block_read_full_page(vfs_mapping_t *m, vfs_page_t *page,
                         void *inode, vfs_get_block_t get_block);

/// \brief Read from an inode through its mapping, bringing pages in as needed.
/// \param node  the inode to read; must have a mapping with a_ops.
/// \param off   absolute byte offset; clamped to the node's cached size.
/// \param buf   kernel buffer of at least `size` bytes.
/// \param size  number of bytes to transfer.
/// \return bytes read (0 at EOF) or a negative `VFS_E*`.
int64_t filecache_read(vfs_node_t *node, uint64_t off, void *buf, uint32_t size);

/// \brief Write to an inode through its mapping, write-through.
///
/// Partial pages are pre-read (write_begin's rule), the data is copied in,
/// and writepage persists the dirtied range before returning.
/// \param node  the inode to write; must have a mapping with a_ops.
/// \param off   absolute byte offset.
/// \param buf   kernel buffer of at least `size` bytes.
/// \param size  number of bytes to transfer.
/// \return bytes written or a negative `VFS_E*`.
int64_t filecache_write(vfs_node_t *node, uint64_t off, const void *buf,
                        uint32_t size);

/// \brief Read one filesystem block of a directory through the page cache.
///
/// Returns a pointer into the cached page covering the block; mutations
/// through it must be followed by dir_block_dirty() so the page is written
/// back, or by vfs_mapping_invalidate() to drop the cached copy.
/// \param node   the directory inode.
/// \param blk    block index in filesystem-block units.
/// \return a pointer into the cached page covering the block; mutations through it must be followed by dir_block_dirty() so the page is written back, or by vfs_mapping_invalidate() to drop the cached copy.
uint8_t *dir_block_data(vfs_node_t *node, uint32_t blk);

/// \brief Write a directory block back after a dirent mutation.
///
/// The block is written through at once, so the cached page and the device
/// agree again by the time it returns.
/// \param node  the directory inode.
/// \param blk   the block index that was modified.
/// \return 0 on success; the writepage's error otherwise, or -VFS_EIO when
///         the block has no cached page.
int dir_block_dirty(vfs_node_t *node, uint32_t blk);

/// \brief Drop every cached page of an inode.
///
/// Used when on-disk data changes outside the page cache (directory
/// mutations here; truncate) so no stale copy survives.  User mappings
/// go first: mm_unmap_node_pages clears the PTEs pointing at these
/// pages in every address space on the inode's mmap_vmas list, so a
/// truncated region refaults (and refills) rather than reading stale
/// bytes through a pinned page.
/// \param node  the inode whose pages to forget.
void vfs_mapping_invalidate(vfs_node_t *node);

/// \brief Fault-path page lookup with a reference: get-or-fill through
/// readpage, then take one reference for the caller's PTE.  Caller holds
/// the VFS mutex; the page stays valid (and unevictable, refcount > 1)
/// until the reference is dropped with pmm_free_page.
///
/// \param node Node owning the mapping.
/// \param index Page index in the file.
/// \return Result of type vfs_page_t *.
vfs_page_t *filecache_page_get(vfs_node_t *node, uint64_t index);

/// \brief Whether the page at `index` is already cached (no I/O, no ref).
///
/// \param node Node owning the mapping.
/// \param index Page index in the file.
/// \return Result of type bool.
bool filecache_page_present(vfs_node_t *node, uint64_t index);

/// \brief Look up the cached page at `index` without I/O and without a
/// reference.  Caller holds the VFS mutex.
///
/// \param node Node owning the mapping.
/// \param index Page index in the file.
/// \return Result of type vfs_page_t *.
vfs_page_t *filecache_page_find(vfs_node_t *node, uint64_t index);

/// \brief Warm the next `n` pages after `index` into the cache (pure
/// readahead; no references, no mappings).
///
/// \param node Node owning the mapping.
/// \param index Page index whose successors to prefetch.
/// \param n Number of pages to prefetch.
/// \return No value.
void filecache_prefetch(vfs_node_t *node, uint64_t index, unsigned n);

/// \brief Release a mapping at inode eviction; drops all pages.
/// \param mapping  the mapping to free (NULL tolerated).
void vfs_mapping_release(vfs_mapping_t *mapping);

#endif
