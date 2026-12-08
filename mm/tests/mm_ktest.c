#include <aether/ktest/ktest.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <aether/pagemap.h>
#include <aether/fs.h>
#include <aether/string.h>
#include <aether/mm.h>
#include <aether/page.h>
#include <aether/pmm.h>
#include <asm/vmm.h>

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

/* ---- file-mapping fixtures ----------------------------------------- */

/* A standalone inode + mapping + a_ops, so the file VMAs can be exercised
 * without a mounted filesystem.  readpage fills with s_fill_byte so a
 * refilled page is distinguishable from a stale one. */
static uint8_t  s_fill_byte;
static unsigned s_read_count;
static unsigned s_write_count;

static int mmtest_readpage(vfs_mapping_t *m, vfs_page_t *page)
{
	(void)m;
	memset(page->addr, s_fill_byte, VFS_PAGE_SIZE);
	page->uptodate = true;
	++s_read_count;
	return 0;
}

static int mmtest_writepage(vfs_mapping_t *m, vfs_page_t *page)
{
	(void)m;
	(void)page;
	++s_write_count;
	return 0;
}

static vfs_node_t    s_fnode;
static vfs_mapping_t s_fmap;
static const vfs_as_ops_t s_faops = {
	.readpage  = mmtest_readpage,
	.writepage = mmtest_writepage,
};

static void fnode_reset(void)
{
	memset(&s_fnode, 0, sizeof(s_fnode));
	memset(&s_fmap, 0, sizeof(s_fmap));
	s_fnode.ref  = 1;             /* the fixture's own ref; VMAs hold theirs */
	s_fnode.size = 64 * P;
	s_fmap.node  = &s_fnode;
	s_fmap.a_ops = &s_faops;
	s_fmap.fs_block_size = VFS_PAGE_SIZE;
	s_fnode.mapping = &s_fmap;
	s_fill_byte   = 0;
	s_read_count  = 0;
	s_write_count = 0;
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
	 * allocations (mm + VMAs + splits) never grow the cache again.
	 * Invalidate kmallocs a snapshot sized by the inode's file-VMA
	 * count, so it is run with six VMAs and then one to warm both of
	 * the size classes the file section reaches. */
	{
		struct mm *warm = mm_alloc();
		KTEST_ASSERT(warm != NULL);
		if (warm) {
			for (unsigned i = 0; i < 4U; ++i) {
				KTEST_ASSERT(mm_add_vma(warm,
					0x1000 + (2U * i) * P, P, VM_READ));
			}
			fnode_reset();
			uint64_t fw = 0x40000;
			for (unsigned i = 0; i < 6U; ++i) {
				KTEST_ASSERT(mm_map_file_range(warm,
					fw + (2U * i) * P, P, VM_READ,
					&s_fnode, 0));
			}
			vfs_fs_lock();
			vfs_mapping_invalidate(&s_fnode);
			vfs_fs_unlock();
			mm_unmap_range(warm, fw + 2U * P, fw + 12U * P);
			vfs_fs_lock();
			vfs_mapping_invalidate(&s_fnode);
			vfs_fs_unlock();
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

	/* ---- file-backed VMAs: page-cache integration ---- */
	{
		fnode_reset();

		/* Warm pass on a throwaway VMA: the vfs_page slab page and
		 * the first-touch machinery are burned once, like the anon
		 * warm-up above, so the section baseline measures exactly
		 * what stays pinned.  All file VAs below sit inside the
		 * 2 MiB region the brk test already materialized, so no
		 * new page tables perturb the page counts either. */
		uint64_t wbase = 0x540000;
		for (unsigned i = 0; i < 6U; ++i) {
			KTEST_ASSERT(mm_map_file_range(mm, wbase + i * P, P,
				VM_READ | VM_WRITE, &s_fnode, 0));
		}
		KTEST_ASSERT(mm_fault(mm, wbase, 0, wbase));
		vfs_fs_lock();
		vfs_mapping_invalidate(&s_fnode);
		vfs_fs_unlock();
		mm_unmap_range(mm, wbase, wbase + 6U * P);
		pmm_drain_pcp();
		uint64_t free_f = pmm_free_pages();
		uint64_t res_f  = mm->resident;
		KTEST_ASSERT(s_fnode.mmap_vmas == NULL);
		KTEST_ASSERT(s_fnode.ref == 1); /* the VMA's ref went back */

		/* An 8-page private mapping records policy only. */
		uint64_t fbase = 0x500000;
		KTEST_ASSERT(mm_map_file_range(mm, fbase, 8 * P,
			VM_READ | VM_WRITE, &s_fnode, 0));
		KTEST_ASSERT(s_fnode.mmap_vmas != NULL);
		KTEST_ASSERT(mm->resident == res_f);
		KTEST_ASSERT(pmm_free_pages() == free_f);

		/* Read fault: the cache page itself, read-only, holding the
		 * file's bytes (the mmap-read == read() rule). */
		s_fill_byte = 0xa5;
		KTEST_ASSERT(mm_fault(mm, fbase, 0, fbase));
		vfs_fs_lock();
		vfs_page_t *cp = filecache_page_find(&s_fnode, 0);
		vfs_fs_unlock();
		KTEST_ASSERT(cp != NULL);
		uint64_t cache_phys = cp ? cp->phys : 0;
		KTEST_ASSERT(pte_phys(mm, fbase) == cache_phys);
		KTEST_ASSERT(!pte_is(mm, fbase, VMM_WRITABLE, VMM_WRITABLE));
		KTEST_ASSERT(pte_is(mm, fbase, VMM_USER | VMM_NX,
			VMM_USER | VMM_NX));
		KTEST_ASSERT(mm->resident == res_f + 1);
		volatile const uint8_t *cv = (volatile const uint8_t *)
			(uintptr_t)(vmm_direct_map_base() + cache_phys);
		KTEST_ASSERT(cv[0] == 0xa5 && cv[P - 1] == 0xa5);

		/* Readahead warmed the window on the miss; faulting into a
		 * warmed page costs no readpage (the hit counter). */
		vfs_fs_lock();
		bool warm = filecache_page_present(&s_fnode, 1) &&
			filecache_page_present(&s_fnode, 2) &&
			filecache_page_present(&s_fnode, 3) &&
			filecache_page_present(&s_fnode, 4);
		vfs_fs_unlock();
		KTEST_ASSERT(warm);
		unsigned reads0 = s_read_count;
		KTEST_ASSERT(mm_fault(mm, fbase + P, 0, fbase));
		KTEST_ASSERT(s_read_count == reads0);
		KTEST_ASSERT(mm->resident == res_f + 2);

		/* Write fault on the private mapping: copy-on-write keeps
		 * the copy private and preserves the read content. */
		KTEST_ASSERT(mm_fault(mm, fbase, 2, fbase));
		uint64_t priv_phys = pte_phys(mm, fbase);
		KTEST_ASSERT(priv_phys != 0 && priv_phys != cache_phys);
		KTEST_ASSERT(pte_is(mm, fbase, VMM_WRITABLE, VMM_WRITABLE));
		volatile uint8_t *pv = (volatile uint8_t *)(uintptr_t)
			(vmm_direct_map_base() + priv_phys);
		KTEST_ASSERT(pv[0] == 0xa5);     /* copied, not re-zeroed */
		pv[0] = 0x77;                    /* private divergence */
		KTEST_ASSERT(cv[0] == 0xa5);     /* the cache page is untouched */
		KTEST_ASSERT(mm->resident == res_f + 2); /* swap, not add */

		/* MAP_SHARED in a second space maps the same cache page. */
		struct mm *mm2 = mm_alloc();
		KTEST_ASSERT(mm2 != NULL);
		if (mm2 != NULL) {
			uint64_t sbase = 0x510000;
			KTEST_ASSERT(mm_map_file_range(mm2, sbase, 2 * P,
				VM_READ | VM_WRITE | VM_SHARED, &s_fnode, 0));
			/* A write fault installs the cache page writable in
			 * place: every mapper and read() see the bytes. */
			KTEST_ASSERT(mm_fault(mm2, sbase, 2, sbase));
			KTEST_ASSERT(pte_phys(mm2, sbase) == cache_phys);
			KTEST_ASSERT(pte_is(mm2, sbase, VMM_WRITABLE,
				VMM_WRITABLE));

			/* msync pushes a dirty shared page through
			 * writepage. */
			KTEST_ASSERT(vmm_space_protect(mm2->pgd, sbase,
				VMM_USER | VMM_WRITABLE | 0x020 | 0x040));
			unsigned writes0 = s_write_count;
			KTEST_ASSERT(mm_sync_range(mm2, sbase, P) ==
				(int64_t)P);
			KTEST_ASSERT(s_write_count == writes0 + 1);

			/* Invalidate unmaps it in every space — including
			 * one the caller does not own — and drops the
			 * PTE's reference with the page. */
			vfs_fs_lock();
			vfs_mapping_invalidate(&s_fnode);
			vfs_fs_unlock();
			KTEST_ASSERT(pte_phys(mm2, sbase) == 0);
			KTEST_ASSERT(mm2->resident == 0);
			mm_put(mm2);
		}
		/* The private CoW copy is not the mapping's page and stays;
		 * the read-faulted cache mapping is gone. */
		KTEST_ASSERT(pte_phys(mm, fbase) == priv_phys);
		KTEST_ASSERT(pte_phys(mm, fbase + P) == 0);
		KTEST_ASSERT(mm->resident == res_f + 1);

		/* A refault refills through the cache: fresh bytes, not the
		 * stale pinned page. */
		s_fill_byte = 0x5b;
		KTEST_ASSERT(mm_fault(mm, fbase + P, 0, fbase));
		uint64_t re_phys = pte_phys(mm, fbase + P);
		KTEST_ASSERT(re_phys != 0);
		volatile const uint8_t *rv = (volatile const uint8_t *)
			(uintptr_t)(vmm_direct_map_base() + re_phys);
		KTEST_ASSERT(rv[0] == 0x5b);

		/* munmap hands the PTE's reference back; the cache's own
		 * keeps the page resident. */
		uint64_t obase = 0x520000;
		KTEST_ASSERT(mm_map_file_range(mm, obase, 2 * P,
			VM_READ, &s_fnode, 8));
		KTEST_ASSERT(mm_fault(mm, obase, 0, obase));
		uint64_t op = pte_phys(mm, obase);
		vfs_fs_lock();
		vfs_page_t *p8 = filecache_page_find(&s_fnode, 8);
		vfs_fs_unlock();
		KTEST_ASSERT(p8 != NULL && p8->phys == op);
		KTEST_ASSERT(page_refcount(op) >= 2);
		mm_unmap_range(mm, obase, obase + 2 * P);
		KTEST_ASSERT(pte_phys(mm, obase) == 0);
		KTEST_ASSERT(page_refcount(op) == 1);

		/* A VMA split keeps the tail registered: invalidate still
		 * finds and unmaps the surviving half. */
		uint64_t tbase = 0x530000;
		KTEST_ASSERT(mm_map_file_range(mm, tbase, 2 * P,
			VM_READ, &s_fnode, 12));
		KTEST_ASSERT(mm_fault(mm, tbase + P, 0, tbase));
		KTEST_ASSERT(pte_phys(mm, tbase + P) != 0);
		mm_unmap_range(mm, tbase, tbase + P); /* head half: split */
		vfs_fs_lock();
		vfs_mapping_invalidate(&s_fnode);
		vfs_fs_unlock();
		KTEST_ASSERT(pte_phys(mm, tbase + P) == 0);
		mm_unmap_range(mm, tbase + P, tbase + 2 * P);

		/* Section parity: everything this section pinned returns —
		 * the private copy, every mapped cache page's PTE ref, and
		 * the cache's own pages through the final invalidate. */
		mm_unmap_range(mm, fbase, fbase + 8 * P);
		vfs_fs_lock();
		vfs_mapping_invalidate(&s_fnode);
		vfs_fs_unlock();
		pmm_drain_pcp();
		KTEST_ASSERT(mm->resident == res_f);
		KTEST_ASSERT(pmm_free_pages() == free_f);
		KTEST_ASSERT(s_fnode.mmap_vmas == NULL);
		KTEST_ASSERT(s_fnode.ref == 1);
	}

	/* ---- fork: shared CoW pages, then private resolution ---- */
	{
		struct mm *par = mm_alloc();
		struct mm *chd = NULL;
		KTEST_ASSERT(par != NULL);
		if (par == NULL) goto done;

		/* Private writable anon page (patterned) + a zero-page
		 * mapping + a private file page + a shared file page. */
		const uint64_t abase = 0x400000;
		KTEST_ASSERT(mm_map_anon_range(par, abase, 2 * P,
			VM_READ | VM_WRITE));
		KTEST_ASSERT(mm_fault(par, abase, 2, abase));
		uint64_t aphys = pte_phys(par, abase);
		KTEST_ASSERT(aphys != 0 && aphys != zero);
		volatile uint8_t *av = (volatile uint8_t *)(uintptr_t)
			(vmm_direct_map_base() + aphys);
		av[0] = 0x31; av[P - 1] = 0x32;
		KTEST_ASSERT(mm_fault(par, abase + P, 0, abase));
		KTEST_ASSERT(pte_phys(par, abase + P) == zero);

		fnode_reset();
		s_fill_byte = 0x66;
		const uint64_t fprv = 0x480000;
		const uint64_t fshr = 0x4c0000;
		KTEST_ASSERT(mm_map_file_range(par, fprv, P,
			VM_READ | VM_WRITE, &s_fnode, 0));
		KTEST_ASSERT(mm_fault(par, fprv, 0, fprv));
		uint64_t fphys = pte_phys(par, fprv);
		KTEST_ASSERT(fphys != 0);
		KTEST_ASSERT(mm_map_file_range(par, fshr, P,
			VM_READ | VM_WRITE | VM_SHARED, &s_fnode, 1));
		KTEST_ASSERT(mm_fault(par, fshr, 2, fshr));
		uint64_t shphys = pte_phys(par, fshr);
		KTEST_ASSERT(shphys != 0);
		KTEST_ASSERT(pte_is(par, fshr, VMM_WRITABLE, VMM_WRITABLE));

		uint64_t par_res = par->resident;
		chd = mm_fork(par);
		KTEST_ASSERT(chd != NULL);
		if (chd == NULL) { mm_put(par); goto done; }

		/* Every present PTE is cloned to the same physical page;
		 * private writable ones go read-only on BOTH sides. */
		KTEST_ASSERT(chd->resident == par_res);
		KTEST_ASSERT(chd->brk == par->brk &&
			chd->start_brk == par->start_brk);
		KTEST_ASSERT(pte_phys(chd, abase) == aphys);
		KTEST_ASSERT(!pte_is(chd, abase, VMM_WRITABLE, VMM_WRITABLE));
		KTEST_ASSERT(!pte_is(par, abase, VMM_WRITABLE, VMM_WRITABLE));
		KTEST_ASSERT(page_refcount(aphys) == 2);
		/* Zero page shared without a reference. */
		KTEST_ASSERT(pte_phys(chd, abase + P) == zero);
		/* The file-private read mapping and the shared write one. */
		KTEST_ASSERT(pte_phys(chd, fprv) == fphys);
		KTEST_ASSERT(!pte_is(chd, fprv, VMM_WRITABLE, VMM_WRITABLE));
		KTEST_ASSERT(pte_phys(chd, fshr) == shphys);
		KTEST_ASSERT(pte_is(chd, fshr, VMM_WRITABLE, VMM_WRITABLE));

		/* Content equality at fork: the child sees the parent's bytes. */
		volatile const uint8_t *cv2 = (volatile const uint8_t *)
			(uintptr_t)(vmm_direct_map_base() + aphys);
		KTEST_ASSERT(cv2[0] == 0x31 && cv2[P - 1] == 0x32);

		/* Parent writes first: a private copy for it, the shared
		 * page drops to the child's sole ownership. */
		KTEST_ASSERT(mm_fault(par, abase, 2, abase));
		uint64_t par_priv = pte_phys(par, abase);
		KTEST_ASSERT(par_priv != aphys);
		KTEST_ASSERT(pte_is(par, abase, VMM_WRITABLE, VMM_WRITABLE));
		KTEST_ASSERT(pte_phys(chd, abase) == aphys);
		KTEST_ASSERT(page_refcount(aphys) == 1);
		volatile uint8_t *pv2 = (volatile uint8_t *)(uintptr_t)
			(vmm_direct_map_base() + par_priv);
		KTEST_ASSERT(pv2[0] == 0x31);          /* content copied */
		pv2[0] = 0x99;
		KTEST_ASSERT(cv2[0] == 0x31);          /* child's copy intact */

		/* Child writes last: sole owner inherits the page — writable
		 * in place, no copy. */
		KTEST_ASSERT(mm_fault(chd, abase, 2, abase));
		KTEST_ASSERT(pte_phys(chd, abase) == aphys);
		KTEST_ASSERT(pte_is(chd, abase, VMM_WRITABLE, VMM_WRITABLE));

		/* Tearing down the child frees only its PTE references:
		 * the parent's pages are untouched. */
		mm_put(chd);
		KTEST_ASSERT(pte_phys(par, abase) == par_priv);
		KTEST_ASSERT(pte_phys(par, fshr) == shphys);
		KTEST_ASSERT(s_fnode.ref == 1 + 2); /* parent's two file VMAs */

		vfs_fs_lock();
		vfs_mapping_invalidate(&s_fnode);
		vfs_fs_unlock();
		mm_put(par);
done:;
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
