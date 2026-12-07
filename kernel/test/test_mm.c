#include "test/ktest.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lib/string.h"
#include "mm/mm.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define P OS_PAGE_SIZE

static bool pte_is(const struct mm *mm, uint64_t virt, uint64_t want,
	uint64_t mask)
{
	uint64_t raw = 0;
	return vmm_space_pte_peek(mm->pgd, virt, &raw) &&
		(raw & mask) == want;
}

void test_mm_run(void)
{
	ktest_suite("mm");

	/* Warm the slab cache the mm/vma objects come from, and settle the
	 * per-CPU page lists into the buddy, so the free-page deltas below
	 * measure exactly what this suite does.  Slab pages never return to
	 * the PMM while their cache lives, and an empty PCP refills a whole
	 * batch on the next allocation -- both would corrupt a bare delta. */
	{
		struct mm *warm = mm_alloc();
		KTEST_ASSERT(warm != NULL);
		if (warm) {
			KTEST_ASSERT(mm_add_vma(warm, 0x1000, P, VM_READ));
			mm_put(warm);
		}
		pmm_drain_pcp();
	}

	uint64_t before = pmm_free_pages();

	/* ---- lifecycle + VMA list ---- */
	struct mm *mm = mm_alloc();
	KTEST_ASSERT(mm != NULL);
	if (!mm) return;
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

	/* ---- anonymous mapping round-trip ---- */
	uint64_t anon = 0x200000;
	KTEST_ASSERT(mm_map_anon_range(mm, anon, 3 * P, VM_READ | VM_WRITE));
	KTEST_ASSERT(mm->resident == 3);
	KTEST_ASSERT(pte_is(mm, anon, VMM_WRITABLE | VMM_USER | VMM_NX,
		VMM_WRITABLE | VMM_USER | VMM_NX));
	KTEST_ASSERT(pte_is(mm, anon + 2 * P, VMM_WRITABLE | VMM_USER | VMM_NX,
		VMM_WRITABLE | VMM_USER | VMM_NX));
	/* Freshly mapped pages are zero, and writing through the direct map is
	 * what the fault-less eager path produced. */
	{
		uint64_t raw = 0, phys = 0;
		KTEST_ASSERT(vmm_space_pte_peek(mm->pgd, anon + P, &raw));
		phys = raw & 0x000ffffffffff000ULL;
		volatile uint8_t *dm =
			(volatile uint8_t *)(uintptr_t)(vmm_direct_map_base() + phys);
		for (uint64_t i = 0; i < P; ++i) {
			KTEST_ASSERT(dm[i] == 0);
		}
		dm[0] = 0x5a;
		KTEST_ASSERT(dm[0] == 0x5a);
	}
	/* A partial unmap frees exactly the pages it covers. */
	{
		pmm_drain_pcp();
		uint64_t free_mid = pmm_free_pages();
		mm_unmap_range(mm, anon + P, anon + 2 * P);
		pmm_drain_pcp();
		KTEST_ASSERT(mm->resident == 2);
		KTEST_ASSERT(pmm_free_pages() == free_mid + 1);
		{
			uint64_t raw = 0;
			KTEST_ASSERT(!vmm_space_pte_peek(mm->pgd, anon + P, &raw) ||
				(raw & 0x001ULL) == 0);
			KTEST_ASSERT(vmm_space_pte_peek(mm->pgd, anon, &raw) &&
				(raw & 0x001ULL) != 0);
		}
	}
	/* Overlap-refusal leaves nothing behind. */
	KTEST_ASSERT(!mm_map_anon_range(mm, anon, P, VM_READ));
	KTEST_ASSERT(mm->resident == 2);

	/* ---- mprotect ---- */
	KTEST_ASSERT(mm_protect_range(mm, anon, 2 * P, VM_READ));
	KTEST_ASSERT(pte_is(mm, anon, VMM_USER | VMM_NX,
		VMM_WRITABLE | VMM_USER | VMM_NX));
	{
		const struct vma *v = vma_find(mm, anon);
		KTEST_ASSERT(v != NULL && (v->flags & VM_WRITE) == 0 &&
			(v->flags & VM_READ) != 0);
	}
	KTEST_ASSERT(mm_protect_range(mm, anon, P, VM_READ | VM_WRITE | VM_EXEC));
	KTEST_ASSERT(pte_is(mm, anon, VMM_WRITABLE | VMM_USER,
		VMM_WRITABLE | VMM_USER | VMM_NX));

	/* ---- brk ---- */
	mm_set_brk_base(mm, 0x400000);
	KTEST_ASSERT(mm_brk(mm, 0) == 0x400000);
	KTEST_ASSERT(mm_brk(mm, 0x3fffff) == 0x400000);  /* below base refused */
	{
		pmm_drain_pcp();
		uint64_t free_b = pmm_free_pages();
		KTEST_ASSERT(mm_brk(mm, 0x400000 + P) == 0x400000 + P);
		pmm_drain_pcp();
		KTEST_ASSERT(mm->resident == 3);
		/* At least the data page; a first-touch brk range can also take a
		 * page-table page, which stays until the space is destroyed. */
		KTEST_ASSERT(pmm_free_pages() <= free_b - 1);
		KTEST_ASSERT(pte_is(mm, 0x400000, VMM_WRITABLE | VMM_USER | VMM_NX,
			VMM_WRITABLE | VMM_USER | VMM_NX));
		/* Shrink returns exactly the data page. */
		uint64_t free_grown = pmm_free_pages();
		KTEST_ASSERT(mm_brk(mm, 0x400000) == 0x400000);
		pmm_drain_pcp();
		KTEST_ASSERT(mm->resident == 2);
		KTEST_ASSERT(pmm_free_pages() == free_grown + 1);
		{
			uint64_t raw = 0;
			KTEST_ASSERT(!vmm_space_pte_peek(mm->pgd, 0x400000, &raw) ||
				(raw & 0x001ULL) == 0);
		}
	}

	/* ---- placement + ASLR ---- */
	{
		uint64_t a = mm_get_unmapped_area(mm, 4 * P, 0);
		KTEST_ASSERT(a != 0 && (a & (P - 1)) == 0);
		KTEST_ASSERT(a >= 0x10000 && a + 4 * P <= MM_MMAP_TOP);
		KTEST_ASSERT(vma_find(mm, a) == NULL);
		KTEST_ASSERT(mm_get_unmapped_area(mm, 4 * P, 0x300000) == 0x300000);
		/* A second search with no hint lands somewhere else valid. */
		uint64_t b = mm_get_unmapped_area(mm, 4 * P, 0);
		KTEST_ASSERT(b != 0 && (b & (P - 1)) == 0 &&
			b + 4 * P <= MM_MMAP_TOP && vma_find(mm, b) == NULL);
		/* The stack gap is never handed out. */
		uint64_t big = mm_get_unmapped_area(mm, MM_MMAP_GAP + P, 0);
		KTEST_ASSERT(big == 0 || big + MM_MMAP_GAP + P <= MM_MMAP_TOP);
	}

	/* ---- fault-path policy ---- */
	{
		/* The last protect made the first page RWE; narrow it back so the
		 * denied cases are meaningful. */
		KTEST_ASSERT(mm_protect_range(mm, anon, P, VM_READ));
		KTEST_ASSERT(mm_access_ok(mm, anon, 0));        /* read permitted */
		KTEST_ASSERT(!mm_access_ok(mm, anon, 2));       /* write denied */
		KTEST_ASSERT(!mm_access_ok(mm, anon, 0x10));    /* exec denied */
		KTEST_ASSERT(mm_access_ok(mm, anon + P - 1, 0));
		KTEST_ASSERT(!mm_access_ok(mm, 0x900000, 0));   /* no VMA */
		KTEST_ASSERT(!mm_access_ok(NULL, anon, 0));
	}

	/* ---- teardown parity ---- */
	mm_put(mm);
	pmm_drain_pcp();
	KTEST_ASSERT(pmm_free_pages() == before);
}
