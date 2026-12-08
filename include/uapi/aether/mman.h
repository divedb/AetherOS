#ifndef _UAPI_AETHER_MMAN_H
#define _UAPI_AETHER_MMAN_H

/// \file include/uapi/aether/mman.h
///
/// \brief Protection and mapping flags for mmap(2)/mprotect(2) (Linux values).

#define PROT_NONE     0x0U
#define PROT_READ     0x1U
#define PROT_WRITE    0x2U
#define PROT_EXEC     0x4U

#define MAP_SHARED    0x01U
#define MAP_PRIVATE   0x02U
#define MAP_FIXED     0x10U
#define MAP_ANONYMOUS 0x20U
#define MAP_ANON      MAP_ANONYMOUS

#endif
