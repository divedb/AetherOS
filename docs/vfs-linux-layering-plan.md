# Design: the Linux VFS type layering

Status: milestones 1-4 IMPLEMENTED and verified (boot test 8602 ktest
assertions on both AHCI and USB/xHCI legs, userland session test green;
new "cache" ktest suite covers inode-cache identity, delete-eviction,
zero-device-read second passes, and write-through coherence).  Verified
against the current Linux VFS guide (docs.kernel.org/filesystems/vfs.html)
and against the tree as of the node/description rework.

Deviations from the original plan, taken during implementation:

- Directory *reads* go through the page cache; directory *mutations*
  (dir_add_entry/dir_remove_entry, raw block writes) keep the scratch path
  and invalidate the directory's cached pages afterwards.  Converting the
  dirent-mutation flows to pages is the follow-up "scratch off the metadata
  path" step.
- Milestone 5 (file-level `iterate` replacing the `listdir` node op, and
  the per-superblock mutex split) is not done; the global VFS mutex stays.
- The inode cache needed its own spinlock discipline beyond what the plan
  described: the final put of an open file runs at fd close without the
  VFS mutex, so eviction re-verifies under a cache lock (see vfs.c).
- node read/write ops remain as the dispatch point (thin filecache
  wrappers) rather than being deleted in favor of file-op dispatch.

## The one-sentence version

Adopt Linux's five interface types — `file_system_type`, super-, inode-,
address-space-, and file-operations — but land them as a single vertical
slice with the page cache and inode cache that give three of them a reason
to exist; an empty vtable layering would be pure indirection.

## Why the types come as a package (the dependency check)

The request is for four structs, but they are not independent additions —
verified against the kernel guide, each one's usefulness assumes another's
machinery:

- `file_system_type` mounts a filesystem and hands back a superblock → only
  interesting once more than ext2 or more than the root mount can exist.
- `super_operations` is dominated by inode lifecycle (`alloc_inode`,
  `destroy_inode`, `evict_inode`, `write_inode`) → only interesting with an
  inode cache.
- `address_space_operations` *is* the page-cache interface (`read_folio`,
  `write_begin`/`write_end`, `writepages`) → only interesting with a page
  cache; and a page cache is keyed by inode, so it requires the inode cache.
- `file_operations` for regular files is generic code over the page cache
  (Linux's `generic_file_read`/`write`) → only interesting once a_ops exist.

So the design is one vertical slice: fs-type registration + inode cache +
page cache + generic file ops, with ext2 reduced to exactly the surface
Linux's ext2 implements: a `file_system_type`, a `super_operations`, an
`inode_operations` mostly for name manipulation, `get_block` + a_ops built
from the generic helpers, and directory access through the page cache.

What this buys beyond shape: the walk's per-component block reads become
cache hits; the shared `fs->scratch` buffer stops being the reason the whole
VFS takes one global mutex (per-superblock locking becomes possible); and
`mmap` later plugs into `read_folio` exactly as in Linux.

## Type definitions (AetherOS cut)

Only fields with a user now or in a named follow-up. Everything runs under
the existing global VFS mutex until milestone 5, so none of these need new
locking beyond the current `refs_lock` discipline.

### `vfs_fs_type_t` — `file_system_type`

```c
typedef struct vfs_fs_type {
    const char *name;                       /* "ext2"                       */
    /* Mount from a GPT partition.  Returns a mounted sb (root node inside),
       or NULL if the partition is not this filesystem. */
    vfs_sb_t *(*mount)(blkdev_t *dev, uint64_t part_lba);
    void (*kill_sb)(vfs_sb_t *sb);          /* unmount: put_super          */
    struct vfs_fs_type *next;               /* registration list           */
} vfs_fs_type_t;

void vfs_register_fs(vfs_fs_type_t *type);
```

Linux separates `init_fs_context`/`get_tree` from mounting; AetherOS keeps
the one-call `mount(dev, lba)` because there are no mount options, no
remount, and no namespace yet. `vfs_init` walks partitions × registered
types; the "is this our root" content probe (`/bin/login`, `/etc/passwd`)
moves from calling `ext2_lookup` to walking `sb->root` with the generic
node ops — after this milestone `kernel/fs/vfs.c` stops including ext2.h,
closing the last layering leak. Rejected trial mounts go through
`kill_sb` instead of a direct `ext2_unmount`.

### `vfs_sb_t` + `vfs_sb_ops_t` — the superblock

Field-by-field from Linux's `super_operations`:

| Linux `super_operations` | AetherOS field | Notes |
|---|---|---|
| `alloc_inode` / `destroy_inode` | `alloc_node(sb)`, `destroy_node(node)` | ext2 embeds `vfs_node_t` in its private inode; needed by the inode cache (M2) |
| `evict_inode` | `evict_node(node)` | called by the core when a cached node loses its last ref: drop the node's page-cache pages, free the private inode |
| `write_inode` | `write_node(node)` | ext2 currently writes inode metadata synchronously inside each op; this op becomes the single place that changes once writeback exists |
| `statfs` | `statfs(sb, vfs_statfs_t *)` | replaces the `ext2_vfs_disk_stats` first-member cast hack; backs `SYS_DISKINFO` and `/bin/df`, and a future `statfs(2)` |
| `put_super` | `put_super(sb)` | folded into `kill_sb` initially |
| `dirty_inode`, `sync_fs`, freeze/thaw, quotas, `show_*` | — | no writeback, no remount, no quota; omitted |

`vfs_sb_t` grows `{ const vfs_fs_type_t *type; const vfs_sb_ops_t *ops;
blkdev_t *dev; uint64_t part_lba; struct mutex lock; }`. The `ext2_fs`
keeps `vfs_sb` as its first member (today's cast becomes legal
container-of style, used only inside ext2).

### `vfs_node_t` + `vfs_node_ops_t` — `inode_operations`

Current `vfs_node_ops_t` already matches the target shape for names; the
data members move out (that is the point of a_ops):

| Linux `inode_operations` | AetherOS | Change |
|---|---|---|
| `lookup`, `create`, `mkdir`, `unlink`, `rmdir`, `rename` | present, same shape | keep |
| `getattr` / `setattr` | `stat`, `chmod`/`chown` | keep (merge chmod/chown into `setattr`-style pairs later if desired) |
| `permission` | — | stays in the core walk (`cred_check` on cached mode/uid/gid); fine because there are no ACLs |
| `read`, `write`, `truncate`, `listdir` (not Linux inode ops) | **removed in M4/M5** | read/write move to generic file ops over the page cache; truncate becomes a core routine that drops pages then calls `setattr(size=0)`; listdir becomes the file op below |

`vfs_node_t` gains the mapping: `{ vfs_mapping_t mapping; }` — the
`address_space`, one per node, exactly `inode->i_mapping`.

### `vfs_mapping_t` + `vfs_as_ops_t` — `address_space_operations`

```c
typedef struct vfs_page {                   /* one cached 4 KiB page        */
    struct vfs_page *hnext;                 /* mapping hash chain           */
    struct vfs_page *lru_prev, *lru_next;   /* global cache LRU             */
    uint64_t index;                         /* page offset in the file      */
    void *addr;                             /* direct-map of a PMM page     */
    bool uptodate, dirty;
} vfs_page_t;

typedef struct vfs_mapping {
    vfs_node_t *node;                       /* owner                        */
    const vfs_as_ops_t *a_ops;
    vfs_page_t *buckets[MAPPING_BUCKETS];   /* index → page hash            */
    uint32_t nr_pages;
} vfs_mapping_t;

typedef struct vfs_as_ops {
    int (*readpage)(vfs_mapping_t *, vfs_page_t *);   /* fill one page     */
    int (*writepage)(vfs_mapping_t *, vfs_page_t *);  /* flush one page    */
    /* later: releasepage, bmap (for swap/mmap tuning)                      */
} vfs_as_ops_t;
```

Concessions to scale, each replacing a Linux mechanism we cannot yet use:

- **Index**: a per-mapping hash instead of xarray; files are capped at
  4 MiB (1024 pages) by the spawn limit anyway.
- **Pages**: PMM pages accessed through the direct map, which also lets
  `blkdev_read` DMA straight into the page (killing one memcpy per block).
  `struct page`, refcounts-on-pages, and LRU per-zone become: one global
  clean-page LRU with a byte cap (start: 4 MiB); eviction frees clean pages
  only — safe because writes are write-through (below).
- **get_block is not an a_op**, matching Linux: the generic helpers take it
  as a parameter. `block_read_full_page(mapping, page, get_block)` loops
  the fs blocks inside the 4 KiB page (four 1 KiB blocks with our images)
  calling `get_block(node, file_block, &dev_block, create)` — ext2's block
  mapping incl. indirects and allocation. `block_write_page` mirrors it.
- **write_begin/write_end**: the generic write path in the core does the
  Linux job — ensure page present (readpage if overwriting a partial
  block), copy into it, set dirty — in one step under the global mutex;
  no per-fs implementation needed, so the ops stay two-entry.
- **Write-through**: `writepage` is called immediately after the copy.
  This deliberately preserves today's synchronous persistence semantics
  (every test and the userland harness assume a write is on disk when it
  returns). Deferred writeback, `fsync(2)`, and a flusher thread are the
  named follow-up, at which point `writepages`/`dirty_folio`-style ops get
  added and `write_node` starts mattering.

### `vfs_file_ops_t` — `file_operations`

Current members map 1:1; additions are the iterate and poll slots:

| Linux | AetherOS | Status |
|---|---|---|
| `read` / `write` | present | implementation becomes `generic_file_read/write` over the mapping for regular files (streams keep custom ops) |
| `llseek` | `seek` | present |
| `iterate_shared` | `iterate(file, cookie, name_out)` | replaces the inode-side `listdir` text op; `sys_listdir` formats "name\n" lines on top, same userland ABI |
| `poll` | planned | already specified in docs/waitqueue-select-plan.md — same slot, independent milestone order |
| `release` | `close` | present |
| `fsync` | — | with write-through it is a no-op; add with writeback |
| `open`, `flush`, `mmap`, ioctls, splice/… | — | omitted for now |

## Path walkthroughs (the check that the types compose)

**`read()` after this design** — `sys_read` → `vfs_file_read` → node-backed
file → `filecache_read(file, buf)`: look up page `(node->mapping, idx)`;
miss → allocate `vfs_page_t` + PMM page, insert, `a_ops->readpage` →
`block_read_full_page` → `ext2_get_block` ×4 → `blkdev_read` into the page;
copy out; move page to LRU head. Second read of `/bin/login` or a second
`ls` of `/bin` touches no block device.

**`write()`** — `filecache_write`: ensure page (readpage first if the write
starts mid-page below EOF — the write_begin pre-read rule from the kernel
guide), memcpy in, zero the tail to page end past new EOF, update the
node's cached size, `writepage` immediately (write-through), `write_node`
for the inode if size/mtime changed.

**lookup** — walk hits the (M2) inode cache first; miss → ext2 reads the
directory block *from the directory's mapping* (Linux's ext2 does exactly
this via `ext2_get_page`), scans the page, `iget(sb, ino)` → cache hit or
`alloc_node` + read inode. The walk stops allocating/freeing a node per
component and re-reading inode blocks per lookup.

## Coherency rules (where caches bite)

- `unlink`/`rmdir` on last link: core calls `evict_node` → drop all mapping
  pages (all dirty pages were already written through) → ext2 frees blocks.
- `truncate`/`O_TRUNC`: drop pages ≥ new size, then `setattr`.
- `rename`: data pages travel with the inode — nothing to do; only the two
  directories' pages change.
- Node attribute cache: unchanged discipline — `chmod`/`chown` ops update
  the cached node (already true); writes update cached size at the source.
- Page-cache cap: eviction takes clean LRU tail pages only; a mapping being
  evicted mid-lookup is safe because pages are looked up under the global
  VFS mutex.
- No coherency problem with a second machine or DMA-bypass path exists
  today — the only writers are the kernel itself.

## Milestones

Each builds, keeps the 8577-assertion boot suite and userland test green,
and is a reviewable unit:

1. **fs-type registry + `super_operations` shell** — `vfs_register_fs`,
   ext2 registers a type; `vfs.c` drops `fs/ext2/ext2.h`; root probe walks the
   candidate sb generically; `statfs` op replaces the disk-stats cast.
   Acceptance: identical boot log, `SYS_DISKINFO` unchanged.
2. **Inode cache** — per-sb hash `(sb, ino) → node`, refcounted; `lookup`
   and `open` return cached nodes; `evict_node` on last-link delete;
   `alloc_node`/`destroy_node` in sb ops. New ktest: two lookups of one
   path yield the same node pointer; deleted-then-recreated name does not
   resurrect the old node.
3. **Page cache read path + a_ops** — mappings, `readpage`, generic
   `filecache_read`; regular-file reads and directory scans served through
   the cache; `ext2_get_block` factored out of `ext2_read`'s guts.
   Acceptance: new ktest asserts a repeated read issues zero block reads
   (needs a per-blkdev read counter added to `blkdev_t` — also useful for
   the boot test's USB/AHCI assertions later).
4. **Write path + coherency** — `filecache_write` (pre-read, copy,
   write-through), truncate/unlink/rename hooks; ext2's data path no longer
   touches `fs->scratch` (metadata still may). Acceptance: the existing
   vfs/vfsperm suites plus a new coherence ktest (write → evict → re-read
   returns the written bytes; truncate drops stale tail).
5. **file_operations completion + locking split** — `iterate` replaces the
   `listdir` inode op (same text ABI via sys_listdir); regular-file
   `read`/`write` ops in `vfs_node_ops_t` deleted; global mutex →
   per-superblock mutex in `vfs_sb_t` now that the scratch buffer is off
   the data path. Acceptance: full CI set; boot-time block-read count
   (milestone-3 counter) should drop measurably versus master.

Follow-ups, explicitly out of scope: deferred writeback + `fsync(2)`,
`mmap(2)` faulting against `readpage` (the a_ops slot is already the right
shape), dentry cache, `statfs(2)` as a userland syscall, a second
filesystem (ramfs for `/tmp` is the natural first customer for the
fs-type registry).

## Risks

- **Memory**: the page cache must obey its cap; dirty pages are
  write-through so eviction only ever frees clean pages — the cap is
  therefore a hard bound, and PMM stats (`/bin/free`) will show it.
- **Scratch removal ordering**: metadata writes (bitmaps, inode tables,
  superblock) still use the single scratch buffer until a later cleanup;
  milestone 5 must confirm no data-path op still bounces through it.
- **1 KiB blocks vs 4 KiB pages**: partial-page reads at EOF must zero-fill
  the tail on first read (the `is_partially_uptodate` concern in the kernel
  guide, handled simply because we serialize).
- **Refcount discipline**: the inode cache adds a second refcount holder
  (the hash) on nodes that files already pin; the eviction path must be
  exercised by ktests, since a leak here strands pages permanently.
