#ifndef _AETHER_PIPE_FS_I_H
#define _AETHER_PIPE_FS_I_H

#include <stdbool.h>
#include <stdint.h>

#include <aether/fs.h>

/// \brief Create both ends of a pipe as open file descriptions.  Returns 0 on
/// success with one reference outstanding per end for the caller, or -1 if
/// the pipe table is full.
///
/// \param read_end Read end.
/// \param write_end Write end.
/// \return 0 on success with one reference outstanding per end for the caller, or -1 if the pipe table is full.
int vfs_pipe_pair(vfs_file_t **read_end, vfs_file_t **write_end);

/// \brief Which end of a pipe a description is — used by spawn to decide whether a
/// parent's descriptor may be inherited as the child's stdin/stdout.
///
/// \param f F.
/// \return Result of type bool.
bool pipe_file_is_read_end(vfs_file_t *f);
bool pipe_file_is_write_end(vfs_file_t *f);

#endif
