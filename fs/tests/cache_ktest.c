#include <aether/ktest/ktest.h>
#include <aether/ktest/suites.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "drivers/tty/serial/serial.h"
#include "mm/pagecache.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include <aether/sched.h>

/// \brief Guards the two caches the VFS layering added: the per-superblock inode
/// cache (one node per inode, coherent attributes, retired on delete) and the
/// page cache (reads served from cached 4 KiB pages after the first pass).
/// Both suites skip gracefully when no filesystem is mounted.

/// \brief Repeated lookups of one path must yield THE SAME node: two nodes for one
/// inode would carry independent attribute/size/page caches and drift apart
/// the moment either was written.
///
/// \return No value.
static void test_inode_cache_identity(void)
{
    vfs_node_t *a = NULL, *b = NULL;
    if (vfs_lookup("/bin", NULL, &a) != 0) return;
    KTEST_ASSERT(vfs_lookup("/bin", NULL, &b) == 0);
    KTEST_ASSERT(a == b);
    KTEST_ASSERT(a->ref >= 1);

    /// \brief Attributes read through one handle are visible through the other,
    /// which only a shared node guarantees.
    uint16_t mode = a->mode;
    KTEST_ASSERT(b->mode == mode);

    vfs_node_put(a);
    vfs_node_put(b);

    /// \brief After both puts the node must still be alive in the cache: a fresh
    /// lookup hands out the same object again.
    vfs_node_t *c = NULL;
    KTEST_ASSERT(vfs_lookup("/bin", NULL, &c) == 0);
    KTEST_ASSERT(c == a);
    vfs_node_put(c);
}

/// \brief Deleting a name and recreating one that reuses the inode number must not
/// serve a stale cached node: attributes would belong to the deleted file.
/// This is the failure mode vfs_node_forget exists to prevent.
///
/// \return No value.
static void test_inode_cache_delete(void)
{
    KTEST_ASSERT(vfs_create("/ktest_cache_a", NULL) == 0);
    vfs_node_t *a = NULL;
    KTEST_ASSERT(vfs_lookup("/ktest_cache_a", NULL, &a) == 0);
    KTEST_ASSERT((a->mode & VFS_S_IFMT) == VFS_S_IFREG);
    /// \brief Copied out before the node is released: the unlink below frees it, and
    /// the heap may hand the same memory to the very next node.
    uint32_t ino = a->ino;
    uint16_t mode = a->mode;
    vfs_node_put(a);

    KTEST_ASSERT(vfs_unlink("/ktest_cache_a", NULL) == 0);

    /// \brief The recreated entry (same inode number, freshly allocated) must be a
    /// fresh node carrying the new entry's metadata.  Its address proves
    /// nothing either way: this used to assert `b != a`, which held only
    /// because the raw-I/O path made throwaway allocations between the free
    /// and the next node, and it compared against `a` after `a` was freed.
    KTEST_ASSERT(vfs_mkdir("/ktest_cache_b", NULL) == 0);
    vfs_node_t *b = NULL;
    KTEST_ASSERT(vfs_lookup("/ktest_cache_b", NULL, &b) == 0);
    if (b->ino == ino) {
        /// \brief Only meaningful when the inode number was actually reused.
        KTEST_ASSERT((b->mode & VFS_S_IFMT) == VFS_S_IFDIR);
        KTEST_ASSERT(b->mode != mode);
        KTEST_ASSERT(!b->dead);
    }
    vfs_node_put(b);
    KTEST_ASSERT(vfs_rmdir("/ktest_cache_b", NULL) == 0);
}

/// \brief Reading a file twice must touch the block device once: the second pass is
/// served entirely from cached pages.  Counted in sectors at the blkdev
/// wrapper, so metadata reads (fresh inode reads) count too — the assertion
/// is on the DELTA between the two reads of the same range.
///
/// \return No value.
static void test_page_cache_hits(void)
{
    vfs_node_t *n = NULL;
    if (vfs_lookup("/hello.txt", NULL, &n) != 0) return;
    vfs_sb_t *sb = n->sb;

    static char buf[64];
    int64_t first = n->ops->read(n, 0, buf, sizeof(buf));
    KTEST_ASSERT(first > 0);
    uint64_t before = sb->dev ? sb->dev->stat_reads : 0;

    int64_t second = n->ops->read(n, 0, buf, sizeof(buf));
    KTEST_ASSERT(second == first);
    uint64_t after = sb->dev ? sb->dev->stat_reads : before;

    KTEST_ASSERT(after == before);   ///< \brief pure cache hits, zero device reads
    vfs_node_put(n);
}

/// \brief Write-through coherence: bytes written through the page cache are on disk
/// and readable back even after the cached pages are thrown away.
///
/// \return No value.
static void test_page_cache_coherence(void)
{
    KTEST_ASSERT(vfs_create("/ktest_pc.txt", NULL) == 0);

    vfs_file_t *w = NULL;
    KTEST_ASSERT(vfs_open_file("/ktest_pc.txt",
                               VFS_O_WRONLY | VFS_O_TRUNC, NULL, &w) == 0);
    static const char msg[] = "page-cache round trip";
    int64_t n = vfs_file_write(w, msg, sizeof(msg));
    KTEST_ASSERT(n == (int64_t)sizeof(msg));
    vfs_file_put(w);

    /// \brief Force every cached page out, then read back from the device.
    vfs_node_t *node = NULL;
    KTEST_ASSERT(vfs_lookup("/ktest_pc.txt", NULL, &node) == 0);
    KTEST_ASSERT(node->size == sizeof(msg));
    vfs_mapping_invalidate(node);

    vfs_file_t *r = NULL;
    KTEST_ASSERT(vfs_open_file("/ktest_pc.txt", VFS_O_RDONLY, NULL, &r) == 0);
    static char back[64];
    n = vfs_file_read(r, back, sizeof(back));
    vfs_file_put(r);
    KTEST_ASSERT(n == (int64_t)sizeof(msg));
    KTEST_ASSERT(memcmp(back, msg, sizeof(msg)) == 0);

    vfs_node_put(node);
    KTEST_ASSERT(vfs_unlink("/ktest_pc.txt", NULL) == 0);
}

void test_cache_run(void)
{
    ktest_suite("cache");

    if (vfs_file_size("/hello.txt", NULL) == UINT64_MAX) {
        serial_write("cache: no filesystem mounted, skipping tests\n");
        return;
    }

    test_inode_cache_identity();
    test_inode_cache_delete();
    test_page_cache_hits();
    test_page_cache_coherence();
}
