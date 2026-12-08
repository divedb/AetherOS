#ifndef _UAPI_AETHER_STAT_H
#define _UAPI_AETHER_STAT_H

#include <stdint.h>

/// \file include/uapi/aether/stat.h
///
/// \brief File metadata layout and mode bits crossing the stat(2) syscall ABI.

struct stat {
    uint16_t st_mode;
    uint16_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t st_size;
    uint32_t st_mtime;
};

_Static_assert(sizeof(struct stat) == 20, "struct stat ABI size");

#define S_IFMT     0xf000u
#define S_IFDIR    0x4000u
#define S_IFREG    0x8000u
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)

#endif
