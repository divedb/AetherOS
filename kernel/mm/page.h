#ifndef KERNEL_MM_PAGE_H
#define KERNEL_MM_PAGE_H

#include <stdbool.h>
#include <stdint.h>

#include "os/bootinfo.h"

/* Per-page metadata: the kernel's memmap, Linux's `struct page` in
   miniature.  One entry per managed PFN, living in a dedicated kernel-half
   region (a vmemmap) rather than inside the page bytes, so free pages carry
   no allocator-readable metadata and the layout survives future fields.
   Phase 0 of the MM plan (docs/mm-linux-alignment-plan.md): the refcount is
   the currency every later sharing feature -- CoW, file mappings, page-cache
   pinning -- pays with; the bitmap PMM stays the allocator underneath. */

#define PAGE_FLAG_RESERVED 0x00000001u

struct page {
	uint32_t refcount;   /* references holding this page live */
	uint32_t flags;      /* PAGE_FLAG_* */
};

/* Build the memmap over everything the PMM manages.  Runs after vmm_init
   (the region is mapped with vmm_map) and before heap_init (the first
   post-boot allocation consumer).  Boot-time allocations made before this
   point are reconciled afterwards: a page the bitmap calls used inside a
   usable range starts with refcount 1. */
void page_init(const struct os_boot_info *boot_info);

/* True once page_init has finished; the page_note_* hooks no-op before. */
bool page_ready(void);

/* Take an extra reference on a page, for a caller that did not allocate it
   (a future sharer: CoW parent, page-cache mapping).  Panics on a zero or
   saturated refcount -- a reference to a freed page is a use-after-free in
   the making.  Dropping a reference is pmm_free_page: it decrements and
   returns the page to the pool only at zero, so every existing owner
   calling it once keeps working unchanged. */
void page_ref_get(uint64_t physical_address);

/* Debug/test accessors. */
uint32_t page_refcount(uint64_t physical_address);
uint32_t page_flags(uint64_t physical_address);

/* First byte above the PFN span the memmap covers.  The indexing arithmetic
   itself has no 64 GiB ceiling -- extending coverage later only means
   mapping more backing pages (the early direct map is the current limit). */
uint64_t page_managed_top(void);

/* PMM-internal: stamp a fresh allocation (refcount 1) and observe a free
   (decrement).  Both no-op until page_init has run, so boot-time
   allocations before the memmap exists need no special casing. */
void page_note_alloc(uint64_t physical_address);
bool page_note_free(uint64_t physical_address);

#endif
