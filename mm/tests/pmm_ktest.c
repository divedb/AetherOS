#include <aether/ktest/ktest.h>

#include <stdint.h>

#include <aether/page.h>
#include <aether/pmm.h>
#include <asm/vmm.h>

void test_pmm_run(void)
{
	ktest_suite("pmm");

	uint64_t before = pmm_free_pages();

	/// \brief basic alloc/free round-trip
	uint64_t page = pmm_alloc_page();
	KTEST_ASSERT(page != PMM_ALLOC_FAILED);
	KTEST_ASSERT(pmm_address_in_range(page));
	KTEST_ASSERT(pmm_free_pages() == before - 1U);
	pmm_free_page(page);
	KTEST_ASSERT(pmm_free_pages() == before);

	/// \brief multiple allocs produce distinct, in-range addresses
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

	/// \brief address_in_range: known-good and known-bad
	KTEST_ASSERT(pmm_address_in_range(0x1000U));
	KTEST_ASSERT(!pmm_address_in_range(UINT64_MAX));

	/// \brief refcounts: a page outlives its allocator's free

	uint64_t rp = pmm_alloc_page();
	KTEST_ASSERT(rp != PMM_ALLOC_FAILED);
	KTEST_ASSERT(page_refcount(rp) == 1U);

	page_ref_get(rp);
	KTEST_ASSERT(page_refcount(rp) == 2U);

	uint64_t refs_free = pmm_free_pages();
	pmm_free_page(rp);   ///< \brief drops the allocation's ref; one is outstanding
	KTEST_ASSERT(page_refcount(rp) == 1U);
	KTEST_ASSERT(pmm_free_pages() == refs_free);   ///< \brief not pooled yet
	pmm_free_page(rp);   ///< \brief last reference: back to the pool
	KTEST_ASSERT(page_refcount(rp) == 0U);
	KTEST_ASSERT(pmm_free_pages() == refs_free + 1U);

	/// \brief Firmware and boot-time-owned pages are flagged reserved: the low page
	/// (realmode trampoline home) and the boot PML4 the loader handed over.
	KTEST_ASSERT((page_flags(0x0ULL) & PAGE_FLAG_RESERVED) != 0);
	KTEST_ASSERT((page_flags(vmm_pml4_phys()) & PAGE_FLAG_RESERVED) != 0);
	/// \brief Descriptor identity and mixed pointer/physical-address ownership.
	rp = pmm_alloc_page();
	KTEST_ASSERT(rp != PMM_ALLOC_FAILED);
	if (rp == PMM_ALLOC_FAILED) {
		return;
	}
	struct page *desc = pfn_to_page(rp / OS_PAGE_SIZE);
	KTEST_ASSERT(page_to_pfn(desc) * OS_PAGE_SIZE == rp);
	KTEST_ASSERT(!page_is_reserved(desc));
	KTEST_ASSERT(page_count(desc) == 1U);
	get_page(desc);
	KTEST_ASSERT(page_get_unless_zero(desc));
	KTEST_ASSERT(page_count(desc) == 3U);
	refs_free = pmm_free_pages();
	put_page(desc);
	pmm_free_page(rp);
	KTEST_ASSERT(page_count(desc) == 1U);
	KTEST_ASSERT(pmm_free_pages() == refs_free);
	put_page(desc);
	KTEST_ASSERT(page_count(desc) == 0U);
	KTEST_ASSERT(pmm_free_pages() == refs_free + 1U);

	/// \brief No intervening allocation: the freed descriptor still identifies
	/// this free page. A failed speculative get must not resurrect it.
	KTEST_ASSERT(!page_get_unless_zero(desc));
	KTEST_ASSERT(page_count(desc) == 0U);
	KTEST_ASSERT(pmm_free_pages() == refs_free + 1U);

	struct page *reserved = pfn_to_page(0);
	uint32_t reserved_refs = page_count(reserved);
	KTEST_ASSERT(page_is_reserved(reserved));
	KTEST_ASSERT(!page_get_unless_zero(reserved));
	KTEST_ASSERT(page_count(reserved) == reserved_refs);
	KTEST_ASSERT(page_to_pfn(pfn_to_page(page_managed_top() /
					  OS_PAGE_SIZE - 1U)) ==
		     page_managed_top() / OS_PAGE_SIZE - 1U);

}
