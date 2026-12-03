#ifndef KERNEL_MM_PAGE_H
#define KERNEL_MM_PAGE_H

#include <stdbool.h>
#include <stdint.h>

#include "os/bootinfo.h"

/* Per-page metadata: the kernel's memmap, Linux's `struct page` in
   miniature.  One entry per managed PFN, living in a dedicated kernel-half
   region (a vmemmap) rather than inside the page bytes, so free pages carry
   no allocator-readable metadata and the layout survives future fields.
   See docs/mm-linux-alignment-plan.md. The refcount is
   the currency every later sharing feature -- CoW, file mappings, page-cache
   pinning -- pays with; buddy and per-CPU lists own free descriptors. */

#define PAGE_FLAG_RESERVED 0x00000001u

/* Allocator state, protected by allocator ownership/locks. Only the head
   of a high-order allocation has references; tails cannot be freed alone. */
enum page_usage {
	PAGE_USAGE_FREE,
	PAGE_USAGE_ALLOCATED,
	PAGE_USAGE_RESERVED,
	PAGE_USAGE_BUDDY,
	PAGE_USAGE_PCP,
	PAGE_USAGE_TAIL,
};

struct page {
	uint32_t refcount;   /* private: use get/put/count helpers */
	uint32_t flags;      /* private: boot-initialized PAGE_FLAG_* */
	uint16_t zone_id;    /* immutable after buddy initialization */
	uint16_t usage;      /* enum page_usage */
	uint32_t order;      /* allocated or buddy head only */
	union {
		struct {
			struct page *next;
			struct page *prev;
		} free;             /* buddy / per-CPU lists */
		uint64_t head_pfn;   /* allocated tail only */
	} owner;
};

/* Build the memmap over everything the PMM manages.  Runs after vmm_init
   (the region is mapped with vmm_map) and before heap_init (the first
   post-boot allocation consumer).  Boot-time allocations made before this
   point are reconciled afterwards: a page the bitmap calls used inside a
   usable range starts with refcount 1. */
void page_init(const struct os_boot_info *boot_info);

/* True once page_init has finished; the page_note_* hooks no-op before. */
bool page_ready(void);

/* Descriptor conversions validate readiness, bounds and alignment. A PFN
   inside the span can describe a reserved hole; conversion does not acquire
   ownership or imply that the page is allocatable. */
struct page *pfn_to_page(uint64_t pfn);
uint64_t page_to_pfn(const struct page *page);

/* Each allocated page starts with one reference. get_page requires an
   existing reference or an external lock protecting the owner's lookup.
   put_page drops one reference and returns the page to the PMM at zero.
   Reserved pages cannot be acquired or released through these APIs.
   For high-order allocations these APIs accept only the head descriptor;
   its last put returns the entire block. Remove mappings and finish
   required TLB invalidation before the last put. */
void get_page(struct page *page);
void put_page(struct page *page);

/* Returns false for a zero-ref or reserved page, without changing it.
   Saturation panics before modification. This does NOT make stale pointers
   safe: memmap descriptors persist across page reuse, so callers must still
   stabilize the identity of the owner they looked up (e.g. with its lock). */
bool page_get_unless_zero(struct page *page);

/* Atomic snapshots, not ownership or synchronization for page contents. */
uint32_t page_count(const struct page *page);
bool page_is_reserved(const struct page *page);

/* Compatibility wrapper for callers holding physical addresses. */
void page_ref_get(uint64_t physical_address);

/* Debug/test accessors. */
uint32_t page_refcount(uint64_t physical_address);
uint32_t page_flags(uint64_t physical_address);

/* First byte above the PFN span the memmap covers.  The indexing arithmetic
   itself has no 64 GiB ceiling -- extending coverage later only means
   mapping more backing pages (the early direct map is the current limit). */
uint64_t page_managed_top(void);

/* PMM-internal: stamp a fresh allocation (refcount 1) and observe a free
   (decrement). Allocation requires exclusive allocator ownership; free
   requires an owned reference. The last decrement transfers ownership to the allocator.
   Both no-op until page_init has run, so boot-time allocations need no
   special casing. */
void page_note_alloc(uint64_t physical_address);
bool page_note_free(uint64_t physical_address);

#endif
