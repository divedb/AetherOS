#ifndef _AETHER_MM_H
#define _AETHER_MM_H

#include <stdbool.h>
#include <stdint.h>

#include <aether/spinlock.h>

struct vfs_node;

/// \file include/aether/mm.h
///
/// \brief The per-process address-space policy layer: `struct mm` plus its
/// VMA list, and the range operations mmap/munmap/mprotect/brk are built on.
///
/// The page tables are the *cache* of the VMA list's decisions, never the
/// source of truth: every mapping goes through a VMA, and the fault path
/// consults the VMA (not just the PTE) before deciding that a user fault is
/// fatal.  In Phase 3 pages are still mapped eagerly — mm_map_anon_range()
/// allocates at mmap/brk time — so the fault path is a policy check only;
/// Phase 4 will turn the same VMA decision into demand paging.
///
/// Locking: `mm->lock` (IRQ-safe) guards the VMA list, brk and the resident
/// count.  It is taken *before* the VMM lock whenever both are needed
/// (mapping and unmapping walk VMAs while editing PTEs), matching the
/// existing `vmm_lock -> pmm` ordering: mm -> vmm -> pmm, never the other
/// way.  The final mm_put() may run from the scheduler's reaper (timer ISR,
/// IF clear), so every path here is IRQ-safe and never waits for another
/// CPU.
///
/// Two further locks join at the leaves.  A single `s_rmap_lock` guards
/// every inode's `mmap_vmas` list (the reverse map truncate invalidation
/// walks): VMA registration edits it inside `mm->lock`, so the order is
/// mm -> rmap, and the invalidation snapshot takes it alone.  The VFS
/// mutex sits *above* `mm->lock` — the file-fault fill and
/// mm_unmap_node_pages both run vfs -> mm — and nothing may take the
/// mutex while holding an mm lock.

/* VMA access permissions; VM_ANON marks private anonymous backing.
 * VM_GROWSDOWN marks a stack VMA that the fault path may extend downward.
 * VM_SHARED marks a file VMA whose pages are the cache's own (writes are
 * visible to every mapper and to read()); without it, file VMA pages are
 * mapped read-only and writes copy privately (MAP_PRIVATE). */
#define VM_READ     0x1U
#define VM_WRITE    0x2U
#define VM_EXEC     0x4U
#define VM_ANON     0x8U
#define VM_GROWSDOWN 0x10U
#define VM_SHARED   0x20U

/* Layout of the user half (matches exec.c's stack and uaccess' limit). */
#define MM_USER_TOP   0x800000000000ULL ///< \brief exclusive top of user space
#define MM_MMAP_GAP   (64ULL * 1024 * 1024)   ///< \brief reserved below the stack
#define MM_MMAP_TOP   (MM_USER_TOP - MM_MMAP_GAP)
#define MM_ASLR_SPAN  (256ULL * 1024 * 1024) ///< \brief randomization window
#define MM_STACK_MAX  (8ULL * 1024 * 1024)   ///< \brief RLIMIT_STACK analog
#define MM_STACK_WINDOW (64ULL * 1024)       ///< \brief grow-down rsp window

struct vma {
	uint64_t start;          ///< \brief first byte, page-aligned
	uint64_t end;            ///< \brief one past the last byte, page-aligned
	uint32_t flags;          ///< \brief VM_* combination
	struct vfs_node *node;   ///< \brief file backing (NULL = anonymous); the VMA holds a node reference
	uint64_t pgoff;          ///< \brief file page index of `start` (file VMAs)
	struct mm *mm;           ///< \brief owning address space (rmap needs the pgd)
	struct vma *prev, *next; ///< \brief sorted by start, guarded by mm->lock
	struct vma *rmap_prev, *rmap_next; ///< \brief node->mmap_vmas chain (file VMAs only)
};

struct mm {
	uint64_t    pgd;        ///< \brief PML4 physical (vmm_space_create result)
	struct vma *vmas;       ///< \brief sorted list head, guarded by mm->lock
	uint32_t    users;      ///< \brief reference count; last put destroys
	uint64_t    resident;   ///< \brief mapped user pages (RSS)
	uint64_t    start_brk;  ///< \brief heap origin, set by the ELF loader
	uint64_t    brk;        ///< \brief current break (raw, like Linux)
	/// \brief CPUs whose CR3 currently holds this mm's PML4 — the target set
	/// for user-half shootdowns.  Maintained by the context switch: a bit is
	/// set before the CPU loads the mm and cleared after it loads something
	/// else.  A kernel thread inherits whatever mm the CPU last ran (lazy
	/// TLB), so a set bit does not mean this mm's thread is running there —
	/// only that its translations may still be cached.
	uint64_t    cpu_mask;
	/// \brief CPUs in cpu_mask that owe this mm a full flush.  A shooter that
	/// cannot wait for IPI acks (anything running under IF-off, e.g. the #PF
	/// path) sets these bits; the target clears its own at its next dispatch
	/// into the mm and reloads CR3.  Stale entries can never be *used* while
	/// a bit is pending — user code for this mm only runs after that check.
	uint64_t    cpu_need_flush;
	spinlock_t  lock;       ///< \brief guards vmas/brk/resident
};

/// \brief Create an empty address space with one reference for the caller.
struct mm *mm_alloc(void);

/// \brief Take a reference; pairs with mm_put.
void mm_get(struct mm *mm);

/// \brief Drop a reference. The last one tears the whole space down: every
/// VMA page is freed, then the page tables, then the mm itself.  Safe from
/// the scheduler reaper (IRQs off), same contract as vmm_space_destroy.
void mm_put(struct mm *mm);

/// \brief Record a VMA for [start, start+len) without touching page tables.
/// The page range must be free and mapped by the caller (the ELF loader
/// maps segment pages itself); permissions land in the fault-path policy.
/// Rounds start up and len up to page granularity.
bool mm_add_vma(struct mm *mm, uint64_t start, uint64_t len, uint32_t flags);

/// \brief Map one already-owned physical page at a page-aligned `virt`,
/// counting it resident.  The mapping itself does not flush: it only ever
/// fills a not-present entry, which cannot be cached anywhere.
/// Used by the ELF loader, which fills the page itself before mapping it.
bool mm_map_page(struct mm *mm, uint64_t virt, uint64_t phys,
	uint32_t flags);

/// \brief Record the heap origin after loading an image; sets start_brk=brk.
void mm_set_brk_base(struct mm *mm, uint64_t brk_base);

/// \brief Load CR3 with this mm's PML4.
static inline void mm_switch(const struct mm *mm)
{
	__asm__ volatile("mov %0, %%cr3" : : "r"(mm->pgd) : "memory");
}

/// \brief Context-switch bookkeeping for cpu_mask: call on the switching CPU
/// BEFORE loading this mm's PML4, and AFTER loading a different one.  The
/// asymmetry is the safe direction both ways: a set bit can only ever
/// over-report a CPU as a shootdown target, never miss one that is loaded.
static inline void mm_cpu_enter(struct mm *mm, uint32_t cpu)
{
	__atomic_or_fetch(&mm->cpu_mask, 1ULL << cpu, __ATOMIC_SEQ_CST);
}

static inline void mm_cpu_leave(struct mm *mm, uint32_t cpu)
{
	__atomic_and_fetch(&mm->cpu_mask, ~(1ULL << cpu), __ATOMIC_SEQ_CST);
}

/// \brief Clear this CPU's deferred-flush bit, reporting whether one was
/// pending — the dispatcher reloads CR3 when it was.  Called on every
/// user-thread dispatch; a fresh load already subsumes the flush.
static inline bool mm_flush_test_and_clear(struct mm *mm, uint32_t cpu)
{
	return (__atomic_and_fetch(&mm->cpu_need_flush,
		~(1ULL << cpu), __ATOMIC_SEQ_CST) & (1ULL << cpu)) != 0U;
}

/// \brief The VMA covering `addr`, or NULL. Caller must hold mm->lock.
struct vma *vma_find(const struct mm *mm, uint64_t addr);

/// \brief Record the VMA for [start, start+len) and map nothing.  Pages
/// materialize on fault (mm_fault): a read fault maps the shared zero page
/// read-only; a write fault allocates a private zeroed page.  Rounds start
/// up and len up to page granularity.
bool mm_map_anon_range(struct mm *mm, uint64_t start, uint64_t len,
	uint32_t flags);

/// \brief Record a file-backed VMA for [start, start+len) — mmap(fd)'s and
/// the ELF loader's path.  Takes a reference on `node` (the caller's own
/// reference is untouched).  Pages materialize on fault through the page
/// cache: reads map the cache page (read-only unless VM_SHARED|VM_WRITE),
/// private writes copy, shared writes map the cache page itself.  Beyond
/// EOF the fault path fills zeros.
bool mm_map_file_range(struct mm *mm, uint64_t start, uint64_t len,
	uint32_t flags, struct vfs_node *node, uint64_t pgoff);

/// \brief Unmap [start, end) — PTEs cleared, backing pages freed, VMAs
/// split/removed. Holes are skipped (Linux munmap semantics).
void mm_unmap_range(struct mm *mm, uint64_t start, uint64_t end);

/// \brief Change permissions of [start, start+len): PTEs rewritten and VMA
/// flags updated, splitting the list as needed.
/// \return true if every overlapping VMA permitted the change.
bool mm_protect_range(struct mm *mm, uint64_t start, uint64_t len,
	uint32_t flags);

/// \brief Set the program break. addr 0 (or below start_brk) queries the
/// current break; growth eagerly maps zeroed pages, shrink unmaps.
/// \return the resulting break, or the old break if the request failed.
uint64_t mm_brk(struct mm *mm, uint64_t addr);

/// \brief Find a page-aligned, VMA-free `len`-sized gap for a new mapping.
/// Uses `hint` as the first candidate (when free), then an ASLR-randomized
/// slot in the window below MM_MMAP_TOP, then a deterministic top-down
/// search.  The result never overlaps the stack gap or the kernel half.
uint64_t mm_get_unmapped_area(struct mm *mm, uint64_t len, uint64_t hint);

/// \brief VMA policy check for the #PF path: true when a VMA covers `addr`
/// and permits the access encoded in the x86 error code.  Does not look at
/// the PTE: with eager mapping a permitted fault with a present PTE is
/// spurious (resume), and any other combination is fatal.
/// \param error_code raw #PF error code (bit 1 = write, bit 4 = fetch).
bool mm_access_ok(struct mm *mm, uint64_t addr, uint64_t error_code);

/// \brief Demand paging for anonymous VMAs — the fault reconciler.  Handles
/// a user #PF when a VMA permits the access: a missing PTE materializes
/// (read/exec faults map the shared zero page read-only, write faults
/// allocate and map a private zeroed page), a write to a zero-page mapping
/// copies into a private writable page (the CoW primitive), and a
/// present+permitted PTE is spurious.  A VM_GROWSDOWN VMA extends downward
/// for faults below its start, bounded by MM_STACK_MAX and the classic
/// rsp window.  IRQ-safe (the #PF handler runs with IF clear).
/// \param addr faulting address (CR2), any alignment.
/// \param error_code raw #PF error code.
/// \param user_rsp ring-3 RSP from the fault frame, for grow-down checks.
/// \return true when the fault is handled (resume), false when the access
/// is a policy violation or allocation failed (caller kills the process).
bool mm_fault(struct mm *mm, uint64_t addr, uint64_t error_code,
	uint64_t user_rsp);

/// \brief Allocate and reserve the shared zero page.  Boot-time, after the
/// buddy allocator is live; panics on failure.
void mm_zero_page_init(void);

/// \brief Materialize writable pages for [start, end) — the kernel-side
/// stack builder (Linux's setup_arg_pages analog).  Unlike mm_fault this
/// grows a VM_GROWSDOWN VMA programmatically, without the rsp window: the
/// caller is deterministically constructing the initial stack, not
/// reacting to a user access.  Existing writable PTEs are left alone;
/// zero-page mappings are copy-replaced.  IRQ-safe.
/// \return true when every page in the range is writable-backed.
bool mm_prefault_range(struct mm *mm, uint64_t start, uint64_t end);

/// \brief msync's engine: write back the dirty pages of shared file VMAs
/// in [start, start+len) through the cache's writepage.  Thread context
/// only — takes the VFS mutex.  Returns the byte count of the flushed
/// range, or a negative VFS_E* on I/O failure.
int64_t mm_sync_range(struct mm *mm, uint64_t start, uint64_t len);

/// \brief unmap_mapping_range: drop every user PTE pointing at a cached
/// page of `node`, in every address space registered on the inode's
/// mmap_vmas list.  Clears each PTE under the owning mm's lock, flushes
/// the translation (local invlpg plus cross-CPU shootdown), then drops
/// the PTE's page reference — private CoW copies (phys differs from the
/// cache page) are not the mapping's pages and stay mapped.
/// Caller holds the VFS mutex (vfs_mapping_invalidate); the cache pages
/// are still the cache's — their phys values are stable during the walk.
void mm_unmap_node_pages(struct vfs_node *node);

/// \brief dup_mm: build a private copy of `parent`'s address space for fork.
/// Every VMA is duplicated (file VMAs take their own node reference and rmap
/// link); every present PTE is cloned into the child's page tables with its
/// own page reference.  Private writable pages are write-protected in BOTH
/// spaces — the first write faults through the same refcount-1/copy CoW
/// logic as the zero page — while VM_SHARED pages keep their flags and stay
/// a single physical page.  Returns the new mm (one reference), NULL on OOM.
struct mm *mm_fork(struct mm *parent);

/// \brief Physical address of the shared zero page (for tests/debug).
uint64_t mm_zero_page_phys(void);

#endif
