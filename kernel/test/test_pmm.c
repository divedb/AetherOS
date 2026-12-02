#include "test/ktest.h"

#include <stdint.h>

#include "mm/page.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

void test_pmm_run(void)
{
	ktest_suite("pmm");

	uint64_t before = pmm_free_pages();

	/* basic alloc/free round-trip */
	uint64_t page = pmm_alloc_page();
	KTEST_ASSERT(page != PMM_ALLOC_FAILED);
	KTEST_ASSERT(pmm_address_in_range(page));
	KTEST_ASSERT(pmm_free_pages() == before - 1U);
	pmm_free_page(page);
	KTEST_ASSERT(pmm_free_pages() == before);

	/* multiple allocs produce distinct, in-range addresses */
	uint64_t pages[16];
	for (uint64_t i = 0; i < 16U; ++i) {
		pages[i] = pmm_alloc_page();
		KTEST_ASSERT(pages[i] != PMM_ALLOC_FAILED);
		KTEST_ASSERT(pmm_address_in_range(pages[i]));
	}
	for (uint64_t i = 0; i < 16U; ++i) {
		for (uint64_t j = i + 1U; j < 16U; ++j) {
			KTEST_ASSERT(pages[i] != pages[j]);
		}
	}
	for (uint64_t i = 0; i < 16U; ++i) {
		pmm_free_page(pages[i]);
	}
	KTEST_ASSERT(pmm_free_pages() == before);

	/* address_in_range: known-good and known-bad */
	KTEST_ASSERT(pmm_address_in_range(0x1000U));
	KTEST_ASSERT(!pmm_address_in_range(UINT64_MAX));

	/* --- refcounts: a page outlives its allocator's free --- */

	uint64_t rp = pmm_alloc_page();
	KTEST_ASSERT(rp != PMM_ALLOC_FAILED);
	KTEST_ASSERT(page_refcount(rp) == 1U);

	page_ref_get(rp);
	KTEST_ASSERT(page_refcount(rp) == 2U);

	uint64_t refs_free = pmm_free_pages();
	pmm_free_page(rp);   /* drops the allocation's ref; one is outstanding */
	KTEST_ASSERT(page_refcount(rp) == 1U);
	KTEST_ASSERT(pmm_free_pages() == refs_free);   /* not pooled yet */
	pmm_free_page(rp);   /* last reference: back to the pool */
	KTEST_ASSERT(page_refcount(rp) == 0U);
	KTEST_ASSERT(pmm_free_pages() == refs_free + 1U);

	/* Firmware and boot-time-owned pages are flagged reserved: the low page
	   (realmode trampoline home) and the boot PML4 the loader handed over. */
	KTEST_ASSERT((page_flags(0x0ULL) & PAGE_FLAG_RESERVED) != 0);
	KTEST_ASSERT((page_flags(vmm_pml4_phys()) & PAGE_FLAG_RESERVED) != 0);
}
