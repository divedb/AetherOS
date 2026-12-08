#include <aether/ktest/suites.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "drivers/tty/serial/serial.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include <aether/cred.h>
#include <aether/ktest/ktest.h>

/// \brief Guards the name cache (docs/fs.md, storage phase 2) and the resolution it
/// hangs off.  A resolved path is remembered as (directory, name) -> node, or
/// as a miss, and every operation that changes a name has to keep that true;
/// a cache that answers from memory must never skip a permission check; and
/// a name is resolved once, not once per step of the operation.
///
/// \param before Before.
/// \return Result of type uint64_t.

static uint64_t lookups_since(uint64_t before)
{
    uint32_t entries, nodes;
    uint64_t lookups, hits;
    vfs_dcache_stats(&entries, &lookups, &hits, &nodes);
    return lookups - before;
}

static uint32_t cached_nodes(void)
{
    uint32_t entries, nodes;
    uint64_t lookups, hits;
    vfs_dcache_stats(&entries, &lookups, &hits, &nodes);
    return nodes;
}

static uint32_t cached_entries(void)
{
    uint32_t entries, nodes;
    uint64_t lookups, hits;
    vfs_dcache_stats(&entries, &lookups, &hits, &nodes);
    return entries;
}

void test_dcache_run(void)
{
    ktest_suite("dcache");

    if (vfs_file_size("/hello.txt", NULL) == UINT64_MAX) {
        serial_write("dcache: no filesystem mounted, skipping tests\n");
        return;
    }

    uint32_t entries, nodes;
    uint64_t hits, l0;
    vfs_node_t *a = NULL, *b = NULL;
    vfs_stat_t st;
    cred_t user;
    cred_init(&user, 1000, 1000);

    /// \brief a resolved path is not resolved again
    KTEST_ASSERT(vfs_lookup("/bin", NULL, &a) == 0);
    vfs_node_put(a);
    vfs_dcache_stats(&entries, &l0, &hits, &nodes);
    KTEST_ASSERT(vfs_lookup("/bin", NULL, &a) == 0);
    KTEST_ASSERT(lookups_since(l0) == 0);            ///< \brief answered from memory
    vfs_node_put(a);

    /// \brief ...as the same node, so an inode still has one set of attributes.
    KTEST_ASSERT(vfs_lookup("/bin", NULL, &a) == 0);
    KTEST_ASSERT(vfs_lookup("/bin", NULL, &b) == 0);
    KTEST_ASSERT(a == b);
    vfs_node_put(a);
    vfs_node_put(b);

    /// \brief Deeper paths are remembered a component at a time.
    KTEST_ASSERT(vfs_stat("/etc/passwd", &st, NULL) == 0);
    vfs_dcache_stats(&entries, &l0, &hits, &nodes);
    KTEST_ASSERT(vfs_stat("/etc/passwd", &st, NULL) == 0);
    KTEST_ASSERT(lookups_since(l0) == 0);

    /// \brief a miss is remembered too
    /// Before, every lookup of a name that did not exist scanned its whole
    /// directory.
    KTEST_ASSERT(vfs_lookup("/ktest_dc_missing", NULL, &a) == -VFS_ENOENT);
    vfs_dcache_stats(&entries, &l0, &hits, &nodes);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_missing", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_missing", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(lookups_since(l0) == 0);

    /// \brief the cache follows the namespace
    /// \brief A remembered miss, created over.  (The walk would refuse a dead node
    /// even if this cache were never told, so what the hooks are judged on is
    /// the reference each entry holds: a node that is still cached afterwards
    /// is one an entry never let go of.)
    uint32_t n_flip = cached_nodes();
    KTEST_ASSERT(vfs_lookup("/ktest_dc_flip", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(vfs_create("/ktest_dc_flip", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_flip", NULL, &a) == 0);
    KTEST_ASSERT(a != NULL && (a->mode & VFS_S_IFMT) == VFS_S_IFREG && !a->dead);
    vfs_node_put(a);

    /// \brief ...and removed again: the name is a miss once more, and the node is
    /// gone from the inode cache.
    KTEST_ASSERT(vfs_unlink("/ktest_dc_flip", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_flip", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(cached_nodes() == n_flip);

    /// \brief Created over a second time: a fresh node, not the deleted one.
    KTEST_ASSERT(vfs_create("/ktest_dc_flip", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_flip", NULL, &a) == 0);
    KTEST_ASSERT(a != NULL && (a->mode & VFS_S_IFMT) == VFS_S_IFREG && !a->dead);
    vfs_node_put(a);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_flip", NULL) == 0);

    /// \brief mkdir and rmdir.
    uint32_t n0 = cached_nodes();
    KTEST_ASSERT(vfs_lookup("/ktest_dc_dir", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(vfs_mkdir("/ktest_dc_dir", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_dir", NULL, &a) == 0);
    KTEST_ASSERT(a != NULL && (a->mode & VFS_S_IFMT) == VFS_S_IFDIR);
    vfs_node_put(a);

    /// \brief Names inside it are remembered against the directory itself.
    KTEST_ASSERT(vfs_lookup("/ktest_dc_dir/inner", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(vfs_create("/ktest_dc_dir/inner", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_dir/inner", NULL, &a) == 0);
    vfs_node_put(a);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_dir/inner", NULL) == 0);

    /// \brief Removing the directory drops every name cached under it.  They hold a
    /// reference on it: left alone, its node would outlive the directory.
    KTEST_ASSERT(vfs_rmdir("/ktest_dc_dir", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_dir", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(cached_nodes() == n0);

    /// \brief Recreated, it is a new directory with nothing of the old one in it.
    KTEST_ASSERT(vfs_mkdir("/ktest_dc_dir", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_dir/inner", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(vfs_rmdir("/ktest_dc_dir", NULL) == 0);

    /// \brief rename: the old name is gone, and the new one is the node.
    KTEST_ASSERT(vfs_create("/ktest_dc_a", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_a", NULL, &a) == 0);
    KTEST_ASSERT(a != NULL);
    uint32_t ino_a = a->ino;
    vfs_node_put(a);
    KTEST_ASSERT(vfs_rename("/ktest_dc_a", "/ktest_dc_b", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_a", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_b", NULL, &a) == 0);
    KTEST_ASSERT(a != NULL && a->ino == ino_a && !a->dead);
    vfs_node_put(a);

    /// \brief Over an existing file: the name now means the file that was moved,
    /// not the one it replaced.
    uint32_t n_c = cached_nodes();
    KTEST_ASSERT(vfs_create("/ktest_dc_c", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_c", NULL, &a) == 0);
    KTEST_ASSERT(a != NULL && a->ino != ino_a);
    vfs_node_put(a);
    KTEST_ASSERT(vfs_rename("/ktest_dc_b", "/ktest_dc_c", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_c", NULL, &a) == 0);
    KTEST_ASSERT(a != NULL && a->ino == ino_a && !a->dead);
    vfs_node_put(a);
    KTEST_ASSERT(cached_nodes() == n_c);              ///< \brief the replaced file's node let go of
    KTEST_ASSERT(vfs_lookup("/ktest_dc_b", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_c", NULL) == 0);

    /// \brief A renamed directory keeps its names: they are keyed by the directory,
    /// not by where it sits in the tree.
    KTEST_ASSERT(vfs_mkdir("/ktest_dc_rd", NULL) == 0);
    KTEST_ASSERT(vfs_create("/ktest_dc_rd/f", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_rd/f", NULL, &a) == 0);
    KTEST_ASSERT(a != NULL);
    uint32_t ino_f = a->ino;
    vfs_node_put(a);
    KTEST_ASSERT(vfs_rename("/ktest_dc_rd", "/ktest_dc_re", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_rd/f", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_re", NULL, &a) == 0);   ///< \brief its new name: resolved once
    vfs_node_put(a);
    vfs_dcache_stats(&entries, &l0, &hits, &nodes);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_re/f", NULL, &a) == 0);
    KTEST_ASSERT(lookups_since(l0) == 0);            ///< \brief still a remembered name
    KTEST_ASSERT(a != NULL && a->ino == ino_f);
    vfs_node_put(a);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_rd", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_re/f", NULL) == 0);
    KTEST_ASSERT(vfs_rmdir("/ktest_dc_re", NULL) == 0);

    /// \brief the search check comes before the cache
    /// A directory the caller may not search must not answer from memory,
    /// whether the name is a remembered hit or a remembered miss.
    KTEST_ASSERT(vfs_mkdir("/ktest_dc_perm", NULL) == 0);
    KTEST_ASSERT(vfs_create("/ktest_dc_perm/inside", NULL) == 0);
    KTEST_ASSERT(vfs_chmod("/ktest_dc_perm", 0600, NULL) == 0);   ///< \brief no search for others
    KTEST_ASSERT(vfs_lookup("/ktest_dc_perm/none", NULL, &a) == -VFS_ENOENT);   ///< \brief a remembered miss
    KTEST_ASSERT(vfs_lookup("/ktest_dc_perm/inside", NULL, &a) == 0);          ///< \brief and a hit
    vfs_node_put(a);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_perm/none", &user, &a) == -VFS_EACCES);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_perm/none", &user, &a) == -VFS_EACCES);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_perm/inside", &user, &a) == -VFS_EACCES);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_perm/inside", &user, &a) == -VFS_EACCES);
    /// \brief Creating under it is refused for the same caller, and creates nothing.
    KTEST_ASSERT(vfs_create("/ktest_dc_perm/new", &user) < 0);
    KTEST_ASSERT(vfs_chmod("/ktest_dc_perm", 0755, NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_perm/new", NULL, &a) == -VFS_ENOENT);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_perm/inside", NULL) == 0);
    KTEST_ASSERT(vfs_rmdir("/ktest_dc_perm", NULL) == 0);

    /// \brief creating resolves the path once
    /// open(O_CREAT) used to walk the path twice: once to find the name
    /// missing, and once more to find its directory again.
    KTEST_ASSERT(vfs_mkdir("/ktest_dc_oc", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_oc", NULL, &a) == 0);
    vfs_node_put(a);                                 ///< \brief a remembered name
    vfs_dcache_stats(&entries, &l0, &hits, &nodes);
    vfs_file_t *f = (vfs_file_t *)1;
    KTEST_ASSERT(vfs_open_file("/ktest_dc_oc/new", VFS_O_CREAT | VFS_O_RDWR,
                               NULL, &f) == 0);
    KTEST_ASSERT(lookups_since(l0) == 1);            ///< \brief the name itself; three before
    KTEST_ASSERT(vfs_file_write(f, "x", 1) == 1);
    vfs_file_put(f);
    /// \brief ...and the name it created is remembered.
    vfs_dcache_stats(&entries, &l0, &hits, &nodes);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_oc/new", NULL, &a) == 0);
    KTEST_ASSERT(lookups_since(l0) == 0);
    vfs_node_put(a);
    KTEST_ASSERT(vfs_stat("/ktest_dc_oc/new", &st, NULL) == 0);
    KTEST_ASSERT(st.size == 1);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_oc/new", NULL) == 0);
    KTEST_ASSERT(vfs_rmdir("/ktest_dc_oc", NULL) == 0);

    /// \brief a deleted file that is still open
    /// Its inode number is the lowest free one, so the next file created
    /// takes it.  The old file's node cannot be evicted while the descriptor
    /// holds it, and the inode cache used to hand that node out again: the
    /// new file was the old one, with its size and its cached pages.
    vfs_file_t *old = NULL, *fresh = NULL;
    KTEST_ASSERT(vfs_open_file("/ktest_dc_reuse", VFS_O_CREAT | VFS_O_RDWR,
                               NULL, &old) == 0);
    KTEST_ASSERT(vfs_file_write(old, "AAAA", 4) == 4);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_reuse", NULL) == 0);
    KTEST_ASSERT(vfs_open_file("/ktest_dc_reuse", VFS_O_CREAT | VFS_O_RDWR,
                               NULL, &fresh) == 0);
    KTEST_ASSERT(fresh->node != old->node);        ///< \brief the inode number is reused; the node is not
    KTEST_ASSERT(fresh->node->ino == old->node->ino);   ///< \brief ...so this is the case described
    KTEST_ASSERT(!fresh->node->dead);
    KTEST_ASSERT(vfs_file_write(fresh, "b", 1) == 1);
    KTEST_ASSERT(vfs_stat("/ktest_dc_reuse", &st, NULL) == 0);
    KTEST_ASSERT(st.size == 1);                    ///< \brief not the old file's size
    static char back[8];
    memset(back, 0, sizeof(back));
    KTEST_ASSERT(vfs_file_seek(fresh, 0, VFS_SEEK_SET) == 0);
    KTEST_ASSERT(vfs_file_read(fresh, back, sizeof(back)) == 1);
    KTEST_ASSERT(back[0] == 'b');
    vfs_file_put(fresh);
    vfs_file_put(old);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_reuse", NULL) == 0);

    /// \brief the cache is bounded, and a dropped entry is only forgotten
    KTEST_ASSERT(vfs_create("/ktest_dc_keep", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_keep", NULL, &a) == 0);
    KTEST_ASSERT(a != NULL);
    vfs_node_t *kept = a;                            ///< \brief the inode cache keeps the node
    uint32_t ino_kept = a->ino;
    vfs_node_put(a);
    /// \brief More misses than the cache holds entries, each a name of its own.
    static char miss[32];
    for (uint32_t i = 0; i < VFS_DENT_MAX + 16u; i++) {
        memcpy(miss, "/ktest_dc_miss_", 15);
        miss[15] = (char)('0' + (i / 100) % 10);
        miss[16] = (char)('0' + (i / 10) % 10);
        miss[17] = (char)('0' + i % 10);
        miss[18] = '\0';
        KTEST_ASSERT(vfs_lookup(miss, NULL, &a) == -VFS_ENOENT);
    }
    KTEST_ASSERT(cached_entries() == VFS_DENT_MAX);
    /// \brief The kept name was among those dropped.  It resolves again, to the same
    /// node, so nothing was lost but the memory of it.
    KTEST_ASSERT(vfs_lookup("/ktest_dc_keep", NULL, &a) == 0);
    KTEST_ASSERT(a == kept && a->ino == ino_kept);
    vfs_node_put(a);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_keep", NULL) == 0);

    /// \brief a trailing separator means a directory
    /// "file/" and "file/." used to be other spellings of "file": unlink
    /// deleted it, and a lookup resolved it.  POSIX makes them ENOTDIR.
    KTEST_ASSERT(vfs_create("/ktest_dc_slash", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_slash/", NULL, &a) == -VFS_ENOTDIR);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_slash/.", NULL, &a) == -VFS_ENOTDIR);
    KTEST_ASSERT(vfs_stat("/ktest_dc_slash/", &st, NULL) == -VFS_ENOTDIR);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_slash/", NULL) == -VFS_ENOTDIR);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_slash/.", NULL) == -VFS_ENOTDIR);
    KTEST_ASSERT(vfs_rename("/ktest_dc_slash/", "/ktest_dc_moved", NULL) == -VFS_ENOTDIR);
    KTEST_ASSERT(vfs_rename("/ktest_dc_slash", "/ktest_dc_moved/", NULL) == -VFS_ENOTDIR);
    /// \brief After all of that the file is still there.
    KTEST_ASSERT(vfs_lookup("/ktest_dc_slash", NULL, &a) == 0);
    vfs_node_put(a);
    /// \brief Nothing can be created under a file, separator or not.
    KTEST_ASSERT(vfs_create("/ktest_dc_slash/x", NULL) == -VFS_ENOTDIR);
    KTEST_ASSERT(vfs_create("/ktest_dc_slash/", NULL) == -VFS_EISDIR);
    KTEST_ASSERT(vfs_unlink("/ktest_dc_slash", NULL) == 0);

    /// \brief A directory keeps its separators.
    KTEST_ASSERT(vfs_mkdir("/ktest_dc_dirslash/", NULL) == 0);
    KTEST_ASSERT(vfs_lookup("/ktest_dc_dirslash/", NULL, &a) == 0);
    KTEST_ASSERT(a != NULL && (a->mode & VFS_S_IFMT) == VFS_S_IFDIR);
    vfs_node_put(a);
    KTEST_ASSERT(vfs_rename("/ktest_dc_dirslash/", "/ktest_dc_dirslash2/", NULL) == 0);
    KTEST_ASSERT(vfs_rmdir("/ktest_dc_dirslash2/", NULL) == 0);

    /// \brief too long is refused, not cut
    /// A path too long to resolve used to be cut to fit, and a component's
    /// length wrapped at 256, so a 257-character name was searched for under
    /// its first character.
    static char name[300];
    memset(name, 'n', sizeof(name));
    memcpy(name, "/ktest_dc_long_", 15);
    name[15 + 241] = '\0';                          ///< \brief a 255-character name: allowed
    KTEST_ASSERT(vfs_lookup(name, NULL, &a) == -VFS_ENOENT);   ///< \brief resolved; nothing of the sort exists
    name[15 + 241] = 'n';
    name[15 + 242] = '\0';                          ///< \brief 256 characters
    KTEST_ASSERT(vfs_lookup(name, NULL, &a) == -VFS_ENAMETOOLONG);
    KTEST_ASSERT(vfs_create(name, NULL) == -VFS_ENAMETOOLONG);
    KTEST_ASSERT(vfs_unlink(name, NULL) == -VFS_ENAMETOOLONG);

    /// \brief As a component in the middle, and as a path past the buffer.
    static char deep[600], huge[700];
    memcpy(deep, "/ktest_dc_deep_", 15);
    memset(deep + 15, 'd', 300);
    deep[315] = '/';
    deep[316] = 'x';
    deep[317] = '\0';
    KTEST_ASSERT(vfs_lookup(deep, NULL, &a) == -VFS_ENAMETOOLONG);
    KTEST_ASSERT(vfs_mkdir(deep, NULL) == -VFS_ENAMETOOLONG);
    KTEST_ASSERT(vfs_create("/ktest_dc_huge", NULL) == 0);
    huge[0] = '/';
    memcpy(huge + 1, "/ktest_dc_huge/", 15);
    memset(huge + 16, 'h', 680);
    huge[696] = '\0';
    KTEST_ASSERT(vfs_unlink(huge, NULL) == -VFS_ENAMETOOLONG);
    KTEST_ASSERT(vfs_file_size("/ktest_dc_huge", NULL) != UINT64_MAX);  ///< \brief not cut to the file
    KTEST_ASSERT(vfs_unlink("/ktest_dc_huge", NULL) == 0);
}
