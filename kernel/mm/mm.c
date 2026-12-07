#include "mm/mm.h"

#include <stddef.h>

#include "core/panic.h"
#include "core/spinlock.h"
#include "drivers/tty/serial.h"
#include "lib/string.h"
#include "mm/heap.h"
#include "mm/page.h"
#include "mm/pmm.h"
#include "mm/vmm.h"

#define PAGE     OS_PAGE_SIZE
#define PAGE_MSK (OS_PAGE_SIZE - 1ULL)

#define PTE_ACCESSED 0x020ULL ///< \brief set at install; never rely on the TLB
#define PTE_DIRTY    0x040ULL ///< \brief set with WRITABLE for the same reason

static uint64_t s_zero_page; ///< \brief shared read-only zero page (reserved)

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

static struct vma *vma_alloc(uint64_t start, uint64_t end, uint32_t flags)
{
	struct vma *v = kmalloc(sizeof(*v));
	if (v == NULL) {
		return NULL;
	}
	v->start = start;
	v->end   = end;
	v->flags = flags;
	v->prev  = NULL;
	v->next  = NULL;
	return v;
}

/// \brief Insert [start, end) keeping the list sorted, merging into a
/// neighbour when contiguous with identical flags (Linux's can_vma_merge).
/// Returns false on overlap or allocation failure; the list is unchanged.
static bool vma_insert(struct mm *mm, uint64_t start, uint64_t end,
	uint32_t flags)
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

	if (prev != NULL && prev->end == start && prev->flags == flags) {
		prev->end = end;
		if (next != NULL && next->start == end && next->flags == flags) {
			prev->end = next->end;
			prev->next = next->next;
			if (next->next != NULL) {
				next->next->prev = prev;
			}
			kfree(next);
		}
		return true;
	}
	if (next != NULL && next->start == end && next->flags == flags) {
		next->start = start;
		return true;
	}

	struct vma *v = vma_alloc(start, end, flags);
	if (v == NULL) {
		return false;
	}
	v->prev = prev;
	v->next = next;
	*link   = v;
	if (next != NULL) {
		next->prev = v;
	}
	return true;
}

/// \brief Split `v` at `addr` so a boundary exists between the two halves.
/// Returns the VMA that starts at `addr`, or NULL when no split was needed
/// or allocation failed.
static struct vma *vma_split(struct mm *mm, struct vma *v, uint64_t addr)
{
	if (addr <= v->start || addr >= v->end) {
		return NULL;
	}
	struct vma *tail = vma_alloc(addr, v->end, v->flags);
	if (tail == NULL) {
		return NULL;
	}
	tail->prev = v;
	tail->next = v->next;
	v->end     = addr;
	v->next    = tail;
	if (tail->next != NULL) {
		tail->next->prev = tail;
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
			kfree(v);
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

/// \brief A user fault or syscall touching this mm runs on this CPU exactly
/// when CR3 equals the mm's PML4.  Only that CPU can hold translations of a
/// single-threaded user half, so updates use the no-broadcast space ops plus
/// a local invlpg when loaded — deliberately avoiding vmm_unmap/protect,
/// whose cross-CPU broadcast must not run under the IRQ-off mm->lock.
static bool mm_is_active(const struct mm *mm)
{
	return mm->pgd == vmm_current_cr3();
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

static void clear_pte(struct mm *mm, uint64_t virt)
{
	if (vmm_space_unmap(mm->pgd, virt) && mm_is_active(mm)) {
		vmm_invlpg(virt);
	}
}

static void set_pte_flags(struct mm *mm, uint64_t virt, uint64_t flags)
{
	if (vmm_space_protect(mm->pgd, virt, flags) && mm_is_active(mm)) {
		vmm_invlpg(virt);
	}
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
	bool ok = vma_insert(mm, start, end, flags);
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
	bool ok = vma_insert(mm, start, end, flags | VM_ANON);
	spinlock_release_irqrestore(&mm->lock, f);
	return ok;
}

void mm_unmap_range(struct mm *mm, uint64_t start, uint64_t end)
{
	if (end <= start) {
		return;
	}

	uint64_t f = spinlock_acquire_irqsave(&mm->lock);
	for (const struct vma *v = mm->vmas; v != NULL; v = v->next) {
		uint64_t s = v->start > start ? v->start : start;
		uint64_t e = v->end < end ? v->end : end;
		for (uint64_t a = s; a < e; a += PAGE) {
			uint64_t phys = 0;
			if (pte_present(mm, a, &phys)) {
				clear_pte(mm, a);
				--mm->resident;
				/* Zero-page mappings are shared and immortal: the
				 * PTE goes, the page stays.  (Reserved-stamped at
				 * init, so a free here would panic anyway.) */
				if (phys != s_zero_page) {
					pmm_free_page(phys);
				}
			}
		}
	}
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
		v->flags = flags | (v->flags & VM_ANON);
		for (uint64_t a = v->start; a < v->end; a += PAGE) {
			set_pte_flags(mm, a, pte);
		}
	}
	spinlock_release_irqrestore(&mm->lock, f);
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
		if (present) {
			if (mm_is_active(mm)) {
				vmm_invlpg(a);
			}
		} else {
			++mm->resident;
		}
		spinlock_release_irqrestore(&mm->lock, f);
	}
	return true;
}

/// \brief The do_anonymous_page/do_wp_page cut.  Caller: the #PF dispatcher,
/// with IF clear — everything here is IRQ-safe by construction (mm->lock is
/// irqsave; PMM and VMM paths are spinlock-only).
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
		/* Write to the read-only zero-page mapping: copy-on-write in
		 * miniature — replace it with a private zeroed page.  This is
		 * the only RO-present PTE a write-permitted anon VMA can hold:
		 * private pages install writable, and mprotected ranges were
		 * rejected above by the VMA flags. */
		uint64_t phys = pmm_alloc_page();
		if (phys == PMM_ALLOC_FAILED) {
			spinlock_release_irqrestore(&mm->lock, f);
			return false; /* OOM: kill rather than loop */
		}
		memset((void *)(uintptr_t)(vmm_direct_map_base() + phys), 0,
			PAGE);
		vmm_space_unmap(mm->pgd, page);
		vmm_space_map(mm->pgd, page, phys, vm_flags_to_pte(v->flags));
		if (mm_is_active(mm)) {
			/* The old RO translation may be cached on this CPU. */
			vmm_invlpg(page);
		}
		/* resident: one PTE replaced by one PTE — unchanged. */
		spinlock_release_irqrestore(&mm->lock, f);
		return true;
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
