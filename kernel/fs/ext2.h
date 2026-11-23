#ifndef KERNEL_FS_EXT2_H
#define KERNEL_FS_EXT2_H

#include <stdbool.h>
#include <stdint.h>

#include "block/blkdev.h"
#include "fs/vfs.h"

typedef struct ext2_fs ext2_fs_t;

/* Mount an ext2 filesystem from `dev`.
   `part_offset_lba` is the partition start (sectors from device LBA 0).
   Returns non-NULL on success; caller must not free. */
ext2_fs_t *ext2_mount(blkdev_t *dev, uint64_t part_offset_lba);

/* Release a mounted filesystem handle (frees the scratch buffer + struct).
   Used to discard a trial mount that turned out not to be the root. */
void ext2_unmount(ext2_fs_t *fs);

/* Look up `path` (absolute, e.g. "/hello.txt") in the filesystem.
   On success fills `inode_out` with the inode number and returns true.
   Used by the root-detection probe; everything else goes through node ops. */
bool ext2_lookup(ext2_fs_t *fs, const char *path, uint32_t *inode_out);

/* The VFS side of the mount: the persistent root node (its ->sb points into
   the ext2_fs) and superblock-level services.  All inode operations are
   reached through the root's ops table — this header no longer exposes any
   path- or inode-number-based entry points to the rest of the kernel. */
vfs_node_t *ext2_vfs_root(ext2_fs_t *fs);
void ext2_vfs_disk_stats(vfs_sb_t *sb, uint64_t *total_bytes, uint64_t *free_bytes);

#endif
