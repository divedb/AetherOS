#ifndef KERNEL_PROC_FD_H
#define KERNEL_PROC_FD_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/vfs.h"

#define MAX_FDS 32

/// \brief A process's descriptor table: each slot holds a reference to an open file
/// description (vfs_file_t).  Every kind of descriptor — regular file, pipe,
/// socket, console — is the same type, dispatched through its fops; there is
/// no per-type tag to switch on.  Slots 0/1/2 are stdio: a fresh process gets
/// the console there, and a spawning parent can replace them with pipe ends.
typedef struct {
    vfs_file_t *fds[MAX_FDS];   ///< \brief NULL = free
} fd_table_t;

void fd_table_init(fd_table_t *t);

/// \brief Install `f` in the lowest free slot >= 3 and return it.  Takes ownership
/// of one reference to `f` (drop the caller's with vfs_file_put, or hand over
/// the one from a creating call).  Returns -1 if the table is full.
///
/// \param t T.
/// \param f F.
/// \return -1 if the table is full.
int fd_install(fd_table_t *t, vfs_file_t *f);

/// \brief Install `f` at a specific slot (stdio replacement during spawn).  Any file
/// already there is released.  Takes ownership of one reference.
///
/// \param t T.
/// \param slot Slot index.
/// \param f F.
/// \return Result of type int.
int fd_install_at(fd_table_t *t, int slot, vfs_file_t *f);

/// \brief Borrow the description at `fd` (increments its refcount); release with
/// vfs_file_put.  Returns NULL for an out-of-range or free slot.
///
/// \param t T.
/// \param fd Fd.
/// \return NULL for an out-of-range or free slot.
vfs_file_t *fd_get(fd_table_t *t, int fd);

/// \brief Release the slot and drop its reference.  Returns -1 for a free slot.
///
/// \param t T.
/// \param fd Fd.
/// \return -1 for a free slot.
int fd_close(fd_table_t *t, int fd);

/// \brief fork()'s descriptor inheritance: copy every occupied slot from src
/// to dst, taking a fresh reference on each description so the two processes
/// share the open file (and its position/pipe end), not just the number.
/// dst must be freshly initialized (empty).
///
/// \param dst Destination table (empty).
/// \param src Source table.
/// \return No value.
void fd_table_clone(fd_table_t *dst, const fd_table_t *src);

#endif
