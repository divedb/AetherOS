#ifndef BOOT_X86_64_UEFI_UTIL_H
#define BOOT_X86_64_UEFI_UTIL_H

#include <stdint.h>

/* Freestanding helpers of the bootloader: the memory and alignment
 * primitives it needs before any library exists.  They are deliberately
 * private to this program -- the kernel has its own (kernel/lib/string.c,
 * size_t-based), and the two must not share code across the loader/kernel
 * boundary.  EFI-typed helpers (console, GUID equality) stay in main.c
 * beside the EFI protocol definitions they close over. */

/// \brief Fill `count` bytes at `dest` with `(uint8_t)value`.
/// \return `dest`.
void *mem_set(void *dest, int value, uint64_t count);

/// \brief Copy `count` bytes from `src` to `dest`.
///
/// The regions must not overlap; there is no memmove.
/// \return `dest`.
void *mem_copy(void *dest, const void *src, uint64_t count);

/// \brief Round `value` down to a multiple of `alignment`.
///
/// `alignment` must be a power of two.
uint64_t align_down(uint64_t value, uint64_t alignment);

/// \brief Round `value` up to a multiple of `alignment`.
///
/// `alignment` must be a power of two.
uint64_t align_up(uint64_t value, uint64_t alignment);

#endif
