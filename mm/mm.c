#include "mm/mm.h"

#include <stddef.h>

#include "arch/x86_64/apic.h"
#include "arch/x86_64/tlb.h"
#include "core/panic.h"
#include "core/spinlock.h"
#include "drivers/tty/serial/serial.h"
#include "fs/pagecache/pagecache.h"
#include "fs/vfs.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/page.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define PAGE     OS_PAGE_SIZE
#define PAGE_MSK (OS_PAGE_SIZE - 1ULL)

#define PTE_ACCESSED 0x020ULL ///< \brief set at install; never rely on the TLB
#define PTE_DIRTY    0x040ULL ///< \brief set with WRITABLE for the same reason

#define MM_READAHEAD 4U ///< \brief pages warmed into the cache on a fault miss

static uint64_t s_zero_page; ///< \brief shared read-only zero page (reserved)

/// \brief Leaf lock guarding every inode's `mmap_vmas` reverse-mapping
/// list.  Registration edits run under mm->lock (they happen inside VMA
/// insert/split/remove), so the nesting order is mm -> rmap; the
/// invalidation snapshot in mm_unmap_node_pages takes it alone, never
/// holding it across an mm lock acquisition.
static spinlock_t s_rmap_lock;

static uint64_t align_up(uint64_t n) { return (n + PAGE_MSK) & ~PAGE_MSK; }

/// \brief VM_* permissions to raw PTE bits.  Mirrors elf_load's discipline:
/// user pages are only accessible from ring 3, and non-executable unless the
/// VMA grants execution.  A/D are set at install so nothing ever depends on
/// stale TLB state carrying them.
static uint64_t vm_flags_to_pte(uint32_t vm)
{
	uint64_t f = VMM_USER | PTE_ACCESSED;
	if (vm & VM_WRITE) {
		f |= VMM_WRITABLE | PTE_DIRTY;
	}
	if (!(vm & VM_EXEC)) {
		f |= VMM_NX;
	}
	return f;
}

/* ---- VMA list primitives (caller holds mm->lock) ----------------------- */

static struct vma *vma_alloc(struct mm *mm, uint64_t start, uint64_t end,
	uint32_t flags, struct vfs_node *node, uint64_t pgoff)
{
	struct vma *v = kmalloc(sizeof(*v));
	if (v == NULL) {
		return NULL;
	}
	v->start = start;
	v->end   = end;
	v->flags = flags;
	v->node  = node;   ///< \brief caller transferred a reference
	v->pgoff = pgoff;
	v->mm    = mm;
	v->prev  = NULL;
	v->next  = NULL;
	v->rmap_prev = NULL;
	v->rmap_next = NULL;
	return v;
}

/// \brief Link a file VMA onto its inode's mmap_vmas list — the
/// registration truncate invalidation uses to find this mapping.
/// Caller holds mm->lock; s_rmap_lock is a leaf inside it.
static void rmap_link(struct vma *v)
{
	uint64_t f = spinlock_acquire_irqsave(&s_rmap_lock);
	v->rmap_next = v->node->mmap_vmas;
	if (v->rmap_next != NULL) {
		v->rmap_next->rmap_prev = v;
	}
	v->node->mmap_vmas = v;
	spinlock_release_irqrestore(&s_rmap_lock, f);
}

/// \brief Drop a file VMA from its inode's list.  Same locking contract
/// as rmap_link.
static void rmap_unlink(struct vma *v)
{
	uint64_t f = spinlock_acquire_irqsave(&s_rmap_lock);
	if (v->rmap_prev != NULL) {
		v->rmap_prev->rmap_next = v->rmap_next;
	} else {
		v->node->mmap_vmas = v->rmap_next;
	}
	if (v->rmap_next != NULL) {
		v->rmap_next->rmap_prev = v->rmap_prev;
	}
	v->rmap_prev = v->rmap_next = NULL;
	spinlock_release_irqrestore(&s_rmap_lock, f);
}

static void vma_free(struct vma *v)
{
	if (v->node != NULL) {
		rmap_unlink(v);
		vfs_node_put(v->node);
	}
	kfree(v);
}

/// \brief Insert [start, end) keeping the list sorted, merging into a
/// neighbour when contiguous with identical flags (Linux's can_vma_merge —
/// only anonymous VMAs merge; a file VMA carries its own node/pgoff).
/// Returns false on overlap or allocation failure; the list is unchanged.
static bool vma_insert(struct mm *mm, uint64_t start, uint64_t end,
	uint32_t flags, struct vfs_node *node, uint64_t pgoff)
{
	struct vma **link = &mm->vmas;
	struct vma *prev  = NULL;
	while (*link != NULL && (*link)->start < end) {
		if ((*link)->end > start) {
			return false; /* overlap */
		}
		prev = *link;
		link = &(*link)->next;
	}

	struct vma *next = *link;

	if (node == NULL && prev != NULL && prev->end == start &&
		prev->node == NULL && prev->flags == flags) {
		prev->end = end;
		if (next != NULL && next->node == NULL && next->start == end &&
			next->flags == flags) {
			prev->end = next->end;
			prev->next = next->next;
			if (next->next != NULL) {
				next->next->prev = prev;
			}
			vma_free(next);
		}
		return true;
	}
	if (node == NULL && next != NULL && next->node == NULL &&
		next->start == end && next->flags == flags) {
		next->start = start;
		return true;
	}

	struct vma *v = vma_alloc(mm, start, end, flags, node, pgoff);
	if (v == NULL) {
		return false;
	}
	v->prev = prev;
	v->next = next;
	*link   = v;
	if (next != NULL) {
		next->prev = v;
	}
	if (node != NULL) {
		rmap_link(v);
	}
	return true;
}

/// \brief Split `v` at `addr` so a boundary exists between the two halves.
/// The tail inherits the file backing, with pgoff shifted past the split.
/// Returns the VMA that starts at `addr`, or NULL when no split was needed
/// or allocation failed.
static struct vma *vma_split(struct mm *mm, struct vma *v, uint64_t addr)
{
	if (addr <= v->start || addr >= v->end) {
		return NULL;
	}
	struct vfs_node *node = v->node ? vfs_node_get(v->node) : NULL;
	struct vma *tail = vma_alloc(mm, addr, v->end, v->flags, node,
		v->pgoff + (addr - v->start) / PAGE);
	if (tail == NULL) {
		if (node != NULL) {
			vfs_node_put(node);
		}
		return NULL;
	}
	tail->prev = v;
	tail->next = v->next;
	v->end     = addr;
	v->next    = tail;
	if (tail->next != NULL) {
		tail->next->prev = tail;
	}
	if (node != NULL) {
		rmap_link(tail);
	}
	return tail;
}

/// \brief Remove [start, end) from the list, splitting at both boundaries
/// first.  PTEs and backing pages are the caller's business.
static bool vma_remove(struct mm *mm, uint64_t start, uint64_t end)
{
	for (struct vma *v = mm->vmas; v != NULL; v = v->next) {
		if (v->start < start && start < v->end &&
			vma_split(mm, v, start) == NULL) {
			return false;
		}
	}
	for (struct vma *v = mm->vmas; v != NULL; v = v->next) {
		if (v->start < end && end < v->end &&
			vma_split(mm, v, end) == NULL) {
			return false;
		}
	}

	struct vma *v = mm->vmas;
	while (v != NULL) {
		struct vma *n = v->next;
		if (v->start >= start && v->end <= end) {
			if (v->prev != NULL) {
				v->prev->next = v->next;
			} else {
				mm->vmas = v->next;
			}
			if (v->next != NULL) {
				v->next->prev = v->prev;
			}
			vma_free(v);
		}
		v = n;
	}
	return true;
}

struct vma *vma_find(const struct mm *mm, uint64_t addr)
{
	for (const struct vma *v = mm->vmas; v != NULL; v = v->next) {
		if (v->start > addr) {
			return NULL;
		}
		if (addr < v->end) {
			return (struct vma *)v;
		}
	}
	return NULL;
}

static bool range_free(const struct mm *mm, uint64_t start, uint64_t end)
{
	for (const struct vma *v = mm->vmas; v != NULL; v = v->next) {
		if (v->start < end && start < v->end) {
			return false;
		}
	}
	return true;
}

/* ---- PTE helpers --------------------------------------------------------- */



/// \brief Flush [start, end) of `mm` on every CPU where its translations may
/// be cached: local invlpg when this CPU's bit is set in cpu_mask, and a
/// directed range shootdown to the rest of the mask.  Wide spans reload the
/// whole translation on each end instead of looping invlpg.
/// Never callable under mm->lock: the remote half waits for IPI acks, which
/// requires interrupts enabled and no IRQ-off lock held — callers collect
/// under the lock and flush right after dropping it.
static void mm_flush_range(struct mm *mm, uint64_t start, uint64_t end)
{
	uint64_t self = (uint64_t)lapic_id();
	uint64_t mask = __atomic_load_n(&mm->cpu_mask, __ATOMIC_ACQUIRE);
	if ((mask & (1ULL << self)) != 0U) {
		if (end - start > TLB_SPAN_MAX * PAGE) {
			/* A CR3 reload drops every non-global entry — the
			 * same thing the remote handler does for big spans. */
			vmm_space_switch(mm->pgd);
		} else {
			for (uint64_t a = start; a < end; a += PAGE) {
				vmm_invlpg(a);
			}
		}
	}
	mask &= ~(1ULL << self);
	if (mask != 0U) {
		/* Record the debt unconditionally: a CPU that misses the IPI
		 * (or that we cannot reach with IF off) still flushes before
		 * this mm's thread next runs there — see cpu_need_flush. */
		__atomic_or_fetch(&mm->cpu_need_flush, mask, __ATOMIC_SEQ_CST);
		tlb_shootdown_mask(start, end, mask);
	}
}

static bool pte_present(const struct mm *mm, uint64_t virt, uint64_t *phys)
{
	uint64_t raw = 0;
	/* The active-space walk (pte_for) and the space walk (pte_for_in) read
	 * the same tables here; vmm_pte_peek is used for the loaded space only
	 * because it resolves through CR3. */
	if (!vmm_space_pte_peek(mm->pgd, virt, &raw)) {
		return false;
	}
	if ((raw & 0x001ULL) == 0) {
		return false;
	}
	*phys = raw & 0x000ffffffffff000ULL;
	return true;
}



/* ---- mm lifecycle ------------------------------------------------------- */

struct mm *mm_alloc(void)
{
	struct mm *mm = kzalloc(sizeof(*mm));
	if (mm == NULL) {
		return NULL;
	}
	uint64_t pgd = vmm_space_create();
	if (pgd == 0) {
		kfree(mm);
		return NULL;
	}
	mm->pgd   = pgd;
	mm->users = 1;
	return mm;
}

void mm_get(struct mm *mm)
{
	if (mm == NULL) {
		return;
	}
	uint32_t u = __atomic_fetch_add(&mm->users, 1U, __ATOMIC_RELAXED);
	if (u == 0U) {
		panic("mm: get on a dead address space");
	}
}

void mm_put(struct mm *mm)
{
	if (mm == NULL) {
		return;
	}
	if (__atomic_fetch_sub(&mm->users, 1U, __ATOMIC_ACQ_REL) != 1U) {
		return;
	}

	/* Last reference.  The scheduler switched CR3 away before the reaper
	 * runs, so this space is loaded nowhere and every PTE update below is
	 * the no-flush variant.  mm_unmap_range takes mm->lock itself. */
	mm_unmap_range(mm, 0, MM_USER_TOP);

	vmm_space_destroy(mm->pgd);
	kfree(mm);
}

/* ---- mapping ------------------------------------------------------------ */

bool mm_map_page(struct mm *mm, uint64_t virt, uint64_t phys, uint32_t flags)
{
	if ((virt & PAGE_MSK) != 0 || virt >= MM_USER_TOP) {
		return false;
	}
	if (!vmm_space_map(mm->pgd, virt, phys, vm_flags_to_pte(flags))) {
		return false;
	}
	uint64_t f = spinlock_acquire_irqsave(&mm->lock);
	++mm->resident;
	spinlock_release_irqrestore(&mm->lock, f);
	return true;
}

bool mm_add_vma(struct mm *mm, uint64_t start, uint64_t len, uint32_t flags)
{
	start = align_up(start);
	uint64_t end = start + align_up(len);
	if (len == 0 || end <= start || end > MM_USER_TOP) {
		return false;
	}
	uint64_t f = spinlock_acquire_irqsave(&mm->lock);
	/* False on overlap with an existing VMA or on vma allocation failure. */
	bool ok = vma_insert(mm, start, end, flags, NULL, 0);
	spinlock_release_irqrestore(&mm->lock, f);
	return ok;
}

bool mm_map_anon_range(struct mm *mm, uint64_t start, uint64_t len,
	uint32_t flags)
{
	start = align_up(start);
	uint64_t end = start + align_up(len);
	if (len == 0 || end <= start || end > MM_USER_TOP) {
		return false;
	}

	/* Phase 4: anonymous VMAs are entirely lazy — record the policy, map
	 * nothing.  Pages materialize in mm_fault; unmap/destroy free exactly
	 * what materialized. */
	uint64_t f = spinlock_acquire_irqsave(&mm->lock);
	if (!range_free(mm, start, end)) {
		spinlock_release_irqrestore(&mm->lock, f);
		return false;
	}
	bool ok = vma_insert(mm, start, end, flags | VM_ANON, NULL, 0);
	spinlock_release_irqrestore(&mm->lock, f);
	return ok;
}

bool mm_map_file_range(struct mm *mm, uint64_t start, uint64_t len,
	uint32_t flags, struct vfs_node *node, uint64_t pgoff)
{
	start = align_up(start);
	uint64_t end = start + align_up(len);
	if (mm == NULL || node == NULL || len == 0 || end <= start ||
		end > MM_USER_TOP) {
		return false;
	}
	if (node->mapping == NULL || node->mapping->a_ops == NULL) {
		return false; /* not a page-cache-backed regular file */
	}

	/* The VMA takes its own reference; the caller's stays untouched. */
	struct vfs_node *held = vfs_node_get(node);

	uint64_t f = spinlock_acquire_irqsave(&mm->lock);
	if (!range_free(mm, start, end) ||
		!vma_insert(mm, start, end, flags, held, pgoff)) {
		spinlock_release_irqrestore(&mm->lock, f);
		vfs_node_put(held);
		return false;
	}
	spinlock_release_irqrestore(&mm->lock, f);
	return true;
}

#define UNMAP_BATCH 256U ///< \brief PTEs cleared per mm->lock hold in unmap

void mm_unmap_range(struct mm *mm, uint64_t start, uint64_t end)
{
	if (end <= start) {
		return;
	}

	/* mmu_gather-lite: PTEs come out under mm->lock in bounded batches, the
	 * covered span is flushed once per batch (targeted at cpu_mask, not the
	 * broadcast a per-page shootdown would cost), and the page references
	 * drop last — a remote CPU keeps a stale entry at worst until the flush
	 * it just acknowledged, so reuse can never reach it. */
	uint64_t cursor = start;
	while (cursor < end) {
		uint64_t phys[UNMAP_BATCH];
		unsigned cnt = 0;

		uint64_t f = spinlock_acquire_irqsave(&mm->lock);
		struct vma *v = mm->vmas;
		while (v != NULL && !(v->end > cursor && v->start < end)) {
			v = v->next;
		}
		if (v == NULL) {
			spinlock_release_irqrestore(&mm->lock, f);
			break;
		}
		uint64_t s = v->start > cursor ? v->start : cursor;
		uint64_t e = v->end < end ? v->end : end;
		uint64_t batch_end = e - s > UNMAP_BATCH * PAGE ?
			s + UNMAP_BATCH * PAGE : e;
		for (uint64_t a = s; a < batch_end; a += PAGE) {
			uint64_t p = 0;
			if (pte_present(mm, a, &p)) {
				vmm_space_unmap(mm->pgd, a);
				--mm->resident;
				phys[cnt++] = p;
			}
		}
		spinlock_release_irqrestore(&mm->lock, f);

		if (cnt != 0) {
			mm_flush_range(mm, s, batch_end);
		}
		for (unsigned i = 0; i < cnt; ++i) {
			/* Zero-page mappings are shared and immortal: the
			 * PTE goes, the page stays.  (Reserved-stamped at
			 * init, so a free here would panic anyway.) */
			if (phys[i] != s_zero_page) {
				pmm_free_page(phys[i]);
			}
		}
		cursor = batch_end;
	}

	uint64_t f = spinlock_acquire_irqsave(&mm->lock);
	(void)vma_remove(mm, start, end);
	spinlock_release_irqrestore(&mm->lock, f);
}

bool mm_protect_range(struct mm *mm, uint64_t start, uint64_t len,
	uint32_t flags)
{
	start = align_up(start);
	uint64_t end = start + align_up(len);
	if (len == 0 || end <= start || end > MM_USER_TOP) {
		return false;
	}

	uint64_t f = spinlock_acquire_irqsave(&mm->lock);

	/* Split at the range boundaries so only fully-covered VMAs change. */
	for (struct vma *v = mm->vmas; v != NULL; v = v->next) {
		if (v->start < start && start < v->end &&
			vma_split(mm, v, start) == NULL) {
			spinlock_release_irqrestore(&mm->lock, f);
			return false;
		}
	}
	for (struct vma *v = mm->vmas; v != NULL; v = v->next) {
		if (v->start < end && end < v->end &&
			vma_split(mm, v, end) == NULL) {
			spinlock_release_irqrestore(&mm->lock, f);
			return false;
		}
	}

	uint64_t pte = vm_flags_to_pte(flags);
	for (struct vma *v = mm->vmas; v != NULL; v = v->next) {
		if (v->start < start || v->end > end) {
			continue; /* not fully covered */
		}
		v->flags = flags | (v->flags & ~(VM_READ | VM_WRITE | VM_EXEC));
		for (uint64_t a = v->start; a < v->end; a += PAGE) {
			vmm_space_protect(mm->pgd, a, pte);
		}
	}
	spinlock_release_irqrestore(&mm->lock, f);
	/* Narrowing permissions must reach every CPU caching this mm; one
	 * targeted span flush instead of a per-page local invlpg. */
	mm_flush_range(mm, start, end);
	return true;
}

/* ---- brk ---------------------------------------------------------------- */

void mm_set_brk_base(struct mm *mm, uint64_t brk_base)
{
	uint64_t f = spinlock_acquire_irqsave(&mm->lock);
	mm->start_brk = align_up(brk_base);
	mm->brk       = mm->start_brk;
	spinlock_release_irqrestore(&mm->lock, f);
}

uint64_t mm_brk(struct mm *mm, uint64_t addr)
{
	uint64_t f = spinlock_acquire_irqsave(&mm->lock);
	uint64_t cur  = mm->brk;
	uint64_t base = mm->start_brk;
	spinlock_release_irqrestore(&mm->lock, f);

	if (addr == 0 || addr < base) {
		return cur; /* query or refusal: report the current break */
	}

	uint64_t old_end = align_up(cur);
	uint64_t new_end = align_up(addr);

	if (new_end > old_end) {
		if (!mm_map_anon_range(mm, old_end, new_end - old_end,
			VM_READ | VM_WRITE)) {
			return cur;
		}
	} else if (new_end < old_end) {
		mm_unmap_range(mm, new_end, old_end);
	}

	f = spinlock_acquire_irqsave(&mm->lock);
	mm->brk = addr;
	spinlock_release_irqrestore(&mm->lock, f);
	return addr;
}

/* ---- placement + ASLR ---------------------------------------------------- */

/// \brief xorshift64 seeded from the TSC on first use.  Racy publication is
/// acceptable: this only decorates the mmap search with entropy.
static uint64_t aslr_rand(void)
{
	static volatile uint64_t state;
	uint64_t x = __atomic_load_n(&state, __ATOMIC_RELAXED);
	if (x == 0) {
		uint32_t lo, hi;
		__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
		x = ((uint64_t)hi << 32) | lo;
		if (x == 0) {
			x = 0x9e3779b97f4a7c15ULL;
		}
	}
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	__atomic_store_n(&state, x, __ATOMIC_RELAXED);
	return x;
}

#define MMAP_FLOOR 0x10000ULL /* never hand out the NULL page */

uint64_t mm_get_unmapped_area(struct mm *mm, uint64_t len, uint64_t hint)
{
	uint64_t n = align_up(len);
	if (n == 0) {
		return 0;
	}

	uint64_t f = spinlock_acquire_irqsave(&mm->lock);

	/* 1. An explicit hint wins when it is free and in bounds. */
	if (hint != 0 && (hint & PAGE_MSK) == 0 && hint >= MMAP_FLOOR &&
		hint + n <= MM_MMAP_TOP && range_free(mm, hint, hint + n)) {
		spinlock_release_irqrestore(&mm->lock, f);
		return hint;
	}

	/* 2. A randomized slot inside the ASLR window below the stack gap. */
	uint64_t off = (aslr_rand() % (MM_ASLR_SPAN / PAGE)) * PAGE;
	uint64_t base = (MM_MMAP_TOP - off - n) & ~PAGE_MSK;
	if (base >= MMAP_FLOOR && range_free(mm, base, base + n)) {
		spinlock_release_irqrestore(&mm->lock, f);
		return base;
	}

	/* 3. Deterministic top-down: walk from the highest VMA down and take
	 * the first gap (capped to the mmap area) that fits. */
	const struct vma *tail = mm->vmas;
	while (tail != NULL && tail->next != NULL) {
		tail = tail->next;
	}
	uint64_t best    = 0;
	uint64_t prev_top = MM_MMAP_TOP;
	for (const struct vma *v = tail; v != NULL; v = v->prev) {
		uint64_t low  = v->end > MMAP_FLOOR ? v->end : MMAP_FLOOR;
		uint64_t high = prev_top < MM_MMAP_TOP ? prev_top : MM_MMAP_TOP;
		if (low < high && high - low >= n) {
			best = high - n;
			break;
		}
		prev_top = v->start;
	}
	if (best == 0 && prev_top > MMAP_FLOOR &&
		prev_top - MMAP_FLOOR >= n && prev_top <= MM_MMAP_TOP) {
		best = prev_top - n; /* the gap below the lowest VMA */
	}

	spinlock_release_irqrestore(&mm->lock, f);
	return best;
}

/* ---- fault-path policy --------------------------------------------------- */

bool mm_access_ok(struct mm *mm, uint64_t addr, uint64_t error_code)
{
	if (mm == NULL) {
		return false;
	}
	uint32_t needed = (error_code & 0x2ULL) ? VM_WRITE :
		((error_code & 0x10ULL) ? VM_EXEC : VM_READ);

	uint64_t f = spinlock_acquire_irqsave(&mm->lock);
	const struct vma *v = vma_find(mm, addr & ~PAGE_MSK);
	bool ok = v != NULL && (v->flags & needed) != 0;
	spinlock_release_irqrestore(&mm->lock, f);
	return ok;
}

void mm_zero_page_init(void)
{
	uint64_t phys = pmm_alloc_page();
	if (phys == PMM_ALLOC_FAILED) {
		panic("mm: zero page allocation failed");
	}
	memset((void *)(uintptr_t)(vmm_direct_map_base() + phys), 0, PAGE);
	page_mark_reserved(phys);
	s_zero_page = phys;
	serial_write("mm: zero page reserved at ");
	serial_write_hex(phys);
	serial_write("\n");
}

uint64_t mm_zero_page_phys(void)
{
	return s_zero_page;
}

bool mm_prefault_range(struct mm *mm, uint64_t start, uint64_t end)
{
	if (mm == NULL || start >= end) {
		return start == end;
	}
	start &= ~PAGE_MSK;
	end = align_up(end);

	for (uint64_t a = start; a < end; a += PAGE) {
		uint64_t f = spinlock_acquire_irqsave(&mm->lock);

		struct vma *v = vma_find(mm, a);
		if (v == NULL) {
			/* Programmatic grow-down: no rsp window, still capped. */
			for (struct vma *g = mm->vmas; g != NULL; g = g->next) {
				if ((g->flags & VM_GROWSDOWN) == 0 || a >= g->start) {
					continue;
				}
				if (g->end - a > MM_STACK_MAX) {
					continue;
				}
				g->start = a;
				v = g;
				break;
			}
		}
		if (v == NULL || (v->flags & VM_WRITE) == 0) {
			spinlock_release_irqrestore(&mm->lock, f);
			return false;
		}

		uint64_t raw = 0;
		bool present = vmm_space_pte_peek(mm->pgd, a, &raw) &&
			(raw & 0x001ULL) != 0;
		if (present && (raw & VMM_WRITABLE) != 0) {
			spinlock_release_irqrestore(&mm->lock, f);
			continue; /* already materialized */
		}

		uint64_t phys = pmm_alloc_page();
		if (phys == PMM_ALLOC_FAILED) {
			spinlock_release_irqrestore(&mm->lock, f);
			return false;
		}
		memset((void *)(uintptr_t)(vmm_direct_map_base() + phys), 0, PAGE);
		if (present) {
			/* A zero-page mapping: copy-replace with the private page. */
			vmm_space_unmap(mm->pgd, a);
		}
		if (!vmm_space_map(mm->pgd, a, phys, vm_flags_to_pte(v->flags))) {
			pmm_free_page(phys);
			spinlock_release_irqrestore(&mm->lock, f);
			return false;
		}
		if (!present) {
			++mm->resident;
		}
		spinlock_release_irqrestore(&mm->lock, f);
		if (present) {
			/* The replaced entry's stale translation must die
			 * everywhere the mm is loaded, not just locally. */
			mm_flush_range(mm, a, a + PAGE);
		}
	}
	return true;
}

/// \brief The do_anonymous_page/do_wp_page/do_fault cut.  Caller: the #PF
/// dispatcher, with IF clear — everything here is IRQ-safe by construction
/// (mm->lock is irqsave; PMM and VMM paths are spinlock-only), except the
/// file-fill window below, which drops mm->lock and re-enables interrupts
/// so the VFS mutex's no-spinlock/no-IF-off discipline holds.
bool mm_fault(struct mm *mm, uint64_t addr, uint64_t error_code,
	uint64_t user_rsp)
{
	if (mm == NULL) {
		return false;
	}
	uint64_t page = addr & ~PAGE_MSK;
	bool write = (error_code & 0x2ULL) != 0;
	bool exec  = (error_code & 0x10ULL) != 0;
	uint32_t needed = write ? VM_WRITE : (exec ? VM_EXEC : VM_READ);

	uint64_t f = spinlock_acquire_irqsave(&mm->lock);

	struct vma *v = vma_find(mm, page);

	/* Stack auto-growth: a fault below a VM_GROWSDOWN VMA extends it down
	 * to the faulting page, bounded by MM_STACK_MAX from the VMA's top and
	 * by the classic rsp window (a wild pointer far below the stack must
	 * not silently grow it). */
	if (v == NULL) {
		for (struct vma *g = mm->vmas; g != NULL; g = g->next) {
			if ((g->flags & VM_GROWSDOWN) == 0 || page >= g->start) {
				continue;
			}
			if (g->end - page > MM_STACK_MAX) {
				continue; /* below the growth floor */
			}
			if (user_rsp > page + MM_STACK_WINDOW) {
				continue; /* not within the rsp window */
			}
			g->start = page;
			v = g;
			break;
		}
	}

	if (v == NULL || (v->flags & needed) == 0) {
		spinlock_release_irqrestore(&mm->lock, f);
		return false; /* no VMA or prot violation: the caller kills */
	}

	/* PTE state decides the materialization. */
	uint64_t raw = 0;
	bool present = vmm_space_pte_peek(mm->pgd, page, &raw) &&
		(raw & 0x001ULL) != 0;

	if (present) {
		if (!write || (raw & VMM_WRITABLE) != 0) {
			/* Permitted access to a present PTE: spurious (an A/D
			 * race or a stale entry the local invlpg already
			 * covered).  Resume. */
			spinlock_release_irqrestore(&mm->lock, f);
			return true;
		}
		uint64_t old_phys = raw & 0x000ffffffffff000ULL;

		if (v->node != NULL && (v->flags & VM_SHARED) != 0) {
			/* Write to a read-faulted shared file page: upgrade the
			 * same physical page in place — every mapper and read()
			 * must see the writes.  Leave D to hardware so msync
			 * only flushes pages actually written. */
			vmm_space_protect(mm->pgd, page,
				vm_flags_to_pte(v->flags) & ~PTE_DIRTY);
			spinlock_release_irqrestore(&mm->lock, f);
			/* A stale read-only entry can linger on any CPU that
			 * still has this mm loaded — flush after the lock. */
			mm_flush_range(mm, page, page + PAGE);
			return true;
		}

		/* do_wp_page's reuse check: sole owner of the mapped page —
		 * grant the write in place instead of copying.  The zero
		 * page and file cache pages always carry an outside
		 * reference so they can never qualify; a fork-shared page
		 * drops to 1 once the other space unmaps or copies, and the
		 * last writer then inherits it. */
		if (old_phys != s_zero_page && page_refcount(old_phys) == 1U) {
			vmm_space_protect(mm->pgd, page,
				vm_flags_to_pte(v->flags));
			spinlock_release_irqrestore(&mm->lock, f);
			mm_flush_range(mm, page, page + PAGE);
			return true;
		}

		/* Write onto a read-only private mapping: copy-on-write.  The
		 * source content is the shared zero page (anon), the
		 * read-faulted cache page (file), or a page fork still
		 * shares with the other address space — all uniform under
		 * refcount > 1. */
		uint64_t priv = pmm_alloc_page();
		if (priv == PMM_ALLOC_FAILED) {
			spinlock_release_irqrestore(&mm->lock, f);
			return false; /* OOM: kill rather than loop */
		}
		uint8_t *dst = (uint8_t *)(uintptr_t)
			(vmm_direct_map_base() + priv);
		if (old_phys == s_zero_page) {
			memset(dst, 0, PAGE);
		} else {
			memcpy(dst, (const void *)(uintptr_t)
				(vmm_direct_map_base() + old_phys), PAGE);
		}
		vmm_space_unmap(mm->pgd, page);
		vmm_space_map(mm->pgd, page, priv, vm_flags_to_pte(v->flags));
		/* resident: one PTE replaced by one PTE — unchanged. */
		spinlock_release_irqrestore(&mm->lock, f);
		/* Retire the stale translation everywhere before dropping
		 * the old page's PTE reference (unmap-then-flush order). */
		mm_flush_range(mm, page, page + PAGE);
		if (old_phys != s_zero_page) {
			pmm_free_page(old_phys);
		}
		return true;
	}

	if (v->node != NULL) {
		/* Missing PTE on a file VMA: fill through the page cache —
		 * filemap_fault.  The fill needs the VFS mutex, a sleeping
		 * lock whose discipline forbids spinlock or IF-off holders,
		 * so drop mm->lock and re-enable interrupts around the
		 * window.  Scheduling from inside the #PF is safe here: this
		 * mm is single-threaded (nothing else mutates its VMAs), the
		 * interrupted ring-3 frame lives on this thread's kernel
		 * stack and survives the preemption, and schedule() itself
		 * is entered with IF clear from the timer ISR routinely. */
		struct vfs_node *node = vfs_node_get(v->node);
		uint64_t index = v->pgoff + (page - v->start) / PAGE;
		bool shared = (v->flags & VM_SHARED) != 0;
		spinlock_release_irqrestore(&mm->lock, f);

		uint64_t saved;
		__asm__ volatile("pushfq; pop %0; sti"
			: "=r"(saved) :: "memory");
		vfs_fs_lock();
		bool was_cached = filecache_page_present(node, index);
		vfs_page_t *cp = filecache_page_get(node, index);
		uint64_t priv = 0;
		if (cp != NULL) {
			if (!was_cached) {
				/* Readahead window: warm the next pages so a
				 * sequential walk faults from cache. */
				filecache_prefetch(node, index, MM_READAHEAD);
			}
			if (write && !shared) {
				/* do_cow_fault: the copy happens under the
				 * VFS mutex so no concurrent write can tear
				 * the snapshot. */
				priv = pmm_alloc_page();
				if (priv != PMM_ALLOC_FAILED) {
					memcpy((void *)(uintptr_t)
						(vmm_direct_map_base() + priv),
						cp->addr, PAGE);
					/* The taken reference goes with the
					 * copy: the mapping is private now. */
					pmm_free_page(cp->phys);
					cp = NULL;
				}
			}
		}

		bool ok = false;
		uint64_t phys = (cp != NULL) ? cp->phys : priv;
		if (phys != 0) {
			/* The PTE write stays inside the mutex hold: paired
			 * with mm_unmap_node_pages running under it from
			 * vfs_mapping_invalidate, {fill, install} is atomic
			 * against truncate — a page the cache is dropping
			 * can never be mapped in behind its back.  Lock
			 * order is vfs -> mm->lock; nothing takes the
			 * mutex while holding an mm lock. */
			f = spinlock_acquire_irqsave(&mm->lock);
			/* Re-validate: single-threaded means nothing should
			 * have moved, but the window slept — verify before
			 * installing into a possibly-unchanged VMA. */
			v = vma_find(mm, page);
			if (v != NULL && v->node == node &&
				(v->flags & needed) != 0) {
				uint64_t pte;
				if (cp == NULL) {
					pte = vm_flags_to_pte(v->flags);
				} else if (write) {
					/* Shared write: leave D to hardware so
					 * msync flushes only real writes. */
					pte = vm_flags_to_pte(v->flags) &
						~PTE_DIRTY;
				} else {
					pte = vm_flags_to_pte(
						v->flags & ~VM_WRITE);
				}
				if (vmm_space_map(mm->pgd, page, phys, pte)) {
					++mm->resident;
					ok = true; /* the PTE owns the ref */
				}
			}
			if (!ok) {
				/* The VMA changed or the map failed: drop the
				 * page (its cache reference, or the private
				 * copy) and report not-handled. */
				pmm_free_page(phys);
			}
			spinlock_release_irqrestore(&mm->lock, f);
		}
		vfs_fs_unlock();
		__asm__ volatile("push %0; popfq"
			:: "r"(saved) : "memory", "cc");
		vfs_node_put(node);
		return ok;
	}

	if (write) {
		/* First write: a private zeroed page, writable. */
		uint64_t phys = pmm_alloc_page();
		if (phys == PMM_ALLOC_FAILED) {
			spinlock_release_irqrestore(&mm->lock, f);
			return false;
		}
		memset((void *)(uintptr_t)(vmm_direct_map_base() + phys), 0,
			PAGE);
		if (!vmm_space_map(mm->pgd, page, phys,
				vm_flags_to_pte(v->flags))) {
			pmm_free_page(phys);
			spinlock_release_irqrestore(&mm->lock, f);
			return false;
		}
		++mm->resident;
		spinlock_release_irqrestore(&mm->lock, f);
		return true;
	}

	/* First read (or instruction fetch): the shared zero page, read-only.
	 * No flush needed — the entry was not present. */
	vmm_space_map(mm->pgd, page, s_zero_page,
		vm_flags_to_pte(v->flags & ~VM_WRITE));
	++mm->resident;
	spinlock_release_irqrestore(&mm->lock, f);
	return true;
}

/* ---- msync --------------------------------------------------------------- */

#define MSYNC_BATCH 64U

int64_t mm_sync_range(struct mm *mm, uint64_t start, uint64_t len)
{
	if (mm == NULL) {
		return -VFS_EINVAL;
	}
	start &= ~PAGE_MSK;
	uint64_t end = start + align_up(len);
	if (len == 0 || end <= start || end > MM_USER_TOP) {
		return -VFS_EINVAL;
	}

	struct {
		struct vfs_node *node;
		uint64_t index;
	} batch[MSYNC_BATCH];
	unsigned n = 0;

	/* Collect the dirty shared file pages under the mm lock (node_get is
	 * spinlock-only, so it is safe here); write them back outside it. */
	uint64_t f = spinlock_acquire_irqsave(&mm->lock);
	for (const struct vma *v = mm->vmas; v != NULL && n < MSYNC_BATCH;
		v = v->next) {
		if (v->node == NULL || (v->flags & VM_SHARED) == 0 ||
			(v->flags & VM_WRITE) == 0) {
			continue;
		}
		uint64_t s = v->start > start ? v->start : start;
		uint64_t e = v->end < end ? v->end : end;
		for (uint64_t a = s; a < e && n < MSYNC_BATCH; a += PAGE) {
			uint64_t raw = 0;
			if (vmm_space_pte_peek(mm->pgd, a, &raw) &&
				(raw & PTE_DIRTY) != 0) {
				batch[n].node = vfs_node_get(v->node);
				batch[n].index = v->pgoff + (a - v->start) / PAGE;
				++n;
			}
		}
	}
	spinlock_release_irqrestore(&mm->lock, f);

	if (n == 0) {
		return 0;
	}

	uint64_t flushed = 0;
	int64_t ret = (int64_t)(n * PAGE);
	vfs_fs_lock();
	for (unsigned i = 0; i < n; ++i) {
		vfs_page_t *p = filecache_page_find(batch[i].node,
			batch[i].index);
		if (p == NULL) {
			continue; /* invalidate dropped the PTE between collect
				   * and flush */
		}
		p->dirty_from = 0;
		p->dirty_to = VFS_PAGE_SIZE;
		vfs_mapping_t *m = batch[i].node->mapping;
		int r = m->a_ops->writepage(m, p);
		if (r != 0) {
			ret = r;
			break;
		}
		flushed += PAGE;
	}
	vfs_fs_unlock();
	for (unsigned i = 0; i < n; ++i) {
		vfs_node_put(batch[i].node);
	}
	(void)flushed;
	return ret;
}

/* ---- reverse mapping: invalidate unmaps user PTEs --------------------- */

/// \brief Pin `mm` unless its last reference is already gone.  The rmap
/// snapshot can meet a VMA whose owner is mid-teardown (the VMA unlinks
/// under the locks teardown still has to take); a dead mm's own unmap
/// clears those PTEs anyway, so skipping it is correct.
static bool mm_get_unless_dead(struct mm *mm)
{
	uint32_t u = __atomic_load_n(&mm->users, __ATOMIC_RELAXED);
	while (u != 0U) {
		if (__atomic_compare_exchange_n(&mm->users, &u, u + 1U,
			false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			return true;
		}
	}
	return false;
}

#define RMAP_BATCH 32U ///< \brief PTEs unmapped per mm->lock hold

/// \brief One address space's share of mm_unmap_node_pages: clear every
/// present PTE inside a VMA of `node` that points at that node's cached
/// copy, then flush and drop the PTE's reference outside the lock.  A
/// pass stops at RMAP_BATCH pages; cleared entries can never re-match,
/// so each rescan makes progress.
static void mm_unmap_mapping(struct mm *mm, struct vfs_node *node)
{
	for (;;) {
		struct {
			uint64_t va, phys;
		} batch[RMAP_BATCH];
		unsigned cnt = 0;

		uint64_t f = spinlock_acquire_irqsave(&mm->lock);
		for (const struct vma *v = mm->vmas;
			v != NULL && cnt < RMAP_BATCH; v = v->next) {
			if (v->node != node) {
				continue;
			}
			for (uint64_t a = v->start;
				a < v->end && cnt < RMAP_BATCH; a += PAGE) {
				uint64_t phys = 0;
				if (!pte_present(mm, a, &phys)) {
					continue;
				}
				uint64_t index = v->pgoff +
					(a - v->start) / PAGE;
				const vfs_page_t *p =
					filecache_page_find(node, index);
				if (p == NULL || phys != p->phys) {
					continue;
				}
				vmm_space_unmap(mm->pgd, a);
				--mm->resident;
				batch[cnt].va   = a;
				batch[cnt].phys = phys;
				++cnt;
			}
		}
		spinlock_release_irqrestore(&mm->lock, f);

		if (cnt == 0) {
			return;
		}
		/* One targeted flush for the whole batch's span — this mm may
		 * be loaded on another CPU (lazily, under a kernel thread), so
		 * the local invlpg is not enough — then the PTE references
		 * drop (the lifecycle contract: invalidation completes
		 * before reuse). */
		uint64_t lo = batch[0].va, hi = batch[0].va;
		for (unsigned i = 1; i < cnt; ++i) {
			if (batch[i].va < lo) lo = batch[i].va;
			if (batch[i].va > hi) hi = batch[i].va;
		}
		mm_flush_range(mm, lo, hi + PAGE);
		for (unsigned i = 0; i < cnt; ++i) {
			pmm_free_page(batch[i].phys);
		}
	}
}

void mm_unmap_node_pages(struct vfs_node *node)
{
	if (node == NULL || node->mapping == NULL) {
		return;
	}

	/* Snapshot the distinct mms on the inode's VMA list.  VMAs created
	 * during the invalidation are safe to miss: file PTEs only ever
	 * appear through the fault path, which needs the VFS mutex the
	 * caller is still holding. */
	uint64_t f = spinlock_acquire_irqsave(&s_rmap_lock);
	size_t n = 0;
	for (const struct vma *v = node->mmap_vmas; v != NULL;
		v = v->rmap_next) {
		++n;
	}
	struct mm **mms = n > 0 ? kmalloc(n * sizeof(*mms)) : NULL;
	size_t k = 0;
	if (mms != NULL) {
		for (const struct vma *v = node->mmap_vmas;
			v != NULL && k < n; v = v->rmap_next) {
			bool seen = false;
			for (size_t i = 0; i < k; ++i) {
				if (mms[i] == v->mm) {
					seen = true;
					break;
				}
			}
			if (!seen && mm_get_unless_dead(v->mm)) {
				mms[k++] = v->mm;
			}
		}
	}
	spinlock_release_irqrestore(&s_rmap_lock, f);

	if (mms == NULL && n > 0) {
		serial_write("mm: unmap_node_pages snapshot alloc failed; "
			"stale mappings retained\n");
	}
	for (size_t i = 0; i < k; ++i) {
		mm_unmap_mapping(mms[i], node);
		mm_put(mms[i]);
	}
	kfree(mms);
}

/* ---- fork: duplicate the address space ---------------------------------- */

#define FORK_FLUSH_SPANS 16U ///< \brief VMA ranges flushed individually past this

struct mm *mm_fork(struct mm *parent)
{
	if (parent == NULL) {
		return NULL;
	}
	struct mm *child = mm_alloc();
	if (child == NULL) {
		return NULL;
	}

	uint64_t spans[FORK_FLUSH_SPANS][2];
	unsigned nspans = 0;
	bool flush_all = false;

	uint64_t f = spinlock_acquire_irqsave(&parent->lock);
	for (const struct vma *pv = parent->vmas; pv != NULL; pv = pv->next) {
		struct vfs_node *held =
			pv->node != NULL ? vfs_node_get(pv->node) : NULL;
		/* The child is still private: its own lock is unneeded, and the
		 * rmap link inside vma_insert nests under the parent lock we
		 * already hold.  vma_insert allocates the child's VMA. */
		if (!vma_insert(child, pv->start, pv->end, pv->flags, held,
				pv->pgoff)) {
			if (held != NULL) {
				vfs_node_put(held);
			}
			goto fork_fail; /* earlier downgrades still need a flush */
		}

		/* Private writable mappings become copy-on-write: the parent's
		 * PTE loses write too, so its next write faults exactly like
		 * the child's.  Shared and read-only pages keep their flags —
		 * VM_SHARED file pages stay one physical page across both. */
		bool cow = (pv->flags & VM_WRITE) != 0 &&
			(pv->flags & VM_SHARED) == 0;
		bool downgraded = false;
		for (uint64_t a = pv->start; a < pv->end; a += PAGE) {
			uint64_t raw = 0;
			if (!vmm_space_pte_peek(parent->pgd, a, &raw) ||
				(raw & 0x001ULL) == 0) {
				continue;
			}
			uint64_t phys = raw & 0x000ffffffffff000ULL;
			uint64_t cfl = raw & ~0x000ffffffffff000ULL;
			if (cow && (raw & VMM_WRITABLE) != 0) {
				cfl &= ~VMM_WRITABLE;
				vmm_space_protect(parent->pgd, a, cfl);
				downgraded = true;
			}
			if (!vmm_space_map(child->pgd, a, phys, cfl)) {
				goto fork_fail;
			}
			/* The child's PTE takes its own reference; the zero
			 * page is reserved and shared by contract instead. */
			if (phys != s_zero_page) {
				page_ref_get(phys);
			}
			++child->resident;
		}
		if (downgraded) {
			if (nspans < FORK_FLUSH_SPANS) {
				spans[nspans][0] = pv->start;
				spans[nspans][1] = pv->end;
				++nspans;
			} else {
				flush_all = true;
			}
		}
	}
	child->start_brk = parent->start_brk;
	child->brk       = parent->brk;
	spinlock_release_irqrestore(&parent->lock, f);

	/* The parent's downgraded PTEs must lose their stale writable
	 * translations wherever it is loaded — flush after the lock, targeted
	 * at cpu_mask (this CPU's bit covers the usual "still running" case). */
	if (flush_all) {
		mm_flush_range(parent, 0, MM_USER_TOP);
	} else {
		for (unsigned i = 0; i < nspans; ++i) {
			mm_flush_range(parent, spans[i][0], spans[i][1]);
		}
	}
	return child;

fork_fail:
	spinlock_release_irqrestore(&parent->lock, f);
	mm_flush_range(parent, 0, MM_USER_TOP);
	mm_put(child);
	return NULL;
}
