#ifndef _AETHER_FS_STRUCT_H
#define _AETHER_FS_STRUCT_H

#include <stdint.h>

#include <aether/spinlock.h>

/// \file include/aether/fs_struct.h
///
/// \brief The refcounted filesystem-context object a task points at
/// (Linux fs_struct): today just the working directory.  AetherOS does
/// not share one fs_struct between tasks — fork clones it — so the
/// refcount is always 1; it exists so the lifetime is the same
/// put-when-done shape as files_struct, and so a future CLONE_FS has
/// its seam already cut.

#define FS_CWD_MAX 256

typedef struct fs_struct {
    uint32_t   refs;
    spinlock_t refs_lock;
    char       cwd[FS_CWD_MAX];
} fs_struct_t;

/// \brief Allocate a filesystem context (refs = 1, cwd "/").  NULL on OOM.
fs_struct_t *fs_alloc(void);

/// \brief fork()'s fs inheritance: a fresh fs_struct (refs = 1) with the
/// parent's cwd copied — later chdirs in either process stay private.
///
/// \param src Source context, or NULL for "/".
/// \return NULL on allocation failure.
fs_struct_t *fs_clone(const fs_struct_t *src);

/// \brief Take a reference.
fs_struct_t *fs_get(fs_struct_t *f);

/// \brief Drop a reference; at zero, frees the struct.  NULL-safe.
///
/// \param f F.
/// \return No value.
void fs_put(fs_struct_t *f);

/// \brief The kernel's own filesystem context — what vfs_resolve chdirs
/// against when there is no current process.  Immortal: replaces the old
/// s_kernel_cwd buffer.
fs_struct_t *fs_kernel(void);

#endif
