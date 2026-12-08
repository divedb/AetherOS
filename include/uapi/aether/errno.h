#ifndef _UAPI_AETHER_ERRNO_H
#define _UAPI_AETHER_ERRNO_H

/// \file include/uapi/aether/errno.h
///
/// \brief Positive errno numbers (Linux values).  Syscalls return them negated.

#define EPERM        1   ///< Operation not permitted.
#define ENOENT       2   ///< No such file or directory.
#define ESRCH        3   ///< No such process.
#define EIO          5   ///< I/O error.
#define EBADF        9   ///< Bad file descriptor.
#define EAGAIN       11  ///< Try again / resource temporarily unavailable.
#define ENOMEM       12  ///< Out of memory.
#define EACCES       13  ///< Permission denied.
#define EFAULT       14  ///< Bad user-space address.
#define EEXIST       17  ///< File exists.
#define ENOTDIR      20  ///< Not a directory.
#define EISDIR       21  ///< Is a directory.
#define EINVAL       22  ///< Invalid argument.
#define EMFILE       24  ///< Too many open files.
#define EFBIG        27  ///< File too large.
#define ENOSPC       28  ///< No space left on device.
#define EPIPE        32  ///< Broken pipe.
#define ERANGE       34  ///< Numerical result out of range.
#define ENAMETOOLONG 36  ///< File name too long.
#define ENOSYS       38  ///< Function not implemented.
#define ENOTEMPTY    39  ///< Directory not empty.

#endif
