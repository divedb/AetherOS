#ifndef KERNEL_MEM_PMM_H
#define KERNEL_MEM_PMM_H

#include <stdbool.h>
#include <stdint.h>

#include "os/bootinfo.h"

#define PMM_ALLOC_FAILED UINT64_MAX

void pmm_init(const struct os_boot_info *boot_info);
uint64_t pmm_alloc_page(void);
/* Drops one reference on the page; it returns to the pool only when the
   last reference goes (allocations arrive with refcount 1, so a plain
   alloc/free pair behaves exactly as before). Reserved pages are rejected
   once the memmap is ready; mappings/TLB users must be retired before the
   last release. This is the physical-address counterpart of put_page(). */
void pmm_free_page(uint64_t physical_address);
uint64_t pmm_total_pages(void);
uint64_t pmm_free_pages(void);
bool pmm_address_in_range(uint64_t physical_address);

/* Firmware-derived range info for the memmap (mm/page.c).  Boot-time only:
   valid after pmm_init and unchanged for the kernel's lifetime. */
uint64_t pmm_managed_top(void);
uint64_t pmm_usable_range_count(void);
void pmm_usable_range(uint64_t index, uint64_t *start, uint64_t *end);
bool pmm_page_is_used(uint64_t physical_address);

#endif

