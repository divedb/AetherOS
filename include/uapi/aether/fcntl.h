#ifndef _UAPI_AETHER_FCNTL_H
#define _UAPI_AETHER_FCNTL_H

/// \file include/uapi/aether/fcntl.h
///
/// \brief Open flags shared across the open(2) syscall ABI (Linux values).

#define O_RDONLY 0x0000  ///< Read-only access.
#define O_WRONLY 0x0001  ///< Write-only access.
#define O_RDWR   0x0002  ///< Read/write access.
#define O_CREAT  0x0040  ///< Create file if it does not exist.
#define O_TRUNC  0x0200  ///< Truncate existing regular file to zero.
#define O_APPEND 0x0400  ///< Position every write at end of file.

#endif
