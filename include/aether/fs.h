#ifndef _AETHER_FS_H
#define _AETHER_FS_H

#include <stdbool.h>
#include <stdint.h>

#include <aether/blkdev.h>
#include <aether/cred.h>
#include <uapi/aether/errno.h>
#include <uapi/aether/fcntl.h>
#include <uapi/aether/stat.h>

/// \file include/aether/fs.h
///
/// \brief Virtual filesystem core: refcounted inodes, open file descriptions,
/// and single-pass credential-checked path resolution over a name cache.
///
/// The design separates three concerns that used to be tangled together in a
/// single path-string API over ext2:
///
/// - `vfs_node_t` — a refcounted inode. Filesystems describe theirs through a
///   `vfs_node_ops_t` vtable, so the core never names ext2.
/// - `vfs_file_t` — an open file description (offset + flags + refcount).
///   Every descriptor a process holds is one of these, whether it is backed
///   by an inode, a pipe, a socket, or the console; the syscall layer
///   dispatches through `fops` instead of switching on an fd type.
/// - the walk — single-pass path resolution with the caller's credentials,
///   checking search permission on each directory as it goes.
///
/// Errors are negative `VFS_E*` throughout. NULL credentials mean kernel
/// context, which is unrestricted (boot, ktests, the login loader).
///
/// Resolved names are remembered per superblock -- (directory, name) maps to
/// its node, or to a miss -- and every operation in this file that changes a
/// name updates that memory once it has succeeded.  Nothing else may call
/// the create, mkdir, unlink, rmdir and rename node operations on a mounted
/// filesystem, or the memory goes stale.
///
/// \note Locking: node operations (walk, lookup, read, write, ...) serialize
/// on one global mutex: every block driver polls, and the name cache and
/// ext2's metadata cache are edited in place with no locking of their own.
/// Stream file ops (pipes, sockets, console) take no VFS
/// lock; they manage their own synchronization and may block or yield. File
/// and node refcounts are guarded by a spinlock so descriptors can be shared
/// across CPUs without the mutex.

/// \brief Maximum path length accepted by any VFS entry point.
#define VFS_PATH_MAX 512

/// \brief Buckets in each superblock's inode-number hash.
#define VFS_NODE_BUCKETS 32

/// \brief Buckets in each superblock's name cache: (parent, name) to node.
#define VFS_DENT_BUCKETS 256

/// \brief Name-cache entries kept per superblock; beyond it the least
/// recently used entry is dropped.
#define VFS_DENT_MAX 512

/// \brief One entry of the name cache (see vfs_dcache_stats).
struct vfs_dent;

/// \brief Negative errno values, mirroring the ABI the syscall layer reports.
///
/// Every function in this header that can fail returns one of these negated.
/// The values are Linux's errno numbers: the syscall layer passes them to
/// userland unchanged, and userland compares them against the usual names.
typedef enum {
    VFS_EPERM        = EPERM,        ///< Operation not permitted.
    VFS_ENOENT       = ENOENT,       ///< No such file or directory.
    VFS_EIO          = EIO,          ///< Physical I/O error.
    VFS_EBADF        = EBADF,        ///< Not an open file description.
    VFS_EAGAIN       = EAGAIN,       ///< Timed out waiting for data.
    VFS_ENOMEM       = ENOMEM,       ///< Kernel heap exhausted.
    VFS_EACCES       = EACCES,       ///< Permission denied by the credential check.
    VFS_EEXIST       = EEXIST,       ///< Name already exists.
    VFS_ENOTDIR      = ENOTDIR,      ///< A path component is not a directory.
    VFS_EISDIR       = EISDIR,       ///< Target is a directory where a file is required.
    VFS_EINVAL       = EINVAL,       ///< Malformed arguments or path.
    VFS_EMFILE       = EMFILE,       ///< Descriptor/entry table is full.
    VFS_EFBIG        = EFBIG,        ///< File larger than the filesystem can map.
    VFS_ENOSPC       = ENOSPC,       ///< No free blocks (or inodes) left on the device.
    VFS_EPIPE        = EPIPE,        ///< Writing to a pipe whose readers are all gone.
    VFS_ENAMETOOLONG = ENAMETOOLONG, ///< A path component exceeds the buffer bound.
    VFS_ENOTEMPTY    = ENOTEMPTY,    ///< Directory still has entries.
} vfs_errno_t;

/// \brief Inode type bits (ext2 layout, which is what the on-disk formats use).
#define VFS_S_IFMT  S_IFMT
#define VFS_S_IFDIR S_IFDIR  ///< Directory.
#define VFS_S_IFREG S_IFREG  ///< Regular file.

/// \brief Open flags. Values match the userland `O_*` ABI (uapi/aether/fcntl.h).
#define VFS_O_RDONLY O_RDONLY  ///< Read-only access.
#define VFS_O_WRONLY O_WRONLY  ///< Write-only access.
#define VFS_O_RDWR   O_RDWR    ///< Read/write access.
#define VFS_O_CREAT  O_CREAT   ///< Create the file if it does not exist.
#define VFS_O_TRUNC  O_TRUNC   ///< Truncate an existing regular file to zero.
#define VFS_O_APPEND O_APPEND  ///< Position every write at end of file.

/// \brief Seek whence values for vfs_file_seek().
#define VFS_SEEK_SET 0  ///< Offset is absolute.
#define VFS_SEEK_CUR 1  ///< Offset is relative to the current position.
#define VFS_SEEK_END 2  ///< Offset is relative to end of file.

/// \brief Full file metadata.
///
/// \warning The field layout matches the userland `struct stat` ABI
/// (sys/stat.h) — do not reorder.
typedef struct {
    uint16_t mode;   ///< Type and permission bits (VFS_S_IFMT | rwxrwxrwx).
    uint16_t nlink;  ///< Hard link count.
    uint32_t uid;    ///< Owner user id.
    uint32_t gid;    ///< Owner group id.
    uint32_t size;   ///< Length in bytes.
    uint32_t mtime;  ///< Last modification time (seconds).
} vfs_stat_t;

_Static_assert(sizeof(vfs_stat_t) == sizeof(struct stat),
               "vfs_stat_t and uapi struct stat size mismatch");

/// \brief A mounted filesystem instance (superblock-level state).
typedef struct vfs_sb vfs_sb_t;

/// \brief A refcounted inode; filesystem-specific state hangs off the ops.
struct vma;
typedef struct vfs_node vfs_node_t;

/// \brief An open file description; the one type behind every fd.
typedef struct vfs_file vfs_file_t;

/// \brief A filesystem driver, registered so the core can mount by probing.
///
/// Mirrors Linux's `struct file_system_type`: the driver hands out
/// superblocks and knows how to discard them.  The registry list is what
/// lets a new filesystem (ramfs for /tmp, say) plug in without the core
/// naming it.
typedef struct vfs_fs_type {
    const char *name;                     ///< Driver name for log lines.
    /// \brief Mount from a partition.
    /// \param dev        block device holding the partition.
    /// \param part_lba   first sector of the partition on `dev`.
    /// \return the mounted superblock (root node inside), or NULL when the
    ///         partition is not this filesystem.
    vfs_sb_t *(*mount)(blkdev_t *dev, uint64_t part_lba);
    /// \brief Release a mount the core rejected or is unmounting.
    /// \param sb  the superblock returned by mount().
    void (*kill_sb)(vfs_sb_t *sb);
    struct vfs_fs_type *next;             ///< Registration list linkage.
} vfs_fs_type_t;

/// \brief Superblock operations: inode lifecycle and filesystem-wide queries.
///
/// Mirrors the inode-lifecycle half of Linux's `struct super_operations`;
/// the writeback half (dirty_inode/write_inode/sync_fs) is deferred until
/// writeback exists — writes are currently synchronous.
typedef struct vfs_sb_ops {
    /// \brief Create the node for `ino` on an inode-cache miss.
    /// \param sb   the owning mount.
    /// \param ino  filesystem-specific inode number.
    /// \return the node with cached attributes (mode/uid/gid/size) filled
    ///         in and one reference held, or NULL if the inode is unreadable.
    vfs_node_t *(*alloc_node)(vfs_sb_t *sb, uint32_t ino);

    /// \brief Free the filesystem-private part of a node at eviction.
    ///
    /// Called by the core after the node has left the inode cache and its
    /// page-cache pages were dropped.
    /// \param node  the node to free.
    void (*destroy_node)(vfs_node_t *node);

    /// \brief Report filesystem capacity.
    /// \param sb            the mount to query.
    /// \param[out] total    receives total capacity in bytes.
    /// \param[out] free     receives free space in bytes.
    void (*statfs)(vfs_sb_t *sb, uint64_t *total, uint64_t *free);
} vfs_sb_ops_t;


/// \brief Per-filesystem inode operations.
///
/// Names are bounded, not NUL-terminated: the walk hands out `(start, len)`
/// slices of the path. All ops run under the VFS mutex and may do block I/O.
/// Every op returns 0 on success or a negative `VFS_E*` on failure unless
/// noted otherwise.  Node lifetime itself is the superblock's business
/// (vfs_sb_ops_t), not an inode op.
typedef struct vfs_node_ops {
    /// \brief Resolve `name` (length `len`) inside directory `dir`.
    /// \param dir   the directory to search.
    /// \param name  the entry name, not NUL-terminated.
    /// \param len   length of `name`.
    /// \param out   receives a new node with one reference on success.
    /// \return 0 on success, -VFS_ENOENT if absent, -VFS_ENOTDIR if `dir` is
    ///         not a directory, -VFS_ENOMEM on allocation failure.
    int (*lookup)(vfs_node_t *dir, const char *name, uint8_t len,
                  vfs_node_t **out);

    /// \brief Create a regular file named `name` in `dir`, owned by uid/gid.
    /// \param dir   the containing directory.
    /// \param name  the entry name, not NUL-terminated.
    /// \param len   length of `name`.
    /// \param uid   owner user id for the new inode.
    /// \param gid   owner group id for the new inode.
    /// \param out   receives the new node with one reference on success.
    /// \return 0 on success, -VFS_EEXIST if the name is taken.
    int (*create)(vfs_node_t *dir, const char *name, uint8_t len,
                  uint32_t uid, uint32_t gid, vfs_node_t **out);

    /// \brief Create a directory named `name` in `dir`, owned by uid/gid.
    /// \param dir   the containing directory.
    /// \param name  the entry name, not NUL-terminated.
    /// \param len   length of `name`.
    /// \param uid   owner user id for the new inode.
    /// \param gid   owner group id for the new inode.
    /// \return 0 on success, -VFS_EEXIST if the name is taken.
    int (*mkdir)(vfs_node_t *dir, const char *name, uint8_t len,
                 uint32_t uid, uint32_t gid);

    /// \brief Remove the name of a regular file from `dir` (last link frees).
    /// \param dir   the containing directory.
    /// \param name  the entry name, not NUL-terminated.
    /// \param len   length of `name`.
    /// \return 0 on success, -VFS_ENOENT if absent, -VFS_EISDIR for a directory.
    int (*unlink)(vfs_node_t *dir, const char *name, uint8_t len);

    /// \brief Remove the empty directory named `name` from `dir`.
    /// \param dir   the containing directory.
    /// \param name  the entry name, not NUL-terminated.
    /// \param len   length of `name`.
    /// \return 0 on success, -VFS_ENOTDIR or -VFS_ENOTEMPTY when inapplicable.
    int (*rmdir)(vfs_node_t *dir, const char *name, uint8_t len);

    /// \brief Move the name `oname` from `olddir` to `nname` in `newdir`.
    ///
    /// An existing regular file at the destination is replaced; a destination
    /// directory is refused. ".." inside a moved directory is repointed.
    /// \param olddir  source containing directory.
    /// \param oname   source entry name, not NUL-terminated.
    /// \param olen    length of `oname`.
    /// \param newdir  destination containing directory.
    /// \param nname   destination entry name, not NUL-terminated.
    /// \param nlen    length of `nname`.
    /// \return 0 on success; rename onto self is a successful no-op.
    int (*rename)(vfs_node_t *olddir, const char *oname, uint8_t olen,
                  vfs_node_t *newdir, const char *nname, uint8_t nlen);

    /// \brief Read up to `size` bytes from byte offset `off` of `node`.
    ///
    /// For inode-backed data this is normally the generic page-cache path
    /// (filecache_read); filesystems without cached data implement it raw.
    /// \param node  the inode to read.
    /// \param off   absolute byte offset; a short result means EOF.
    /// \param buf   kernel buffer of at least `size` bytes.
    /// \param size  number of bytes to transfer.
    /// \return bytes read (0 at EOF) or a negative `VFS_E*`.
    int64_t (*read)(vfs_node_t *node, uint64_t off, void *buf, uint32_t size);

    /// \brief Write up to `size` bytes at byte offset `off` of `node`.
    ///
    /// Allocates blocks as needed; the filesystem grows the file to cover
    /// the written range.
    /// \param node  the inode to write.
    /// \param off   absolute byte offset.
    /// \param buf   kernel buffer of at least `size` bytes.
    /// \param size  number of bytes to transfer.
    /// \return bytes written or a negative `VFS_E*`; a short write means the
    ///         disk is full.
    int64_t (*write)(vfs_node_t *node, uint64_t off, const void *buf,
                     uint32_t size);

    /// \brief Reduce `node` to zero length, freeing all data blocks.
    /// \param node  the inode to truncate.
    /// \return 0 on success, -VFS_EIO on device failure.
    int (*truncate)(vfs_node_t *node);

    /// \brief Fill `out` with the full metadata of `node`.
    /// \param node  the inode to inspect.
    /// \param out   receives the metadata.
    /// \return 0 on success, -VFS_EIO on device failure.
    int (*stat)(vfs_node_t *node, vfs_stat_t *out);

    /// \brief Set the owner of `node`.
    /// \param node  the inode to modify.
    /// \param uid   new owner user id.
    /// \param gid   new owner group id.
    /// \return 0 on success, -VFS_EIO on device failure.
    int (*chown)(vfs_node_t *node, uint32_t uid, uint32_t gid);

    /// \brief Replace the permission bits of `node` (type bits are kept).
    /// \param node  the inode to modify.
    /// \param mode  new low-12 permission bits.
    /// \return 0 on success, -VFS_EIO on device failure.
    int (*chmod)(vfs_node_t *node, uint16_t mode);

    /// \brief Render directory entries of `dir` as "name\n" lines into `buf`.
    ///
    /// A cookie-based iterator is the natural next step; the text form is
    /// what listdir(2) serves today.
    /// \param dir    the directory to list.
    /// \param buf    output buffer.
    /// \param bufsz  size of `buf`; entries that do not fit are dropped.
    /// \param flags  bit 0 includes "." and "..".
    /// \return bytes written (0 for an empty directory or error).
    uint32_t (*listdir)(vfs_node_t *dir, char *buf, uint32_t bufsz,
                        uint32_t flags);
} vfs_node_ops_t;

/// \brief Superblock-level state of a mounted filesystem.
///
/// The mount owns the root node's reference and the inode cache: nodes
/// hashed by inode number that stay resident after their last external
/// reference drops, so repeated lookups of the same file share one node and
/// its cached attributes.  Filesystems embed this as their first member
/// (ext2 does) and reach their private state by casting back.
struct vfs_sb {
    const vfs_fs_type_t *type;             ///< Driver that mounted this.
    const vfs_sb_ops_t *ops;               ///< Superblock operations.
    blkdev_t *dev;                         ///< Underlying block device.
    uint64_t part_lba;                     ///< Partition start (sectors).
    vfs_node_t *root;                      ///< Root node; mount holds the ref.
    vfs_node_t *node_cache[VFS_NODE_BUCKETS]; ///< Inode-number hash chains.
    uint32_t node_count;                   ///< Cached nodes, for stats.
    struct vfs_dent *dent_cache[VFS_DENT_BUCKETS]; ///< Name cache, by hash of (parent, name).
    struct vfs_dent *dent_lru_head;        ///< Most recently used name-cache entry.
    struct vfs_dent *dent_lru_tail;        ///< Least recently used; the first to go.
    uint32_t dent_count;                   ///< Name-cache entries held.
    uint64_t stat_lookups;                 ///< Names handed to the filesystem: cache misses.
    uint64_t stat_dent_hits;               ///< Names answered from the name cache.
};

/// \brief A refcounted inode.
///
/// Filesystems allocate these through the inode cache (`vfs_node_iget`),
/// fill in `ops`, and update the cached attributes in their chmod/chown
/// ops and `size` on write/truncate.  Cached owner/mode feed the walk's
/// permission checks; `size` bounds page-cache reads.
struct vfs_node {
    const vfs_node_ops_t *ops;  ///< Operations of the filesystem that owns this node.
    vfs_sb_t *sb;               ///< Owning mount.
    uint32_t ino;               ///< Filesystem-specific inode number.
    int ref;                    ///< Reference count (spinlock-guarded).
    uint16_t mode;              ///< Cached type + permission bits.
    uint32_t uid;               ///< Cached owner user id.
    uint32_t gid;               ///< Cached owner group id.
    uint64_t size;              ///< Cached file size in bytes.
    bool dead;                  ///< Inode deleted while references remained.
    struct vfs_mapping *mapping;///< Page cache for this inode (lazy; NULL = none).
    struct vma *mmap_vmas;      ///< File VMAs mapping this inode — mm.c's reverse-mapping
                                ///< list, guarded by its own leaf lock (i_mmap-lite).
    struct vfs_node *hnext_cache; ///< Inode-cache hash chain (sb->node_cache).
};

/// \brief Operations of an open file description.
///
/// Inode-backed files share one table; pipes, sockets, and the console
/// install their own. Both data-transfer ops take kernel buffers (callers
/// bounce user memory) and may block or yield for streams; inode-backed ops
/// take the VFS mutex internally.
typedef struct vfs_file_ops {
    /// \brief Read up to `size` bytes into `buf`.
    /// \param f     the description to read from.
    /// \param buf   kernel buffer of at least `size` bytes.
    /// \param size  number of bytes to transfer.
    /// \return bytes read (0 = EOF) or a negative `VFS_E*`.
    int64_t (*read)(vfs_file_t *f, void *buf, uint32_t size);

    /// \brief Write up to `size` bytes from `buf`.
    /// \param f     the description to write to.
    /// \param buf   kernel buffer of at least `size` bytes.
    /// \param size  number of bytes to transfer.
    /// \return bytes written or a negative `VFS_E*`.
    int64_t (*write)(vfs_file_t *f, const void *buf, uint32_t size);

    /// \brief Reposition the description; NULL means the stream cannot seek.
    /// \param f        the description to reposition.
    /// \param off      byte offset relative to `whence`.
    /// \param whence   one of VFS_SEEK_SET / _CUR / _END.
    /// \return the new absolute offset or a negative `VFS_E*`.
    int64_t (*seek)(vfs_file_t *f, int64_t off, int whence);

    /// \brief Release filesystem resources at the last reference; optional.
    /// \param f  the description being freed.
    void (*close)(vfs_file_t *f);
} vfs_file_ops_t;

/// \brief Refcounting is skipped for static, never-freed files (the console).
#define VFS_F_IMMORTAL 0x1u

/// \brief An open file description: what one fd (or a set of shared fds) is.
///
/// The offset lives here, so descriptors that share a description (spawn
/// inheritance) share their file position, while separate opens of the same
/// inode each get their own.
struct vfs_file {
    const vfs_file_ops_t *fops;  ///< Dispatch table for this description.
    vfs_node_t *node;            ///< Backing inode, or NULL for streams.
    void *priv;                  ///< Stream payload (pipe/socket index, ...).
    uint64_t offset;             ///< Current read/write position.
    int flags;                   ///< VFS_O_* the description was opened with.
    unsigned fflags;             ///< VFS_F_IMMORTAL when refcounting is off.
    int ref;                     ///< Reference count (spinlock-guarded).
};

/// \brief mount / init

/// \brief Scan block devices (USB, AHCI, NVMe) and mount the root filesystem.
///
/// Devices are probed in that order; every GPT partition is offered to each
/// registered filesystem type, and the first mount that carries the OS
/// layout (checked by content: /bin/login or /etc/passwd) becomes the root.
/// \return true if a root filesystem was mounted, false if none was found.
bool vfs_init(void);

/// \brief Credentials of the current process.
/// \return the current process's credentials, or NULL in kernel context
///         (which every permission check treats as unrestricted).
const cred_t *vfs_cred_current(void);

/// \brief nodes

/// \brief Acquire an additional reference to a node.
/// \param n  the node to pin; NULL is tolerated.
/// \return `n`.
vfs_node_t *vfs_node_get(vfs_node_t *n);
/// \brief Lock/unlock the global FS mutex from outside vfs.c (mmap fault
/// path, msync).  Same discipline as every VFS call: thread context, no
/// spinlock held, interrupts re-enabled around the section.
void vfs_fs_lock(void);
void vfs_fs_unlock(void);

/// \brief Release a reference to a node obtained from the inode cache.
///
/// A node whose references reach zero stays resident in its superblock's
/// cache (that is the point of the cache); it is only evicted when its
/// inode is deleted.  Safe without the VFS mutex (the final put of an open
/// file runs at fd close), so eviction re-verifies under the cache lock.
/// \param n  the node to unpin; NULL is tolerated.
void vfs_node_put(vfs_node_t *n);

/// \brief Fetch the node for an inode number, through the inode cache.
///
/// Repeated calls for one inode return the same node, so cached
/// attributes, size, and page-cache state stay coherent.  On a miss the
/// superblock's alloc_node op builds it.  Chain updates are guarded by the
/// cache lock, so this is safe from any thread context.
/// \param sb   the owning mount.
/// \param ino  filesystem-specific inode number.
/// \return the node with one reference for the caller, or NULL.
vfs_node_t *vfs_node_iget(vfs_sb_t *sb, uint32_t ino);

/// \brief Retire a deleted inode's node from the cache.
///
/// Called by filesystems when an inode's last link is removed (unlink,
/// rmdir, rename-overwrite): evicts it immediately when unreferenced, or
/// marks it dead so the final vfs_node_put evicts it.  Chain updates are
/// guarded by the cache lock, so this is safe from any thread context.
/// \param sb   the owning mount.
/// \param ino  inode number of the deleted inode.
void vfs_node_forget(vfs_sb_t *sb, uint32_t ino);

/// \brief Register a filesystem driver for mount probing.
/// \param type  driver description; must have static storage duration.
void vfs_register_fs(vfs_fs_type_t *type);

/// \brief open file descriptions

/// \brief Resolve `path` and open it per `flags`.
///
/// The path is walked once with the caller's credentials: each directory
/// entered must grant search permission, and the final node must permit the
/// access the flags request. With VFS_O_CREAT a missing name is created after
/// requiring write+search on the containing directory.
/// \param path   absolute or cwd-relative path.
/// \param flags  VFS_O_* combination.
/// \param cred   credentials to check against; NULL means kernel context.
/// \param out    receives the description with one reference for the caller.
/// \return 0 on success, or a negative `VFS_E*`.
int  vfs_open_file(const char *path, int flags, const cred_t *cred,
                   vfs_file_t **out);

/// \brief Allocate a stream description (pipes, sockets, console).
/// \param fops  the stream's operations table.
/// \param priv  opaque payload reachable as `f->priv`.
/// \return the description with one reference, or NULL on allocation failure.
vfs_file_t *vfs_file_alloc(const vfs_file_ops_t *fops, void *priv);

/// \brief Acquire an additional reference to a description.
/// \param f  the description to pin; NULL is tolerated.
/// \return `f`.
vfs_file_t *vfs_file_get(vfs_file_t *f);

/// \brief Release a reference, running the close op when it was the last.
/// \param f  the description to unpin; NULL and immortal files are no-ops.
void vfs_file_put(vfs_file_t *f);

/// \brief Read through a description.
///
/// Node-backed reads advance the shared offset and stop at EOF; stream reads
/// return one chunk, blocking only until some data exists.
/// \param f     the description to read from.
/// \param buf   kernel buffer of at least `size` bytes.
/// \param size  number of bytes to transfer.
/// \return bytes read (0 = EOF) or a negative `VFS_E*`.
int64_t vfs_file_read(vfs_file_t *f, void *buf, uint32_t size);

/// \brief Write through a description.
///
/// Node-backed writes honor VFS_O_APPEND on every call and advance the
/// shared offset; stream writes define their own semantics.
/// \param f     the description to write to.
/// \param buf   kernel buffer of at least `size` bytes.
/// \param size  number of bytes to transfer.
/// \return bytes written or a negative `VFS_E*`.
int64_t vfs_file_write(vfs_file_t *f, const void *buf, uint32_t size);

/// \brief Reposition a node-backed description.
/// \param f       the description to reposition.
/// \param off     byte offset relative to `whence`.
/// \param whence  one of VFS_SEEK_SET / _CUR / _END.
/// \return the new absolute offset, or -VFS_EINVAL for streams, a negative
///         whence, or a position before the start of the file.
int64_t vfs_file_seek(vfs_file_t *f, int64_t off, int whence);

/// \brief Stat the inode an open description refers to.
///
/// Acting on the description rather than re-resolving a path is what keeps
/// decisions tied to the exact inode that was opened.
/// \param f    the description to inspect.
/// \param out  receives the metadata.
/// \return 0 on success, -VFS_EBADF for a stream description.
int vfs_file_stat(vfs_file_t *f, vfs_stat_t *out);

/// \brief Change permission bits of the inode an open description refers to.
/// \param f     the description whose inode to modify.
/// \param mode  new low-12 permission bits.
/// \return 0 on success, -VFS_EBADF for a stream description.
int vfs_file_chmod(vfs_file_t *f, uint16_t mode);

/// \brief path operations (explicit credentials)
/// Every operation resolves the path once, checking search permission on each
/// directory component; mutators additionally require write+search on the
/// containing directory (this is the check that stops an unprivileged user
/// from unlinking /etc/passwd and recreating it).

/// \brief Look up a path and return its node.
/// \param path  absolute or cwd-relative path.
/// \param cred  credentials to check against; NULL means kernel context.
/// \param out   receives the node with one reference for the caller.
/// \return 0 on success, or a negative `VFS_E*` (e.g. -VFS_ENOENT).
int  vfs_lookup(const char *path, const cred_t *cred, vfs_node_t **out);

/// \brief Create a regular file at `path`, owned by the credential's ids.
/// \param path  absolute or cwd-relative path.
/// \param cred  credentials; the euid/egid own the new file, and NULL means
///              kernel context (root-owned).
/// \return 0 on success, or a negative `VFS_E*` (-VFS_EACCES without
///         write+search on the containing directory).
int  vfs_create(const char *path, const cred_t *cred);

/// \brief Create a directory at `path`, owned by the credential's ids.
/// \param path  absolute or cwd-relative path.
/// \param cred  credentials; the euid/egid own the new directory, and NULL
///              means kernel context (root-owned).
/// \return 0 on success, or a negative `VFS_E*` (-VFS_EEXIST when taken).
int  vfs_mkdir(const char *path, const cred_t *cred);

/// \brief Remove a file's name (the inode is freed with its last link).
/// \param path  absolute or cwd-relative path.
/// \param cred  credentials to check against; NULL means kernel context.
/// \return 0 on success, -VFS_EISDIR for a directory (use vfs_rmdir).
int  vfs_unlink(const char *path, const cred_t *cred);

/// \brief Remove an empty directory.
/// \param path  absolute or cwd-relative path.
/// \param cred  credentials to check against; NULL means kernel context.
/// \return 0 on success, -VFS_ENOTDIR for a regular file, -VFS_ENOTEMPTY
///         when entries remain; the root itself is refused.
int  vfs_rmdir(const char *path, const cred_t *cred);

/// \brief Rename or move `oldpath` to `newpath`.
///
/// Both containing directories must be writable by `cred`; an existing
/// regular file at the destination is replaced.
/// \param oldpath  source path.
/// \param newpath  destination path.
/// \param cred     credentials to check against; NULL means kernel context.
/// \return 0 on success (rename onto self is a successful no-op).
int  vfs_rename(const char *oldpath, const char *newpath, const cred_t *cred);

/// \brief Set the owner of the file at `path`.
/// \param path  absolute or cwd-relative path.
/// \param uid   new owner user id.
/// \param gid   new owner group id.
/// \param cred  credentials to check against; NULL means kernel context.
/// \return 0 on success, or a negative `VFS_E*`.
int  vfs_chown(const char *path, uint32_t uid, uint32_t gid, const cred_t *cred);

/// \brief Replace the permission bits of the file at `path`.
/// \param path  absolute or cwd-relative path.
/// \param mode  new low-12 permission bits.
/// \param cred  credentials to check against; NULL means kernel context.
/// \return 0 on success, or a negative `VFS_E*`.
int  vfs_chmod(const char *path, uint16_t mode, const cred_t *cred);

/// \brief Stat the file at `path`.
/// \param path  absolute or cwd-relative path.
/// \param out   receives the metadata.
/// \param cred  credentials to check against; NULL means kernel context.
/// \return 0 on success, -VFS_ENOENT when the path does not resolve.
int  vfs_stat(const char *path, vfs_stat_t *out, const cred_t *cred);

/// \brief Convenience size probe for kernel code.
/// \param path  absolute or cwd-relative path.
/// \param cred  credentials to check against; NULL means kernel context.
/// \return the file size, or UINT64_MAX on any error.
uint64_t vfs_file_size(const char *path, const cred_t *cred);

/// \brief List a directory's entries as "name\n" lines.
/// \param path   absolute or cwd-relative path.
/// \param cred   credentials; read permission on the directory is required.
/// \param buf    output buffer.
/// \param bufsz  size of `buf`; entries that do not fit are dropped.
/// \param flags  bit 0 includes "." and "..".
/// \return bytes written (0 for an empty directory or on error).
uint32_t vfs_listdir(const char *path, const cred_t *cred,
                     char *buf, uint32_t bufsz, uint32_t flags);

/// \brief Change the working directory of the current context.
///
/// The target must be a directory granting search permission, so
/// cwd-relative paths cannot sidestep the traversal checks elsewhere.
/// \param path  absolute or cwd-relative path.
/// \param cred  credentials to check against; NULL means kernel context.
/// \return 0 on success, or a negative `VFS_E*`.
int  vfs_chdir(const char *path, const cred_t *cred);

/// \brief Copy the working directory of the current context.
/// \param buf   output buffer, always NUL-terminated.
/// \param size  size of `buf`.
/// \return 0 on success, -VFS_EINVAL for a NULL/empty buffer.
int  vfs_getcwd(char *buf, uint32_t size);

/// \brief Report root-filesystem capacity.
/// \param[out] total_bytes  receives total capacity in bytes.
/// \param[out] free_bytes   receives free space in bytes.
void vfs_disk_stats(uint64_t *total_bytes, uint64_t *free_bytes);

/// \brief Report how the root filesystem's caches are doing.
///
/// Telemetry for the cache tests, and for telling a name that was resolved
/// again from one that was remembered.
/// \param[out] entries  name-cache entries currently held.
/// \param[out] lookups  lookups handed to the filesystem so far.
/// \param[out] hits     names answered from the name cache so far.
/// \param[out] nodes    inodes currently held in the inode cache.
void vfs_dcache_stats(uint32_t *entries, uint64_t *lookups, uint64_t *hits,
                      uint32_t *nodes);

/// \brief Log what the boot cost the disks, and how names were resolved.
///
/// The standing yardstick for the filesystem's I/O path (docs/fs.md 8.3.3):
/// a cache in the driver shows up here as a drop in sectors read.  The name
/// counts are the same kind of measure for the name cache: how many names
/// had to be looked up in their directory, how many were already known.
void vfs_report_boot_io(void);

#endif
