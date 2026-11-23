#include "fs/vfs.h"

#include <stddef.h>
#include <stdint.h>

#include "block/blkdev.h"
#include "block/gpt.h"
#include "core/serial.h"
#include "drivers/ahci.h"
#include "drivers/nvme.h"
#include "drivers/usb_msc.h"
#include "fs/ext2.h"
#include "lib/string.h"
#include "mem/heap.h"
#include "proc/process.h"
#include "sched/sched.h"
#include "sync/mutex.h"
#include "sync/spinlock.h"

/* ---- block-device plumbing (unchanged by the vnode refactor) -------------- */

typedef struct {
    uint8_t port;
} ahci_blkdev_priv_t;

static bool ahci_blkdev_read(blkdev_t *self, uint64_t lba, uint32_t count, void *buf)
{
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
    (void)self;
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
    (void)self;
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

/* ---- mount state ------------------------------------------------------------ */

static vfs_node_t *s_root;       /* root node of the mounted filesystem */

/* Persistent block-device objects (ext2 keeps a pointer into the chosen one, so
   these must outlive vfs_init). Index: 0=AHCI, 1=NVMe, 2=USB. */
static blkdev_t        s_blkdevs[3];
static ahci_blkdev_priv_t s_blkpriv;

/* One global FS lock. ext2 shares a single `scratch` buffer, so all inode
   operations must serialize — user threads can run concurrently on multiple
   CPUs. The cleanup-attribute guard releases on every return path.

   A mutex, not a spinlock: every operation here polls a block device for
   milliseconds (reads reach AHCI, NVMe or USB), and a spinlock made every
   other CPU burn that entire time in a pause loop. Worse, the holder is
   preemptible, so a spinner could be waiting on a thread that is not even
   running. Blocking hands the CPU to something useful instead.

   Safe to block here: no VFS entry point is reached from an interrupt handler,
   and no caller holds a spinlock or has interrupts disabled across a VFS call
   (process_close_all_fds runs before sys_exit disables them).

   Stream file descriptions (pipes, sockets, console) never take this lock —
   only inode-backed paths and the walk do. */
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

/* Guards file/node refcounts so descriptors can be shared across CPUs
   (spawn inheritance, fd_get in syscalls) without holding vfs_lock.  Order:
   vfs_lock -> refs_lock is the only nesting; nothing takes them in reverse. */
static spinlock_t refs_lock = SPINLOCK_INIT;

/* A mounted ext2 is "our" root only if it carries the OS layout — otherwise we
   could latch onto an unrelated ext2/ext4 disk (ext4 shares the 0xEF53 magic)
   and, since this kernel writes ext2, corrupt it. Require /bin/login or the
   password file. */
static bool fs_is_our_root(ext2_fs_t *fs)
{
    uint32_t ino;
    return ext2_lookup(fs, "/bin/login", &ino) ||
           ext2_lookup(fs, "/etc/passwd", &ino);
}

/* Try every non-ESP GPT partition on `dev`; mount the first that is our root.
   Rejected trial mounts are unmounted so they don't leak. Returns true if
   s_root was set. `label` is only for the log line. */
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
        ext2_fs_t *fs = ext2_mount(dev, parts[i].first_lba);
        if (!fs) continue;
        if (fs_is_our_root(fs)) {
            s_root = ext2_vfs_root(fs);
            if (s_root) {
                serial_write("vfs: mounted ext2 root on ");
                serial_write(label);
                serial_write(" partition ");
                serial_write_dec((uint64_t)i);
                serial_write("\n");
                return true;
            }
        }
        ext2_unmount(fs);   /* not our root — discard */
    }
    return false;
}

bool vfs_init(void)
{
    /* Assemble the available block devices, then scan each for our root. USB is
       tried first so a machine that also has an internal disk still boots from
       the USB stick it was launched from. */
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

/* ---- credentials ------------------------------------------------------------ */

const cred_t *vfs_cred_current(void)
{
    struct process *p = sched_current_process();
    return p ? &p->cred : NULL;
}

/* ---- path normalization ------------------------------------------------------
   The kernel's own cwd, used when no process context is available. */
static char s_kernel_cwd[256] = "/";

/* Resolve a possibly-relative path to a normalized absolute path in `out`.
   Relative paths are taken against the current process cwd (or the kernel cwd).
   Collapses ".", "..", and redundant slashes; ".." at the root stays at the
   root.  Returns false only when `path` is NULL. */
static bool vfs_resolve(const char *path, char *out, uint32_t outsz)
{
    char tmp[VFS_PATH_MAX];

    if (path && path[0] == '/') {
        strncpy(tmp, path, sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = '\0';
    } else {
        struct process *proc = sched_current_process();
        const char *cwd = proc ? proc->cwd : s_kernel_cwd;
        strncpy(tmp, cwd, sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = '\0';
        uint32_t n = strlen(tmp);
        if ((n == 0 || tmp[n - 1] != '/') && n < sizeof(tmp) - 1) {
            tmp[n] = '/'; tmp[n + 1] = '\0';
        }
        if (path) strncat(tmp, path, sizeof(tmp) - 1 - strlen(tmp));
    }

    /* Normalize components into out. */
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
            /* Pop the last component from out. */
            char *last = out;
            for (char *r = out; r < o; r++)
                if (*r == '/') last = r;
            o = last;
            *o = '\0';
        } else {
            if ((uint32_t)(o - out) + len + 1U >= outsz) break; /* overflow guard */
            *o++ = '/';
            for (uint32_t i = 0; i < len; i++) *o++ = start[i];
            *o = '\0';
        }
    }
    if (out[0] == '\0') { out[0] = '/'; out[1] = '\0'; }
    return true;
}

/* ---- refcounting ------------------------------------------------------------ */

vfs_node_t *vfs_node_get(vfs_node_t *n)
{
    if (!n) return NULL;
    spinlock_acquire(&refs_lock);
    n->ref++;
    spinlock_release(&refs_lock);
    return n;
}

void vfs_node_put(vfs_node_t *n)
{
    if (!n) return;
    spinlock_acquire(&refs_lock);
    int last = (--n->ref == 0);
    spinlock_release(&refs_lock);
    if (last && n->ops->release) n->ops->release(n);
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

/* ---- the walk -----------------------------------------------------------------
   Single-pass resolution of a normalized absolute path.  Each directory whose
   contents are searched must grant the caller search (x) permission, which
   folds the old may_traverse() re-walk into the same pass.  With want_parent,
   the walk stops one component short and hands back the containing directory
   plus the final name, so create/unlink/rename never resolve a path twice.

   Must be called with vfs_lock held. */
static int vfs_walk(const char *abs, const cred_t *cred, bool want_parent,
                    vfs_node_t **out, vfs_node_t **parent_out,
                    char *lastname, size_t lastsz)
{
    if (!s_root) return -VFS_ENOENT;

    vfs_node_t *cur = vfs_node_get(s_root);
    const char *p = abs;
    while (*p == '/') p++;

    /* The root itself. */
    if (!*p) {
        if (want_parent) {
            vfs_node_put(cur);
            if (parent_out) *parent_out = NULL;    /* "/" has no parent */
            if (lastname) lastname[0] = '\0';
            return -VFS_EINVAL;                    /* nothing to create/unlink */
        }
        *out = cur;
        return 0;
    }

    while (*p) {
        const char *start = p;
        while (*p && *p != '/') p++;
        uint8_t len = (uint8_t)(p - start);
        while (*p == '/') p++;                     /* collapse trailing runs */
        bool is_final = (*p == '\0');

        if (is_final && want_parent) {
            if ((cur->mode & VFS_S_IFMT) != VFS_S_IFDIR) {
                vfs_node_put(cur);
                return -VFS_ENOTDIR;
            }
            if (lastname) {
                if (len >= lastsz) {
                    vfs_node_put(cur);
                    return -VFS_ENAMETOOLONG;
                }
                for (uint8_t i = 0; i < len; i++) lastname[i] = start[i];
                lastname[len] = '\0';
            }
            if (parent_out) *parent_out = cur;     /* reference transfers */
            return 0;
        }

        if ((cur->mode & VFS_S_IFMT) != VFS_S_IFDIR) {
            vfs_node_put(cur);
            return -VFS_ENOTDIR;
        }
        /* POSIX path resolution: searching a name inside a directory requires
           search (x) permission on that directory, whatever the target's own
           mode says. */
        if (cred && !cred_check(cred, cur->uid, cur->gid, cur->mode, 1u /* X */)) {
            vfs_node_put(cur);
            return -VFS_EACCES;
        }

        vfs_node_t *next = NULL;
        int r = cur->ops->lookup(cur, start, len, &next);
        vfs_node_put(cur);
        if (r) return r;
        cur = next;

        if (is_final) {
            *out = cur;
            return 0;
        }
    }
    return -VFS_ENOENT;   /* unreachable for normalized input */
}

/* Does `n` permit `access` to `cred`?  NULL cred (kernel) is unrestricted. */
static bool node_permits(vfs_node_t *n, const cred_t *cred, uint8_t access)
{
    if (!cred) return true;
    return cred_check(cred, n->uid, n->gid, n->mode, access);
}

/* ---- inode-backed file ops -------------------------------------------------- */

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
    /* APPEND is honored on every write, not frozen at open time, so two
       descriptors appending to one file interleave as POSIX intends. */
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

/* ---- open -------------------------------------------------------------------- */

int vfs_open_file(const char *path, int flags, const cred_t *cred,
                  vfs_file_t **out)
{
    if (!path || !out) return -VFS_EINVAL;
    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));

    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_walk(abuf, cred, false, &node, NULL, NULL, 0);

    if (r == -VFS_ENOENT && (flags & VFS_O_CREAT)) {
        /* Create through the same single walk: resolve the parent directory,
           require write+search on it, then let the filesystem make the name. */
        vfs_node_t *parent = NULL;
        char name[256];
        r = vfs_walk(abuf, cred, true, NULL, &parent, name, sizeof(name));
        if (r == 0) {
            if (!parent) {
                r = -VFS_EINVAL;            /* creating "/" is meaningless */
            } else if (!node_permits(parent, cred, 2u /* W */ | 1u /* X */)) {
                vfs_node_put(parent);
                r = -VFS_EACCES;
            } else {
                uint32_t uid = cred ? cred->euid : 0;
                uint32_t gid = cred ? cred->egid : 0;
                r = parent->ops->create(parent, name, (uint8_t)strlen(name),
                                        uid, gid, &node);
                vfs_node_put(parent);
            }
        }
        if (r) return r;
    } else if (r) {
        return r;
    }

    /* Access check on the final node per the requested mode. */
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
    if (!f->fops->seek) return -VFS_EINVAL;   /* pipes/sockets don't seek */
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

/* ---- path operations ---------------------------------------------------------- */

int vfs_lookup(const char *path, const cred_t *cred, vfs_node_t **out)
{
    if (!path || !out) return -VFS_EINVAL;
    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));
    VFS_LOCK();
    return vfs_walk(abuf, cred, false, out, NULL, NULL, 0);
}

int vfs_create(const char *path, const cred_t *cred)
{
    uint32_t uid = cred ? cred->euid : 0;
    uint32_t gid = cred ? cred->egid : 0;
    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));
    VFS_LOCK();
    vfs_node_t *parent = NULL;
    char name[256];
    int r = vfs_walk(abuf, cred, true, NULL, &parent, name, sizeof(name));
    if (r) return r;
    if (!parent) return -VFS_EINVAL;
    if (!node_permits(parent, cred, 2u | 1u)) {
        vfs_node_put(parent);
        return -VFS_EACCES;
    }
    vfs_node_t *node = NULL;
    r = parent->ops->create(parent, name, (uint8_t)strlen(name), uid, gid, &node);
    if (r == 0) vfs_node_put(node);
    vfs_node_put(parent);
    return r;
}

int vfs_mkdir(const char *path, const cred_t *cred)
{
    uint32_t uid = cred ? cred->euid : 0;
    uint32_t gid = cred ? cred->egid : 0;

    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));
    VFS_LOCK();
    vfs_node_t *parent = NULL;
    char name[256];
    int r = vfs_walk(abuf, cred, true, NULL, &parent, name, sizeof(name));
    if (r) return r;
    if (!parent) return -VFS_EINVAL;
    if (!node_permits(parent, cred, 2u | 1u)) {
        vfs_node_put(parent);
        return -VFS_EACCES;
    }
    r = parent->ops->mkdir(parent, name, (uint8_t)strlen(name), uid, gid);
    vfs_node_put(parent);
    return r;
}

int vfs_unlink(const char *path, const cred_t *cred)
{
    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));
    VFS_LOCK();
    vfs_node_t *parent = NULL;
    char name[256];
    int r = vfs_walk(abuf, cred, true, NULL, &parent, name, sizeof(name));
    if (r) return r;
    if (!parent) return -VFS_EINVAL;
    if (!node_permits(parent, cred, 2u | 1u)) {
        vfs_node_put(parent);
        return -VFS_EACCES;
    }
    r = parent->ops->unlink(parent, name, (uint8_t)strlen(name));
    vfs_node_put(parent);
    return r;
}

int vfs_rmdir(const char *path, const cred_t *cred)
{
    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));
    VFS_LOCK();
    vfs_node_t *parent = NULL;
    char name[256];
    int r = vfs_walk(abuf, cred, true, NULL, &parent, name, sizeof(name));
    if (r) return r;
    if (!parent) return -VFS_EINVAL;
    if (!node_permits(parent, cred, 2u | 1u)) {
        vfs_node_put(parent);
        return -VFS_EACCES;
    }
    r = parent->ops->rmdir(parent, name, (uint8_t)strlen(name));
    vfs_node_put(parent);
    return r;
}

int vfs_rename(const char *oldpath, const char *newpath, const cred_t *cred)
{
    char oabuf[VFS_PATH_MAX], nabuf[VFS_PATH_MAX];
    vfs_resolve(oldpath, oabuf, sizeof(oabuf));
    vfs_resolve(newpath, nabuf, sizeof(nabuf));
    VFS_LOCK();

    /* A rename removes a name from one directory and adds one to another, so
       both containing directories must be writable by the caller. */
    vfs_node_t *oparent = NULL, *nparent = NULL;
    char oname[256], nname[256];
    int r = vfs_walk(oabuf, cred, true, NULL, &oparent, oname, sizeof(oname));
    if (r) return r;
    if (!oparent) { vfs_node_put(oparent); return -VFS_EINVAL; }
    r = vfs_walk(nabuf, cred, true, NULL, &nparent, nname, sizeof(nname));
    if (r) { vfs_node_put(oparent); return r; }
    if (!nparent) { vfs_node_put(oparent); vfs_node_put(nparent); return -VFS_EINVAL; }

    if (!node_permits(oparent, cred, 2u | 1u) ||
        !node_permits(nparent, cred, 2u | 1u)) {
        vfs_node_put(oparent);
        vfs_node_put(nparent);
        return -VFS_EACCES;
    }

    r = oparent->ops->rename(oparent, oname, (uint8_t)strlen(oname),
                             nparent, nname, (uint8_t)strlen(nname));
    vfs_node_put(oparent);
    vfs_node_put(nparent);
    return r;
}

int vfs_chown(const char *path, uint32_t uid, uint32_t gid, const cred_t *cred)
{
    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));
    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_walk(abuf, cred, false, &node, NULL, NULL, 0);
    if (r) return r;
    r = node->ops->chown(node, uid, gid);
    vfs_node_put(node);
    return r;
}

int vfs_chmod(const char *path, uint16_t mode, const cred_t *cred)
{
    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));
    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_walk(abuf, cred, false, &node, NULL, NULL, 0);
    if (r) return r;
    r = node->ops->chmod(node, mode);
    vfs_node_put(node);
    return r;
}

int vfs_stat(const char *path, vfs_stat_t *out, const cred_t *cred)
{
    if (!out) return -VFS_EINVAL;
    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));
    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_walk(abuf, cred, false, &node, NULL, NULL, 0);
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
    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));
    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_walk(abuf, cred, false, &node, NULL, NULL, 0);
    if (r) return 0;
    if ((node->mode & VFS_S_IFMT) != VFS_S_IFDIR) {
        vfs_node_put(node);
        return 0;
    }
    /* Reading a directory listing requires read permission on it. */
    if (!node_permits(node, cred, 4u /* R */)) {
        vfs_node_put(node);
        return 0;
    }
    uint32_t n = node->ops->listdir(node, buf, bufsz, flags);
    vfs_node_put(node);
    return n;
}

/* ---- working directory -------------------------------------------------------- */

int vfs_chdir(const char *path, const cred_t *cred)
{
    if (!path) return -VFS_EINVAL;
    char abuf[VFS_PATH_MAX];
    vfs_resolve(path, abuf, sizeof(abuf));

    VFS_LOCK();
    vfs_node_t *node = NULL;
    int r = vfs_walk(abuf, cred, false, &node, NULL, NULL, 0);
    if (r) return r;
    /* Entering a directory requires it to be one, and to grant search —
       otherwise cwd-relative paths would sidestep the traversal checks the
       other entry points perform. */
    if ((node->mode & VFS_S_IFMT) != VFS_S_IFDIR) {
        vfs_node_put(node);
        return -VFS_ENOTDIR;
    }
    if (!node_permits(node, cred, 1u /* X */)) {
        vfs_node_put(node);
        return -VFS_EACCES;
    }
    vfs_node_put(node);

    struct process *proc = sched_current_process();
    char *cwd = proc ? proc->cwd : s_kernel_cwd;
    strncpy(cwd, abuf, 255);
    cwd[255] = '\0';
    return 0;
}

int vfs_getcwd(char *buf, uint32_t size)
{
    if (!buf || size == 0) return -VFS_EINVAL;
    struct process *proc = sched_current_process();
    const char *cwd = proc ? proc->cwd : s_kernel_cwd;
    strncpy(buf, cwd, size - 1);
    buf[size - 1] = '\0';
    return 0;
}

void vfs_disk_stats(uint64_t *total_bytes, uint64_t *free_bytes)
{
    if (!total_bytes || !free_bytes) return;
    if (s_root && s_root->sb) {
        ext2_vfs_disk_stats(s_root->sb, total_bytes, free_bytes);
    } else {
        *total_bytes = 0;
        *free_bytes = 0;
    }
}
