#include "fs/vfs.h"

#include <stddef.h>
#include <stdint.h>

#include "block/blkdev.h"
#include "block/gpt.h"
#include "drivers/tty/serial.h"
#include "drivers/ata/ahci.h"
#include "drivers/nvme/nvme.h"
#include "drivers/usb/storage/usb_msc.h"
#include "fs/pagecache/pagecache.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "task/task.h"
#include "sched/sched.h"
#include "core/mutex.h"
#include "core/spinlock.h"

/// \brief block-device plumbing (unchanged by the vnode refactor)

typedef struct {
    uint8_t port;
} ahci_blkdev_priv_t;

static bool ahci_blkdev_read(blkdev_t *self, uint64_t lba, uint32_t count, void *buf)
{
    self->stat_reads += count;
    ahci_blkdev_priv_t *priv = (ahci_blkdev_priv_t *)self->priv;
    uint8_t *p = (uint8_t *)buf;
    while (count > 0) {
        uint16_t batch = (count > 8) ? 8 : (uint16_t)count;
        if (!ahci_read_sectors(priv->port, lba, batch, p)) return false;
        p     += (uint64_t)batch * 512;
        lba   += batch;
        count -= batch;
    }
    return true;
}

static bool ahci_blkdev_write(blkdev_t *self, uint64_t lba, uint32_t count, const void *buf)
{
    self->stat_writes += count;
    ahci_blkdev_priv_t *priv = (ahci_blkdev_priv_t *)self->priv;
    const uint8_t *p = (const uint8_t *)buf;
    while (count > 0) {
        uint16_t batch = (count > 8) ? 8 : (uint16_t)count;
        if (!ahci_write_sectors(priv->port, lba, batch, p)) return false;
        p     += (uint64_t)batch * 512;
        lba   += batch;
        count -= batch;
    }
    return true;
}

static bool nvme_blkdev_read(blkdev_t *self, uint64_t lba, uint32_t count, void *buf)
{
    self->stat_reads += count;
    (void)self;
    uint8_t *p = (uint8_t *)buf;
    while (count > 0) {
        uint16_t batch = (count > 8) ? 8 : (uint16_t)count;
        if (!nvme_read_sectors(lba, batch, p)) return false;
        p     += (uint64_t)batch * 512;
        lba   += batch;
        count -= batch;
    }
    return true;
}

static bool nvme_blkdev_write(blkdev_t *self, uint64_t lba, uint32_t count, const void *buf)
{
    self->stat_writes += count;
    const uint8_t *p = (const uint8_t *)buf;
    while (count > 0) {
        uint16_t batch = (count > 8) ? 8 : (uint16_t)count;
        if (!nvme_write_sectors(lba, batch, p)) return false;
        p     += (uint64_t)batch * 512;
        lba   += batch;
        count -= batch;
    }
    return true;
}

static bool usb_blkdev_read(blkdev_t *self, uint64_t lba, uint32_t count, void *buf)
{
    self->stat_reads += count;
    (void)self;
    uint8_t *p = (uint8_t *)buf;
    while (count > 0) {
        uint16_t batch = (count > 8) ? 8 : (uint16_t)count;
        if (!usb_msc_read_sectors(lba, batch, p)) return false;
        p     += (uint64_t)batch * 512;
        lba   += batch;
        count -= batch;
    }
    return true;
}

static bool usb_blkdev_write(blkdev_t *self, uint64_t lba, uint32_t count, const void *buf)
{
    self->stat_writes += count;
    const uint8_t *p = (const uint8_t *)buf;
    while (count > 0) {
        uint16_t batch = (count > 8) ? 8 : (uint16_t)count;
        if (!usb_msc_write_sectors(lba, batch, p)) return false;
        p     += (uint64_t)batch * 512;
        lba   += batch;
        count -= batch;
    }
    return true;
}

/// \brief mount state

static vfs_node_t *s_root;       ///< \brief root node of the mounted filesystem

/// \brief Registered filesystem drivers, probed in registration order.  ext2
/// registers from its own translation unit; the core never names it.
static vfs_fs_type_t *s_fs_types;

/// \brief Persistent block-device objects (ext2 keeps a pointer into the chosen one, so
/// these must outlive vfs_init). Index: 0=AHCI, 1=NVMe, 2=USB.
static blkdev_t        s_blkdevs[3];
static ahci_blkdev_priv_t s_blkpriv;

/// \brief One global FS lock. ext2's metadata cache is edited in place and has no
/// locking of its own, so all inode operations must serialize — user threads
/// can run concurrently on multiple CPUs. The cleanup-attribute guard
/// releases on every return path.
/// A mutex, not a spinlock: every operation here polls a block device for
/// milliseconds (reads reach AHCI, NVMe or USB), and a spinlock made every
/// other CPU burn that entire time in a pause loop. Worse, the holder is
/// preemptible, so a spinner could be waiting on a thread that is not even
/// running. Blocking hands the CPU to something useful instead.
/// Safe to block here: no VFS entry point is reached from an interrupt handler,
/// and no caller holds a spinlock or has interrupts disabled across a VFS call
/// (process_close_all_fds runs before sys_exit disables them).
/// Stream file descriptions (pipes, sockets, console) never take this lock —
/// only inode-backed paths and the walk do.
static mutex_t vfs_lock = MUTEX_INIT;

static inline void vfs_unlock_cleanup(int *held)
{
    (void)held;
    mutex_unlock(&vfs_lock);
}

#define VFS_LOCK()                                                       \
    mutex_lock(&vfs_lock);                                               \
    int __vfs_guard __attribute__((cleanup(vfs_unlock_cleanup))) = 1;    \
    (void)__vfs_guard

/// \brief Expose the global FS lock for paths that live outside vfs.c but
/// must serialize page-cache access the same way every VFS operation does
/// — the mmap fault path (mm_fault) and msync.  Those callers run in
/// thread context with no spinlock held and interrupts re-enabled around
/// the critical section, preserving the lock's documented discipline.
void vfs_fs_lock(void)  { mutex_lock(&vfs_lock); }
void vfs_fs_unlock(void) { mutex_unlock(&vfs_lock); }

/// \brief Guards file/node refcounts so descriptors can be shared across CPUs
/// (spawn inheritance, fd_get in syscalls) without holding vfs_lock.  Order:
/// vfs_lock -> refs_lock is the only nesting; nothing takes them in reverse.
static spinlock_t refs_lock = SPINLOCK_INIT;

/// \brief Guards the per-superblock inode-cache chains.  iget nests this inside a
/// reference take (cache -> refs); the put side drops its reference first and
/// re-verifies under the cache lock before evicting, so the two orders never
/// nest against each other.  Needed because the final put of an open file
/// (fd close) runs without the VFS mutex, where it may evict a dead node.
static spinlock_t cache_lock = SPINLOCK_INIT;

/// \brief Does `dir` contain `a/b`?  Two-component lookup through the node ops, so
/// the root probe works for any filesystem.
///
/// \param dir Directory to operate on.
/// \param a A.
/// \param b B.
/// \return Result of type bool.
static bool dir_has_child(vfs_node_t *dir, const char *a, const char *b)
{
    vfs_node_t *mid = NULL, *leaf = NULL;
    size_t alen = strlen(a), blen = strlen(b);
    if (dir->ops->lookup(dir, a, (uint8_t)alen, &mid) != 0) return false;
    bool ok = (mid->ops->lookup(mid, b, (uint8_t)blen, &leaf) == 0);
    if (ok) vfs_node_put(leaf);
    vfs_node_put(mid);
    return ok;
}

/// \brief A mount is "our" root only if it carries the OS layout — otherwise we
/// could latch onto an unrelated ext2/ext4 disk (ext4 shares the 0xEF53
/// magic) and, since this kernel writes, corrupt it.  Require /bin/login or
/// /etc/passwd, resolved through the candidate's own node ops.  The probe
/// populates the candidate's inode cache; teardown happens in kill.
///
/// \param sb Sb.
/// \return Result of type bool.
static bool sb_is_our_root(vfs_sb_t *sb)
{
    return dir_has_child(sb->root, "bin", "login") ||
           dir_has_child(sb->root, "etc", "passwd");
}

/// \brief Drop every name-cache entry of a superblock (defined with the cache).
///
/// \param sb Sb.
/// \return No value.
static void dent_flush(vfs_sb_t *sb);

/// \brief Tear a rejected trial mount down: evict every cached node (dropping its
/// pages) and hand the mount back to the driver.
///
/// \param sb Sb.
/// \return No value.
static void kill_trial_mount(vfs_sb_t *sb)
{
    if (!sb || !sb->type || !sb->type->kill_sb) return;
    dent_flush(sb);                        ///< \brief before the nodes: entries hold references
    for (uint32_t i = 0; i < VFS_NODE_BUCKETS; i++) {
        while (sb->node_cache[i]) {
            spinlock_acquire(&cache_lock);
            vfs_node_t *n = sb->node_cache[i];
            if (n) sb->node_cache[i] = n->hnext_cache;
            spinlock_release(&cache_lock);
            if (!n) break;
            vfs_mapping_release(n->mapping);
            n->mapping = NULL;
            if (sb->ops && sb->ops->destroy_node) sb->ops->destroy_node(n);
        }
    }
    sb->type->kill_sb(sb);
}

/// \brief Try every non-ESP GPT partition on `dev` against every registered fs type;
/// adopt the first mount that carries our root layout.  Rejected trial mounts
/// are torn down so they leak nothing.  `label` is only for the log line.
///
/// \param dev Device handle.
/// \param label Label.
/// \return Result of type bool.
static bool try_mount_root(blkdev_t *dev, const char *label)
{
    static const uint8_t esp_type_guid[16] = {
        0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
        0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b,
    };
    gpt_partition_t parts[4];
    int np = gpt_read(dev, parts, 4);
    for (int i = 0; i < np; ++i) {
        if (memcmp(parts[i].type_guid, esp_type_guid, 16) == 0) continue;
        for (vfs_fs_type_t *t = s_fs_types; t; t = t->next) {
            if (!t->mount) continue;
            vfs_sb_t *sb = t->mount(dev, parts[i].first_lba);
            if (!sb) continue;                     ///< \brief not this filesystem
            if (sb_is_our_root(sb)) {
                s_root = sb->root;
                serial_write("vfs: mounted ");
                serial_write(t->name);
                serial_write(" root on ");
                serial_write(label);
                serial_write(" partition ");
                serial_write_dec((uint64_t)i);
                serial_write("\n");
                return true;
            }
            kill_trial_mount(sb);                  ///< \brief not our root — discard
        }
    }
    return false;
}

void vfs_register_fs(vfs_fs_type_t *type)
{
    if (!type) return;
    type->next = s_fs_types;
    s_fs_types = type;
}

bool vfs_init(void)
{
    /// \brief Assemble the available block devices, then scan each for our root. USB is
    /// tried first so a machine that also has an internal disk still boots from
    /// the USB stick it was launched from.
    int order = 0;
    struct { blkdev_t *dev; const char *label; } cands[3];

    if (usb_msc_first() >= 0) {
        blkdev_t *d = &s_blkdevs[2];
        d->sector_size = 512; d->sector_count = 0;
        d->read = usb_blkdev_read; d->write = usb_blkdev_write; d->priv = NULL;
        cands[order].dev = d; cands[order].label = "usb"; order++;
    }
    int disk = ahci_first_disk();
    if (disk >= 0) {
        s_blkpriv.port = (uint8_t)disk;
        blkdev_t *d = &s_blkdevs[0];
        d->sector_size = 512; d->sector_count = 0;
        d->read = ahci_blkdev_read; d->write = ahci_blkdev_write; d->priv = &s_blkpriv;
        cands[order].dev = d; cands[order].label = "ahci"; order++;
    }
    if (nvme_first_ns() >= 0) {
        blkdev_t *d = &s_blkdevs[1];
        d->sector_size = 512; d->sector_count = 0;
        d->read = nvme_blkdev_read; d->write = nvme_blkdev_write; d->priv = NULL;
        cands[order].dev = d; cands[order].label = "nvme"; order++;
    }

    if (order == 0) { serial_write("vfs: no disk\n"); return false; }

    for (int i = 0; i < order; ++i)
        if (try_mount_root(cands[i].dev, cands[i].label))
            return true;

    serial_write("vfs: no ext2 root found\n");
    return false;
}

/// \brief credentials
///
/// \return Result of type const cred_t *.

const cred_t *vfs_cred_current(void)
{
    struct task_struct *p = task_current_process();
    return p ? &p->cred : NULL;
}

/// \brief path normalization
/// The kernel's own cwd, used when no process context is available.
static char s_kernel_cwd[256] = "/";

/// \brief Turn a possibly-relative path into a normalized absolute one in `out`:
/// relative paths are taken against the current process cwd (or the kernel
/// cwd), "." and ".." are collapsed, and redundant separators go.  ".." at
/// the root stays at the root.  `as_dir` says whether the path ended in a
/// separator or in "/.", which means that what it names has to be a
/// directory.  Returns 0, or -VFS_ENAMETOOLONG when the path is too long to
/// resolve: it used to be cut to fit instead, quietly.  The normalized form
/// is never longer than the input, so once the input fits, this fits.
///
/// \param path Filesystem path.
/// \param out Output storage for the result.
/// \param outsz Outsz.
/// \param as_dir As dir.
/// \return 0, or -VFS_ENAMETOOLONG when the path is too long to resolve: it used to be cut to fit instead, quietly.
static int vfs_resolve(const char *path, char *out, uint32_t outsz, bool *as_dir)
{
    char tmp[VFS_PATH_MAX];
    const char *src = path ? path : "";

    if (src[0] == '/') {
        if (strlen(src) >= sizeof(tmp)) return -VFS_ENAMETOOLONG;
        strncpy(tmp, src, sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = '\0';
    } else {
        struct task_struct *proc = task_current_process();
        const char *cwd = proc ? proc->cwd : s_kernel_cwd;
        if (strlen(cwd) + 1 + strlen(src) >= sizeof(tmp)) return -VFS_ENAMETOOLONG;
        strncpy(tmp, cwd, sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = '\0';
        uint32_t n = strlen(tmp);
        if ((n == 0 || tmp[n - 1] != '/') && n < sizeof(tmp) - 1) {
            tmp[n] = '/'; tmp[n + 1] = '\0';
        }
        if (src[0]) strncat(tmp, src, sizeof(tmp) - 1 - strlen(tmp));
    }

    /// \brief Normalize components into out.
    char *o = out;
    *o = '\0';
    const char *p = tmp;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        uint32_t len = (uint32_t)(p - start);
        if (len == 1 && start[0] == '.') {
            continue;
        } else if (len == 2 && start[0] == '.' && start[1] == '.') {
            /// \brief Pop the last component from out.
            char *last = out;
            for (char *r = out; r < o; r++)
                if (*r == '/') last = r;
            o = last;
            *o = '\0';
        } else {
            if ((uint32_t)(o - out) + len + 1U >= outsz) return -VFS_ENAMETOOLONG;
            *o++ = '/';
            for (uint32_t i = 0; i < len; i++) *o++ = start[i];
            *o = '\0';
        }
    }
    if (out[0] == '\0') { out[0] = '/'; out[1] = '\0'; }

    /// \brief The path had a trailing separator, or what is left once its trailing
    /// separators are gone is "." or ends in "/.".
    if (as_dir) {
        size_t n = strlen(src);
        while (n > 0 && src[n - 1] == '/') n--;
        *as_dir = n != strlen(src) ||                       ///< \brief trailing separators
                  (n == 1 && src[0] == '.') ||             ///< \brief "."
                  (n >= 2 && src[n - 1] == '.' && src[n - 2] == '/');   ///< \brief "/."
    }
    return 0;
}
/// \brief refcounting
///
/// \param n N.
/// \return Result of type vfs_node_t *.

vfs_node_t *vfs_node_get(vfs_node_t *n)
{
    if (!n) return NULL;
    spinlock_acquire(&refs_lock);
    n->ref++;
    spinlock_release(&refs_lock);
    return n;
}

/// \brief Evict a node from its superblock's cache and free it.  cache_lock held.
///
/// \param n N.
/// \return No value.
static void node_evict_locked(vfs_node_t *n)
{
    vfs_sb_t *sb = n->sb;
    vfs_node_t **pp = &sb->node_cache[n->ino % VFS_NODE_BUCKETS];
    while (*pp && *pp != n) pp = &(*pp)->hnext_cache;
    if (*pp) *pp = n->hnext_cache;
    if (sb->node_count > 0) sb->node_count--;
    vfs_mapping_release(n->mapping);
    n->mapping = NULL;
    if (sb->ops && sb->ops->destroy_node) sb->ops->destroy_node(n);
}

void vfs_node_put(vfs_node_t *n)
{
    if (!n) return;
    spinlock_acquire(&refs_lock);
    bool last = (--n->ref == 0);
    spinlock_release(&refs_lock);
    if (!last) return;
    /// \brief A node whose references are gone stays cached — until its inode was
    /// deleted, in which case this put performs the deferred eviction.  This
    /// runs without the VFS mutex (fd close), so re-verify under the cache
    /// lock: a concurrent iget may have re-acquired the node in between.
    spinlock_acquire(&cache_lock);
    if (n->ref == 0 && n->dead) node_evict_locked(n);
    spinlock_release(&cache_lock);
}

vfs_node_t *vfs_node_iget(vfs_sb_t *sb, uint32_t ino)
{
    if (!sb || !sb->ops || !sb->ops->alloc_node) return NULL;
    /// \brief A dead node is skipped wherever the cache is searched by number: it is
    /// a deleted inode that some descriptor still holds, and its number may
    /// already belong to a new file, which needs a node of its own.  It stays
    /// in its chain until that last reference goes, and is evicted then.
    spinlock_acquire(&cache_lock);
    for (vfs_node_t *n = sb->node_cache[ino % VFS_NODE_BUCKETS]; n;
         n = n->hnext_cache) {
        if (n->ino == ino && !n->dead) {
            /// \brief Take the reference while holding the cache lock so the node
            /// cannot be evicted between find and pin.
            spinlock_acquire(&refs_lock);
            n->ref++;
            spinlock_release(&refs_lock);
            spinlock_release(&cache_lock);
            return n;
        }
    }
    spinlock_release(&cache_lock);

    vfs_node_t *n = sb->ops->alloc_node(sb, ino);
    if (!n) return NULL;
    spinlock_acquire(&cache_lock);
    /// \brief Another CPU may have inserted the same inode meanwhile.
    for (vfs_node_t *c = sb->node_cache[ino % VFS_NODE_BUCKETS]; c;
         c = c->hnext_cache) {
        if (c->ino == ino && !c->dead) {
            spinlock_acquire(&refs_lock);
            c->ref++;
            spinlock_release(&refs_lock);
            spinlock_release(&cache_lock);
            if (sb->ops->destroy_node) sb->ops->destroy_node(n);
            return c;
        }
    }
    n->hnext_cache = sb->node_cache[ino % VFS_NODE_BUCKETS];
    sb->node_cache[ino % VFS_NODE_BUCKETS] = n;
    sb->node_count++;
    spinlock_release(&cache_lock);
    return n;
}

void vfs_node_forget(vfs_sb_t *sb, uint32_t ino)
{
    if (!sb) return;
    spinlock_acquire(&cache_lock);
    /// \brief Only the live node: one that is already dead may share the number.
    for (vfs_node_t *n = sb->node_cache[ino % VFS_NODE_BUCKETS]; n;
         n = n->hnext_cache) {
        if (n->ino == ino && !n->dead) {
            if (n->ref > 0) {
                /// \brief Still held by an open descriptor: retire it at the final
                /// put so the holder's node never disappears underneath it.
                n->dead = true;
            } else {
                node_evict_locked(n);
            }
            spinlock_release(&cache_lock);
            return;
        }
    }
    spinlock_release(&cache_lock);
}

vfs_file_t *vfs_file_get(vfs_file_t *f)
{
    if (!f) return NULL;
    if (f->fflags & VFS_F_IMMORTAL) return f;
    spinlock_acquire(&refs_lock);
    f->ref++;
    spinlock_release(&refs_lock);
    return f;
}

void vfs_file_put(vfs_file_t *f)
{
    if (!f) return;
    if (f->fflags & VFS_F_IMMORTAL) return;
    spinlock_acquire(&refs_lock);
    int last = (--f->ref == 0);
    spinlock_release(&refs_lock);
    if (last) {
        if (f->fops->close) f->fops->close(f);
        kfree(f);
    }
}

vfs_file_t *vfs_file_alloc(const vfs_file_ops_t *fops, void *priv)
{
    vfs_file_t *f = kmalloc(sizeof(*f));
    if (!f) return NULL;
    f->fops   = fops;
    f->node   = NULL;
    f->priv   = priv;
    f->offset = 0;
    f->flags  = 0;
    f->fflags = 0;
    f->ref    = 1;
    return f;
}

/// \brief the name cache
/// A name that has been resolved is remembered: (directory, name) maps to
/// the node it names, or to the fact that it names nothing.  This is the
/// small version of Linux's dcache.  What it buys is what dcache buys -- a
/// path is not searched for in its directory again -- and what makes a miss
/// cheap is the negative entry: before, looking up a name that did not exist
/// scanned the whole directory, every time.
/// Entries are keyed by the parent NODE rather than arranged as a tree, so
/// when a directory is renamed nothing below it has to be found and fixed:
/// its entries are as true as they were.  Each entry holds a reference on
/// its parent and, when positive, on its node.  Dropping an entry only
/// forgets a name; the next lookup resolves it again.  Entries are capped
/// per superblock, and the least recently used are the ones dropped.
/// A negative entry is true only while nothing creates the name behind the
/// cache's back, and a positive one only while nothing removes it, so every
/// operation that changes a name updates the cache here, in the core, once
/// it has succeeded.  Nothing else calls those operations.  Two things keep
/// a missed update from becoming a dangling pointer: the search check on a
/// directory is made before its entries are consulted, and an entry found
/// holding a dead node is dropped, not returned.
/// All of it runs under the VFS mutex, as the walk does.

struct vfs_dent {
    vfs_node_t      *parent;   ///< \brief the directory the name is in; one reference
    vfs_node_t      *node;     ///< \brief what it names, NULL for a negative entry
    uint16_t         name_len;
    char             name[256];
    struct vfs_dent *hnext;    ///< \brief hash chain
    struct vfs_dent *lru_prev, *lru_next;
};
typedef struct vfs_dent vfs_dent_t;

static uint32_t dent_hash(vfs_node_t *parent, const char *name, uint8_t len)
{
    uint32_t h = 2166136261u ^ parent->ino;             ///< \brief FNV-1a
    for (uint8_t i = 0; i < len; i++) {
        h ^= (uint8_t)name[i];
        h *= 16777619u;
    }
    return h % VFS_DENT_BUCKETS;
}

static void dent_lru_unlink(vfs_sb_t *sb, vfs_dent_t *d)
{
    if (d->lru_prev) d->lru_prev->lru_next = d->lru_next;
    else             sb->dent_lru_head = d->lru_next;
    if (d->lru_next) d->lru_next->lru_prev = d->lru_prev;
    else             sb->dent_lru_tail = d->lru_prev;
}

static void dent_lru_push(vfs_sb_t *sb, vfs_dent_t *d)
{
    d->lru_prev = NULL;
    d->lru_next = sb->dent_lru_head;
    if (sb->dent_lru_head) sb->dent_lru_head->lru_prev = d;
    sb->dent_lru_head = d;
    if (!sb->dent_lru_tail) sb->dent_lru_tail = d;
}

/// \brief The entry for `name` in `parent`, or NULL.  One that is found becomes the
/// most recently used.
///
/// \param parent Parent object.
/// \param name Name to look up or assign.
/// \param len Length in bytes.
/// \return Result of type vfs_dent_t *.
static vfs_dent_t *dent_find(vfs_node_t *parent, const char *name, uint8_t len)
{
    vfs_sb_t *sb = parent->sb;
    for (vfs_dent_t *d = sb->dent_cache[dent_hash(parent, name, len)]; d;
         d = d->hnext) {
        if (d->parent == parent && d->name_len == len &&
            memcmp(d->name, name, len) == 0) {
            dent_lru_unlink(sb, d);
            dent_lru_push(sb, d);
            return d;
        }
    }
    return NULL;
}

/// \brief Forget an entry: out of both lists, its references dropped.
///
/// \param d D.
/// \return No value.
static void dent_unlink(vfs_dent_t *d)
{
    vfs_sb_t *sb = d->parent->sb;
    vfs_dent_t **pp =
        &sb->dent_cache[dent_hash(d->parent, d->name, (uint8_t)d->name_len)];
    while (*pp && *pp != d) pp = &(*pp)->hnext;
    if (*pp) *pp = d->hnext;
    dent_lru_unlink(sb, d);
    sb->dent_count--;
    vfs_node_put(d->node);
    vfs_node_put(d->parent);
    kfree(d);
}

/// \brief Remember that `name` in `parent` is `node`, or names nothing when `node`
/// is NULL.  Takes its own references; the caller's are untouched.  Whatever
/// was remembered for the name before is out of date and goes first.  A
/// memory short only leaves the name uncached.
///
/// \param parent Parent object.
/// \param name Name to look up or assign.
/// \param len Length in bytes.
/// \param node Filesystem node.
/// \return No value.
static void dent_add(vfs_node_t *parent, const char *name, uint8_t len,
                     vfs_node_t *node)
{
    vfs_sb_t *sb = parent->sb;
    vfs_dent_t *old = dent_find(parent, name, len);
    if (old) dent_unlink(old);

    vfs_dent_t *d = kmalloc(sizeof(*d));
    if (!d) return;
    d->parent   = vfs_node_get(parent);
    d->node     = node ? vfs_node_get(node) : NULL;
    d->name_len = len;
    memcpy(d->name, name, len);
    d->hnext = sb->dent_cache[dent_hash(parent, name, len)];
    sb->dent_cache[dent_hash(parent, name, len)] = d;
    dent_lru_push(sb, d);
    sb->dent_count++;

    while (sb->dent_count > VFS_DENT_MAX) dent_unlink(sb->dent_lru_tail);
}

/// \brief The node an entry resolved to is gone: remember the name as a miss.
///
/// \param d D.
/// \return No value.
static void dent_make_negative(vfs_dent_t *d)
{
    vfs_node_put(d->node);
    d->node = NULL;
}

/// \brief Nothing is remembered for `name` in `parent` any more.
///
/// \param parent Parent object.
/// \param name Name to look up or assign.
/// \param len Length in bytes.
/// \return No value.
static void dent_forget(vfs_node_t *parent, const char *name, uint8_t len)
{
    vfs_dent_t *d = dent_find(parent, name, len);
    if (d) dent_unlink(d);
}

/// \brief `name` has been removed from `parent`: a positive entry becomes a miss,
/// and no entry needs adding.
///
/// \param parent Parent object.
/// \param name Name to look up or assign.
/// \param len Length in bytes.
/// \return No value.
static void dent_flip_negative(vfs_node_t *parent, const char *name, uint8_t len)
{
    vfs_dent_t *d = dent_find(parent, name, len);
    if (d && d->node) dent_make_negative(d);
}

/// \brief Every name cached under `dir`.  A directory that is going away must have
/// this called while it is still a node: its entries hold references on it.
///
/// \param dir Directory to operate on.
/// \return No value.
static void dent_forget_children(vfs_node_t *dir)
{
    vfs_sb_t *sb = dir->sb;
    for (uint32_t i = 0; i < VFS_DENT_BUCKETS; i++) {
        vfs_dent_t *d = sb->dent_cache[i];
        while (d) {
            vfs_dent_t *next = d->hnext;
            if (d->parent == dir) dent_unlink(d);
            d = next;
        }
    }
}

/// \brief Drop the whole cache, for an unmount: before the nodes go, since entries
/// hold references on them.
///
/// \param sb Sb.
/// \return No value.
static void dent_flush(vfs_sb_t *sb)
{
    for (uint32_t i = 0; i < VFS_DENT_BUCKETS; i++) {
        while (sb->dent_cache[i]) dent_unlink(sb->dent_cache[i]);
    }
}

/// \brief the walk
/// Resolving a path is two steps around one position.  vfs_walk_start walks
/// down to the directory the path's final name lives in and stops there; the
/// walk then holds that directory, the final name, and the caller's
/// credentials; vfs_walk_name resolves the name in it.  An operation that
/// creates a name therefore resolves its path once: the lookup that found the
/// name missing was made in the very directory it will be created in.  It
/// used to walk the whole path a second time to find that directory again.
/// Each directory whose contents are consulted must grant the caller search
/// (x) permission, whatever the target's own mode says, and that check is
/// made before the directory's cached names are looked at -- a remembered
/// name never answers for a caller who may not search the directory.
/// Must be called with vfs_lock held.

/// \brief Where a path's resolution stands.
typedef struct {
    vfs_node_t   *dir;     ///< \brief the directory of the final name; one reference
    char          name[256]; ///< \brief the final name, empty when the path is the root
    bool          as_dir;  ///< \brief the path ended in a separator or "/."
    const cred_t *cred;    ///< \brief who is resolving; NULL is kernel context
} vfs_walk_t;

static inline bool node_is_dir(vfs_node_t *n)
{
    return (n->mode & VFS_S_IFMT) == VFS_S_IFDIR;
}

/// \brief Does `n` permit `access` to `cred`?  NULL cred (kernel) is unrestricted.
///
/// \param n N.
/// \param cred Credentials used for access checks.
/// \param access Access.
/// \return Result of type bool.
static bool node_permits(vfs_node_t *n, const cred_t *cred, uint8_t access)
{
    if (!cred) return true;
    return cred_check(cred, n->uid, n->gid, n->mode, access);
}

/// \brief Resolve `name` (length `len`, at most 255) inside directory `dir`.
/// Success hands back the node with a reference for the caller.
///
/// \param dir Directory to operate on.
/// \param name Name to look up or assign.
/// \param len Length in bytes.
/// \param cred Credentials used for access checks.
/// \param out Output storage for the result.
/// \return Result of type int.
static int walk_component(vfs_node_t *dir, const char *name, uint8_t len,
                          const cred_t *cred, vfs_node_t **out)
{
    if (!node_is_dir(dir)) return -VFS_ENOTDIR;
    /// \brief X
    if (cred && !cred_check(cred, dir->uid, dir->gid, dir->mode, 1u  )) {
        return -VFS_EACCES;
    }

    vfs_dent_t *d = dent_find(dir, name, len);
    if (d) {
        if (d->node == NULL) {                        ///< \brief a remembered miss
            dir->sb->stat_dent_hits++;
            return -VFS_ENOENT;
        }
        if (!d->node->dead) {
            *out = vfs_node_get(d->node);
            dir->sb->stat_dent_hits++;
            return 0;
        }
        /// \brief An update was missed somewhere.  Forget the entry and ask the
        /// filesystem rather than hand out a node that was deleted.
        dent_unlink(d);
    }

    vfs_node_t *next = NULL;
    dir->sb->stat_lookups++;
    int r = dir->ops->lookup(dir, name, len, &next);
    if (r == 0) {
        dent_add(dir, name, len, next);
        *out = next;
    } else if (r == -VFS_ENOENT) {
        dent_add(dir, name, len, NULL);               ///< \brief remember the miss
    }
    return r;
}

/// \brief Walk `path` down to the directory of its final name.  On success the walk
/// holds that directory; release it with vfs_walk_end.
///
/// \param w W.
/// \param path Filesystem path.
/// \param cred Credentials used for access checks.
/// \return Result of type int.
static int vfs_walk_start(vfs_walk_t *w, const char *path, const cred_t *cred)
{
    char abuf[VFS_PATH_MAX];
    bool as_dir = false;
    int r = vfs_resolve(path, abuf, sizeof(abuf), &as_dir);
    if (r) return r;
    if (!s_root) return -VFS_ENOENT;

    w->cred = cred;
    w->as_dir = as_dir;
    w->name[0] = '\0';

    vfs_node_t *cur = vfs_node_get(s_root);
    const char *p = abuf;
    while (*p == '/') p++;
    if (!*p) {                                        ///< \brief the root itself
        w->dir = cur;
        return 0;
    }

    for (;;) {
        const char *start = p;
        while (*p && *p != '/') p++;
        uint32_t len = (uint32_t)(p - start);
        while (*p == '/') p++;                        ///< \brief collapse runs

        if (*p == '\0') {
            /// \brief The final component is looked up in what the walk reached,
            /// which has to be a directory.
            if (!node_is_dir(cur)) {
                vfs_node_put(cur);
                return -VFS_ENOTDIR;
            }
            if (len >= sizeof(w->name)) {
                vfs_node_put(cur);
                return -VFS_ENAMETOOLONG;
            }
            memcpy(w->name, start, len);
            w->name[len] = '\0';
            w->dir = cur;                             ///< \brief reference transfers
            return 0;
        }

        if (len > 255u) {                             ///< \brief not a name anyone can have
            vfs_node_put(cur);
            return -VFS_ENAMETOOLONG;
        }
        vfs_node_t *next = NULL;
        r = walk_component(cur, start, (uint8_t)len, cred, &next);
        vfs_node_put(cur);
        if (r) return r;
        cur = next;
    }
}

/// \brief Resolve the final name of a walk.  The root names itself.  Success hands
/// back the node with a reference for the caller.  A path that ended in a
/// separator or in "/." has to name a directory: "file/" and "file/." are
/// ENOTDIR, not other spellings of "file", as they used to be.
///
/// \param w W.
/// \param out Output storage for the result.
/// \return Result of type int.
static int vfs_walk_name(vfs_walk_t *w, vfs_node_t **out)
{
    if (w->name[0] == '\0') {
        *out = vfs_node_get(w->dir);
        return 0;
    }
    int r = walk_component(w->dir, w->name, (uint8_t)strlen(w->name),
                           w->cred, out);
    if (r == 0 && w->as_dir && !node_is_dir(*out)) {
        vfs_node_put(*out);
        *out = NULL;
        return -VFS_ENOTDIR;
    }
    return r;
}

static void vfs_walk_end(vfs_walk_t *w)
{
    vfs_node_put(w->dir);
    w->dir = NULL;
}

/// \brief Resolve a path all the way to its node: the two steps above.
///
/// \param path Filesystem path.
/// \param cred Credentials used for access checks.
/// \param out Output storage for the result.
/// \return Result of type int.
static int vfs_resolve_node(const char *path, const cred_t *cred,
                            vfs_node_t **out)
{
    vfs_walk_t w;
    int r = vfs_walk_start(&w, path, cred);
    if (r) return r;
    r = vfs_walk_name(&w, out);
    vfs_walk_end(&w);
    return r;
}

/// \brief Walk to where a name is to be created, removed or renamed, and check that
/// `cred` may write and search that directory: the beginning of every change
/// to the namespace.  The root is refused, since nothing can be created in,
/// removed from, or renamed at "/".
///
/// \param w W.
/// \param path Filesystem path.
/// \param cred Credentials used for access checks.
/// \return Result of type int.
static int vfs_walk_for_change(vfs_walk_t *w, const char *path,
                               const cred_t *cred)
{
    int r = vfs_walk_start(w, path, cred);
    if (r) return r;
    if (w->name[0] == '\0') {
        vfs_walk_end(w);
        return -VFS_EINVAL;
    }
    /// \brief W
    /// \brief X
    if (!node_permits(w->dir, cred, 2u   | 1u  )) {
        vfs_walk_end(w);
        return -VFS_EACCES;
    }
    return 0;
}
/// \brief inode-backed file ops
///
/// \param f F.
/// \param buf Data buffer.
/// \param size Size in bytes.
/// \return Result of type int64_t.

static int64_t node_file_read(vfs_file_t *f, void *buf, uint32_t size)
{
    VFS_LOCK();
    int64_t n = f->node->ops->read(f->node, f->offset, buf, size);
    if (n > 0) f->offset += (uint64_t)n;
    return n;
}

static int64_t node_file_write(vfs_file_t *f, const void *buf, uint32_t size)
{
    VFS_LOCK();
    /// \brief APPEND is honored on every write, not frozen at open time, so two
    /// descriptors appending to one file interleave as POSIX intends.
    if (f->flags & VFS_O_APPEND) {
        vfs_stat_t st;
        if (f->node->ops->stat(f->node, &st) == 0) f->offset = st.size;
    }
    int64_t n = f->node->ops->write(f->node, f->offset, buf, size);
    if (n > 0) f->offset += (uint64_t)n;
    return n;
}

static int64_t node_file_seek(vfs_file_t *f, int64_t off, int whence)
{
    VFS_LOCK();
    uint64_t base;
    if (whence == VFS_SEEK_SET)      base = 0;
    else if (whence == VFS_SEEK_CUR) base = f->offset;
    else if (whence == VFS_SEEK_END) {
        vfs_stat_t st;
        if (f->node->ops->stat(f->node, &st) != 0) return -VFS_EIO;
        base = st.size;
    } else {
        return -VFS_EINVAL;
    }
    if (off < 0 && (uint64_t)(-off) > base) return -VFS_EINVAL;
    f->offset = base + (uint64_t)off;
    return (int64_t)f->offset;
}

static void node_file_close(vfs_file_t *f)
{
    vfs_node_put(f->node);
}

static const vfs_file_ops_t node_file_ops = {
    .read  = node_file_read,
    .write = node_file_write,
    .seek  = node_file_seek,
    .close = node_file_close,
};

/// \brief open

/// \brief Create a regular file as the final name of a walk, and tell the name
/// cache.  Success hands back the node with a reference for the caller.
///
/// \param w W.
/// \param uid User ID.
/// \param gid Group ID.
/// \param node Filesystem node.
/// \return Result of type int.
static int create_at(vfs_walk_t *w, uint32_t uid, uint32_t gid,
                     vfs_node_t **node)
{
    uint8_t len = (uint8_t)strlen(w->name);
    int r = w->dir->ops->create(w->dir, w->name, len, uid, gid, node);
    if (r == 0) dent_add(w->dir, w->name, len, *node);
    return r;
}

int vfs_open_file(const char *path, int flags, const cred_t *cred,
                  vfs_file_t **out)
{
    if (!path || !out) return -VFS_EINVAL;

    VFS_LOCK();
    vfs_walk_t w;
    int r = vfs_walk_start(&w, path, cred);
    if (r) return r;

    vfs_node_t *node = NULL;
    r = vfs_walk_name(&w, &node);
    if (r == -VFS_ENOENT && (flags & VFS_O_CREAT)) {
        /// \brief Created through the same resolution: the lookup that just failed
        /// was made in the directory the name belongs in, so the path is not
        /// walked a second time to find it.
        if (w.as_dir) {
            r = -VFS_EISDIR;                 ///< \brief "name/" is not a file to create
        /// \brief W
        /// \brief X
        } else if (!node_permits(w.dir, cred, 2u   | 1u  )) {
            r = -VFS_EACCES;
        } else {
            r = create_at(&w, cred ? cred->euid : 0, cred ? cred->egid : 0,
                          &node);
        }
    }
    vfs_walk_end(&w);
    if (r) return r;

    /// \brief Access check on the final node per the requested mode.
    uint32_t rw = (uint32_t)flags & 3u;
    uint8_t access = (rw == 1u) ? 2u : (rw == 2u) ? 6u : 4u;
    if (!node_permits(node, cred, access)) {
        vfs_node_put(node);
        return -VFS_EACCES;
    }

    if ((flags & VFS_O_TRUNC) &&
        (node->mode & VFS_S_IFMT) == VFS_S_IFREG) {
        node->ops->truncate(node);
    }

    vfs_file_t *f = kmalloc(sizeof(*f));
    if (!f) {
        vfs_node_put(node);
        return -VFS_ENOMEM;
    }
    f->fops   = &node_file_ops;
    f->node   = node;
    f->priv   = NULL;
    f->offset = 0;
    f->flags  = flags;
    f->fflags = 0;
    f->ref    = 1;

    if (flags & VFS_O_APPEND) {
        vfs_stat_t st;
        if (node->ops->stat(node, &st) == 0) f->offset = st.size;
    }

    *out = f;
    return 0;
}

int64_t vfs_file_read(vfs_file_t *f, void *buf, uint32_t size)
{
    if (!f || !f->fops->read) return -VFS_EBADF;
    return f->fops->read(f, buf, size);
}

int64_t vfs_file_write(vfs_file_t *f, const void *buf, uint32_t size)
{
    if (!f || !f->fops->write) return -VFS_EBADF;
    return f->fops->write(f, buf, size);
}

int64_t vfs_file_seek(vfs_file_t *f, int64_t off, int whence)
{
    if (!f) return -VFS_EBADF;
    if (!f->fops->seek) return -VFS_EINVAL;   ///< \brief pipes/sockets don't seek
    return f->fops->seek(f, off, whence);
}

int vfs_file_stat(vfs_file_t *f, vfs_stat_t *out)
{
    if (!f || !f->node || !out) return -VFS_EBADF;
    VFS_LOCK();
    return f->node->ops->stat(f->node, out);
}

int vfs_file_chmod(vfs_file_t *f, uint16_t mode)
{
    if (!f || !f->node) return -VFS_EBADF;
    VFS_LOCK();
    return f->node->ops->chmod(f->node, mode);
}

/// \brief path operations
/// Every change to a name passes through here, and each one tells the name
/// cache what it did once it has succeeded.
///
/// \param path Filesystem path.
/// \param cred Credentials used for access checks.
/// \param out Output storage for the result.
/// \return Result of type int.

int vfs_lookup(const char *path, const cred_t *cred, vfs_node_t **out)
{
    if (!path || !out) return -VFS_EINVAL;
    VFS_LOCK();
    return vfs_resolve_node(path, cred, out);
}

int vfs_create(const char *path, const cred_t *cred)
{
    VFS_LOCK();
    vfs_walk_t w;
    int r = vfs_walk_for_change(&w, path, cred);
    if (r) return r;
    if (w.as_dir) {                         ///< \brief "name/" is not a file to create
        vfs_walk_end(&w);
        return -VFS_EISDIR;
    }
    vfs_node_t *node = NULL;
    r = create_at(&w, cred ? cred->euid : 0, cred ? cred->egid : 0, &node);
    if (r == 0) vfs_node_put(node);
    vfs_walk_end(&w);
    return r;
}

int vfs_mkdir(const char *path, const cred_t *cred)
{
    VFS_LOCK();
    vfs_walk_t w;
    int r = vfs_walk_for_change(&w, path, cred);
    if (r) return r;
    uint8_t len = (uint8_t)strlen(w.name);
    r = w.dir->ops->mkdir(w.dir, w.name, len, cred ? cred->euid : 0,
                          cred ? cred->egid : 0);
    if (r == 0) dent_forget(w.dir, w.name, len);   ///< \brief a remembered miss is out of date
    vfs_walk_end(&w);
    return r;
}

int vfs_unlink(const char *path, const cred_t *cred)
{
    VFS_LOCK();
    vfs_walk_t w;
    int r = vfs_walk_for_change(&w, path, cred);
    if (r) return r;

    /// \brief "name/" and "name/." name a directory, which unlink never removes.
    if (w.as_dir) {
        vfs_node_t *target = NULL;
        r = vfs_walk_name(&w, &target);     ///< \brief ENOTDIR for a file, ENOENT for nothing
        if (r == 0) vfs_node_put(target);   ///< \brief a directory: the filesystem refuses it
        if (r) {
            vfs_walk_end(&w);
            return r;
        }
    }

    uint8_t len = (uint8_t)strlen(w.name);
    r = w.dir->ops->unlink(w.dir, w.name, len);
    if (r == 0) dent_flip_negative(w.dir, w.name, len);
    vfs_walk_end(&w);
    return r;
}

int vfs_rmdir(const char *path, const cred_t *cred)
{
    VFS_LOCK();
    vfs_walk_t w;
    int r = vfs_walk_for_change(&w, path, cred);
    if (r) return r;

    /// \brief The directory is resolved before it goes, so that the names cached
    /// under it can be released afterwards: they hold a reference on it.
    /// Nothing is cached under a directory that is empty enough to remove
    /// except misses, but they would keep its node alive for nothing.
    vfs_node_t *victim = NULL;
    (void)vfs_walk_name(&w, &victim);       ///< \brief a missing one: the filesystem says so

    uint8_t len = (uint8_t)strlen(w.name);
    r = w.dir->ops->rmdir(w.dir, w.name, len);
    if (r == 0) {
        if (victim) dent_forget_children(victim);
        dent_flip_negative(w.dir, w.name, len);
    }
    vfs_node_put(victim);
    vfs_walk_end(&w);
    return r;
}

int vfs_rename(const char *oldpath, const char *newpath, const cred_t *cred)
{
    VFS_LOCK();

    /// \brief A rename removes a name from one directory and adds one to another, so
    /// both containing directories must be writable by the caller.
    vfs_walk_t ow, nw;
    int r = vfs_walk_for_change(&ow, oldpath, cred);
    if (r) return r;
    r = vfs_walk_for_change(&nw, newpath, cred);
    if (r) {
        vfs_walk_end(&ow);
        return r;
    }

    /// \brief A trailing separator says the name is a directory's: the source's,
    /// when the old path has one, and, when the new path has one, a
    /// directory is the only thing that may be moved onto it.
    if (ow.as_dir || nw.as_dir) {
        vfs_node_t *src = NULL;
        r = vfs_walk_name(&ow, &src);       ///< \brief ENOTDIR for a file, ENOENT for nothing
        if (r == 0) {
            bool is_dir = node_is_dir(src);
            vfs_node_put(src);
            if (!is_dir) r = -VFS_ENOTDIR;
        }
        if (r) {
            vfs_walk_end(&ow);
            vfs_walk_end(&nw);
            return r;
        }
    }

    uint8_t olen = (uint8_t)strlen(ow.name), nlen = (uint8_t)strlen(nw.name);
    r = ow.dir->ops->rename(ow.dir, ow.name, olen, nw.dir, nw.name, nlen);
    if (r == 0) {
        /// \brief The old name is gone and the new one means something else now.
        /// Neither is remembered, which needs no care over a rename onto
        /// itself: the next lookup resolves the name again.
        dent_forget(ow.dir, ow.name, olen);
        dent_forget(nw.dir, nw.name, nlen);
    }
    vfs_walk_end(&ow);
    vfs_walk_end(&nw);
    return r;
}

int vfs_chown(const char *path, uint32_t uid, uint32_t gid, const cred_t *cred)
{
    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_resolve_node(path, cred, &node);
    if (r) return r;
    r = node->ops->chown(node, uid, gid);
    vfs_node_put(node);
    return r;
}

int vfs_chmod(const char *path, uint16_t mode, const cred_t *cred)
{
    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_resolve_node(path, cred, &node);
    if (r) return r;
    r = node->ops->chmod(node, mode);
    vfs_node_put(node);
    return r;
}

int vfs_stat(const char *path, vfs_stat_t *out, const cred_t *cred)
{
    if (!out) return -VFS_EINVAL;
    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_resolve_node(path, cred, &node);
    if (r) return r;
    r = node->ops->stat(node, out);
    vfs_node_put(node);
    return r;
}

uint64_t vfs_file_size(const char *path, const cred_t *cred)
{
    vfs_stat_t st;
    if (vfs_stat(path, &st, cred) != 0) return UINT64_MAX;
    return st.size;
}

uint32_t vfs_listdir(const char *path, const cred_t *cred,
                     char *buf, uint32_t bufsz, uint32_t flags)
{
    if (!buf || bufsz == 0) return 0;
    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_resolve_node(path, cred, &node);
    if (r) return 0;
    if ((node->mode & VFS_S_IFMT) != VFS_S_IFDIR) {
        vfs_node_put(node);
        return 0;
    }
    /// \brief Reading a directory listing requires read permission on it.
    /// \brief R
    if (!node_permits(node, cred, 4u  )) {
        vfs_node_put(node);
        return 0;
    }
    uint32_t n = node->ops->listdir(node, buf, bufsz, flags);
    vfs_node_put(node);
    return n;
}
/// \brief working directory
///
/// \param path Filesystem path.
/// \param cred Credentials used for access checks.
/// \return Result of type int.

int vfs_chdir(const char *path, const cred_t *cred)
{
    if (!path) return -VFS_EINVAL;
    char abuf[VFS_PATH_MAX];
    bool as_dir = false;

    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_resolve_node(path, cred, &node);
    if (r) return r;
    /// \brief Entering a directory requires it to be one, and to grant search —
    /// otherwise cwd-relative paths would sidestep the traversal checks the
    /// other entry points perform.
    if ((node->mode & VFS_S_IFMT) != VFS_S_IFDIR) {
        vfs_node_put(node);
        return -VFS_ENOTDIR;
    }
    /// \brief X
    if (!node_permits(node, cred, 1u  )) {
        vfs_node_put(node);
        return -VFS_EACCES;
    }
    vfs_node_put(node);

    /// \brief The cwd is kept as a path, so the resolved one has to fit it.
    r = vfs_resolve(path, abuf, sizeof(abuf), &as_dir);
    if (r == 0 && strlen(abuf) >= sizeof(s_kernel_cwd)) r = -VFS_ENAMETOOLONG;
    if (r) return r;

    struct task_struct *proc = task_current_process();
    char *cwd = proc ? proc->cwd : s_kernel_cwd;
    strncpy(cwd, abuf, sizeof(s_kernel_cwd) - 1);
    cwd[sizeof(s_kernel_cwd) - 1] = '\0';
    return 0;
}

void vfs_dcache_stats(uint32_t *entries, uint64_t *lookups, uint64_t *hits,
                      uint32_t *nodes)
{
    vfs_sb_t *sb = s_root ? s_root->sb : NULL;
    if (entries) *entries = sb ? sb->dent_count : 0;
    if (lookups) *lookups = sb ? sb->stat_lookups : 0;
    if (hits)    *hits    = sb ? sb->stat_dent_hits : 0;
    if (nodes)   *nodes   = sb ? sb->node_count : 0;
}

int vfs_getcwd(char *buf, uint32_t size)
{
    if (!buf || size == 0) return -VFS_EINVAL;
    struct task_struct *proc = task_current_process();
    const char *cwd = proc ? proc->cwd : s_kernel_cwd;
    strncpy(buf, cwd, size - 1);
    buf[size - 1] = '\0';
    return 0;
}

void vfs_disk_stats(uint64_t *total_bytes, uint64_t *free_bytes)
{
    if (!total_bytes || !free_bytes) return;
    if (s_root && s_root->sb && s_root->sb->ops && s_root->sb->ops->statfs) {
        s_root->sb->ops->statfs(s_root->sb, total_bytes, free_bytes);
    } else {
        *total_bytes = 0;
        *free_bytes = 0;
    }
}

void vfs_report_boot_io(void)
{
    /// \brief Slot indices as vfs_init assigns them.
    static const char *const names[3] = { "ahci", "nvme", "usb" };
    for (int i = 0; i < 3; i++) {
        if (!s_blkdevs[i].read) continue;          ///< \brief no such device
        serial_write("kernel: boot I/O on ");
        serial_write(names[i]);
        serial_write(": ");
        serial_write_dec(s_blkdevs[i].stat_reads);
        serial_write(" sectors read, ");
        serial_write_dec(s_blkdevs[i].stat_writes);
        serial_write(" written\n");
    }
    /// \brief The same yardstick for names: how many had to be searched for in
    /// their directory, and how many were already known.
    if (s_root && s_root->sb) {
        serial_write("kernel: boot names: ");
        serial_write_dec(s_root->sb->stat_lookups);
        serial_write(" looked up, ");
        serial_write_dec(s_root->sb->stat_dent_hits);
        serial_write(" remembered\n");
    }
}
