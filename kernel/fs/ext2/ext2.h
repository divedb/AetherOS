#ifndef KERNEL_FS_EXT2_H
#define KERNEL_FS_EXT2_H

#include <stdbool.h>
#include <stdint.h>

#include "block/blkdev.h"
#include "fs/vfs.h"

/// \file kernel/fs/ext2/ext2.h
///
/// \brief The ext2 driver's registration hook.
///
/// Everything the driver exposes to the rest of the kernel is the
/// file_system_type it registers; mount probing, inode caching, and the page
/// cache are core services.  ext2_init() must run before vfs_init().

/// \brief The driver's private mount handle (defined in ext2.c).
typedef struct ext2_fs ext2_fs_t;

/// \brief The registered filesystem type.
///
/// Non-static in ext2.c so the kernel's own tests can mount private
/// instances (on a ramblk) without going through the root-mount probing
/// in vfs.c.  Everything else should reach ext2 through the registry.
extern vfs_fs_type_t ext2_fs_type;

/// \brief Register the ext2 filesystem type with the VFS.
void ext2_init(void);

#endif
