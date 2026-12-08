# Design: aligning the MM subsystem with Linux

Status: Phases 0 through 5 IMPLEMENTED. Phase 1 replaced runtime bitmap
allocation with buddy/zones/per-CPU caches (the bitmap remains only for
bootstrap allocations before the memmap exists); Phase 2 split the kernel
allocators (slab magazines, vmalloc+guard pages, PAT-typed ioremap, DMA
helpers); Phase 3 added the policy layer (`struct mm` + VMAs, anonymous
mmap/munmap/mprotect/brk, the VMA fault-path hook, brk-backed userland
malloc); Phase 4 made anonymous memory entirely lazy (demand paging with
the shared zero page, the CoW fault primitive, stack auto-growth); Phase 5
gave VMAs file backing (filemap_fault through the page cache, MAP_SHARED
and MAP_PRIVATE, msync/mincore, readahead, demand-paged exec, and
invalidate that unmaps user PTEs); Phase 6 added fork/execve with
cross-space copy-on-write, mmu_gather-lite batched teardown, mm_cpumask
targeted shootdowns and lazy TLB for kernel threads. Validation is
recorded under each phase below. Grounded in the
tree as of the clang-format branch (after the P13 locking/shootdown fixes)
and verified file by file: kernel/mm/{pmm,vmm,heap,uaccess}.*,
arch/x86_64/tlb.*, fs/exec.c, fs/pagecache/, the #PF path in idt.c, the
reaper in sched.c, the boot page-table build, and the audits in docs/. It
extends — and keeps the ordering of — the roadmap already sketched in
docs/audit-2026-08-14.md ("a VMA list + a page-fault handler, in that
order: demand paging → stack auto-growth → copy-on-write → fork → mmap")
by adding the physical-layer work Linux does *underneath* those features,
which the audit assumes but does not schedule.

Deviations from the plan as written, taken during Phase 0:

- `pmm_free_page` drops one reference and pools the page at zero (Linux's
  `put_page` semantics) rather than requiring the count to be pre-dropped
  to zero.  More Linux-faithful, and every existing single-owner caller
  behaves exactly as before.
- "Count resident pages per mm" landed as a `resident_pages` counter on
  `struct process`, seeded from the loader's new page count — there is no
  mm to hang it from until Phase 3, which is when it becomes enforced.

## The one-sentence version

Adopt the three load-bearing ideas of the Linux MM — every physical page
is a refcounted `struct page`, every process address space is a set of
VMAs that the fault path reconciles with the page tables, and allocators
are layered (memmap → buddy/zones → slab + vmalloc) behind a GFP-style
context contract — landing them as eight vertical slices, each of which
keeps the tree booting, ktest-green on both the AHCI and USB legs, and
the userland session test passing.

## Linux's MM as the reference architecture (the short tour)

Layered bottom-up; each layer only exists to serve the one above:

1. **Early boot**: firmware map → `memblock` (reserve/alloc before any
   allocator exists) → hand over to the buddy allocator at `mm_core_init`.
2. **`struct page` (the memmap)**: one struct per PFN, out of line from
   the page bytes, carrying `_refcount`, mapcount, flags (dirty, locked,
   lru...), and the page-cache mapping/index union. It is the currency in
   which every sharing feature is paid for: CoW, page cache, GUP pinning,
   reclaim all just manipulate refcounts.
3. **Zones + buddy + per-CPU pages**: free lists per order
   (`MAX_ORDER` = 10 → up to 4 MiB contiguous on 4 KiB pages) per zone
   (DMA, DMA32, NORMAL, MOVABLE); order-0 fast path through per-CPU page
   lists with batched refill; the `GFP` mask is the caller's contract —
   zone constraint, context (atomic?), reclaim allowance; watermarks
   drive kswapd / direct reclaim / OOM.
4. **SLUB**: typed caches (`kmem_cache_create`) plus generic kmalloc-8…
   kmalloc-8k size classes; per-CPU freelists make the common case
   lock-free; slabs come from multi-page buddy allocations.
5. **vmalloc / ioremap / percpu**: virtually contiguous memory over
   scattered pages; MMIO mapped with explicit cache types (PAT), never
   aliased through the direct map as a matter of policy.
6. **`mm_struct` + VMAs**: the process address space as a tree of
   `(start, end, prot, backing)` intervals — anon, or file + pgoff via
   `address_space`. `mmap`/`brk`/`mprotect`/`mremap`/`madvise` operate on
   VMAs; `get_unmapped_area` + ASLR place new ones; `mmap_lock` (and in
   current kernels per-VMA locks) scope contention.
7. **The fault path**: `handle_mm_fault` is where policy meets mechanism:
   anon read fault → map the shared zero page; anon write → allocate and
   zero; write to a write-protected private page → CoW; file fault →
   `filemap_fault` from the page cache (+ readahead); swap fault →
   `do_swap_page`. The page tables are never edited speculatively; they
   are the cache of the VMA's decisions.
8. **Lifecycle**: `fork` = `dup_mmap` + a PTE walk that bumps every page's
   refcount and write-protects private writable pages; `exec` = swap in a
   new mm; exit = `exit_mmap` under `mmu_gather` — batched PTE clears with
   range TLB flushes and deferred page-table frees. `mm_cpumask` targets
   shootdowns at CPUs that actually ran the mm; kernel threads use lazy
   TLB mode (keep the old mm loaded rather than switching CR3).
9. **Page cache & writeback**: per-inode `address_space` indexed by page
   offset; dirty tracking with per-BDI writeback; readahead; truncate
   invalidation.
10. **Reclaim / swap / OOM**: LRU lists (anon and file, active/inactive),
    watermarks, kswapd, direct reclaim, swap cache, memcg limits, OOM
    killer, THP/KSM on top.

The principles under all ten layers, distilled: **refcounted pages enable
sharing; VMAs own policy and faults reconcile it with the tables; lazy is
the default (demand paging, zero page, lazy TLB, deferred frees); per-page
work gets batched (pcp refill, mmu_gather); allocation context is an
explicit contract, not ambient state; every layer exports counters.**

## Baseline inventory and implemented foundations

Except for explicitly updated Phase 0 entries, this inventory records the
pre-Phase-0 baseline; it is not a claim that implemented foundations are
still missing.

Solid, and worth keeping as the foundation:

- Careful UEFI map ingestion with per-type reclamation rules and honest
  `pmm_total` (pmm.c:90-110); double-free and bad-free panics.
- A documented global lock order `vmm_lock → pmm_lock`, both IRQ-safe
  because the reaper frees from the timer ISR (vmm.c:13-29, sched.c:296).
- Cross-CPU TLB shootdown with acknowledgements and a bounded wait
  (tlb.c:64-112), correctly released from the VMM lock first.
- Exception-table `copy_to/from_user` with SMAP windows (uaccess.c) — the
  same recovery design as Linux's uaccess, in miniature.
- NX-hardened direct map and RWX-disciplined kernel segments
  (vmm.c:74-130, linker.ld PHDRS).
- A page cache already modeled on `address_space`: per-inode mappings,
  `readpage`/`writepage` a_ops, `block_read_full_page`, holes read as
  zeros, write-through so every cached page is clean (pagecache.h).
- An eager but leak-free ELF loader with an anti-DoS page cap
  (exec.c:24-190), and deferred address-space teardown after CR3 has
  switched away (sched.c:289-322).

The gaps, mapped layer by layer against the tour above:

| Linux layer | AetherOS today | Gap |
|---|---|---|
| struct page | Phase 1: 32-byte descriptor per PFN, atomic references, reserved-page guards, zone/use/order and a free-list/tail-owner union; Phase 6: the refcount doubles as the CoW sharing test (a dedicated mapcount proved unnecessary — the zero page and cache pages always carry an outside reference, so "refcount == 1" is exactly "sole owner") | cache ownership integration (vfs_page fields into the descriptor) remains a future phase |
| zones/buddy/pcp | Phase 1 implemented: orders 0–10, DMA32/NORMAL, per-CPU order-0 lists and allocation context flags | 64 GiB direct-map ceiling remains; no watermarks, reclaim or OOM policy |
| SLUB | Phase 2: size classes, per-CPU magazines, typed `thread`/`vfs_page` caches, kzalloc; large kmalloc via buddy orders | per-CPU freelists are magazines, not lockless SLUB cpu slabs |
| vmalloc/ioremap | Phase 2: 1 GiB vmalloc with guard pages and deferred vfree; PAT-typed ioremap for all MMIO (xHCI, AHCI, e1000, NVMe, LAPIC, framebuffer); kernel stacks vmalloc'd; DMA helpers on zones | no vmap-area rbtree (linear area list) |
| mm_struct + VMA | Phase 3: `struct mm` + sorted VMA list, anon mmap/munmap/mprotect/brk, VMA fault-path policy, brk-backed userland malloc | no rbtree/maple index; single-threaded mm locking |
| fault path | Phase 4: demand paging — read faults map the shared zero page, writes allocate private pages, writes onto zero-page mappings CoW, stack auto-grows; Phase 5: file faults fill through the page cache, shared writes upgrade in place, private writes CoW; kernel faults stay extable-or-panic | no swap fault (Phase 7 is directional only) |
| lifecycle | Phase 6: fork (57) clones VMAs + PTEs with shared CoW pages; execve (59) swaps the running thread's image in place; teardown batches PTE clears and drops references (file pages to the cache, CoW pages to the last owner) | spawn remains alongside (not yet reimplemented as fork+exec); multi-threaded address spaces deferred |
| TLB mgmt | Phase 6: `tlb_shootdown_mask(start, end, mask)` targets `mm->cpu_mask` (LAPIC-id indexed), per-page invlpg up to `TLB_SPAN_MAX` else CR3 reload; lazy TLB keeps the last mm loaded for kernel threads, deferred flushes drain via `cpu_need_flush` at dispatch | no PCID |
| page cache ↔ MM | Phase 5: cache pages map into user space with PTE-held references pinning them out of eviction; mapped PTEs unmapped on invalidate | write-through only; no mmap'd writeback beyond msync's on-demand flush |
| reclaim/OOM | none; page-cache eviction = global cap, clean pages, global LRU | no watermarks, no per-process budget (audit P6 :147-165), no OOM policy |
| user API | Phase 3: mmap/munmap/mprotect/brk (Linux numbers 9-12); Phase 5: file-backed mmap with MAP_SHARED/MAP_PRIVATE plus msync/mincore (26-27); Phase 6: fork 57, execve 59 with libc wrappers; user heap = brk-grown free-list arena (stdlib.c) | no ASLR for ELF/stack, no mremap, no madvise/mlock, spawn (500-501) not yet retired |

The original three prerequisites, with current status:

1. **Kernel-half PML4 propagation — implemented in Phase 0** (P13 remainder) — no new kernel VA
   region (vmalloc, ioremap) can exist post-boot until all 256 kernel
   PML4 entries are pre-populated at boot, as the audit already prescribes.
2. **`struct page` references — implemented in Phase 0**. The lifecycle
   APIs now support shared ownership; mapping and fault paths still need
   to adopt them when sharing is introduced (Phase 4/5).
3. **No VMA layer — was the gap until Phase 3** — every user-visible
   memory feature (brk, mmap, lazy stack, ASLR, mprotect) is a VMA
   operation plus a fault-path decision; both exist now, and Phase 4's
   demand paging hangs off the same fault hook.

## Principles: adopt, adapt, decline

**Adopt as-is**: refcounted `struct page`; VMA-as-policy with the fault
path as reconciler; lazy materialization; batching over per-page work;
explicit allocation-context flags; counters with every layer.

**Adapt to hobby scale**: two zones, not five (DMA32 + NORMAL — the 4 GiB
boundary matters the day AHCI meets a 32-bit DMA device); an rbtree or
sorted list for VMAs, not a maple tree; IRQ-safe global locks stay until
measured contended (the reaper's free-from-ISR contract, documented in
audit-08-12 :224-226, must survive every allocator change); shootdown
batching before PCID.

**Decline, with reasons** (revisit only when a concrete need arrives):
NUMA and memcg (no hardware/tenants to justify them), KSM, userfaultfd,
mmu_notifiers, folios, multi-gen LRU machinery, migratetypes and
compaction (meaningful only with reclaim + THP), per-VMA locks
(single-threaded processes), 5-level-paging generality, and swap — swap is
listed as a directional Phase 7 item, not a commitment.

## The dependency check (why the phases are in this order)

- vmalloc/ioremap (2) need new kernel-half PML4 slots post-boot → the P13
  pre-population lands first (0).
- CoW fork (6) needs page refcounts (0) *and* a write-fault path (4).
- File mmap (5) needs VMAs (3), the fault path (4), and the page cache
  (already present); it does *not* need fork, because MAP_PRIVATE's
  write-time copy is a private decision — Phase 5 implements the CoW
  *fault mechanism*, and Phase 6's fork reuses it across processes.
- Slab (2) needs multi-page contiguous allocations → buddy (1) first.
- The audit's own sequence — VMA list → fault handler → demand paging →
  stack growth → CoW → fork → mmap — is preserved intact as Phases 3-6.
  What is inserted before it is the physical layer Linux builds first,
  because the top half of that sequence silently depends on it.

## Milestones

### Phase 0 — Foundations (no behavior change)

- Pre-populate all 256 kernel-half PML4 entries with empty PDPTs at boot
  (the P13 fix, audit-08-14 :528) so every later kernel-half mapping is
  inherited by all address spaces; `vmm_space_create` becomes a plain
  PML4 alloc + copy.
- Introduce `struct page` (a `memmap` array over managed PFNs): refcount,
  flags (reserved), space for mapcount/LRU later. The bitmap remains the
  allocator; `pmm_alloc/free_page` become refcount-aware wrappers (alloc
  → ref 1, free drops one reference and pools at zero) with
  underflow/double-free panics kept.
- Per-process page accounting starts here (audit P6's "no page budget"):
  count resident pages per mm from day one.
- Design `struct page` and the memmap indexing without the 64 GiB cap in
  the data layout, even though the early direct map keeps it for now.

Verification: existing pmm/vmm/userspace suites unmodified and green; new
ktests for refcount abuse and kernel-half inheritance (map a kernel page
post-boot, read it through a process's kernel half).

### Phase 0 follow-up — page lifecycle contract (implemented)

At this milestone the descriptor was 8 bytes (`uint32_t refcount`,
`uint32_t flags`); Phase 1 below expands it to 32 bytes.
Fields are private by convention: consumers use helpers, while boot-time
initialization derives the state from firmware ranges and the PMM bitmap.
Adding inert mapcount/LRU fields would not implement their ownership rules.

Implemented interfaces and invariants:

- `pfn_to_page` / `page_to_pfn` check readiness, range and descriptor
  alignment. A descriptor can represent a reserved hole: conversion alone
  grants neither ownership nor permission to allocate it.
- `get_page` takes one reference; `put_page` drops one through the PMM.
  `page_ref_get(phys)` and `pmm_free_page(phys)` remain compatibility APIs.
  Initially the PMM lock covered the last decrement and bitmap reuse.
  In Phase 1 the successful atomic 1 → 0 transition grants exclusive
  ownership to the freeing CPU, which then queues the block under the
  PCP/buddy lock. `put_page` never decrements twice.
- `page_get_unless_zero` uses compare-and-exchange and returns false without
  modification for zero-reference or reserved pages. Saturation, underflow
  and allocation of a live page panic before changing the reference count.
- Reference count and flag accessors use atomic loads. `ready` is published
  with release and consumed with acquire; flags are immutable after init
  for now. A count snapshot is not a reference and does not synchronize
  access to the page's contents.
- Reserved pages cannot be acquired or returned to the allocator through
  these APIs. Firmware holes, low memory, the kernel image and boot PML4
  retain their existing protection; memmap backing pages are now reserved
  too, because destroying their metadata would invalidate all descriptors.
- Callers must already own a reference or stabilize the owner's lookup
  with its lock before acquiring another. A descriptor persists across
  reuse, so `page_get_unless_zero` does not solve stale-pointer/ABA races.
- Mapping teardown must clear PTEs and complete required TLB invalidation
  before releasing its final ownership reference. These helpers do not
  edit page tables or send IPIs; existing VMM teardown remains responsible.

The PMM hooks retain their pre-memmap boot behavior. Reserved-page enforcement
starts when `page_init` publishes the initialized memmap. Initialization is
single-threaded and a second call is rejected.

Tests added: PFN/descriptor round trips including the last covered PFN,
interoperability of pointer and physical-address APIs, multiple-reference
release, zero-reference non-resurrection, reserved-page acquisition refusal,
and four scheduler workers contending on one page's reference count. Each
worker owns a reference before it becomes runnable, including on timeout.
The normal boot suite does not deliberately trigger fatal panic paths;
overflow, underflow and invalid-descriptor panics are not fault-injection
coverage claims.

The first follow-up userland boot exposed a scheduler race: the page
reference workers timed out, and the NMI diagnostic found a CPU stopped in
`thread_exit` with interrupts disabled. `thread_exit` read `sched_current()`
before disabling interrupts; migration between the CPU-ID lookup and the
per-CPU slot load can return another thread's pointer. It now disables
interrupts before that lookup. This small lifecycle fix accompanies the
page tests; successful reruns do not constitute proof against every
scheduler timing failure.

Validation after the exit-path fix (2026-12-03):

- `make test`: AHCI boot passed, **21354 assertions, 0 failed**.
- `BOOT_TEST_USB=1 BOOT_TEST_LOG=build/qemu-page-usb.log make test`:
  USB/xHCI boot passed, **21354 assertions, 0 failed**.
- `make userland-test`: passed the login, file operations and pipeline checks.
- All commands used
  `OVMF_CODE=/tmp/aether-ovmf/usr/share/OVMF/OVMF_CODE_4M.fd` in this
  environment. Logs: `build/qemu-boot.log`, `build/qemu-page-usb.log`,
  `build/qemu-userland.log`. No real-hardware validation was performed.

#### Descriptor roadmap (updated after Phase 1)

1. **Implemented in Phase 1:** zone identity, page-use discriminator,
   block order, and a union containing free-list links or the allocated
   tail's head PFN. Only an allocated block head holds references; its
   last put returns all constituent pages together.
2. With user mapping ownership: add mapcount and update every PTE
   insertion/removal path. Use logical zero for no user mappings; exclude
   the kernel direct map. Initially each user mapping owns a reference
   independently of cache ownership. Finish TLB invalidation before reuse.
3. With file mappings: integrate `vfs_page_t`'s LRU, mapping and index with
   the page descriptor. Migrate each field's authoritative owner instead
   of retaining two independently updated copies. Keep filesystem-specific
   dirty-byte ranges in cache-specific metadata as needed.

A possible later layout is 64-bit flags, 32-bit refcount/mapcount, explicit
zone/use fields and a union for buddy versus cache metadata (about 56 bytes
on x86-64 for the discussed layout). This is a design target, not a Linux
ABI or a size commitment. Measure `sizeof(struct page)` when adding fields:
a complete 4 GiB PFN span costs 8 MiB at the original 8-byte layout,
32 MiB with Phase 1's 32-byte layout, and 56 MiB at 56 bytes each. The current
dense memmap also backs holes inside the span. Sparse backing and compound-page/folio designs remain separate
work rather than implicit features of a larger struct.

### Phase 1 — Buddy, zones, per-CPU pages (implemented)

The runtime allocator lives in `mm/page_alloc.c`. `pmm.c` retains the
boot bitmap, firmware ranges and compatibility entry points. Boot ordering:

```text
pmm_init (bitmap) → vmm_init → page_init (memmap)
→ pmm_finish_init (buddy handoff) → heap_init
→ lapic_init → pmm_enable_pcp → SMP startup
```

The handoff derives free blocks from descriptors and verifies that the
free-page total exactly matches the boot allocator. The bitmap is never
consulted or updated at runtime; `pmm_page_is_used` rejects post-handoff
calls. Its static BSS storage has not yet been reclaimed.

`struct page` is now 32 bytes on x86-64:

- `refcount`, reserved flags: the existing ownership contract.
- `zone_id`: immutable DMA32 (< 4 GiB) or NORMAL (>= 4 GiB).
- `usage`: reserved, allocated head, allocated tail, buddy head, PCP,
  or unlisted free metadata. Runtime state transitions are atomic because
  buddy coalescing can inspect a neighbor while another CPU owns it.
- `order`: valid for allocated and buddy heads; `PMM_MAX_ORDER = 10`
  is **inclusive**, so orders 0–10 cover 4 KiB through 4 MiB.
- `owner` union: free-list `next/prev` pointers, or an allocated tail's
  `head_pfn`. No cache/LRU/mapcount fields are present yet.

Buddy lists are per zone and order. Splits preserve power-of-two alignment;
coalescing requires a same-zone free buddy of the same order. Reserved
holes and PCP pages do not qualify. A high-order allocation has one
reference on its head and zero on its tails. Tail references/releases are
not supported; `get_page(head)` shares the entire block and the head's last
`put_page` returns it all. Order-specific release rejects a mismatched
order. No compound-tail-to-head redirection or arbitrary sub-block frees
are implied by this API.

Public APIs:

```c
pmm_alloc_pages(order, PMM_KERNEL);                 // NORMAL, then DMA32
pmm_alloc_pages(order, PMM_ATOMIC | PMM_DMA32);      // strictly below 4 GiB
pmm_alloc_contig(order);                            // ATOMIC wrapper
pmm_free_contig(phys, order);                        // drops head reference
pmm_alloc_page();                                   // order 0, ATOMIC
pmm_free_page(phys);                                // drops head reference
```

`PMM_KERNEL` permits future process-context reclaim; `PMM_ATOMIC` forbids
blocking. Both are currently spinlock-only and perform no reclaim, sleep
or heap allocation. Unsupported flags/orders and allocation exhaustion
return `PMM_ALLOC_FAILED`; invalid frees panic. Before buddy handoff only
order-zero allocations/releases are supported. DMA32 never falls back to
NORMAL; unqualified allocation prefers NORMAL and can fall back to DMA32.
This is a physical-address constraint, not a complete DMA mapping API.

Order-zero per-CPU caches are separate for each zone. Empty caches refill
up to 16 pages; reaching 64 cached pages drains 16 to buddy. IRQs are
disabled **before** reading the CPU ID, preventing migration between cache
selection and locking. The common cached path avoids the global buddy
lock. A reference can be released on a CPU different from the allocator.

Lock order is PCP → buddy, never buddy → PCP. The existing VMM → PMM
ordering remains valid, including releases from the timer ISR's reaper.
`pmm_drain_pcp()` locks caches synchronously and returns their pages to
buddy without IPIs or sleeping; allocation failure drains all caches and
retries once, including for high-order requests. Draining is bounded by
CPU count and the cache high watermark. No guarantee is made that another
CPU will not refill a cache during a concurrent global drain.

`pmm_free_pages()` includes cached pages. `pmm_get_zone_stats()` exposes
free-page counts, buddy blocks per order, PCP pages and refill/drain batch
counts. Individual counters are safe to read concurrently; the combined
snapshot is diagnostic, not a globally atomic accounting transaction.
Exact histogram reconciliation is tested with quiescent allocators.

Validation covers:

- Orders 0–10: alignment, disjoint live ranges, page-table translations
  confirming physical contiguity, retained data, head references and tails.
- Exact free-block histograms before allocation and after release/drain,
  checking coalescing as well as aggregate page accounting.
- DMA32 constraints, NORMAL preference on a 5 GiB guest, PCP batch refill
  and high-watermark drain, invalid allocation flags/order.
- Complete DMA32 exhaustion with block-resident test bookkeeping: allocation
  failure, automatic PCP drain/retry, no forbidden NORMAL fallback, and
  complete recovery of counts and normalized histograms after release.
- Four scheduler workers allocating mixed orders/zone constraints, yielding,
  checking contents and freeing, alongside concurrent shared-page references.

The normal suite does not inject fatal mismatched-order/tail-free panics.
The optional removal of the 64 GiB early-direct-map ceiling is deferred:
no >64 GiB hardware validation is available. Watermarks, reclaim, migration,
compaction and DMA bounce buffering are not implemented in this phase.

Validation (2026-12-03):

| Guest / test | Result |
|---|---|
| 512 MiB, AHCI boot (`make test`) | 44462 assertions, 0 failed |
| 5 GiB, AHCI boot (`BOOT_TEST_MEMORY=5G make test`) | 44855 assertions, 0 failed |
| 5 GiB, USB/xHCI (`BOOT_TEST_USB=1 BOOT_TEST_MEMORY=5G make test`) | 44856 assertions, 0 failed |
| 512 MiB, userland (`make userland-test`) | Login, file operations and pipelines passed |

Exhaustion assertions depend on the number of free blocks in the guest's
memory layout, so counts differ by configuration. The 5 GiB USB handoff
reported DMA32 free=506725 and NORMAL free=786432 pages; the tests therefore
exercised both zones rather than merely checking the zone flag API.

Tests used `OVMF_CODE=/tmp/aether-ovmf/usr/share/OVMF/OVMF_CODE_4M.fd`.
The larger guests used `BOOT_TEST_TIMEOUT=120s`. Logs are
`build/qemu-boot.log`, `build/qemu-buddy-5g.log`,
`build/qemu-buddy-usb-5g.log`, and `build/qemu-userland.log`.
`git diff --check` (scoped to this change) and shell syntax checks passed.
No real-hardware or >64 GiB validation was performed.

### Phase 2 — Slab + vmalloc + ioremap (implemented)

- SLUB-lite: kmalloc size classes (32…4096) with per-CPU freelists, slabs
  carved from multi-page buddy allocations; keep the `kmalloc`/`kfree`
  signatures so all ~20 call sites are untouched; add `kzalloc`. Typed
  caches for the hot fixed-size objects (`vfs_page_t`, thread structs).
- vmalloc region + a vmap-area allocator for virtually contiguous,
  physically scattered memory; the fixed-VA heap retires. Kernel stacks
  move to vmalloc'd 64 KiB + an unmapped guard page (today only the BSP
  stack has one — audit-08-14 :38-39).
- `ioremap` with PAT cache types; xHCI's hardcoded-VA BAR mapping
  (xhci.c:25-26) is its first client and the direct map stops being an
  MMIO alias.
- Small DMA helpers on top of zones: `dma_alloc_pages(mask)` selecting
  DMA32 vs NORMAL, unifying the per-driver `pmm_alloc_page` +
  direct-map patterns (e1000.c:266-305, nvme.c:265-398, ahci.c:193-205).

Implemented shape (mm/heap.c, mm/vmalloc.c, kernel/dma/direct.c):

- `heap.c` is the slab: `kmem_cache_create/alloc/free/shrink/destroy/
  get_stats` with per-cache magazines (`MAX_CPUS` slots of 16 objects,
  refill batch 8, enabled by `heap_enable_percpu()` after LAPIC init so
  the CPU id is stable). The 8 builtin `kmalloc` classes (32…4096) come
  from the same registry; larger requests take a buddy order directly.
  The freelist pointer lives inside free objects; a state word
  (free/cached/used/large) plus the slab back-pointer make double frees
  and wrong-cache frees panics, replacing `HEAP_MAGIC`. `kzalloc` was
  added. Typed caches: `thread` (sched/thread.c) and `vfs_page`
  (pagecache.c, lazily under the VFS mutex).
- `vmalloc.c`: a 1 GiB region at 0xffff900000000000 (the old heap's VA,
  repurposed); `vmalloc`/`vmalloc_guarded` (one unmapped page each side),
  `vfree` deferred through a pending queue that `vmalloc_reap()` finishes
  in thread context with IRQs on — pages are never reused before the
  shootdown — plus `vfree_unpublished` for allocations no other CPU has
  seen. Kernel stacks (all three thread-creation paths) are
  `vmalloc_guarded(THREAD_KSTACK_SIZE)`.
- `ioremap(phys, size, UC|WC)`: PAT-typed, page-aligned, deduplicated,
  and `vmm_remove_boot_alias` splits the 2 MiB direct-map leaves so MMIO
  is never aliased (the x86-64 policy). Clients: LAPIC, IOAPIC, AHCI
  ABAR, e1000, the framebuffer (WC when PAT is on), NVMe, and xHCI — the
  hardcoded-VA BAR mapping is gone.
- `dma.c`: `dma_alloc_pages(order, mask)` on the zone API.
- vmm.c gained `vmm_space_pte_peek` (read back PTEs of a not-loaded
  space) and `vmm_remove_boot_alias`.

Validation (2026-12-07, on the merge of the Phase 2 work into main,
before Phase 3):

| Guest / test | Result |
|---|---|
| 512 MiB, AHCI boot (`make test`) | 72393 assertions, 0 failed |
| 512 MiB, USB/xHCI (`BOOT_TEST_USB=1 make test`) | 72391 assertions, 0 failed |
| 5 GiB, AHCI (`BOOT_TEST_MEMORY=5G make test`) | 72765 assertions, 0 failed |
| 512 MiB, userland (`make userland-test`) | login, file operations and pipelines passed |

The new `allocators` ktest suite covers typed-cache round trips with
magazine refill/drain statistics, shrink returning slab pages to the PMM,
kzalloc zeroing, vmalloc guard pages (probed through the exception
table), deferred vfree ordering, DMA mask constraints, and ioremap
dedup/cache-type PTE bits including the WC path when PAT is enabled.

### Phase 3 — mm_struct + VMAs + brk/mmap/mprotect (implemented)

- `struct mm` (refcounted) owning a sorted VMA tree (rbtree or list;
  maple tree declined per the principles above): start/end, prot, flags,
  anon backing for now.
- Syscalls: `mmap` (MAP_ANON private), `munmap`, `mprotect`, and `brk` as
  a bump allocator inside a [heap] VMA. `get_unmapped_area` top-down with
  ASLR.
- `elf_load` rewritten to build an mm: VMAs for segments and stack from
  the ELF headers (pages still eagerly mapped — mechanics unchanged,
  bookkeeping now VMA-driven). tinylibc's malloc switches from the static
  256 KiB arena to brk; the cap disappears.
- The #PF handler grows a VMA-lookup hook immediately after the extable
  check (where audit-08-14 slots it): no VMA / prot violation → existing
  segfault kill, unchanged.
- Per-mm RSS feeds ps; the uaccess/`USER_ADDR_LIMIT` machinery is already
  correct for LA48 and stays.

Implemented shape (mm/mm.{c,h}, fs/binfmt_elf.c, syscall.c,
arch/x86/kernel/idt.c, user/libc/src/stdlib.c):

- `struct mm` { pgd, sorted doubly-linked VMA list, users refcount,
  resident count, start_brk/brk, IRQ-safe lock }; `struct vma` {start,
  end, VM_READ/WRITE/EXEC/ANON flags, prev/next}. Adjacent VMAs with
  identical flags merge on insert (Linux's can_vma_merge).
- Range operations: `mm_map_anon_range` (eager zeroed pages + VMA),
  `mm_map_page`/`mm_add_vma` (the ELF loader's path), `mm_unmap_range`
  (PTE clear + page free + VMA split/remove, Linux munmap hole
  semantics), `mm_protect_range` (PTE rewrite + VMA split), `mm_brk`
  (raw-address break like Linux, page-unit grow/shrink),
  `mm_get_unmapped_area` (hint → ASLR window below MM_MMAP_TOP →
  deterministic top-down), `mm_access_ok` (fault-path policy from the #PF
  error code's write/fetch bits).
- Deviations taken during implementation: the *thread* holds the owning
  mm reference (not the process) because the scheduler's reaper frees
  the space from the thread after CR3 switched away — reading
  t->process there was the use-after-free the old comment warns about;
  unmap/protect on the loaded space use space-scoped PTE ops plus a
  local invlpg rather than vmm_unmap/protect's cross-CPU broadcast,
  which must not run under the IRQ-off mm->lock (single-threaded user
  halves need no broadcast; kernel-half flushes keep the existing
  paths); mmap is capped at 1 GiB as the eager-mapping DoS guard the ELF
  loader already has; MAP_FIXED replaces overlapping mappings by
  unmapping first, per Linux.
- Syscalls use Linux's x86_64 numbers: mmap 9, mprotect 10, munmap 11,
  brk 12 (fd/off slot accepted and ignored for MAP_ANONYMOUS; MAP_SHARED
  refused until Phase 5).
- elf_load builds the mm through the same eager page loop (content
  copies unchanged), records one VMA per PT_LOAD (segments' RWX from
  p_flags) and one for the stack, and sets start_brk one page past the
  highest segment. The failure path is a single `mm_put` — every mapped
  page, table and VMA unwinds, which also fixed a latent leak in
  process_create's table-full path (it destroyed the space without the
  mm objects).
- The #PF hook: user fault → `mm_access_ok` + PTE-present peek → resume
  silently (spurious); anything else falls into the existing
  segfault-kill path with the same serial log. A permitted VMA with a
  missing PTE cannot occur while mapping stays eager — Phase 4 replaces
  exactly that branch with demand paging.
- tinylibc's malloc keeps its free-list block layout but the arena now
  grows through brk(2) in 64 KiB steps; the 256 KiB static cap is gone.

Validation (2026-12-07, on this tree; tests used
`OVMF_CODE=/tmp/aether-ovmf/usr/share/OVMF/OVMF_CODE_4M.fd`; logs
`build/qemu-boot.log`, `build/qemu-p3-usb.log`,
`build/qemu-p3-5g.log`, `build/qemu-userland.log`):

| Guest / test | Result |
|---|---|
| 512 MiB, AHCI boot (`make test`) | 76549 assertions, 0 failed |
| 512 MiB, USB/xHCI (`BOOT_TEST_USB=1 make test`) | 76542 assertions, 0 failed |
| 5 GiB, AHCI (`BOOT_TEST_MEMORY=5G make test`) | 76917 assertions, 0 failed |
| 512 MiB, userland (`make userland-test`) | login, file operations and pipelines passed — every /bin program's malloc now runs through SYS_BRK |

The new `mm` ktest suite covers: VMA add/find/merge/overlap-refusal,
mm refcounting, anonymous map round-trips (PTE flags, zero-fill,
partial unmap with exact page accounting), mprotect PTE and VMA flag
transitions, brk grow/shrink (data-page-exact deltas that tolerate
first-touch page-table pages), get_unmapped_area bounds/hint/ASLR
behavior, mm_access_ok write/exec denial, and full teardown parity.
Free-page deltas are measured after `pmm_drain_pcp()` with a warmed slab
cache, because an empty PCP refills a whole batch and a cold slab takes
a page that never returns while the cache lives.

### Phase 4 — Demand paging, anonymous (implemented)

- Anon read fault → the shared, reserved zero page mapped read-only;
  write fault → allocate, zero, map writable. Entirely lazy anon VMAs.
- Stack VMA auto-grows downward with a fixed cap (RLIMIT_STACK analog,
  e.g. 8 MiB); growth beyond → segfault.
- ELF file-backed segments stay eager until Phase 5; bss/heap/stack
  become lazy now.
- Accessed/dirty bit hygiene in the fault path (set via the PTE write,
  never relied on stale TLB state).

Verification: faults actually materialize pages (meminfo deltas), zero
page shared across processes (RSS counts differ from page counts), stack
growth + guard kill, spawn touches fewer pages than the eager loader did.

Implemented shape (mm/mm.c, fs/binfmt_elf.c, syscall.c,
arch/x86/kernel/idt.c):

- `mm_map_anon_range` now records policy only — no pages, no PTEs.
  mmap and brk growth are therefore free; the fault path pays.
- `mm_fault(mm, addr, error_code, user_rsp)` is the fault reconciler the
  #PF hook calls: read/exec fault on a readable VMA maps the shared zero
  page read-only (resident counted, no physical page consumed — RSS
  legitimately exceeds physical pages); write fault on a writable VMA
  allocates and maps a private zeroed page; a write onto a zero-page
  mapping copy-replaces it with a private writable page (the CoW
  primitive, with a local invlpg on the loaded space because the old RO
  translation may be cached); a present+permitted PTE resumes (spurious).
  A/D bits are set at PTE-install time, never relied on from the TLB.
- The zero page: `mm_zero_page_init()` at boot (one page, zeroed,
  reserved through `page_mark_reserved`), so no free path can return it
  — `mm_unmap_range` clears its PTEs without freeing, and the reserved
  stamp would panic any stray `put_page` anyway.
- Stack auto-growth: `VM_GROWSDOWN` VMAs grow to cover faults below
  their start, bounded by `MM_STACK_MAX` (8 MiB) and the classic rsp
  window (64 KiB, Linux's expand_downwards heuristic); beyond either
  bound the fault kills.  `elf_load` maps no stack pages at all — the
  VMA is the initial 16 KiB plus growth; `r.pages` now counts eager
  segment pages only, so a spawn consumes four pages fewer than the
  eager loader did.
- `mm_prefault_range` is the kernel-side stack builder (Linux's
  `setup_arg_pages` analog): programmatic grow-down without the rsp
  window, materializing writable pages for a computed range.
  `spawn_process` dry-runs its argv-packing arithmetic, prefaults the
  initial stack, and only then switches CR3 to write the ABI frame —
  the eager-era code wrote directly to the child's stack top, which
  panicked once the stack went lazy (caught by the userland session
  test, not by any ktest).

Validation (2026-12-07; tests used
`OVMF_CODE=/tmp/aether-ovmf/usr/share/OVMF/OVMF_CODE_4M.fd`; logs
`build/qemu-boot.log`, `build/qemu-p4-usb.log`,
`build/qemu-p4-5g.log`, `build/qemu-userland.log`):

| Guest / test | Result |
|---|---|
| 512 MiB, AHCI boot (`make test`) | 72493 assertions, 0 failed |
| 512 MiB, USB/xHCI (`BOOT_TEST_USB=1 make test`) | 72495 assertions, 0 failed |
| 5 GiB, AHCI (`BOOT_TEST_MEMORY=5G make test`) | 72870 assertions, 0 failed |
| 512 MiB, userland (`make userland-test`) | login, file operations and pipelines passed on fully lazy stacks and heaps |

The `mm` ktest suite now asserts the lazy semantics: mapping consumes
nothing; read faults cost no physical pages and share one zero page
across address spaces (checked by PTE-phys identity across two mms);
write faults and CoW take exactly one page (with first-touch table-page
tolerance); denied writes/execs fall through to the kill path; the stack
grows inside the window and rsp, is refused below the floor and outside
the window, and unmap returns exactly the materialized pages; teardown
parity accounts the space's own root page (`before + 1`, measured with
the PML4 held).

### Phase 5 — File mmap + page-cache integration (implemented)

- VMAs gain file backing (node + pgoff); `filemap_fault` analog fills
  through the existing `readpage` a_ops — the page cache was built for
  exactly this and needs no changes to serve faults.
- MAP_SHARED: map cache pages with page refcounts pinning them (struct
  page, Phase 0) — mapped pages leave the LRU eviction candidate set
  until unmapped; dirty ranges from store faults feed the existing
  write-through `writepage` initially.
- MAP_PRIVATE: read faults map the cache page read-only; write faults
  copy to a fresh anon page and remap — this is the CoW fault mechanism,
  implemented process-locally.
- `msync`/`mincore`; readahead window (fill the next N pages on a miss);
  `vfs_mapping_invalidate` learns to unmap; ELF exec becomes fully
  demand-paged through the cache — spawn touches only what it runs.

Verification: mmap-read equals read(), MAP_SHARED writes visible to
read() and a second mapper, MAP_PRIVATE isolation after write,
truncate-during-mmap unmaps cleanly, readahead hit counter.

Implemented shape (mm/mm.{c,h}, fs/binfmt_elf.c, syscall.c,
mm/filemap.c, fs/vfs.h):

- `struct vma` carries `node` + `pgoff`; file VMAs never merge.  The
  fault path's file branch fills through `filecache_page_get` (cache
  reference taken for the PTE): a read/exec fault maps the cache page
  read-only, a shared write maps it writable with D left to hardware so
  msync flushes only real writes, and a private write copies under the
  VFS mutex into a private page (`do_cow_fault`).  A write fault onto a
  read-faulted shared page upgrades the same PTE in place
  (`page_mkwrite` semantics); onto a private one it copy-replaces
  (`do_wp_page`).  A fault miss prefetches `MM_READAHEAD` = 4 pages so
  sequential walks hit the cache.
- Syscalls: mmap accepts a fd for MAP_SHARED and MAP_PRIVATE (the 6th
  argument, file offset, is not forwarded by the 5-register dispatch —
  mappings start at file offset 0); msync 26, mincore 27.  A shared
  writable mmap on a read-only fd is -EACCES.  Mapped pages hold the
  PTE's reference, so `cache_shrink` skips them (refcount > 1) — they
  leave the eviction set until unmapped.
- exec is fully demand-paged: `elf_load` records one file VMA per
  PT_LOAD and faults every page in through the cache — `out->pages` is
  zero; nothing is eagerly mapped anymore.
- The reverse map (`i_mmap`-lite): `vfs_node.mmap_vmas` is a doubly
  linked list of the file VMAs on the inode, guarded by the leaf
  `s_rmap_lock`; registration runs in vma_insert/split/remove under
  `mm->lock` (order mm -> rmap).  `vfs_mapping_invalidate` first calls
  `mm_unmap_node_pages`: it snapshots the distinct mms through the list
  (a `users == 0` mm is skipped — its own teardown clears its PTEs),
  then under each `mm->lock` clears every present PTE inside a VMA of
  the node whose phys is that node's cached copy, broadcasts the
  shootdown, and drops the PTE's reference — batched at 32 pages per
  lock hold (mmu_gather's outline).  Private CoW copies keep their own
  pages, matching Linux.  Only then does invalidate free the cache's
  references, so a truncated region refaults with fresh bytes instead
  of leaking a pinned stale page.
- Deviation taken during implementation: the fault path's PTE install
  moved inside the VFS-mutex window, making {fill, install} atomic
  against invalidate — otherwise a page the cache had just dropped
  could be mapped in behind its back.  Lock order is vfs -> mm->lock;
  nothing takes the mutex while holding an mm lock.

Validation: pending a QEMU run in this environment — run
`make test`, `BOOT_TEST_USB=1 make test`, `BOOT_TEST_MEMORY=5G make test`
and `make userland-test`.  The `mm` ktest suite's file-mapping section
covers: private read faults mapping the cache page read-only with the
file's bytes, the readahead window plus a hit that spends no readpage,
private write CoW preserving content, MAP_SHARED mapping the same cache
page writable in a second address space, msync pushing a dirty page
through writepage, invalidate clearing PTEs in an mm the caller does not
own while the private copy survives, refaults refilling fresh bytes,
munmap returning the PTE's reference to the cache, and a split VMA's
tail staying registered for invalidation.

### Phase 6 — fork + CoW + batched teardown

- `fork`: duplicate the mm (VMA tree copy) and walk the page tables —
  bump refcounts on every mapped page, write-protect private writable
  PTEs; the Phase 5 CoW fault resolves writes privately.
- `exec` as the natural companion (spawn's elf_load onto an existing
  process); spawn can later become fork + exec.
- Teardown via mmu_gather-lite: batch PTE clears per VMA with one range
  flush, replacing per-page `tlb_shootdown_page`; `mm_cpumask` so
  user-space flushes target only CPUs that ran the mm (kernel-half
  flushes keep the broadcast).
- Lazy TLB: kernel threads keep the previous mm loaded instead of
  switching to the kernel PML4 each schedule.
- `vmm_space_destroy`'s blind walk retires; freeing honors refcounts
  (file-backed pages return to the cache, CoW pages to the last owner).
- Multi-threaded address spaces (shared mm across threads, page-table
  refcounting) are explicitly deferred; the doc notes what changes when
  they arrive.

Implemented shape (mm/mm.{c,h}, arch/x86/mm/tlb.c, arch/x86/include/asm/tlbflush.h,
core/sched/{sched,thread}.{c,h}, core/process.{c,h}, fs/fd.{c,h},
syscall/syscall.c, user/libc):

- `mm_fork` copies the VMA list (node refs taken for file VMAs) and
  walks the parent's present PTEs under `mm->lock`: every mapped page
  gets a reference for the child's PTE (the reserved zero page shares
  by contract), and private writable PTEs lose `VMM_WRITABLE` in BOTH
  spaces so either side's next write faults into CoW — a
  `dup_mmap`+PTE-walk like Linux's, with the parent's downgrade flushed
  after the lock against `cpu_mask`.
- The CoW resolution is unified under the page refcount rather than a
  per-source rule: a present-RO-write on a private VMA checks
  `page_refcount` — `== 1` flips the PTE writable in place (the last
  writer inherits the page, `do_wp_page`'s reuse), `> 1` copies.  That
  one test covers fork-shared anon pages, private file CoW and cache
  pages, because the zero page and cache pages always carry an outside
  reference and can never qualify for reuse.  No `_mapcount` was added:
  it would only ever equal the refcount on non-compound pages.
- `sys_fork` (57) translates the 15-qword syscall-entry frame at
  `kstack_top` into the child's 20-qword scheduler iretq frame through
  `thread_create_user_ctx` — same post-syscall RIP/RSP/registers,
  `rax = 0` — purely in C.  `sys_execve` (59) loads a fresh
  demand-paged image via the helpers factored out of `spawn_process`
  (`open_exec_image`, `build_initial_stack`, `apply_image_cred`), then
  in one cli window swaps CR3 + thread/process bookkeeping and rewrites
  the saved frame so the sysret enters the new image; `sched_mm_replaced`
  retires this CPU's lazily-held mm reference and the old space is put
  after re-enabling interrupts.  libc grew `fork()`/`execve()`; spawn
  stays for now.
- `mm->cpu_mask` (LAPIC-id indexed) is the live "where is this mm
  loaded" bitmap — `mm_cpu_enter` before the CR3 load, `mm_cpu_leave`
  after switching away.  `cpu_mm[MAX_CPUS]` in sched.c holds a
  reference on the mm each CPU keeps loaded: a kernel thread no longer
  switches to the kernel PML4 (lazy TLB — safe because every kernel
  half PML4 slot was prepopulated at boot and lower tables are shared),
  and a stale-entry debt is recorded in `mm->cpu_need_flush` so a CPU
  that missed an IPI (or could not receive one under IF-off) reloads
  CR3 before running that mm's thread again.
- Teardown and invalidate are mmu_gather-lite: `mm_unmap_range` clears
  PTEs in bounded batches under `mm->lock`, then `mm_flush_range` does
  the per-batch shootdown — local invlpg (or CR3 reload past
  `TLB_SPAN_MAX`) plus `tlb_shootdown_mask` to the rest of `cpu_mask` —
  and the page references drop last, after the flush, so a remote stale
  entry can never reach a recycled page.  `mm_unmap_mapping`,
  `mm_protect_range` and `mm_unmap_node_pages` share the same engine.
- `process_create_fork` clones creds/cwd/name, `fd_table_clone` takes a
  `vfs_file_get` per open slot (shared descriptions, matching dup
  semantics), and the thread is published parked for `process_start`
  exactly like spawn's contract.

Verification: fork page accounting (shared pages counted once), CoW
produces private copies on write, parent/child content equality at fork,
batched teardown returns exactly what test_userspace's destroy-parity
checks demand today.

Validation: pending a QEMU run in this environment — run `make test`
and `make userland-test`.  The `mm` ktest suite's fork section covers:
same-phys PTE cloning with private writables downgraded on both sides,
zero-page and shared-file mappings keeping their flags, content
equality at fork, parent-writes-first producing a private copy while
the child inherits sole ownership (refcount-1 writable in place),
child teardown returning only its own references, and the section's
page parity.

### Phase 7 — Reclaim, OOM, and the long tail (pick by need)

- Watermarks live: free below low → reclaim clean page-cache pages from
  the existing global LRU (already clean-only by write-through design,
  so no writeback path is needed yet).
- Per-process limits (the page budget from Phase 0 becomes an enforced
  cap); OOM killer picks the largest-RSS process when allocation fails
  in process context.
- `madvise` (DONTNEED at minimum — cheap with the zero page), `mlock`,
  `mremap`.
- THP as a stretch: 2 MiB mappings for large aligned anon regions and
  the vmalloc area; hugetlbfs declined.
- Observability: /proc/meminfo, /proc/<pid>/maps (smaps fields that are
  real, per docs/procs.md's no-fake-numbers rule); retire SYS_MEMINFO
  behind /proc per audit-08-14 :549.
- Swap to an ext2 file via the page-cache machinery: directional only,
  and the largest single item here — take it up for its own sake or not
  at all.

## Non-goals (documented so they stop being re-litigated)

NUMA, memcg/cgroups, KSM, userfaultfd, mmu_notifiers, folios, compaction
and migratetypes, per-VMA locks, 5-level paging generality, and a
writeback subsystem with dirty-page writebehind (write-through remains
the coherence model until a workload demands otherwise).
