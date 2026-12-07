#include "test/ktest.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lib/string.h"
#include "mm/mm.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define P OS_PAGE_SIZE

static bool pte_is(struct mm *mm, uint64_t virt, uint64_t want,
	uint64_t mask)
{
	uint64_t raw = 0;
	return vmm_space_pte_peek(mm->pgd, virt, &raw) &&
		(raw & mask) == want;
}

static uint64_t pte_phys(struct mm *mm, uint64_t virt)
{
	uint64_t raw = 0;
	if (!vmm_space_pte_peek(mm->pgd, virt, &raw) || (raw & 0x1ULL) == 0) {
		return 0;
	}
	return raw & 0x000ffffffffff000ULL;
}

void test_mm_run(void)
{
	ktest_suite("mm");

	/* Warm the slab cache the mm/vma objects come from, and settle the
	 * per-CPU page lists into the buddy, so the free-page deltas below
	 * measure exactly what this suite does.  Slab pages never return to
	 * the PMM while their cache lives, and an empty PCP refills a whole
	 * batch on the next allocation -- both would corrupt a bare delta.
	 * Four non-adjacent VMAs warm enough objects that the suite's own
	 * allocations (mm + VMAs + splits) never grow the cache again. */
	{
		struct mm *warm = mm_alloc();
		KTEST_ASSERT(warm != NULL);
		if (warm) {
			for (unsigned i = 0; i < 4U; ++i) {
				KTEST_ASSERT(mm_add_vma(warm,
					0x1000 + (2U * i) * P, P, VM_READ));
			}
			mm_put(warm);
		}
		pmm_drain_pcp();
	}

	uint64_t before = pmm_free_pages();
	uint64_t zero = mm_zero_page_phys();
	KTEST_ASSERT(zero != 0);

	/* ---- lifecycle + VMA list ---- */
	struct mm *mm = mm_alloc();
	KTEST_ASSERT(mm != NULL);
	if (!mm) return;
	/* The PML4 is the one page mm_alloc takes; every delta below is
	 * measured against the space existing. */
	before = pmm_free_pages();
	KTEST_ASSERT(mm->users == 1);
	KTEST_ASSERT(mm->pgd != 0 && mm->pgd != vmm_pml4_phys());
	KTEST_ASSERT(mm->resident == 0);
	KTEST_ASSERT(vma_find(mm, 0x1000) == NULL);

	KTEST_ASSERT(mm_add_vma(mm, 0x100000, P, VM_READ));
	KTEST_ASSERT(vma_find(mm, 0x100000) != NULL);
	KTEST_ASSERT(vma_find(mm, 0x100000 + P) == NULL);  /* end is exclusive */

	/* Adjacent same-flags ranges merge into one VMA. */
	KTEST_ASSERT(mm_add_vma(mm, 0x100000 + P, P, VM_READ));
	{
		const struct vma *v = vma_find(mm, 0x100000 + P - 1);
		KTEST_ASSERT(v != NULL && v->start == 0x100000 &&
			v->end == 0x100000 + 2 * P);
	}
	/* Overlap is refused. */
	KTEST_ASSERT(!mm_add_vma(mm, 0x100000 + P, P, VM_READ));
	KTEST_ASSERT(!mm_add_vma(mm, 0x100000, 2 * P, VM_READ));

	/* Reference counting. */
	mm_get(mm);
	KTEST_ASSERT(mm->users == 2);
	mm_put(mm);
	KTEST_ASSERT(mm->users == 1);

	/* ---- anonymous VMAs are entirely lazy ---- */
	uint64_t anon = 0x200000;
	KTEST_ASSERT(mm_map_anon_range(mm, anon, 3 * P, VM_READ | VM_WRITE));
	KTEST_ASSERT(mm->resident == 0);
	KTEST_ASSERT(pte_phys(mm, anon) == 0);
	uint64_t after_lazy = pmm_free_pages();
	KTEST_ASSERT(after_lazy == before);  /* nothing allocated at all */
	/* Overlap-refusal leaves nothing behind. */
	KTEST_ASSERT(!mm_map_anon_range(mm, anon, P, VM_READ));
	KTEST_ASSERT(mm->resident == 0);

	/* ---- read fault: the shared zero page, read-only ---- */
	KTEST_ASSERT(mm_fault(mm, anon + 0x100, 0, anon));
	KTEST_ASSERT(mm->resident == 1);
	uint64_t after_zero1 = pmm_free_pages();
	/* The zero page is shared, but the first fault into a fresh 2 MiB
	 * range can take the intermediate page tables. */
	KTEST_ASSERT(after_zero1 == before || after_zero1 == before - 3);
	KTEST_ASSERT(pte_phys(mm, anon) == zero);
	KTEST_ASSERT(pte_is(mm, anon, VMM_USER | VMM_NX,
		VMM_WRITABLE | VMM_USER | VMM_NX));
	/* A second read fault, another page: zero pages only, no new tables. */
	KTEST_ASSERT(mm_fault(mm, anon + P + 8, 0, anon));
	KTEST_ASSERT(mm->resident == 2);
	uint64_t after_zero2 = pmm_free_pages();
	KTEST_ASSERT(after_zero2 == after_zero1);
	KTEST_ASSERT(pte_phys(mm, anon + P) == zero);
	/* Refault on a mapped page is spurious and changes nothing. */
	KTEST_ASSERT(mm_fault(mm, anon + 0x100, 0, anon));
	KTEST_ASSERT(mm->resident == 2);

	/* ---- write fault: a private zeroed page ---- */
	{
		pmm_drain_pcp();
		uint64_t free_w = pmm_free_pages();
		KTEST_ASSERT(mm_fault(mm, anon + 2 * P, 2, anon));
		pmm_drain_pcp();
		KTEST_ASSERT(mm->resident == 3);
		/* The data page for sure; possibly a first-touch table page. */
		KTEST_ASSERT(pmm_free_pages() <= free_w - 1);
		uint64_t priv = pte_phys(mm, anon + 2 * P);
		KTEST_ASSERT(priv != 0 && priv != zero);
		KTEST_ASSERT(pte_is(mm, anon + 2 * P,
			VMM_WRITABLE | VMM_USER | VMM_NX,
			VMM_WRITABLE | VMM_USER | VMM_NX));
		/* The page is zero-filled: read it through the direct map. */
		volatile uint8_t *dm = (volatile uint8_t *)(uintptr_t)
			(vmm_direct_map_base() + priv);
		KTEST_ASSERT(dm[0] == 0 && dm[P - 1] == 0);
		dm[0] = 0x5a;
		KTEST_ASSERT(dm[0] == 0x5a);
	}

	/* ---- write fault onto a zero-page mapping: CoW ---- */
	{
		pmm_drain_pcp();
		uint64_t free_c = pmm_free_pages();
		uint64_t resident_c = mm->resident;
		KTEST_ASSERT(mm_fault(mm, anon + P + 8, 2, anon));
		pmm_drain_pcp();
		/* One PTE replaced by one PTE. */
		KTEST_ASSERT(mm->resident == resident_c);
		KTEST_ASSERT(pmm_free_pages() <= free_c - 1);
		uint64_t priv = pte_phys(mm, anon + P);
		KTEST_ASSERT(priv != 0 && priv != zero);
		KTEST_ASSERT(pte_is(mm, anon + P,
			VMM_WRITABLE | VMM_USER | VMM_NX,
			VMM_WRITABLE | VMM_USER | VMM_NX));
	}

	/* ---- denied faults fall through to the kill ---- */
	KTEST_ASSERT(mm_protect_range(mm, anon, P, VM_READ));
	KTEST_ASSERT(!mm_fault(mm, anon, 2, anon));    /* write to RO VMA */
	KTEST_ASSERT(!mm_fault(mm, anon, 0x10, anon)); /* exec on non-exec VMA */
	KTEST_ASSERT(mm_fault(mm, anon, 0, anon));     /* read still resumes */
	KTEST_ASSERT(!mm_fault(mm, 0x900000, 0, anon));/* no VMA */
	KTEST_ASSERT(!mm_fault(NULL, anon, 0, anon));

	/* ---- unmap: private pages freed, the zero page retained ---- */
	{
		pmm_drain_pcp();
		uint64_t free_u = pmm_free_pages();
		mm_unmap_range(mm, anon, anon + 3 * P);
		pmm_drain_pcp();
		KTEST_ASSERT(mm->resident == 0);
		/* Exactly the two private pages come back; the zero page stays. */
		KTEST_ASSERT(pmm_free_pages() == free_u + 2);
		KTEST_ASSERT(pte_phys(mm, anon) == 0);
	}

	/* ---- the zero page is shared across address spaces ---- */
	{
		pmm_drain_pcp();
		uint64_t free_s = pmm_free_pages();
		struct mm *other = mm_alloc();
		KTEST_ASSERT(other != NULL);
		if (other) {
			KTEST_ASSERT(mm_map_anon_range(other, 0x300000, P, VM_READ));
			KTEST_ASSERT(mm_fault(other, 0x300000 + 4, 0, 0x300000));
			KTEST_ASSERT(pte_phys(other, 0x300000) == zero);
			KTEST_ASSERT(other->resident == 1);
			/* Only the space's page tables, no data pages. */
			KTEST_ASSERT(pmm_free_pages() >= free_s - 4);
			mm_put(other);
			pmm_drain_pcp();
			KTEST_ASSERT(pmm_free_pages() == free_s);
		}
	}

	/* ---- brk: lazy grow, materialize on write, shrink frees ---- */
	mm_set_brk_base(mm, 0x400000);
	KTEST_ASSERT(mm_brk(mm, 0) == 0x400000);
	KTEST_ASSERT(mm_brk(mm, 0x3fffff) == 0x400000);  /* below base refused */
	{
		pmm_drain_pcp();
		uint64_t free_b = pmm_free_pages();
		KTEST_ASSERT(mm_brk(mm, 0x400000 + P) == 0x400000 + P);
		pmm_drain_pcp();
		KTEST_ASSERT(mm->resident == 0);      /* growth maps nothing */
		KTEST_ASSERT(pmm_free_pages() == free_b);
		/* A write inside the heap materializes one page. */
		KTEST_ASSERT(mm_fault(mm, 0x400000 + 8, 2, 0x400000 + P));
		pmm_drain_pcp();
		KTEST_ASSERT(mm->resident == 1);
		KTEST_ASSERT(pmm_free_pages() <= free_b - 1);
		/* Shrink returns exactly the materialized data page. */
		uint64_t free_g = pmm_free_pages();
		KTEST_ASSERT(mm_brk(mm, 0x400000) == 0x400000);
		pmm_drain_pcp();
		KTEST_ASSERT(mm->resident == 0);
		KTEST_ASSERT(pmm_free_pages() == free_g + 1);
	}

	/* ---- placement + ASLR ---- */
	{
		uint64_t a = mm_get_unmapped_area(mm, 4 * P, 0);
		KTEST_ASSERT(a != 0 && (a & (P - 1)) == 0);
		KTEST_ASSERT(a >= 0x10000 && a + 4 * P <= MM_MMAP_TOP);
		KTEST_ASSERT(vma_find(mm, a) == NULL);
		KTEST_ASSERT(mm_get_unmapped_area(mm, 4 * P, 0x500000) == 0x500000);
		/* A second search with no hint lands somewhere else valid. */
		uint64_t b = mm_get_unmapped_area(mm, 4 * P, 0);
		KTEST_ASSERT(b != 0 && (b & (P - 1)) == 0 &&
			b + 4 * P <= MM_MMAP_TOP && vma_find(mm, b) == NULL);
		/* The stack gap is never handed out. */
		uint64_t big = mm_get_unmapped_area(mm, MM_MMAP_GAP + P, 0);
		KTEST_ASSERT(big == 0 || big + MM_MMAP_GAP + P <= MM_MMAP_TOP);
	}

	/* ---- stack auto-growth ---- */
	{
		uint64_t stk = 0x10000000ULL; /* top of a fresh grow-down VMA */
		KTEST_ASSERT(mm_map_anon_range(mm, stk, 2 * P,
			VM_READ | VM_WRITE | VM_GROWSDOWN));
		/* Fault one page below the start, with rsp close by: grows. */
		KTEST_ASSERT(mm_fault(mm, stk - P, 0, stk));
		{
			const struct vma *v = vma_find(mm, stk - P);
			KTEST_ASSERT(v != NULL && v->start == stk - P);
		}
		KTEST_ASSERT(mm->resident == 1);
		KTEST_ASSERT(pte_phys(mm, stk - P) == zero);
		/* A write two pages below, rsp tracking down: grows again. */
		KTEST_ASSERT(mm_fault(mm, stk - 2 * P, 2, stk - P));
		{
			const struct vma *v = vma_find(mm, stk - 2 * P);
			KTEST_ASSERT(v != NULL && v->start == stk - 2 * P);
		}
		KTEST_ASSERT(pte_phys(mm, stk - 2 * P) != zero);
		/* Far below the rsp window: refused, no growth. */
		{
			const struct vma *v = vma_find(mm, stk - 2 * P);
			uint64_t start = v ? v->start : stk;
			KTEST_ASSERT(!mm_fault(mm, start - P, 0, start + 0x10000));
			KTEST_ASSERT(vma_find(mm, start - P) == NULL);
		}
		/* Below the MM_STACK_MAX floor: refused, no growth. */
		{
			uint64_t floor = stk + 2 * P - MM_STACK_MAX;
			KTEST_ASSERT(!mm_fault(mm, floor - P, 0, floor - P));
			KTEST_ASSERT(vma_find(mm, floor - P) == NULL);
		}
		/* Unmap drops the materialized stack pages. */
		pmm_drain_pcp();
		uint64_t free_st = pmm_free_pages();
		mm_unmap_range(mm, stk - 2 * P, stk + 2 * P);
		pmm_drain_pcp();
		KTEST_ASSERT(mm->resident == 0);
		KTEST_ASSERT(pmm_free_pages() == free_st + 1);
	}

	/* ---- fault-path policy predicate (pure, no materialization) ---- */
	{
		KTEST_ASSERT(mm_protect_range(mm, 0x100000, P, VM_READ));
		KTEST_ASSERT(mm_access_ok(mm, 0x100000, 0));
		KTEST_ASSERT(!mm_access_ok(mm, 0x100000, 2));
		KTEST_ASSERT(!mm_access_ok(mm, 0x100000, 0x10));
		KTEST_ASSERT(!mm_access_ok(mm, 0x900000, 0));
		KTEST_ASSERT(!mm_access_ok(NULL, 0x100000, 0));
	}

	/* ---- teardown parity ---- */
	/* `before` was captured with the PML4 held (after mm_alloc): every
	 * mapped page and page table comes back, plus the space's own root. */
	mm_put(mm);
	pmm_drain_pcp();
	uint64_t after_teardown = pmm_free_pages();
	KTEST_ASSERT(after_teardown == before + 1);
	KTEST_ASSERT(mm_zero_page_phys() == zero);  /* immortal through it all */
}
