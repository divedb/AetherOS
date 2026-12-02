#include "mm/page.h"

#include <stddef.h>
#include <stdint.h>

#include "core/panic.h"
#include "drivers/tty/serial.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "os/bootinfo.h"

/* The memmap lives in its own kernel-half region (PML4 slot 272, clear of
   the direct map at 256, the heap at 288, and xHCI's MMIO at 320), mapped
   page by page at boot -- Linux's vmemmap arrangement.  sizeof(struct page)
   entries per managed page: 8 MiB of metadata on a 4 GiB machine. */
#define MEMMAP_VIRT_BASE 0xffff880000000000ULL

static bool ready;
static uint64_t managed_top;
static uint64_t entry_count;

static struct page *page_for_pfn(uint64_t pfn)
{
	return (struct page *)(uintptr_t)(MEMMAP_VIRT_BASE +
					  pfn * sizeof(struct page));
}

static struct page *page_for_phys(uint64_t physical_address)
{
	if (!ready || (physical_address & (OS_PAGE_SIZE - 1U)) != 0 ||
	    physical_address >= managed_top) {
		panic("page: metadata access outside the memmap");
	}
	return page_for_pfn(physical_address / OS_PAGE_SIZE);
}

bool page_ready(void)
{
	return ready;
}

uint64_t page_managed_top(void)
{
	return managed_top;
}

uint32_t page_refcount(uint64_t physical_address)
{
	return page_for_phys(physical_address)->refcount;
}

uint32_t page_flags(uint64_t physical_address)
{
	return page_for_phys(physical_address)->flags;
}

void page_ref_get(uint64_t physical_address)
{
	struct page *p = page_for_phys(physical_address);
	uint32_t old = __atomic_fetch_add(&p->refcount, 1U, __ATOMIC_SEQ_CST);
	if (old == 0U || old == UINT32_MAX) {
		panic("page: ref_get on an unreferenced or saturated page");
	}
}

void page_note_alloc(uint64_t physical_address)
{
	if (!ready) {
		return;
	}
	struct page *p = page_for_phys(physical_address);
	uint32_t old = __atomic_exchange_n(&p->refcount, 1U, __ATOMIC_SEQ_CST);
	if (old != 0U) {
		panic("page: allocation handed out a live page");
	}
}

bool page_note_free(uint64_t physical_address)
{
	if (!ready) {
		return true;
	}
	struct page *p = page_for_phys(physical_address);
	uint32_t old = __atomic_fetch_sub(&p->refcount, 1U, __ATOMIC_SEQ_CST);
	if (old == 0U) {
		panic("page: refcount underflow (free without a reference)");
	}
	return old == 1U;
}

/* One reserved range: [start, end) gets PAGE_FLAG_RESERVED but keeps the
   refcount the derive pass assigned (live, just never hand-out-able). */
static void mark_reserved(uint64_t start, uint64_t end)
{
	if (start >= managed_top) {
		return;
	}
	if (end > managed_top) {
		end = managed_top;
	}
	for (uint64_t pfn = start / OS_PAGE_SIZE; pfn < end / OS_PAGE_SIZE;
	     ++pfn) {
		page_for_pfn(pfn)->flags |= PAGE_FLAG_RESERVED;
	}
}

void page_init(const struct os_boot_info *boot_info)
{
	managed_top = pmm_managed_top();
	entry_count = managed_top / OS_PAGE_SIZE;
	if (managed_top == 0) {
		panic("page: the PMM manages no memory");
	}

	/* Backing pages come from the PMM before refcounts exist (page_note_alloc
	   no-ops until `ready`), so the derive pass below is what accounts them:
	   each is bitmap-used inside a usable range and therefore ends up live. */
	uint64_t backing_pages =
		(entry_count * sizeof(struct page) + OS_PAGE_SIZE - 1U) /
		OS_PAGE_SIZE;
	for (uint64_t i = 0; i < backing_pages; ++i) {
		uint64_t phys = pmm_alloc_page();
		if (phys == PMM_ALLOC_FAILED) {
			panic("page: memmap backing allocation exhausted the PMM");
		}
		if (!vmm_map(MEMMAP_VIRT_BASE + i * OS_PAGE_SIZE, phys,
			     VMM_WRITABLE | VMM_NX)) {
			panic("page: memmap mapping failed");
		}
	}

	/* Derive every page's state from the bitmap:
	   - used inside a usable range  -> refcount 1 (a live boot allocation:
	     kernel image, bootloader page tables and info, these backing pages)
	   - free inside a usable range  -> refcount 0
	   - outside any usable range    -> refcount 0 and PAGE_FLAG_RESERVED
	   The whole span starts reserved, then usable ranges overwrite their
	   entries, so firmware/MMIO holes keep the flag without needing a
	   second walk to find them. */
	for (uint64_t pfn = 0; pfn < entry_count; ++pfn) {
		page_for_pfn(pfn)->flags = PAGE_FLAG_RESERVED;
		page_for_pfn(pfn)->refcount = 0;
	}
	for (uint64_t i = 0; i < pmm_usable_range_count(); ++i) {
		uint64_t start = 0;
		uint64_t end = 0;
		pmm_usable_range(i, &start, &end);
		for (uint64_t pfn = start / OS_PAGE_SIZE; pfn < end / OS_PAGE_SIZE;
		     ++pfn) {
			struct page *p = page_for_pfn(pfn);
			p->flags = 0;
			p->refcount = pmm_page_is_used(pfn * OS_PAGE_SIZE) ? 1U : 0U;
		}
	}

	/* Live ranges the kernel must never treat as allocatable. */
	mark_reserved(0, 0x100000ULL);                        /* low memory + trampoline */
	mark_reserved(boot_info->kernel_phys_start,
		      boot_info->kernel_phys_end);           /* kernel image */
	mark_reserved(boot_info->page_table_root,
		      boot_info->page_table_root + OS_PAGE_SIZE);  /* boot PML4 */

	__atomic_store_n(&ready, true, __ATOMIC_RELEASE);

	serial_write("page: memmap entries=");
	serial_write_dec(entry_count);
	serial_write(" backing_pages=");
	serial_write_dec(backing_pages);
	serial_write("\n");
}
