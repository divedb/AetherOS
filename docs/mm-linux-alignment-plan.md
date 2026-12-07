# Design: the Linux mm alignment plan

Status: PLANNING — research and design, nothing implemented. Revision 2.

**Revision note.** The first draft of this plan kept every existing ABI
(`pmm_alloc_page`, `kmalloc`'s heap, the pmm/vmm/heap ktest suites) and
shaped Linux *around* them. By explicit decision that constraint is
dropped: the mm module adopts Linux's names, file layout, and structures
wherever they differ, callers are rewritten, and the module ktests are
deleted and rewritten against the new interfaces. The only gates that must
stay green end-to-end are the boot smoke test and the userland session
test. Verified against current mainline (7.x, 2026-12: `init/main.c`,
`mm/{mm_init,page_alloc,memblock,memory,mmap,mu_gather,slub,vmalloc}.c`,
`arch/x86/mm/{pgtable,init_64,fault,tlb}.c`, `kernel/fork.c`) and against
this tree (`kernel/mm/`, `kernel/arch/x86_64/{idt,tlb}.c`,
`kernel/fs/exec.c`, `kernel/core/process.c`,
`kernel/fs/pagecache/pagecache.c`, `include/os/bootinfo.h`).

## The one-sentence version

Stop having "an mm module" and have Linux's instead: memblock →
free_area_init → buddy zones over a vmemmap-backed `struct page`, SLUB
kmalloc plus vmalloc, per-process `mm_struct` with an rbtree of VMAs,
demand paging with the zero page and COW, mmu_gather teardown with
mm_cpumask-directed flushes, and `pgd_ctor`/`pgd_list`/
`arch_sync_kernel_mappings` for the shared kernel half — with the pmm/vmm/
heap trio and their tests deleted rather than wrapped.

## What already matches (and stays)

- **uaccess** (kernel/mm/uaccess.c): `rep movsb` under SMAP + exception
  table is already Linux's design. Untouched.
- **The NX direct map + separate higher-half text** is the same hardening
  split. Untouched.
- **kernel_main's init order** already mirrors `setup_arch →
  mm_core_init`: the milestones formalize the names, not the order.
- **vmm_space_create's kernel-half clone** is `pgd_ctor`'s
  `clone_pgd_range` already — it just lacked the other half of the design
  (`pgd_list` + sync), which milestone 3 adds.

## The constraint change, and what it buys

Dropping interface compatibility is what makes the real alignment
affordable:

- The **bitmap PMM dies** rather than being kept as a "memblock role".
  Linux's early allocator is a *region list*, not a bitmap; adopting
  memblock's actual shape (memory[] + reserved[] arrays, add/reserve/
  alloc/free_all, then frozen) is only possible if `pmm_*` callers move.
- The **private-VA-range heap dies** rather than being kept behind
  `kmalloc`. SLUB's model — slab pages on the buddy, objects addressed
  through the direct map, freelist inside free objects — replaces it.
- The **global `vmm_lock` dies** rather than wrapping new code in it.
  Linux's discipline (per-PTE-page `ptl` from `struct page`, intermediate
  levels under `mmap_write_lock`/`page_table_lock`, kernel-half under
  `pgd_lock` + init_mm) replaces one IRQ-off global with scoped locks.
- **`VMM_*` user-facing flags die** for `pgprot`/`_PAGE_*` + `VM_*` VMA
  flags, and `vmm_space_*` dies for `mm_struct` + `pgd_alloc`/`mmput`.

## Target layout

### File map (Linux → AetherOS)

| Linux | AetherOS (new) | Replaces / absorbs |
|---|---|---|
| `mm/memblock.c`, include/linux/memblock.h | `kernel/mm/memblock.{c,h}` | pmm.c (map parse, bitmap, reservations) |
| `mm/page_alloc.c` | `kernel/mm/page_alloc.c` | pmm.c (alloc) |
| `mm/mm_init.c` (`mm_core_init`, `free_area_init`, `memmap_init`) | `kernel/mm/mm_init.c` | the pmm/vmm/heap init call sites in kernel_main |
| include/linux/mm_types.h, gfp.h, page-flags.h | `kernel/mm/mm_types.h`, `gfp.h`, `page-flags.h` | vmm.h flags, ad-hoc fields |
| `mm/slub.c` + `mm/slab_common.c` | `kernel/mm/slab.c` | heap.c (deleted) |
| `mm/vmalloc.c` | `kernel/mm/vmalloc.c` | heap.c's VA-range concept |
| arch/x86/mm/pgtable.c (`pgd_alloc`/`pgd_ctor`/`pgd_list`) | `kernel/arch/x86_64/pgtable.c` | vmm.c (space create/destroy) |
| arch/x86/mm/init_64.c (kernel_physical_mapping_init, vmemmap_populate, `preallocate_vmalloc_pages`, `arch_sync_kernel_mappings`) | same file | vmm.c (init, harden, sync) |
| arch/x86/mm/fault.c (`do_user_addr_fault`) | `kernel/arch/x86_64/fault.c` | idt.c's fault dispatch (idt.c keeps gates) |
| arch/x86/mm/tlb.c (`flush_tlb_mm/range/page`, lazy TLB) | `kernel/arch/x86_64/tlb.c` (extended) | tlb.c |
| arch/x86/include/asm/pgtable*.h (set_pte, pte_* ops) | `kernel/arch/x86_64/pgtable.h` | inline walks in vmm.c |
| `mm/memory.c` (faults, zap, COW) | `kernel/mm/memory.c` | idt.c segfault path |
| `mm/mmap.c` (mmap_region, do_munmap, brk, VMA tree) | `kernel/mm/mmap.c` | — (new) |
| `mm/mmu_gather.c` + include/asm-generic/tlb.h | `kernel/mm/mmu_gather.c` | vmm_space_destroy's free loop |
| `mm/filemap.c` (page cache, filemap_fault) | `kernel/fs/pagecache/pagecache.c` (reworked) | pagecache.c's `vfs_page_t` |
| kernel/fork.c (`copy_mm`/`dup_mm`) | `kernel/core/process.c` + `sys_fork` | process_create paths |

Deleted outright: `kernel/mm/pmm.c`, `kernel/mm/heap.c`,
`kernel/mm/vmm.c` (dissolved into the arch and mm files above),
`kernel/test/test_pmm.c`, `test_vmm.c`, `test_heap.c`. New suites are
written per milestone against the new APIs; the pmm/vmm/heap assertions
worth keeping (buddy coalescing, PTE/NX readback, cr3 tracking) are
re-expressed, not lost.

### Virtual region map (adopts Linux's literal x86_64 addresses)

```
0xffff800000000000  direct map   (existing OS_DIRECT_MAP_BASE, PML4 slot 256;
                                 64 GiB early span; grows by PDPT entries)
0xffffc90000000000  VMALLOC_START (Linux's literal value, slot 402; 32 TiB
                                 span; vmap areas + modules later)
0xffffea00000000000  VMEMMAP_START (Linux's literal value, slot 468; struct
                                 page array, 2 MiB large pages, populated
                                 only for present RAM)
0xffffffff80000000  kernel text  (existing, slot 511; unchanged)
```

The slots are disjoint from today's in-use entries, so the loader-built
tables need no surgery — only population of the empty slots, which is
exactly what milestone 3's pre-population does.

## Core types (AetherOS, Linux names)

### `struct page` — include/linux/mm_types.h shape

```c
typedef struct page {
    unsigned long flags;          /* PG_reserved, PG_slab, PG_zero...      */
    union {
        struct {                  /* page cache / anonymous                */
            struct list_head lru; /* buddy free lists, later LRU           */
            struct address_space *mapping;
            pgoff_t index;        /* pagecache offset within mapping       */
            unsigned long private;/* compound order, fs-private            */
        };
        struct {                  /* slab (SLUB)                           */
            struct list_head slab_list;
            struct kmem_cache *slab_cache;
            void *freelist;       /* free objects, pointer-in-object       */
            void *s_mem;          /* first object address                  */
        };
    };
    union {
        spinlock_t *ptl;          /* split pte lock (M3)                   */
        unsigned long compound_head;
    };
    atomic_t _mapcount;           /* PTEs mapping this page, -1 = none     */
    atomic_t _refcount;           /* put_page at zero -> __free_pages      */
} page_t;
```

64 bytes, vmemmap-backed: `pfn_to_page(pfn) = VMEMMAP_START +
pfn * sizeof(page_t)`, populated with 2 MiB pages for present RAM only
(the 2025 mainline boot crashes from un-synced vmemmap PGDs are the
cautionary tale milestone 3 closes). `__pa`/`__va` walk the direct map;
`virt_to_page` composes the two.

### Zones and the buddy — mm/page_alloc.c shape

`struct zone` per `ZONE_DMA` (16 MiB), `ZONE_DMA32` (4 GiB),
`ZONE_NORMAL` — the x86_64 set — each with
`free_area[MAX_ORDER].free_list[MIGRATE_TYPES]` (UNMOVABLE/MOVABLE/
RECLAIMABLE kept as shape; without compaction the fallback walk is the
only consumer), `pageset[NR_CPUS]` per-CPU lists (indexed by CPU id —
the tree has no GS-based per-CPU machinery, deviation D6),
`zone_watermark` min/low/high computed at init and inert until reclaim
exists, and one irqsave zone lock. `struct pglist_data` (one node —
`NODE_DATA(0)`) holds `node_zones[]`; `build_all_zonelists()` produces
the DMA→DMA32→NORMAL fallback list GFP_DMA/GFP_KERNEL/GFP_ATOMIC walk.
API: `alloc_pages(gfp, order)`, `__free_pages(page, order)`,
`free_pages(addr, order)`, `pfn_to_page`/`page_to_pfn`,
`get_zeroed_page`, plus `alloc_pages_contig(gfp, n)` for the AHCI PRD
roadmap item (Linux solves this with `alloc_pages_range`/CMA —
deviation D8 notes we take the simple scan).

### memblock — the boot allocator

Static `memory[INIT_MEMBLOCK_REGIONS]` and `reserved[]` region arrays
(allow_resize deferred, D7). `memblock_add` from the UEFI descriptors
(conventional/loader-code/boot-services free; LOADER_DATA *reserved* —
the kernel's live page tables live there); `memblock_reserve` for the
low 1 MiB, kernel image, boot tables; `memblock_alloc` serves early
boot allocations (memmap pages, the zero page, the first page-table
pages); `memblock_free_all()` performs the handoff — walk `memory[]`,
skip `reserved[]` overlaps, push every page into its zone — and then
the structure is frozen, exactly memblock's post-boot state. The
double-free detection the bitmap provided moves into the buddy
(free-list membership check via `page->flags`).

### SLUB + vmalloc — mm/slab.c, mm/vmalloc.c

`kmem_cache` {name, size, obj flags, cpu freelist per CPU, partial
full/partial lists, ctor}, `kmem_cache_create/alloc/free`, and the
`kmalloc_caches[]` size classes (16..512, powers of two); kmalloc
objects are `direct_map + slab_page_phys + offset`. The freelist pointer
lives inside free objects; the owning cache comes back via
`page->slab_cache` and `s_mem`; freed objects are poisoned (the job
`HEAP_MAGIC` does today). Per-cache irqsave spinlocks keep the
timer-ISR reaper's `kfree` working (the tree's documented IRQ-safety
requirement for kmalloc/kfree survives). `vmalloc(size)` allocates a
`vm_struct` in the VMALLOC range via an rbtree of areas, allocates pages
from the buddy, and maps them under init_mm's page_table_lock — the
kernel-half slot is pre-populated (M3) so no sync walk is ever needed on
the hot path, with `arch_sync_kernel_mappings` as the belt-and-braces
invariant guard. `vfree` unmaps, flushes the range, frees.

### `struct mm`, VMAs, faults — mm/memory.c shape

```c
typedef struct vm_area_struct {
    uint64_t vm_start, vm_end;
    uint32_t vm_flags;             /* VM_READ/_WRITE/_EXEC/_ANON           */
    struct file *vm_file;          /* NULL = anonymous                     */
    uint64_t vm_pgoff;
    struct vm_area_struct *vm_next, *vm_prev;   /* sorted list             */
    rb_node_t vm_rb;               /* tree node, mm->mm_rb root            */
} vma_t;

typedef struct mm_struct {
    mm_pgd_t  pgd;                 /* PML4 physical                        */
    vma_t    *mmap;                /* head of sorted list                  */
    rb_root_t mm_rb;
    uint64_t  mm_brk, start_brk;
    atomic_t  mm_users, mm_count;  /* exact Linux semantics                */
    uint64_t  mm_cpumask;          /* CPUs running this mm (flush target)  */
    rwsem_t   mmap_lock;           /* read: faults; write: VMA changes      */
    spinlock_t page_table_lock;    /* intermediate levels                  */
} mm_t;
```

`mmget`/`mmput` with the two-level refcount, `mmap_read_lock` on the
fault path, `mmap_write_lock` for VMA surgery. The fault dispatch is
Linux's table verbatim in `handle_mm_fault` → `handle_pte_fault`:
pte-none+anon → `do_anonymous_page` (read: the shared `empty_zero_page`
read-only; write: fresh zeroed page); pte-none+file → `do_read_fault` →
page cache; present+ro+write → `do_wp_page` (COW — zero page and, after
fork, shared parent pages). `zap_page_range` is the unmap primitive;
`exit_mmap` runs from `mmput` **in thread context** (process exit), not
from the timer-ISR reaper — mmput is deferred like `process_put`, which
retires the ISR-destroys-address-space hazard entirely.

### Teardown: mmu_gather + mm_cpumask flushes

`tlb_gather_mmu(tlb, mm, start, end)` / `tlb_finish_mmu` with a small
on-stack page batch; `tlb_remove_page` queues data pages,
`tlb_remove_table` queues page-table pages. Ordering is the
asm-generic/tlb.h rule: unhook → flush → free. No RCU in this tree, so
table pages free synchronously *after* the range flush — which Linux's
own comment endorses for IPI-flushing architectures ("we unlink the
page, flush TLBs, free the page"). Flushes are
`flush_tlb_mm/range/page`, and the IPI goes **only to CPUs in
`mm_cpumask`** (cleared when `switch_mm` installs another mm) — kernel
threads already park on the kernel PML4 in this tree, which is the lazy
TLB position, so a user process's unmap stops broadcasting to CPUs that
never ran it.

## Locking model (replaces `vmm_lock`)

| Operation | Lock | Note |
|---|---|---|
| PTE alloc/free/mod | `ptl` — a spinlock in the PTE page's `struct page` | CONFIG_SPLIT_PTLOCK_CPUS design |
| Intermediate table install (pud/pmd) | `mm->page_table_lock` under `mmap_write_lock` | pud/pmd_populate discipline |
| VMA list/tree | `mmap_lock` (rwsem) | readers = fault path |
| Kernel-half PGD/pud changes | `pgd_lock` + init_mm `page_table_lock` + `arch_sync_kernel_mappings` | pgd_ctor/pgd_free maintain `pgd_list` |
| Zone/pcp/slab | zone lock / per-cache irqsave spinlocks | as today |
| `tlb_*` | none (handler-side) | must not be under IRQ-disabling locks — the existing tlb.c rule |

## Path walkthroughs

**spawn** — read phdrs; `mm_alloc` → `pgd_alloc` (pgd_ctor clones the
kernel half, joins `pgd_list`); `mmap_region` builds text (file-backed,
from the node's mapping) and data/stack VMAs; nothing mapped. First
instruction fetch #PFs: `do_user_addr_fault` (fault.c) →
`mmap_read_lock` → VMA lookup → `handle_mm_fault` → `do_read_fault` →
page cache → `set_pte`. `.bss` reads stay on the zero page until
written.

**fork** — `copy_process` → `dup_mm`: `vma_copy` each VMA,
`copy_page_range` walks parent PTEs, increments `page->_refcount`,
marks both sides read-only; first write on either side →
`do_wp_page` → allocate, copy, remap writable.

**kmalloc/vmalloc** — slab freelist pop or `alloc_pages(order)` +
`page->s_mem` registration; no VMM call on the path. Large allocations:
`vmalloc` → vmap area + buddy pages + `set_pte` under init_mm.

**exit** — dying thread: `mmput` → last put → `exit_mmap`:
`tlb_gather_mmu_fullmm`, zap every VMA (`tlb_remove_page` for data,
`tlb_remove_table` for emptied tables), one `flush_tlb_mm`, free,
`pgd_free` (leaves `pgd_list`). The timer-ISR reaper only reaps the
process struct.

## Milestones

Each ends with a bootable tree passing the smoke + userland tests;
module ktests are rewritten in the same milestone that deletes their
subject:

1. **memblock + vmemmap + zones + buddy + GFP** — `kernel/mm/{memblock,
   page_alloc, mm_init}.{c,h}`, `arch/x86_64/pgtable.c` boot half;
   kernel_main restructured into `setup_arch` (memblock, vmemmap
   population, direct-map final+NX) → `mm_core_init_early`
   (`free_area_init`) → `mm_core_init` (`memblock_free_all`,
   `build_all_zonelists`); **every pmm_* caller migrated** (pagecache,
   ext2 ×4, gpt, exec, main.c self-checks) to `alloc_pages`/
   `__free_pages`/`__pa`/`__va`/`pfn_to_page`; pmm.c + test_pmm.c
   deleted. New suite: zone fallback, order-N coalescing round-trip,
   GFP_DMA stays under 16 MiB, `alloc_pages_contig` shapes.
2. **SLUB + vmalloc** — heap.c + test_heap.c deleted; kmalloc/kfree/
   kzalloc over `kmem_cache`; vmalloc/vfree over the 32 TiB range; the
   `HEAP_VIRT_BASE` range retires. New suite: size-class routing,
   freelist poison double-free panic, slab page return at empty,
   vmalloc round-trip + TLB flush on vfree (SMP).
3. **pgd lifecycle + sync + split ptl** — `pgd_alloc`/`pgd_ctor`/
   `pgd_free` + `pgd_list` + `arch_sync_kernel_mappings` in
   arch/x86_64/pgtable.c; boot pre-populates every kernel-half PML4 slot
   and runs `preallocate_vmalloc_pages()`; vmm.c dissolves into
   pgtable.c/memory.c; the global vmm_lock is deleted in favor of the
   locking table above; test_vmm.c deleted. New suite: all-256-present
   boot invariant, sync propagates a new top-level kernel entry into
   pre-existing spaces, ptl contention smoke on 2 CPUs.
4. **`mm_struct` + VMA + fault path** — mm_t/vma_t with rbtree + list
   (lib/rbtree.c added), rwsem, `do_user_addr_fault`/`handle_mm_fault`
   anon + zero page + `do_wp_page` primitive; process.c moves to
   `process->mm`; elf_load builds VMAs only. New suite: spawn allocates
   nothing, read-fault zero page costs no pages, write-fault installs
   RW PTE, out-of-VMA faults kill (existing userspace tests).
5. **Teardown: mmu_gather + flush_tlb_mm/range + mm_cpumask** —
   `exit_mmap` from mmput in thread context; `zap_page_range`;
   range-batched shootdown; reaper's destroy path deleted. New suite:
   unmap frees pages exactly once (refcount round-trip), flush IPIs only
   to mm_cpumask CPUs, full destroy leaves pmm_free unchanged.
6. **File-backed mmap + page cache on struct page + demand ELF** —
   pagecache.c reworked: cached unit becomes `page_t` with ->
   mapping/->index in the per-mapping hash (the xarray slot, D5);
   `do_read_fault` → `filemap_fault` equivalent over the existing
   a_ops; ELF text VMAs file-backed; whole-image buffer and 4 MiB cap
   deleted from spawn. New suite: second spawn of a binary does zero
   data-block reads (`blkdev_t.stat_reads`), eviction skips mapped pages
   (refcount > 1).
7. **User ABI: mmap/munmap/brk/mprotect + fork(2)** — syscalls over the
   VMA machinery; `sys_fork` → `dup_mm`/`copy_page_range` COW; execve
   path = exit_mmap + fresh mmap_region. New suite: userland fork-COW
   test (child writes, parent's page unchanged — the pte readback via
   the debug interface), mmap round-trip, brk growth.

## Deliberate deviations from current mainline (the register)

Each is a *shape* decision, recorded so a future change knows what to
replace:

- **D1 maple tree → classical `mm_rb` + `mmap` list.** Current Linux
  indexes VMAs in a maple tree; this tree takes the pre-6.1 rbtree +
  list Linux used for ~15 years. Maple is a self-contained ~5k-line
  B-tree whose value appears under concurrent fault/mmap load; VMA
  lookup stays behind `vma_find(mm, addr)` so it can slot in later.
- **D2 per-VMA locks → mmap_lock only.** `lock_vma_under_rcu` requires
  RCU, which this tree does not have. Pre-6.4 Linux is the reference
  shape: faults under `mmap_read_lock`.
- **D3 RCU-delayed table freeing → sync free after IPI flush.** Linux's
  own comment: IPI-flushing architectures may free synchronously because
  IRQ-off walks cannot observe a freed page. Adopted; revisit if lockless
  walkers (GUP) ever land.
- **D4 GFP_KERNEL does not sleep.** No reclaim exists to wait for; the
  GFP space (zones, `__GFP_ZERO`, GFP_ATOMIC as "no IRQ-off deadlock
  latitude") is adopted now so the day reclaim lands, the callsites are
  already correct.
- **D5 xarray → per-mapping hash.** The page cache keeps the VFS plan's
  hash keyed by (mapping, index) with `struct page` as the cached unit.
- **D6 per-CPU machinery → arrays indexed by CPU id.** `pageset[NR_CPUS]`,
  per-CPU slab freelists, `mm_cpumask` as a u64 mask — no GS-based
  per-CPU areas.
- **D7 memblock resize → fixed arrays** (`INIT_MEMBLOCK_REGIONS` = 128).
- **D8 contiguity → buddy-order scan, not CMA.** `alloc_pages_contig`
  for AHCI PRD; CMA/compaction are reclaim-adjacent and out.
- **D9 fixed virtual layout, no KASLR.** The literal Linux addresses are
  adopted but fixed; `page_offset_base` randomization is out.
- **D10 PTI/PCID/5-level — out.** No Meltdown mitigation, no la57, no
  PCID tagging; 4-level, flush-on-switch stays.
- **D11 folios — out.** `struct page` only; the folio refactor is a
  naming layer on top of the same refcount/lru machinery this plan
  builds.
- **D12 reclaim/LRU/kswapd/OOM/swap/THP/hugetlb/NUMA/hotplug — out.**
  No consumer yet; migratetype and watermark shapes are kept inert so
  they have somewhere to land.

## Risks

- **Migration scale.** Milestone 1 rewrites ~30 pmm_* callsites and
  milestone 2 rewrites every kmalloc consumer's expectations (pointers
  now live in the NX direct map — data only; nothing executes from
  kmalloc, and the audit confirms nothing does). Each milestone must
  compile with callers migrated atomically, not piecemeal.
- **struct page cost.** vmemmap populates only present RAM (512 MiB
  machine ⇒ ~4 MiB of struct page); a span-sized array would be ~1 GiB
  and must never be allocated. Holes in the memory map (PCI hole) leave
  unmapped vmemmap ranges — `pfn_valid` gates every deref.
- **Split-ptl discipline.** Removing the global vmm_lock means every
  page-table writer must hold the right scoped lock or nothing at all;
  the IRQ-context writers the old design tolerated (schedule's destroy)
  are eliminated by mmput-in-thread-context in milestone 5, so the
  ordering matters: M3's lock split lands only after M2 deletes the
  ISR-time heap expansion, and M4's fault path must never run from the
  timer ISR.
- **Zero page / page cache ownership.** `put_page` on zap, `PG_reserved`
  on the zero page, eviction skipping `refcount > 1` pages — the
  protocol spans M4-M6 and the suites there exist to catch violations
  (free-count round-trips are the strongest assertion).
- **fork reactivates the multi-thread question.** `vmm_space_destroy`'s
  no-shootdown reasoning ("one thread per process") is superseded by
  M5's flush machinery before `sys_fork` can create a second holder of
  a page table; the milestone order enforces this.
- **Cross-plan coupling.** Milestone 6 reworks the VFS plan's
  pagecache's page type; the a_ops/mapping interface survives, but the
  two plans' changes must be sequenced (mm M6 after VFS M1-4, which is
  already implemented).
- **memblock_boot→buddy handoff correctness.** `memblock_free_all` is
  the one pass where pages enter the buddy; a bug there poisons
  everything downstream. The buddy's free-list membership check and the
  boot-time `pmm_free == sum(zones)` assertion are the guardrails.
