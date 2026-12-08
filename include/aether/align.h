#ifndef _AETHER_ALIGN_H
#define _AETHER_ALIGN_H

#include <stdint.h>

/* Shared by the bootloader and the kernel (both compile with -Iinclude).
 * Header-only: every helper is a one-line expression, so there is nothing
 * a .c file could hold, and no build-system entry to keep in step.  The
 * kernel's equivalents for memory fill/copy live in lib/string.c;
 * see arch/x86/boot/efi/string.h for that split. */

/// \brief Round `value` down to a multiple of `alignment`.
///
/// `alignment` must be a power of two.
static inline uint64_t align_down(uint64_t value, uint64_t alignment)
{
    return value & ~(alignment - 1ULL);
}

/// \brief Round `value` up to a multiple of `alignment`.
///
/// `alignment` must be a power of two.
static inline uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1ULL) & ~(alignment - 1ULL);
}

#endif
