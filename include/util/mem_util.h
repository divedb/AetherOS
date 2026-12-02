#ifndef UTIL_MEM_UTIL_H
#define UTIL_MEM_UTIL_H

#include <stdint.h>

/* Shared by the bootloader and the kernel (both compile with -Iinclude).
 * Header-only: the loops are tiny and inline, so there is nothing a .c
 * file could hold.
 *
 * The split with the kernel's own primitives is deliberate: the kernel's
 * memset/memcpy/memmove/memcmp (kernel/lib/string.c) are word-wide,
 * optimized, and named after the C standard because the compiler emits
 * calls to memcpy for large struct copies even under -fno-builtin -- they
 * must stay.  These mem_set/mem_copy are the freestanding fill/copy pair
 * for programs without a libc (today the bootloader); the kernel does not
 * call them. */

/// \brief Fill `count` bytes at `dest` with `(uint8_t)value`.
/// \return `dest`.
static inline void *mem_set(void *dest, int value, uint64_t count)
{
    uint8_t *out = dest;
    for (uint64_t i = 0; i < count; ++i) {
        out[i] = (uint8_t)value;
    }
    return dest;
}

/// \brief Copy `count` bytes from `src` to `dest`.
///
/// The regions must not overlap; there is no memmove.
/// \return `dest`.
static inline void *mem_copy(void *dest, const void *src, uint64_t count)
{
    uint8_t       *out = dest;
    const uint8_t *in  = src;
    for (uint64_t i = 0; i < count; ++i) {
        out[i] = in[i];
    }
    return dest;
}

#endif
