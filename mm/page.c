#include "mm/page.h"

#include <stddef.h>
#include <stdint.h>

#include <aether/panic.h>
#include "drivers/tty/serial/serial.h"
#include "mm/pmm.h"
#include <asm/vmm.h>
#include "os/bootinfo.h"

/// \brief The memmap lives in its own kernel-half region (PML4 slot 272, clear of
/// the direct map at 256, the heap at 288, and xHCI's MMIO at 320), mapped
/// page by page at boot -- Linux's vmemmap arrangement.  sizeof(struct page)
/// bytes per managed page: 32 MiB of metadata over a 4 GiB PFN span on x86-64.
#define MEMMAP_VIRT_BASE 0xffff880000000000ULL

static bool ready;
static uint64_t managed_top;
static uint64_t entry_count;

static struct page *page_for_pfn(uint64_t pfn)
{
	return (struct page *)(uintptr_t)(MEMMAP_VIRT_BASE +
					  pfn * sizeof(struct page));
}

bool page_ready(void)
{
	return __atomic_load_n(&ready, __ATOMIC_ACQUIRE);
}

struct page *pfn_to_page(uint64_t pfn)
{
	if (!page_ready() || pfn >= entry_count) {
		panic("page: PFN outside the memmap");
	}
	return page_for_pfn(pfn);
}

uint64_t page_to_pfn(const struct page *page)
{
	uint64_t address = (uint64_t)(uintptr_t)page;
	if (!page_ready() || address < MEMMAP_VIRT_BASE) {
		panic("page: descriptor outside the memmap");
	}
	uint64_t offset = address - MEMMAP_VIRT_BASE;
	if (offset % sizeof(struct page) != 0 ||
	    offset / sizeof(struct page) >= entry_count) {
		panic("page: invalid page descriptor");
	}
	return offset / sizeof(struct page);
}

static struct page *page_for_phys(uint64_t physical_address)
{
	if ((physical_address & (OS_PAGE_SIZE - 1U)) != 0) {
		panic("page: unaligned physical address");
	}
	return pfn_to_page(physical_address / OS_PAGE_SIZE);
}

uint64_t page_managed_top(void)
{
	return page_ready() ? managed_top : 0;
}

uint32_t page_count(const struct page *page)
{
	(void)page_to_pfn(page);
	return __atomic_load_n(&page->refcount, __ATOMIC_RELAXED);
}

bool page_is_reserved(const struct page *page)
{
	(void)page_to_pfn(page);
	return (__atomic_load_n(&page->flags, __ATOMIC_RELAXED) &
		PAGE_FLAG_RESERVED) != 0;
}

uint32_t page_refcount(uint64_t physical_address)
{
	return page_count(page_for_phys(physical_address));
}

uint32_t page_flags(uint64_t physical_address)
{
	return __atomic_load_n(&page_for_phys(physical_address)->flags,
			      __ATOMIC_RELAXED);
}

void page_mark_reserved(uint64_t physical_address)
{
	struct page *p = page_for_phys(physical_address);
	__atomic_fetch_or(&p->flags, PAGE_FLAG_RESERVED, __ATOMIC_RELAXED);
	__atomic_store_n(&p->usage, PAGE_USAGE_RESERVED, __ATOMIC_RELAXED);
}

bool page_get_unless_zero(struct page *page)
{
	if (page_is_reserved(page)) {
		return false;
	}
	uint32_t old = page_count(page);
	for (;;) {
		if (old == 0U) {
			return false;
		}
		if (old == UINT32_MAX) {
			panic("page: reference count overflow");
		}
		if (__atomic_compare_exchange_n(&page->refcount, &old, old + 1U,
				false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
			return true;
		}
	}
}

void get_page(struct page *page)
{
	if (!page_get_unless_zero(page)) {
		panic("page: get on a free or reserved page");
	}
}

void put_page(struct page *page)
{
	/// \brief The last put transfers ownership back to the allocator. Do not
	/// decrement here and then call pmm_free_page: that would drop twice.
	pmm_free_page(page_to_pfn(page) * OS_PAGE_SIZE);
}

void page_ref_get(uint64_t physical_address)
{
	get_page(page_for_phys(physical_address));
}

void page_note_alloc(uint64_t physical_address)
{
	if (!page_ready()) {
		return;
	}
	struct page *p = page_for_phys(physical_address);
	if (page_is_reserved(p)) {
		panic("page: allocation of a reserved page");
	}
	uint32_t old = 0;
	if (!__atomic_compare_exchange_n(&p->refcount, &old, 1U, false,
				__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
		panic("page: allocation handed out a live page");
	}
}

bool page_note_free(uint64_t physical_address)
{
	if (!page_ready()) {
		return true;
	}
	struct page *p = page_for_phys(physical_address);
	if (page_is_reserved(p)) {
		panic("page: release of a reserved page");
	}
	uint32_t old = page_count(p);
	for (;;) {
		if (old == 0U) {
			panic("page: refcount underflow (free without a reference)");
		}
		if (__atomic_compare_exchange_n(&p->refcount, &old, old - 1U,
				false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
			return old == 1U;
		}
	}
}

/// \brief One reserved range: [start, end) gets PAGE_FLAG_RESERVED but keeps the
/// refcount the derive pass assigned (live, just never hand-out-able).
///
/// \param start Start.
/// \param end End.
/// \return No value.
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
		page_for_pfn(pfn)->usage = PAGE_USAGE_RESERVED;
	}
}

void page_init(const struct os_boot_info *boot_info)
{
	if (page_ready()) {
		panic("page: memmap initialized twice");
	}
	managed_top = pmm_managed_top();
	entry_count = managed_top / OS_PAGE_SIZE;
	if (managed_top == 0) {
		panic("page: the PMM manages no memory");
	}

	/// \brief Backing pages come from the PMM before refcounts exist (page_note_alloc
	/// no-ops until `ready`), so the derive pass below is what accounts them:
	/// each is bitmap-used inside a usable range and therefore ends up live.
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

	/// \brief Derive every page's state from the bitmap:
	/// - used inside a usable range  -> refcount 1 (a live boot allocation:
	/// kernel image, bootloader page tables and info, these backing pages)
	/// - free inside a usable range  -> refcount 0
	/// - outside any usable range    -> refcount 0 and PAGE_FLAG_RESERVED
	/// The whole span starts reserved, then usable ranges overwrite their
	/// entries, so firmware/MMIO holes keep the flag without needing a
	/// second walk to find them.
	for (uint64_t pfn = 0; pfn < entry_count; ++pfn) {
		page_for_pfn(pfn)->flags = PAGE_FLAG_RESERVED;
		page_for_pfn(pfn)->refcount = 0;
		page_for_pfn(pfn)->zone_id = 0;
		page_for_pfn(pfn)->usage = PAGE_USAGE_RESERVED;
		page_for_pfn(pfn)->order = 0;
		page_for_pfn(pfn)->owner.free.next = NULL;
		page_for_pfn(pfn)->owner.free.prev = NULL;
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
			p->usage = p->refcount ? PAGE_USAGE_ALLOCATED : PAGE_USAGE_FREE;
		}
	}

	/// \brief Live ranges the kernel must never treat as allocatable.
	mark_reserved(0, 0x100000ULL);                        ///< \brief low memory + trampoline
	mark_reserved(boot_info->kernel_phys_start,
		      boot_info->kernel_phys_end);           ///< \brief kernel image
	mark_reserved(boot_info->page_table_root,
		      boot_info->page_table_root + OS_PAGE_SIZE);  ///< \brief boot PML4

	/// \brief Metadata backing must stay live for the lifetime of the kernel.
	for (uint64_t i = 0; i < backing_pages; ++i) {
		uint64_t phys;
		if (!vmm_virt_to_phys(MEMMAP_VIRT_BASE + i * OS_PAGE_SIZE, &phys)) {
			panic("page: missing memmap backing");
		}
		mark_reserved(phys, phys + OS_PAGE_SIZE);
	}

	__atomic_store_n(&ready, true, __ATOMIC_RELEASE);

	serial_write("page: memmap entries=");
	serial_write_dec(entry_count);
	serial_write(" backing_pages=");
	serial_write_dec(backing_pages);
	serial_write("\n");
}
