# Filesystem and Storage Subsystem: Linux Research and AetherOS Rewrite Blueprint

Status: **research document and roadmap.** Phases 0 and 1 of the roadmap in
chapter 11 are implemented; each phase carries a dated status note there.

- **Linux reference version:** `v6.12` (tagged release; ~85 relevant source
  files fetched per-file from the canonical tree via the GitHub mirror,
  `raw.githubusercontent.com/torvalds/linux/v6.12`, and studied locally).
  All `path:line` citations of Linux code refer to that tag.
- **AetherOS baseline:** commit `5a04990` ("Rework the VFS around
  refcounted nodes and open file descriptions") plus the page-cache work
  (`kernel/fs/pagecache.{c,h}`, `kernel/test/test_cache.c`) that now ships
  with it. All `kernel/...` citations that describe "AetherOS today"
  refer to that tree, not to the current one; phase status notes cite the
  code of their own day.

## How to read this document

| Convention | Meaning |
|---|---|
| Bare statement with a `file:line` cite | **Verified** in the cited v6.12 source file. |
| "Linux rationale:" prefix | The design *reason*, from source comments or structure, still grounded in the cited code. |
| "Assumption:" prefix | Not directly verifiable from the sources studied; stated as such. |
| §10 "Proposed" sections | *Decisions proposed for AetherOS* — explicitly not Linux behavior. |

Chapters 1–8 describe Linux as it is. Chapter 9 compares it with AetherOS
at the baseline above. Chapters 10–11 propose what AetherOS should become,
and in what order; what has actually been built so far is recorded only in
the status notes of chapter 11.

## Table of contents

1. [Overall architecture](#1-overall-architecture)
2. [Core data structures](#2-core-data-structures)
3. [Operation interfaces](#3-operation-interfaces)
4. [Sequence diagrams](#4-sequence-diagrams)
5. [Complete function call chains](#5-complete-function-call-chains)
6. [Object lifecycles and state machines](#6-object-lifecycles-and-state-machines)
7. [Concurrency and synchronization](#7-concurrency-and-synchronization)
8. [Testing and validation strategy](#8-testing-and-validation-strategy)
9. [Comparison with the current operating system](#9-comparison-with-the-current-operating-system)
10. [Proposed architecture](#10-proposed-architecture)
11. [Implementation roadmap](#11-implementation-roadmap)
12. [Unresolved questions](#12-unresolved-questions)

## 1. Overall architecture

### 1.1 The stack from syscall to platter

Linux's filesystem/storage stack is a chain of five layers, each with a
strictly one-directional dependency: a layer only knows the interface *below*
it and is only invoked through interfaces it *exports upward*.

```mermaid
flowchart TB
    subgraph SYSCALL["System call layer  (fs/read_write.c, fs/open.c, fs/stat.c ...)"]
        SE["sys_read / sys_write / sys_openat2 /<br/>sys_unlinkat / sys_renameat2 / getdents64 / fsync ..."]
    end

    subgraph VFS["Virtual filesystem  (fs/namei.c, fs/dcache.c, fs/inode.c, fs/super.c, fs/file_table.c, fs/namespace.c)"]
        NAMEI["path resolution<br/>(RCU-walk / ref-walk)"]
        DCACHE["dentry cache<br/>(name -> inode map)"]
        ICACHE["inode cache<br/>(iget_locked / evict)"]
        FT["file table + fdtable<br/>(open file descriptions)"]
        MNT["mount tree + namespaces<br/>(struct mount)"]
    end

    subgraph MMIO["Page cache / address_space  (mm/filemap.c, mm/readahead.c, mm/page-writeback.c, fs/buffer.c, fs/iomap/)"]
        PC["page cache per inode<br/>(XArray of folios)"]
        RA["readahead engine"]
        WB["writeback + dirty accounting<br/>(per-BDI flusher)"]
        BH["buffer_head / iomap<br/>(block mapping helpers)"]
    end

    subgraph FS["Concrete filesystems  (fs/ext2, fs/ext4, fs/ramfs, ...)"]
        EXT2["ext2<br/>(bitmaps, indirect blocks)"]
        EXT4["ext4 + jbd2 journal"]
        RAMFS["ramfs/tmpfs<br/>(pages are the data)"]
    end

    subgraph BLOCK["Block layer  (block/blk-core.c, block/blk-mq.c, block/bio.c, block/blk-flush.c)"]
        BDEV["block_device / gendisk<br/>(partitions, bdev page cache)"]
        BIO["bio layer<br/>(submit_bio, merging, split)"]
        MQ["blk-mq<br/>(soft queues, tags, schedulers, flush machine)"]
    end

    subgraph DRV["Device drivers"]
        VBLK["virtio-blk"]
        NVME["NVMe"]
        AHCI["AHCI/ATA"]
    end

    HW["Storage device (DMA, MSI-X IRQ)"]

    SE --> NAMEI
    NAMEI --> DCACHE
    NAMEI --> MNT
    DCACHE --> ICACHE
    SE --> FT
    FT -->|"f_op->read_iter/write_iter"| PC
    FT -->|"f_op->fsync"| WB
    NAMEI -->|"i_op / s_op"| FS
    PC -->|"a_ops: read_folio, writepages"| FS
    WB --> FS
    FS -->|"get_block / iomap_begin"| BH
    BH -->|"submit_bh / bios"| BIO
    PC -->|"bios of folios"| BIO
    FS -->|"metadata bios"| BIO
    BIO --> MQ
    MQ -->|"queue_rq"| DRV
    DRV -->|"DMA + IRQ"| HW
    MQ --> BDEV
    BDEV --> BIO
```

Key observations, each verifiable in the tree:

- **The VFS never names a filesystem.** `fs/namei.c` and `fs/read_write.c`
  dispatch exclusively through `inode->i_op`, `inode->i_fop`,
  `super_block->s_op`, and `mapping->a_ops` function tables
  (include/linux/fs.h:2062-2249). A filesystem registers itself by providing
  those tables plus a `struct file_system_type` (fs/filesystems.c:72-105).
- **The page cache is keyed by inode, not by file or fd.** Every regular-file
  `struct file` gets `f_mapping = inode->i_mapping` at open
  (fs/open.c:916), so all descriptions of one inode share one cache and one
  offset-independent view of the bytes.
- **Filesystems do not read disks.** They translate file offsets to device
  blocks (`get_block`, `iomap_begin`) and build *bios*; only the block layer
  and drivers know about queues, tags, and interrupts
  (Documentation/block/blk-mq.rst:44-71). The one exception is metadata
  through the buffer cache: `fs/buffer.c` turns a `buffer_head` into a bio
  with `submit_bh()` (fs/buffer.c:2822) — still via the block layer.
- **Even `/dev/sda` is a page-cache object.** A `block_device` embeds an
  inode whose `i_data` is the bdev's mapping (block/bdev.c:415-444), so
  buffered reads of the device node, partition scanning
  (block/partitions/core.c:704-719), and filesystem metadata all flow
  through the same cache machinery.

### 1.2 Layer responsibilities and boundaries

```mermaid
flowchart LR
    subgraph L1["1. Syscall layer"]
        A1["copy user buffers, validate fd/flags,<br/>freeze protection (sb_start_write),<br/>f_pos_lock, errseq sampling"]
    end
    subgraph L2["2. VFS"]
        A2["names and lifecycles:<br/>walk, dcache, icache, file/mount<br/>refcounts, permissions, notify"]
    end
    subgraph L3["3. Page cache / MM"]
        A3["bytes and caching:<br/>folios, XArray, readahead,<br/>dirty/writeback state, mmap faults, reclaim"]
    end
    subgraph L4["4. Filesystem"]
        A4["on-disk truth:<br/>layout, allocation, metadata,<br/>consistency (journal), statfs"]
    end
    subgraph L5["5. Block layer"]
        A5["device I/O:<br/>bio merge/split, requests, tags,<br/>scheduling, flush/FUA, partitions"]
    end
    subgraph L6["6. Driver"]
        A6["hardware:<br/>rings/queues, DMA, IRQ,<br/>completion -> blk_mq_complete_request"]
    end
    A1 --> A2 --> A3 --> A4 --> A5 --> A6
```

The contract each boundary enforces:

- **Syscall → VFS**: everything is `struct path` + `struct file`; errors are
  negative errno or `ERR_PTR`. The syscall layer owns
  `fdget`/`fdput` and `f_pos` serialization (fs/file.c:1142-1163).
- **VFS → page cache**: `file->f_mapping->a_ops` and `iomap`-style helpers;
  the VFS's `generic_perform_write` (mm/filemap.c:4015-4102) drives
  `write_begin`/`copy`/`write_end` without knowing what a block is.
- **Page cache → filesystem**: aops callbacks are the *only* entry
  (`read_folio`, `readahead`, `writepages`, `write_begin/end`,
  `direct_IO`, `invalidate_folio`, `release_folio` — fs.h:397-439).
- **Filesystem → block layer**: `submit_bio()` and its few companions
  (`submit_bh`, `blkdev_issue_flush`). Everything above the block layer is
  asynchronous from here down: a `bio` carries `bi_end_io`, the completion
  fires in IRQ/softirq context, and the layers above see ordering only via
  their own waiting primitives (`folio_wait_bit`, `wait_on_buffer`,
  `blk_mq_tag_wait`).

### 1.3 VFS ↔ concrete filesystem relationship

```mermaid
flowchart TB
    subgraph CORE["VFS core (fs/* generic)"]
        FST["file_system_type<br/>+ fs_context"]
        SBOP["super_operations"]
        IOP["inode_operations"]
        FOP["file_operations"]
        DOP["dentry_operations"]
    end
    subgraph GEN["Generic implementations (shared by most filesystems)"]
        G1["generic_file_read_iter / filemap_read<br/>(mm/filemap.c)"]
        G2["generic_perform_write"]
        G3["block_read_full_folio / block_write_begin<br/>(fs/buffer.c)"]
        G4["mpage_readahead / mpage_writepages<br/>(fs/mpage.c)"]
        G5["iomap_* buffered/DIO helpers<br/>(fs/iomap/)"]
        G6["page_symlink, simple_* (fs/libfs.c)"]
    end
    subgraph FS2["Filesystem-specific code"]
        E2["ext2: bitmaps, indirect blocks,<br/>dir entries, ext2_get_block"]
        E4["ext4: extents, jbd2 journal, delalloc"]
        RM["ramfs: inode ctor only"]
    end
    FST -->|"mount / get_tree"| E2 & E4 & RM
    SBOP --> E2 & E4 & RM
    IOP --> E2 & E4 & RM
    FOP --> G1
    FOP --> G2
    E2 --> G3 & G4
    E4 --> G5
    RM -->|"aops = simple_read_folio,<br/>pages ARE the data"| G6
```

Linux's polymorphism is entirely structural: a filesystem is a *set of tables
plus whatever private state it hangs off the generic objects*
(`sb->s_fs_info`, `inode->i_private`, `file->private_data`,
`dentry->d_fsdata`). ramfs demonstrates the minimum: an inode constructor
(`ramfs_get_inode`, fs/ramfs/inode.c:57-91), a root, and libfs generics;
ext2's ~6k lines exist only because its data lives on a block device with
geometry and crash-repair obligations. A key 6.12 fact: ext2 still uses the
*legacy* mount API (`ext2_fs_type.mount = ext2_mount`, fs/ext2/super.c:1627)
while ext4/ramfs use `fs_context` — both paths converge on the same
`sget_fc`/superblock machinery (fs/super.c:730-805).

### 1.4 Filesystem ↔ memory management integration

```mermaid
flowchart TB
    subgraph MM["Memory management (mm/)"]
        FAULT["page fault handlers<br/>(do_read_fault, do_shared_fault)"]
        RMAP["reverse map<br/>(mapping->i_mmap interval tree)"]
        LRU2["LRU + workingset<br/>(folio_add_lru, shadow entries)"]
        VMS["reclaim (vmscan)<br/>+ pageout"]
    end
    subgraph PCM["Page cache (mm/filemap.c)"]
        XA["per-inode XArray<br/>(mapping->i_pages)"]
        FOLIO["folios: PG_locked/uptodate/<br/>dirty/writeback/readahead flags"]
    end
    subgraph FSX["Filesystem"]
        AOPS2["a_ops: read_folio, readahead,<br/>write_begin/end, dirty_folio,<br/>release_folio, migrate_folio"]
    end
    subgraph BLOCK2["Block layer"]
        BIOS["bios built from folios<br/>(bio_add_folio)"]
    end
    FAULT -->|"vm_ops->fault = filemap_fault"| XA
    FAULT -->|"vm_ops->map_pages = filemap_map_pages"| XA
    FAULT -->|"vm_ops->page_mkwrite"| FOLIO
    RMAP -->|"unmap_mapping_pages on truncate"| XA
    LRU2 -->|"reclaim: folio locks, release_folio"| FOLIO
    VMS -->|"pageout: writepage"| AOPS2
    XA --> FOLIO
    FOLIO --> AOPS2
    AOPS2 --> BIOS
```

Two integrations matter architecturally:

- **mmap**: `generic_file_mmap` installs `generic_file_vm_ops`
  (mm/filemap.c:3729-3746); read faults call `filemap_fault`, which either
  maps already-cached folios (fault-around via `filemap_map_pages`,
  mm/filemap.c:3630-3701) or creates and fills one through `a_ops->read_folio`
  under `mapping->invalidate_lock` (mm/filemap.c:3344-3355). MAP_SHARED write
  faults go through `page_mkwrite` (`filemap_page_mkwrite`,
  mm/filemap.c:3703-3727), which dirties the folio *before* waiting for
  writeback — the rule that keeps writeback and page tables coherent.
- **Reclaim**: cached folios are ordinary LRU pages. Reclaim calls
  `filemap_release_folio` → `a_ops->release_folio` (mm/filemap.c:4207-4221)
  to detach filesystem-private state (buffers) before freeing; evicted folios
  leave *shadow entries* in the XArray so refault statistics can distinguish
  "first read" from "cache thrash" (mm/filemap.c:986-988).

### 1.5 Page cache ↔ block layer integration

```mermaid
flowchart LR
    subgraph READPATH["Buffered read"]
        R1["filemap_read"] --> R2["filemap_get_pages<br/>(XArray batch lookup)"]
        R2 -->|"miss"| R3["readahead:<br/>page_cache_ra_unbounded"]
        R3 --> R4["a_ops->readahead / read_folio"]
        R4 --> R5["bio per extent<br/>(mpage or iomap)"]
    end
    subgraph WRITEPATH2["Buffered write"]
        W1["generic_perform_write"] --> W2["a_ops->write_begin<br/>(folio locked, blocks mapped)"]
        W2 --> W3["copy_folio_from_iter_atomic"]
        W3 --> W4["a_ops->write_end<br/>(dirty_folio: XArray DIRTY tag)"]
    end
    subgraph WBACK["Writeback (async)"]
        WB1["flusher work<br/>(wb_workfn on bdi_wq)"] --> WB2["do_writepages -><br/>writeback_iter"]
        WB2 --> WB3["filemap_get_folios_tag<br/>(DIRTY/TOWRITE)"]
        WB3 --> WB4["a_ops->writepages:<br/>bios per dirty folio"]
    end
    subgraph BLO["Block layer"]
        SB2["submit_bio_noacct"]
        PLUG["per-task plug<br/>(merge)"]
        SCH["blk-mq scheduler"]
        HCTX["hw queue + tags"]
    end
    R5 --> SB2
    W4 -.->|"30 s / 5 s / fsync / memory pressure"| WB1
    WB4 --> SB2
    SB2 --> PLUG --> SCH --> HCTX
```

The write path is deliberately split in two: the *dirtying* half
(`write_begin` → copy → `write_end`) runs synchronously in the writer's
context under `inode_lock`; the *persisting* half (`writepages` under
`writeback_control`) runs later, in flusher context, per backing device.
Everything between them — dirty tags in the XArray, per-BDI accounting,
`errseq_t` cursors per `struct file` (mm/filemap.c:735-761) — exists to make
that deferral safe and observable. `fsync` is the rendezvous:
`file_write_and_wait_range` (mm/filemap.c:779-799) writes the range with
`WB_SYNC_ALL`, waits for `PG_writeback` to clear, and advances the fd's
errseq cursor so each descriptor reports each asynchronous failure exactly
once.

### 1.6 Block layer ↔ device driver integration

```mermaid
flowchart TB
    subgraph BLK["Block layer (block/)"]
        SUBMIT["submit_bio<br/>(fs / page cache / bdev fops)"]
        GA["gendisk + partitions<br/>(part_tbl xarray)"]
        BD["block_device per partition<br/>(bd_queue = whole disk queue)"]
        CTX2["per-CPU software queues<br/>(blk_mq_ctx)"]
        H2["per-device hw queues<br/>(blk_mq_hw_ctx)"]
        TAGS2["tag set: preallocated requests<br/>(static_rqs + sbitmap)"]
        FLUSH2["flush/FUA state machine<br/>(blk-flush.c)"]
    end
    subgraph DRV2["Driver (e.g. virtio-blk)"]
        PROBE["probe(): tag set + limits<br/>blk_mq_alloc_disk, add_disk"]
        QRQ["queue_rq(hctx, bd)<br/>build descriptor, kick doorbell"]
        COMP["IRQ/poll callback:<br/>blk_mq_complete_request(rq)"]
    end
    HW2["device"]
    SUBMIT --> CTX2
    CTX2 --> H2
    H2 --> TAGS2
    H2 --> QRQ
    FLUSH2 --> H2
    GA --> BD
    PROBE --> GA
    QRQ --> HW2
    HW2 --> COMP
    COMP -->|"softirq on submitter CPU"| SUBMIT
```

The contract is one sentence in the documentation: *"filesystems build bios;
blk-mq turns them into tagged requests; drivers consume requests"*
(Documentation/block/blk-mq.rst:44-71). The driver sees: `queue_rq` (must
not sleep, returns `BLK_STS_*`), `complete` (softirq context, on the CPU
that submitted, thanks to the IPI/softirq steering in
`blk_mq_complete_request_remote`, block/blk-mq.c:1192-1216), `timeout`,
and `commit_rqs` (batched doorbell). Completion flows back as
`blk_mq_end_request` → `blk_update_request` → `bio_endio` per bio — which is
the exact point where the block layer's asynchronous world re-enters the
filesystem's world (e.g. `end_buffer_async_read` → `folio_end_read`,
fs/buffer.c:245-290).

### 1.7 Control flow vs data flow

```mermaid
flowchart LR
    subgraph CTL["Control flow (synchronous)"]
        C1["syscall"] --> C2["VFS walk<br/>(locks: rcu or i_rwsem)"]
        C2 --> C3["file ops<br/>(f_pos_lock, i_rwsem)"]
        C3 --> C4["write_begin/end<br/>(folio lock, xa_lock)"]
        C4 --> C5["return to user"]
    end
    subgraph DAT["Data flow (asynchronous below the fs)"]
        D1["dirty folio<br/>(DIRTY tag)"] -.->|"deferred"| D2["writepages -> bio"]
        D2 --> D3["request (tagged)"]
        D3 --> D4["DMA"]
        D4 --> D5["IRQ -> softirq"]
        D5 --> D6["bio_endio"]
        D6 -.-> D7["folio_end_writeback<br/>wakes fsync/waiters"]
    end
    C4 -.-> D1
```

The point of the split: a `write()` returns after the copy into the page
cache; persistence happens whenever writeback runs, and *failure* of that
persistence travels back asynchronously through the mapping's `errseq` — not
through the `write()` return value. Linux's rationale is throughput
(batching, merging, ordering) at the cost of an error-reporting machinery
AetherOS must consciously decide to adopt or reject (§10.5).

## 2. Core data structures

### 2.1 The object graph

Five in-memory objects carry a path like `/bin/login` through the system,
and the references between them are the filesystem's spine:

```mermaid
classDiagram
    class fdtable {
        +file fd array
        +int max_fds
        +close_on_exec / open_fds
    }
    class file {
        +atomic_long f_count
        +file_operations f_op
        +path f_path
        +address_space f_mapping
        +uint64 f_pos
        +mutex f_pos_lock
        +errseq_t f_wb_err
        +f_flags / f_mode
        +void private_data
    }
    class path {
        +vfsmount mnt
        +dentry dentry
        +path_get()
        +path_put()
    }
    class dentry {
        +qstr d_name
        +dentry d_parent
        +inode d_inode
        +lockref d_lockref
        +seqcount d_seq
        +d_flags DCACHE
        +dentry_operations d_op
        +children / sibling lists
        +lru d_lru
    }
    class inode {
        +i_mode i_uid i_gid i_size
        +inode_operations i_op
        +file_operations i_fop
        +super_block i_sb
        +address_space i_mapping
        +atomic i_count
        +i_state I_flags
        +rwsem i_rwsem
        +i_nlink
        +alias list i_dentry
    }
    class mount {
        +percpu mnt_count
        +mount mnt_parent
        +dentry mnt_mountpoint
        +dentry mnt_root
        +super_block mnt_sb
        +mnt_flags
        +mnt_namespace mnt_ns
    }
    class super_block {
        +s_type / s_op
        +dentry s_root
        +s_active / s_count
        +rwsem s_umount
        +s_writers freeze
        +lru s_dentry_lru
        +lru s_inode_lru
        +s_fs_info s_bdev s_bdi
    }
    class file_system_type {
        +name / fs_flags
        +init_fs_context()
        +kill_sb()
        +hlist fs_supers
    }

    fdtable "many" --> "1..*" file : slot
    file "1" --> "1" path : f_path
    path --> dentry
    path --> mount : mnt
    mount "many" --> "1" super_block : mnt_sb holds s_active
    mount --> dentry : mnt_root and mnt_mountpoint
    dentry "1" --> "0..1" inode : d_inode holds ref
    dentry "many" --> "1" dentry : d_parent holds ref
    inode "1" --> "1" super_block : i_sb
    inode "1" --> "0..*" dentry : i_dentry aliases
    super_block "1" --> "1" dentry : s_root
    super_block "0..*" --> "1" file_system_type : fs_supers
```

The reference-direction invariants that make the whole thing safe
(fs/dcache.c:11-16, 40-75):

- A **positive dentry owns one inode reference** (dropped via `d_iput`/`iput`
  in `dentry_unlink_inode`, fs/dcache.c:395-413). Hence: *inode refcount ≥
  number of positive dentry aliases*. The dcache is "a master of the icache".
- A **child dentry owns a parent reference** (`dget_dlock` in `__d_alloc`,
  fs/dcache.c:1724). The name tree keeps itself alive from the leaves up.
- A **file owns a path** (mount ref + dentry ref, taken in
  `do_dentry_open`, fs/open.c:907-1022) and *borrows* the mapping, inode,
  and f_op of that dentry.
- A **mount owns an `s_active` reference** on its superblock
  (`vfs_create_mount`, fs/namespace.c:1216) and a dentry ref on
  `mnt_root`. Last `mntput` → `deactivate_super` is what eventually tears
  the whole sb down.

### 2.2 `struct file_system_type` and `struct fs_context`

`file_system_type` (include/linux/fs.h:2536-2564) is the registration
record: `name` (unique, no `.` — enforced by `register_filesystem`,
fs/filesystems.c:73), `fs_flags` (`FS_REQUIRES_DEV`, `FS_USERNS_MOUNT`,
...), the `init_fs_context` constructor (or a legacy `mount` shim that
`legacy_init_fs_context` wraps, fs/fs_context.c:702-709), `kill_sb`, and
`fs_supers` — the hlist of live superblocks of this type, which
`sget_fc` walks for reuse (fs/super.c:753).

`fs_context` (include/linux/fs_context.h:90-113) is the *parameter-passing
and construction state machine* for one mount (or reconfigure) attempt:
`ops` (`parse_param`, `get_tree`, `reconfigure`), `uapi_mutex` (one fsopen
fd = one context), `source`, `sb_flags`, `purpose/phase`
(`FS_CONTEXT_AWAITING_MOUNT` etc.), `s_fs_info` (proposed private), and
`root` (the dget'd root dentry that `get_tree` must fill). Linux's
rationale: `mount(2)`'s untyped `data=` blob was parsed twice with no error
reporting; fs_context makes every parameter a typed, validatable,
reportable event (`fc_log` ring, fs_context.h:179-186).

### 2.3 `struct super_block`

include/linux/fs.h:1253-1393. Groups by concern:

| Group | Fields | Notes |
|---|---|---|
| Identity | `s_list` (global, `sb_lock`), `s_instances` (in `fs_type->fs_supers`), `s_dev`, `s_id`, `s_uuid` | `sget_fc` deduplicates on `test()` of these |
| Refcounts | `s_count` (temp refs), `s_active` (one per mount + reconfigure) | "alive" means `s_active > 0`; zero triggers `deactivate_locked_super` → `kill_sb` (fs/super.c:468-492) |
| State | `s_flags` (`SB_BORN/ACTIVE/DYING/DEAD/...`) | nascent sbs waited on via `super_lock` (fs/super.c:109-134) |
| Trees | `s_root`, `s_roots`, `s_mounts` | `s_mounts` links every `mount` of this sb |
| Locks | `s_umount` rwsem, `s_vfs_rename_mutex`, `s_inode_list_lock`, `s_writers` (freeze) | shared `s_umount` = "sb stable"; exclusive = mount/umount/freeze |
| Caches | `s_dentry_lru`, `s_inode_lru`, `s_shrink` | per-sb shrinker (`super_cache_scan`, fs/super.c:196) |
| Backing | `s_bdev`, `s_bdev_file` (6.12 keeps the open bdev *file* with `fs_holder_ops` so the fs learns mark_dead/freeze), `s_bdi`, `s_maxbytes`, `s_wb_err` | writeback identity + limits |
| Private | `s_fs_info` | the filesystem's own mount object (e.g. ext2's `ext2_sb_info`) |

### 2.4 `struct inode`

include/linux/fs.h:632-747. The hot-path fields lead the struct
(`i_mode`, `i_opflags`, `i_uid/gid`, `i_flags`) so RCU-walk permission
checks touch one cacheline. Lifecycle fields: `i_count` (atomic, raised
under `i_lock` via `__iget`), `i_state` (`I_NEW` = being filled, acts as
completion for `wait_on_inode`; `I_FREEING/I_WILL_FREE`; `I_DIRTY_*`;
`I_REFERENCED` for LRU aging), `i_rwsem` (the old i_mutex; per-filesystem
lockdep classes stamped in `inode_init_always`, fs/inode.c:199-220).
Namespace fields: `i_nlink` (writable only through helpers), `i_op`,
`i_fop`, `i_mapping` (always `&i_data` for regular files). Lists: `i_hash`
(global `inode_hashtable`), `i_sb_list`, `i_lru`, `i_io_list`, and the
`i_dentry` alias list.

The invariant worth stealing for any rewrite: **an inode is findable
(`iget`) iff it is hashed, and hashed iff its filesystem says the number is
live; the VFS only adds/removes cache presence around that fact.**

### 2.5 `struct dentry`

include/linux/dcache.h:82-119. A dentry is a *(parent, name) → inode* map
entry — one name instance, not one file (hard links give one inode several
dentries on `inode->i_dentry`). Fields: `d_name` (inline for ≤32 chars +
NUL, `external_name` refcounted otherwise), `d_parent`, `d_inode` (NULL =
negative), `d_lockref` (a `lockref`: spinlock+refcount fused for
cmpxchg-fast `dput`), `d_seq` (seqcount written when name/parent/inode
mutate — the basis of RCU-walk), `d_flags` (`DCACHE_REFERENCED`,
`DCACHE_MOUNTED`, `DCACHE_PAR_LOOKUP`, `DCACHE_OP_*` fast-path bits),
`d_lru` (per-sb shrink list), `d_op` (or the sb's `s_d_op`).

Three populations coexist: **hashed** (in `dentry_hashtable`, the normal
case), **in-lookup** (`d_alloc_parallel` parks concurrent misses of the
same name on `in_lookup_hashtable` and a wait queue, fs/dcache.c:2471-2578
— this is how two threads racing a miss run `->lookup` once), and
**anonymous/unhashed** (just created, or `d_alloc_pseudo` for sockets etc.).

### 2.6 `struct file`, `struct path`, fd tables

`struct file` (include/linux/fs.h:1032-1070) is the *open file description*
(POSIX term): `f_count` (atomic_long), `f_op` (module-pinned copy of
`i_fop`), `f_path`, `f_mapping`, `f_pos` guarded by `f_pos_lock` *only when
the description is shared* (`FMODE_ATOMIC_POS`; `fdget_pos` decides,
fs/file.c:1147-1163), `f_wb_err`/`f_sb_err` (errseq cursors sampled at
open, fs/open.c:917-918), `f_ra` (readahead state), `private_data`.
Lifetime: `alloc_empty_file` (fs/file_table.c:191-230) → `fd_install`
consumes the initial ref; the final `fput` is **deferred to task_work**
(`____fput` on return to userspace, fs/file_table.c:480-503) because
`__fput` may sleep, take `i_rwsem`, and run writeback — impossible from
arbitrary contexts.

`struct path` (include/linux/path.h:8-11) is just `{mnt, dentry}` and is
always refcounted as a pair (`path_get`/`path_put`). It is the universal
currency of "a position in the namespace" — lookups return paths, files
embed one, and mount traversal swaps them.

fd tables (include/linux/fdtable.h:26-57): `fdtable` is an RCU-replaced
array `fd[]` + bitmaps; `files_struct` embeds a first table of 64 slots and
grows by allocating a larger `fdtable` and publishing it under RCU. Readers
(`fget`, `fdget`) are lockless; writers (`install`/`close`/`dup`) hold the
`file_lock` spinlock. `fdget` borrows the reference instead of taking one
when `files->count == 1` — a micro-optimization with a subtle memory-order
contract (fs/file.c:1114-1124).

### 2.7 `struct mount` and mount namespaces

`struct vfsmount` (include/linux/mount.h:69-74) is the small public part
(`mnt_root`, `mnt_sb`, `mnt_flags`, `mnt_idmap`); the real `struct mount`
(fs/mount.h:35-80) wraps it with: `mnt_hash` (hash of *(parent,
mountpoint)* — this is what path-walk consults when crossing a
`DCACHE_MOUNTED` dentry), back-pointers `mnt_parent`/`mnt_mountpoint`,
per-cpu `mnt_count` + `mnt_writers`, the child lists
(`mnt_mounts`/`mnt_child`), `mnt_instance` on `sb->s_mounts`, propagation
lists, and `mnt_ns` (NULL once detached — `is_mounted()`). A
`mnt_namespace` holds the rbtree of mounts under `namespace_sem`
(fs/namespace.c:79). Detach (`umount_tree`, fs/namespace.c:1755-1810)
unlinks from the namespace and defers the actual `mntput` cascade past an
`synchronize_rcu_expedited` — walkers in RCU mode may still be standing on
the mount.

### 2.8 `struct address_space`, folios, and the XArray

`struct address_space` (include/linux/fs.h:465-485) is the page cache of
one inode (or of one block device):

| Field | Role |
|---|---|
| `host` | owner inode / bdev |
| `i_pages` | `struct xarray` — the cache itself, folios keyed by page index |
| `invalidate_lock` | rwsem excluding page-cache instantiation vs truncate/invalidate and mmap modification (fs.h:447-450) |
| `nrpages` | size, under `i_pages` xa_lock |
| `writeback_index` | where cyclic writeback restarts (mm/page-writeback.c:2547) |
| `a_ops` | the filesystem's page-cache contract (§3.6) |
| `wb_err` | `errseq_t` of asynchronous writeback errors |
| `i_mmap` + `i_mmap_rwsem` | interval tree of mapped VMAs (reverse map) |
| `i_private_lock` | serializes `buffer_head` lists attached to folios |

Three XArray *marks* (bitmaps stored at every node level, so
`xa_marked()` on the head is O(1) — lib/xarray.c:880-893) double as the
cache's state summary: `PAGECACHE_TAG_DIRTY`, `..._WRITEBACK`,
`..._TOWRITE` (fs.h:493-495). Writeback, fsync, and sync(2) find work by
*querying the tree for marks*, not by walking lists — the tree *is* the
scheduler's data structure.

`struct folio` (include/linux/mm_types.h:286-400) is a head-`page` view of
1..N physically contiguous pages ("large folio"), introduced to amortize
per-page overhead (lock, refcount, LRU, one XArray slot per 2^N indices
via multi-index entries, mm/filemap.c:867). Folio flags (`PG_locked`,
`PG_uptodate`, `PG_dirty`, `PG_writeback`, `PG_readahead`) are the
synchronous per-cache-unit state machine; the waiting/waking primitive is
`folio_wait_bit`/`folio_wake_bit` (mm/filemap.c:1230, 1167). Non-leaf
*value entries* in the tree carry shadow/workingset information for evicted
folios (mm/filemap.c:150) and `XA_ZERO_ENTRY` for efficient zero ranges.

```mermaid
flowchart LR
    subgraph MAP["address_space (one per inode)"]
        X["XArray i_pages<br/>index -> folio"]
        M1["mark DIRTY"]
        M2["mark WRITEBACK"]
        M3["mark TOWRITE"]
        IL["invalidate_lock"]
        WE["wb_err (errseq_t)"]
    end
    F1["folio (4K..1M)<br/>flags: locked/uptodate/<br/>dirty/writeback<br/>private: buffer_heads or<br/>iomap_folio_state"]
    X --> F1
    X -.-> M1 & M2 & M3
    WB3["writeback_iter:<br/>filemap_get_folios_tag"]
    FS3["a_ops->writepages"]
    WB3 -->|"finds by mark"| X
    WB3 --> FS3
```

### 2.9 Block layer structures

| Structure | File | Purpose |
|---|---|---|
| `bio` | include/linux/blk_types.h:214-278 | one I/O as seen by submitters: `bi_bdev`, `bi_iter` (sector/size cursor), `bi_vcnt`/`bi_io_vec` (page vector), `bi_opf` (op + REQ_* flags incl. `REQ_PREFLUSH`/`REQ_FUA`), `bi_end_io`/`bi_private`, `__bi_remaining` for chained bios, `bi_status` |
| `bio_vec` | include/linux/bvec.h | one page fragment: page + offset + len; bios are scatter-gather by construction |
| `request` | include/linux/blk-mq.h:102-211 | one I/O as seen by drivers: the bio list merged/placed, `tag` (driver completion handle), `mq_ctx`/`mq_hctx`, `state` (IDLE/IN_FLIGHT/COMPLETE) + `ref`, `end_io`, `cmd_flags` |
| `request_queue` | include/linux/blkdev.h:444-588 | per-device state: `queue_limits`, `mq_ops`, per-CPU `queue_ctx`, hctx table, `q_usage_counter` (percpu_ref for freeze), `nr_requests`, elevator, flush queue `fq` |
| `blk_mq_hw_ctx` | include/linux/blk-mq.h:312-453 | one hardware queue: dispatch list, run state (`BLK_MQ_S_*`), `tags` + `sched_tags` (sbitmap), CPU map, kblockd `run_work` |
| `blk_mq_tag_set` | include/linux/blk-mq.h:519-539 | template shared by queues of one device: `ops`, `nr_hw_queues`, `queue_depth`, `cmd_size`, flags; owns the preallocated request pool |
| `gendisk` | include/linux/blkdev.h:141-221 | the *disk* as a device: name, majors/minors, `part_tbl` (xarray of `block_device*`), `fops`, `queue`, `open_mutex`/`open_partitions`, `GD_*` state |
| `block_device` | include/linux/blk_types.h:41-82 | one openable unit (whole disk or partition): `bd_start_sect`/`bd_nr_sectors`, `bd_disk`, `bd_queue` (always the *whole disk's* queue), `bd_mapping` (its page cache), `bd_openers`, claim/holder state |

Two structural facts drive everything else: **partitions are
`block_device`s that share the whole disk's queue** (remap is
`bi_iter.bi_sector += bd_start_sect`, block/blk-core.c:555-569), and
**requests are a fixed preallocated pool** indexed by tags
(`blk_mq_alloc_rqs` slices `sizeof(request)+cmd_size` entries from
GFP_NOIO pages, block/blk-mq.c:3404-3479) — a driver's `queue_rq` can
therefore never fail allocation, only back-pressure via
`BLK_STS_DEV_RESOURCE`.

### 2.10 Filesystem on-disk structures (ext2, the reference)

From fs/ext2/ext2.h:

- **Superblock** (`ext2_super_block`, :410-480) at byte 1024 of the volume:
  `s_magic` 0xEF53, `s_log_block_size` (block = 1024<<v), geometry
  (`s_inodes_count`, `s_blocks_count`, `s_blocks_per_group`,
  `s_inodes_per_group`, `s_first_data_block`), advisory free counters,
  `s_state` (`EXT2_VALID_FS`/`EXT2_ERROR_FS` — ext2's entire "journal"),
  `s_rev_level` + dynamic-rev fields (`s_inode_size`, `s_first_ino`,
  feature bitmasks).
- **Group descriptors** (`ext2_group_desc`, :191-201, 32 B each): per block
  group — block bitmap block, inode bitmap block, inode table block, free
  counts, `bg_used_dirs_count`. `s_desc_per_block = blocksize/32`.
- **Inode** (`ext2_inode`, :290-342): mode, uid/gid (16+16), 32-bit size
  (`i_dir_acl` holds high bits for regular files), timestamps (`atime,
  ctime, mtime, dtime`, 32-bit seconds), `i_links_count`, `i_blocks`
  (512 B units), `i_flags`, `i_block[15]` = 12 direct + single + double +
  triple indirect pointers, `i_generation`.
- **Directory entries** (`ext2_dir_entry_2`, :591-597): `inode` (u32; 0 =
  deleted — *not* `rec_len == 0`, which is corruption, dir.c:299-304),
  `rec_len` (u16, 4-aligned, entries never cross a block boundary),
  `name_len` (u8), `file_type` (u8, with the FILETYPE feature).
- Block groups: 8192 blocks/group at 1K, backup super/descriptors in groups
  0, 1, powers of 3/5/7 (sparse_super). Reserved inodes: 1 bad-blocks,
  **2 = root**, 5 boot loader, 6 undelete; first generic inode 11.

The equivalent AetherOS structures are compared in §9.2.

### 2.11 Journaling structures (jbd2)

From include/linux/jbd2.h and fs/jbd2/:

- **On-disk log**: a sequence of transactions, each = *descriptor blocks*
  (header magic 0xc03b3998 + tags `{blocknr, flags ESCAPE/SAME_UUID/LAST,
  checksum}`) + *metadata data block images* + one *commit block*
  (jbd2.h:167-177) carrying transaction checksums; optionally *revoke
  blocks*. A journal superblock (`journal_superblock_t`, :226-277) tracks
  `s_start` (log tail; **0 = clean**) and `s_sequence` for recovery.
- **`journal_t`** (:750-1303): `j_running_transaction` /
  `j_committing_transaction` / `j_checkpoint_transactions` ring,
  `j_state_lock` rwlock + `j_list_lock`, log geometry
  (`j_head/j_tail/j_free`), sequence numbers, `j_commit_interval` (5 s),
  the commit thread (`j_task` = kjournald2), and the
  `j_submit_inode_data_buffers` hook — how ext4's ordered mode injects
  data writeback into the commit (jbd2.h:1198-1210).
- **`transaction_t`** (:551-709): state machine `T_RUNNING → T_LOCKED →
  T_SWITCH → T_FLUSH → T_COMMIT → ... → T_FINISHED` plus buffer lists by
  role (`t_reserved_list`, `t_buffers` = metadata, `t_forget`,
  `t_shadow_list` = logged and in flight, checkpoint list).
- **`journal_head`** (include/linux/journal-head.h:22-112): per-buffer_head
  journal state: `b_transaction`/`b_next_transaction`, list membership,
  and the two snapshot buffers that make concurrent modification safe —
  `b_frozen_data` (copy taken when a buffer in the *committing* transaction
  is modified again) and `b_committed_data` (the last committed copy, which
  the *allocator* consults so a block freed in an uncommitted transaction
  is not handed out for new data).
- **`handle_t`** (:477-504): a credit reservation (`h_total_credits`,
  `h_revoke_credits`) on the running transaction; ext4 opens one per
  metadata operation via `ext4_journal_start` wrappers.

## 3. Operation interfaces

Linux's separation of concerns is a small number of function-table types.
For each: who implements it, who calls it, and the contract.

### 3.1 `super_operations` (fs.h:2216-2249) — superblock/inode lifecycle

| Op | Called by / when | Contract |
|---|---|---|
| `alloc_inode(sb)` | `alloc_inode()` (fs/inode.c:259) | allocate fs-private inode embedding `struct inode`; default = slab from sb's inode LRU |
| `destroy_inode` / `free_inode` | `destroy_inode()` (fs/inode.c:308-321) | release private memory; `free_inode` runs after the RCU grace period (`i_callback`) |
| `dirty_inode(inode, mode)` | `__mark_inode_dirty` | record why the inode needs writing (journaling fs open a transaction here) |
| `write_inode(inode, wbc)` | writeback (`write_inode_now`, incl. from `iput_final`) | persist one inode; `wbc->sync_mode` says whether to wait |
| `drop_inode(inode)` | `iput_final()` (fs/inode.c:1846) | should last-put delete or cache? default `generic_drop_inode` = `!i_nlink \|\| unhashed` |
| `evict_inode(inode)` | `evict()` (fs/inode.c:724) | the deletion/unmount hook: truncate pages, free blocks, clear the on-disk inode |
| `put_super`, `sync_fs`, `statfs`, `remount_fs`, `freeze_fs`/`unfreeze_fs`, `umount_begin`, `show_*`, quota ops | unmount / sync / statfs / remount / freeze / MNT_FORCE / proc | mostly optional metadata plumbing |

`evict_inode` is the single most load-bearing op: it is the *only* place the
VFS tells a filesystem "this inode is dying, do the on-disk work now" —
which is why deletion cost (truncate, bitmap frees) lands there and not in
`unlink` (fs/namei.c:4491-4496 comment: final `iput` runs outside the
directory lock).

### 3.2 `inode_operations` (fs.h:2127-2168) — names and attributes

Called on directories unless noted; **all mutators run with the parent
directory's `i_rwsem` held exclusively** (lookup: shared, or exclusive when
creating — fs/namei.c:3691-3693):

- `lookup(dir, dentry, flags)` — fill a negative dentry
  (`d_add`/`d_splice_alias`) or return an alias; invoked by
  `__lookup_slow` (fs/namei.c:1705-1740) under
  `inode_lock_shared` + `d_alloc_parallel` de-duplication.
- `create`, `link`, `unlink`, `symlink`, `mkdir`, `rmdir`, `mknod`,
  `rename` — the namespace mutations, each wrapped by a `vfs_*` helper
  that does permission checks, locking, fsnotify, and dcache maintenance
  around the callback.
- `get_link` (symlink body; may return `-ECHILD` to force ref-walk),
  `readlink`, `permission` (optional; default checks mode bits —
  `acl_permission_check`), `get_inode_acl`/`get_acl`/`set_acl`.
- `setattr` / `getattr` — attribute write/read; the default
  `simple_setattr` just copies (fs/attr.c:502-505); `chmod`/`chown` funnel
  through `notify_change` (fs/attr.c:377-513) which requires `i_rwsem`.
- `atomic_open(dir, dentry, file, flags, mode)` — optional combined
  lookup+create+open used to avoid races on network filesystems
  (fs/namei.c:3442-3480).
- `update_time`, `tmpfile`, `fileattr_get/set`, `fiemap`.

### 3.3 `file_operations` (fs.h:2062-2105) — open descriptions

Copied from `inode->i_fop` into `file->f_op` in `do_dentry_open`
(fs/open.c:939). The data-path members modern filesystems implement:

- `read_iter` / `write_iter` (`kiocb` + `iov_iter`) — everything else is
  legacy; `new_sync_read` adapts (fs/read_write.c:478-495). For regular
  files these are generic (`filemap_read` / `generic_file_write_iter`); the
  filesystem only supplies `a_ops`.
- `llseek`, `iterate_shared` (the only readdir op in 6.12, called with
  shared `i_rwsem`, fs/readdir.c:101-113), `poll`, `ioctl`,
- `mmap` (installs `vm_ops`; usually `generic_file_mmap`),
- `open` (per-description setup), `flush` (per-fd close), `release` (last
  reference), `fsync`/`fasync`, `lock`, `splice_*`, `copy_file_range`,
  `remap_file_range` (reflink/dedupe), `fallocate`, `uring_cmd`.

### 3.4 `dentry_operations` (dcache.h:138-153) — per-name behavior

Optional and rare outside network/casefold filesystems: `d_revalidate`
(may run in RCU mode; must not sleep), `d_weak_revalidate` (after magic
symlink jumps), `d_hash`/`d_compare` (case folding), `d_delete` (advise
"don't cache after unlink"), `d_release`/`d_prune`/`d_iput` (lifetime
hooks), `d_automount`/`d_manage` (autofs), `d_dname` (synthetic names like
`pipe:[1234]`). Presence is flagged in `DCACHE_OP_*` so the hot path never
dereferences `d_op` needlessly (fs/dcache.c:1787-1815).

### 3.5 `fs_context_operations` (fs_context.h:115-122) — construction

`parse_param` (one typed key; `-ENOPARAM` defers), `parse_monolithic`
(legacy `data=`), `get_tree` (**mandatory**: create or reuse the
superblock, set `fc->root`; helpers `get_tree_bdev` for block
filesystems), `reconfigure` (remount), `free`/`dup`. The parse pipeline is
common-flags → LSM → filesystem (fs/fs_context.c:127-161) — the structure
that replaced ad-hoc `data=` string parsing.

### 3.6 `address_space_operations` (fs.h:397-439) — the page-cache contract

The interface a *block* filesystem must implement to get caching for free.
Caller is always generic code (filemap.c / page-writeback.c / truncate.c /
buffer.c):

| Op | When invoked | Contract |
|---|---|---|
| `read_folio(file, folio)` | single-folio miss (`filemap_read_folio`, faults) | fill the locked folio; end with `folio_end_read(folio, ok)` |
| `readahead(rac)` | batch miss (readahead engine) | folios pre-installed, locked; submit merged bios; leftover folios are cleaned up by the caller |
| `write_begin(file, mapping, pos, len, foliop)` | `generic_perform_write` | return a **locked** folio covering the range, blocks allocated, partial-block regions brought uptodate |
| `write_end(...)` | after the copy | mark range dirty+uptodate, unlock+put folio, update `i_size` (generic impls) |
| `dirty_folio(mapping, folio)` | `folio_mark_dirty` | set dirty bit + DIRTY tag + accounting; buffer variant dirties all bh first (ordering comment fs/buffer.c:702-707) |
| `writepages(mapping, wbc)` | writeback (`do_writepages`) | write the tagged folio set; honor range/sync/count; or legacy `writepage` per folio |
| `release_folio(folio, gfp)` | reclaim | may private state detach now? (buffers gone) |
| `invalidate_folio(folio, off, len)` | truncate/punch | drop private state for the sub-range |
| `direct_IO(iocb, iter)` | O_DIRECT paths | or delegate to iomap (`iomap_dio_rw`) |
| `bmap`, `migrate_folio`, `is_partially_uptodate`, `error_remove_folio`, `launder_folio`, `swap_activate` | FIBMAP / compaction / sub-block uptodate / hwpoison / strict invalidate / swapon | optional |

`get_block` is deliberately *not* an aop: it is a filesystem callback
passed as a parameter to generic helpers (`block_read_full_folio`,
`__block_write_begin_int`, `mpage_*`) — the seam that lets ext2 stay ~200
lines of mapping logic on top of thousands of lines of shared machinery.
iomap replaces the per-block `get_block`+`buffer_head` pair with one
per-extent `iomap_begin` (`struct iomap`: offset/length/type
`HOLE|MAPPED|UNWRITTEN|DELALLOC|INLINE`, flags; fs/iomap/iomap.h:94-106),
driven by an iterator (`iomap_iter`, fs/iomap/iter.c:74-97) — the same
pattern at extent granularity, which is why it also powers DIO, fiemap,
and seeks.

### 3.7 Block interfaces

**`block_device_operations`** (blkdev.h:1469-1502) — the *driver's*
character-device face: `open`/`release`, `ioctl`, `submit_bio` (only for
stacking drivers; real drivers use blk-mq), `check_events`, `free_disk`.

**`blk_mq_ops`** (blk-mq.h:490+) — the *driver's* queue face:
`queue_rq(hctx, bd)` (the dispatch; `bd->last` is a batching hint; must
not sleep unless `BLK_MQ_F_BLOCKING`; returns `BLK_STS_OK`,
`BLK_STS_RESOURCE`/`BLK_STS_DEV_RESOURCE` for back-pressure),
`commit_rqs` (doorbell for batches), `complete(rq)` (softirq context),
`timeout(rq)`, `map_queues`, `init_request`/`exit_request`,
`poll`. `blk_mq_tag_set` carries them plus geometry; the completion side
`blk_mq_complete_request` may be called from any context and will steer
to the submitter's CPU via IPI + `BLOCK_SOFTIRQ` (block/blk-mq.c:1145-1216).

### 3.8 How Linux achieves polymorphism here

- **One dispatch rule per layer**: syscall → `f_op`; name step → `i_op`;
  page-cache fill/flush → `a_ops`; mount → `fs_context_ops` → `s_op`;
  device I/O → `bio` → `mq_ops`. No layer calls a filesystem by name.
- **Default implementations make ops optional**: absent `->getattr` means
  `generic_fillattr`; absent `->setattr` means `simple_setattr`; absent
  `->writepages` means per-folio `writepage` under a plug
  (page-writeback.c:2651-2670). Interfaces degrade, they don't require.
- **The generic code owns the hard parts** (locking, refcounts, retry
  ladders — e.g. the RCU→ref fallback machinery in namei), so filesystem
  code contains policy, not concurrency machinery. The price: the generic
  contracts are subtle (`write_begin` locking rules, `release_folio`
  contexts) and must be learned as API law.

## 4. Sequence diagrams

All diagrams reflect v6.12 behavior with the function names verified in the
cited files. "ext2" stands in for any block filesystem; generic layers are
named as in the source.

### 4.1 Filesystem registration and initialization

```mermaid
sequenceDiagram
    autonumber
    participant K as kernel init
    participant FS as fs/filesystems.c
    participant REG as registry list
    K->>FS: register_filesystem(&ext2_fs_type)
    FS->>REG: validate name unique (fs/filesystems.c:73)
    FS->>REG: link under file_systems_lock
    Note over REG: fs_type.fs_supers starts empty
    Note over FS: module owners pin via try_module_get on every use
```

### 4.2 Block device discovery (driver probe → partitions)

```mermaid
sequenceDiagram
    autonumber
    participant DRV as driver (virtio-blk)
    participant GEN as block/genhd.c
    participant BD as block/bdev.c
    participant PART as partitions/core.c
    Note over DRV: virtio bus probe → virtblk_probe (virtio_blk.c:1437)
    DRV->>DRV: init_vq + tag set (ops, queue_depth, nr_hw_queues)
    DRV->>GEN: blk_mq_alloc_disk(set, limits) → gendisk
    DRV->>GEN: device_add_disk(disk) (genhd.c:394-556)
    GEN->>GEN: elevator_init_mq, devt alloc, device_add
    GEN->>GEN: blk_register_queue, bdi_register
    GEN->>BD: bdev_add(disk->part0, devt) — inode into bdev fs hash
    GEN->>PART: disk_scan_partitions(disk) (BLK_OPEN_READ)
    PART->>BD: bdev_file_open_by_dev → blkdev_get_whole
    BD->>PART: bdev_disk_changed(disk) (bdev.c:707)
    PART->>PART: check_partition: efi (GPT) before msdos (core.c:15-86)
    loop each partition found
        PART->>BD: add_partition → bdev_alloc(disk, partno) + bdev_set_nr_sectors
        BD->>GEN: xa_insert(disk->part_tbl, partno, bdev)
    end
    PART-->>BD: last close → blkdev_flush_mapping (sync + kill_bdev)
```

### 4.3 Mounting (legacy `mount(2)` path, as ext2 uses it)

```mermaid
sequenceDiagram
    autonumber
    participant U as userspace
    participant NS as fs/namespace.c
    participant FC as fs/fs_context.c
    participant SUP as fs/super.c
    participant FS as ext2
    participant BD as block/bdev.c
    U->>NS: mount(dev, dir, "ext2", data)
    NS->>NS: do_mount → path_mount → do_new_mount (namespace.c:3460)
    NS->>FC: fs_context_for_mount + legacy parse (oldapi=true)
    FC->>FC: vfs_parse_fs_param per key (common → LSM → fs)
    NS->>SUP: vfs_get_tree(fc) (super.c:1803)
    SUP->>FS: fc→ops or legacy → ext2_mount → get_tree_bdev equivalent
    SUP->>BD: bdev_file_open_by_dev(dev, holder=sb, fs_holder_ops)
    BD-->>SUP: file on the block device (s_bdev_file)
    SUP->>SUP: sget_fc: scan fs_supers for reuse, else alloc_super
    SUP->>FS: fill_super(sb, fc) = ext2_fill_super (ext2/super.c:804)
    FS->>BD: sb_bread superblock, check 0xEF53, parse features
    FS->>BD: read group descriptors into sbi->s_group_desc[]
    FS->>FS: ext2_iget(sb, EXT2_ROOT_INO=2)
    FS-->>SUP: d_make_root(root) → fc->root
    SUP->>SUP: super_wake(SB_BORN)
    NS->>NS: vfs_create_mount (s_active++, mnt_root=dget)
    NS->>NS: lock_mount → get_mountpoint(dentry): DCACHE_MOUNTED set
    NS->>NS: do_add_mount → graft_tree (parent/child links, hash (parent,mountpoint))
    NS-->>U: 0
```

Superblock *reuse* is the branch to note: a second mount of the same device
finds the existing sb in `fs_type->fs_supers` (test = `s_dev` match),
bumps `s_active`, and creates only a new `mount` (fs/super.c:753, 1604-1648).

### 4.4 Unmounting

```mermaid
sequenceDiagram
    autonumber
    participant U as userspace
    participant NS as fs/namespace.c
    participant DC as fs/dcache.c
    participant IN as fs/inode.c
    participant FS as ext2
    U->>NS: umount2(dir, 0)
    NS->>NS: ksys_umount → path_umount (LOOKUP_MOUNTPOINT)
    NS->>NS: do_umount: namespace_lock + lock_mount_hash
    NS->>NS: umount_tree: unlink from rbtree/parent, mnt_ns=NULL
    NS->>NS: propagate_umount (peer groups)
    Note over NS: deferred: mntput past synchronize_rcu_expedited
    NS->>NS: cleanup_mnt → deactivate_locked_super on last ref
    NS->>DC: shrink_dcache_for_umount (s_root=NULL first)
    NS->>IN: evict_inodes — every inode with i_count==0
    IN->>FS: evict → ext2_evict_inode (free blocks/inode if nlink==0)
    NS->>FS: ext2_put_super: s_state=VALID, sync super, brelse all metadata
    NS->>DC: generic_shutdown_super completes
```

### 4.5 Path lookup — dentry-cache hit (fast path)

```mermaid
sequenceDiagram
    autonumber
    participant W as walker (nameidata)
    participant DH as dentry hashtable
    participant MO as mount hash
    Note over W: RCU mode: no locks, no refcounts (namei.c:758-767)
    W->>W: link_path_walk: hash_name(component)
    W->>DH: __d_lookup_rcu(parent, name, &seq)
    DH-->>W: dentry + d_seq snapshot
    W->>W: validate parent d_seq unchanged
    alt d_revalidate present
        W->>W: d_op->d_revalidate (must not sleep, -ECHILD → unlazy)
    end
    W->>MO: __follow_mount_rcu if DCACHE_MOUNTED
    MO-->>W: switch (mnt,dentry) to child mnt_root, retry m_seq
    W->>W: step_into: commit nd->path/seq, next component
    Note over W: zero refcounts taken, on any seq mismatch: try_to_unlazy or restart
```

### 4.6 Path lookup — cache miss

```mermaid
sequenceDiagram
    autonumber
    participant W as walker
    participant DC as fs/dcache.c
    participant IN as dir inode
    participant FS as ext2 lookup
    W->>DC: lookup_fast: __d_lookup_rcu → miss
    W->>W: try_to_unlazy (legitimize refs) → ref-walk mode
    W->>IN: inode_lock_shared(dir)
    W->>DC: __lookup_slow → d_alloc_parallel(parent, name)
    alt another thread already looking up this name
        DC-->>W: d_wait_lookup (park on winner's waitqueue)
    else we are first
        DC-->>W: in-lookup dentry (DCACHE_PAR_LOOKUP)
    end
    W->>FS: dir->i_op->lookup(dir, dentry, flags)
    FS->>FS: ext2_find_entry (dir.c:342) → ext2_get_folio reads dir page from page cache
    FS->>IN: ext2_iget(sb, ino) → iget_locked
    FS->>DC: d_splice_alias(inode, dentry) — positive instant
    W->>DC: d_lookup_done — unhash from in-lookup, wake waiters
    W->>IN: inode_unlock_shared(dir)
```

### 4.7 Path lookup — negative dentry

```mermaid
sequenceDiagram
    autonumber
    participant W as walker
    participant DH as dentry hashtable
    participant FS as ext2 lookup
    Note over DH: cached miss: d_inode == NULL, still hashed, on LRU
    W->>DH: __d_lookup_rcu hit
    DH-->>W: negative dentry (d_seq valid)
    alt plain stat/enoent-expected
        W-->>W: -ENOENT, no fs call at all
    else O_CREAT open
        W->>W: unlazy, inode_lock(dir) exclusive
        W->>DC: lookup_open → d_lookup again, still negative
        W->>FS: (atomic_open or) i_op->create path — see 4.8
        FS->>DC: d_instantiate(dentry, new_inode) — negative flips positive
    end
```

### 4.8 File creation (`open(O_CREAT)`)

```mermaid
sequenceDiagram
    autonumber
    participant SY as sys_openat2
    participant PA as path_openat
    participant LO as lookup_open
    participant FS as ext2
    participant FT as fs/file_table.c
    SY->>PA: do_filp_open → path_openat (LOOKUP_CREATE)
    PA->>FT: alloc_empty_file (f_count=1)
    PA->>PA: walk parents, mnt_want_write
    PA->>PA: inode_lock(dir) exclusive (open_last_lookups)
    PA->>LO: lookup_open
    LO->>LO: d_lookup → miss → d_alloc_parallel
    LO->>LO: may_o_create: dir MAY_WRITE|MAY_EXEC + security hooks
    alt fs has atomic_open
        LO->>FS: i_op->atomic_open(dir, dentry, file, flags, mode)
    else
        LO->>FS: i_op->lookup (returns negative)
        LO->>FS: i_op->create(dir, dentry, mode, excl)
        FS->>FS: ext2_new_inode (ialloc.c:419): Orlov group pick, set bitmap bit
        FS->>FS: ext2_add_link (dir.c:476): scan for rec_len slack or grow dir
        FS->>LO: d_instantiate_new(dentry, inode), FMODE_CREATED set
    end
    PA->>PA: do_open: may_open, then vfs_open
    PA->>FT: do_dentry_open: f_op = i_fop, f_op->open, f_mapping set
    PA->>SY: fd_install(fd, f) — ref consumed by the slot
```

### 4.9 File open (existing) and close

```mermaid
sequenceDiagram
    autonumber
    participant SY as syscall layer
    participant PA as path_openat
    participant DOPEN as do_dentry_open
    participant FD as fdtable
    SY->>PA: open("/bin/login", O_RDONLY)
    PA->>PA: filename_lookup: walk (4.5/4.6)
    PA->>DOPEN: vfs_open(&nd->path, f)
    DOPEN->>DOPEN: path_get(f_path), f_inode, f_mapping
    DOPEN->>DOPEN: f_op = fops_get(inode->i_fop)
    DOPEN->>DOPEN: f_op->open(inode, f), FMODE_CAN_READ/WRITE
    DOPEN->>DOPEN: f_wb_err = errseq_sample(mapping->wb_err)
    SY->>FD: fd_install
    Note over SY: ---- close ----
    SY->>FD: close_fd: slot=NULL under file_lock
    SY->>SY: filp_close → f_op->flush
    SY->>SY: fput (last ref)
    Note over SY: deferred: task_work ____fput runs at return-to-user
    SY->>SY: __fput: f_op->release, dput(f_path.dentry), mntput
```

Note the asymmetry: open runs in the opener's context synchronously, but
the *last* put of a file runs as `task_work` precisely because it may
cascade into `evict_inode` and writeback (fs/file_table.c:405-503).

### 4.10 Buffered read — page-cache hit

```mermaid
sequenceDiagram
    autonumber
    participant SY as sys_read
    participant VR as vfs_read (fs/read_write.c)
    participant FM as filemap_read (mm/filemap.c)
    participant XA as mapping->i_pages (XArray)
    SY->>VR: fdget_pos (f_pos_lock if shared)
    VR->>VR: rw_verify_area, f_op->read_iter
    VR->>FM: filemap_read(iocb, iter)
    loop per folio batch
        FM->>XA: filemap_get_read_batch (RCU xas walk, contiguous folios)
        XA-->>FM: uptodate folios
        FM->>FM: copy_folio_to_iter → user buffer (usercopy)
        FM->>FM: folio_mark_accessed (LRU/workingset)
    end
    FM-->>VR: bytes read, f_pos updated under f_pos_lock
```

### 4.11 Buffered read — page-cache miss (single folio and readahead)

```mermaid
sequenceDiagram
    autonumber
    participant FM as filemap_read/filemap_get_pages
    participant RA as mm/readahead.c
    participant FS as a_ops (ext2)
    participant PC as page cache (XArray)
    participant BL as block layer
    FM->>PC: batch lookup → miss
    FM->>RA: page_cache_sync_readahead(mapping, ra, filp, index)
    RA->>RA: ondemand heuristics: window ×2/×4, clamp ra_pages
    RA->>PC: page_cache_ra_unbounded: alloc + __filemap_add_folio all first
    Note over PC: folios locked, PG_readahead marker on last
    alt a_ops->readahead (batch)
        RA->>FS: mpage_readahead → bios per extent via ext2_get_block
    else a_ops->read_folio (single)
        RA->>FS: ext2_read_folio → block_read_full_folio (buffer.c:2365)
        FS->>FS: per fs-block: get_block (indirect walk), holes zero-filled
        FS->>BL: submit_bh / bio per page
    end
    BL-->>FS: bio_endio (IRQ/softirq)
    FS->>PC: folio_end_read(folio, uptodate) — unlock, wake waiters
    FM->>PC: copy_folio_to_iter, next hit at marker → async readahead
```

### 4.12 Buffered write

```mermaid
sequenceDiagram
    autonumber
    participant SY as sys_write
    participant GW as generic_file_write_iter
    participant GP as generic_perform_write
    participant FS as ext2 aops
    participant PC as page cache
    participant DP as dirty accounting
    SY->>GW: fdget_pos, sb_start_write (freeze)
    GW->>GW: inode_lock (i_rwsem exclusive)
    GW->>GP: generic_write_checks then loop per chunk
    GP->>DP: balance_dirty_pages_ratelimited
    GP->>FS: a_ops->write_begin(pos, len)
    FS->>PC: __filemap_get_folio(FGP_WRITEBEGIN) — locked, created if absent
    FS->>FS: __block_write_begin_int: create buffer_heads, get_block(create=1)
    Note over FS: partial blocks: read (bh_read) or zero, indirects allocated
    GP->>GP: copy_folio_from_iter_atomic (usercopy into folio)
    GP->>FS: a_ops->write_end → block_write_end
    FS->>FS: __block_commit_write: set_buffer_uptodate + mark_buffer_dirty
    FS->>PC: dirty_folio → __folio_mark_dirty: XArray DIRTY tag under xa_lock
    FS->>FS: generic_write_end: i_size update under folio lock
    GP-->>GW: loop until iov_iter empty
    GW-->>SY: return count (data is in cache, dirty — NOT on disk)
```

### 4.13 Dirty-page writeback (asynchronous)

```mermaid
sequenceDiagram
    autonumber
    participant TRG as trigger (timer 5s / dirty thresholds / fsync / reclaim)
    participant WB as flusher (bdi_wq worker)
    participant WI as writeback_iter (page-writeback.c)
    participant FS as ext2 writepages
    participant PC as page cache
    participant BL as block layer
    TRG-->>WB: wb_workfn queued
    WB->>WI: do_writepages(mapping, wbc)
    alt WB_SYNC_ALL or tagged
        WI->>PC: tag_pages_for_writeback: set TOWRITE tag (close re-dirty race)
    end
    loop per folio batch
        WI->>PC: filemap_get_folios_tag (DIRTY or TOWRITE)
        WI->>PC: folio_prepare_writeback: folio_clear_dirty_for_io
        Note over PC: folio_mkclean write-protects PTEs, dirty PTEs re-dirty
        WI->>PC: folio_start_writeback: PG_writeback + WRITEBACK tag
        WI->>FS: a_ops->writepages → mpage_writepages(mapping, wbc, get_block)
        FS->>BL: bios per dirty folio (REQ_SYNC etc.)
        BL-->>FS: completion
        FS->>PC: folio_end_writeback: clear PG_writeback, wake fsync waiters
    end
    Note over WI,PC: on error: mapping_set_error → wb_err (errseq) — see 4.17
```

### 4.14 fsync

```mermaid
sequenceDiagram
    autonumber
    participant SY as sys_fsync
    participant VF as vfs_fsync_range (fs/sync.c:180)
    participant FM as mm/filemap.c
    participant FS as ext2/ext4 fsync
    participant BU as fs/buffer.c
    participant BL as block layer
    SY->>VF: f_op->fsync
    VF->>FM: file_write_and_wait_range(start,end)
    FM->>FM: __filemap_fdatawrite_range(WB_SYNC_ALL): writeback all dirty in range
    FM->>FM: __filemap_fdatawait_range: wait PG_writeback clear
    alt ext2 (buffer fs)
        FS->>BU: generic_buffers_fsync → sync_mapping_buffers
        BU->>BU: fsync_buffers_list: write dirty assoc buffers REQ_SYNC
        BU->>BL: sync_dirty_buffer per bh, then wait_on_buffer
    else ext4 (journal)
        FS->>FS: ext4_sync_file: jbd2 commit for inode's tid<br/>(commit block written PREFLUSH+FUA)
    end
    FM-->>VF: file_check_and_advance_wb_err — report each error once per fd
```

### 4.15 Memory-mapped read fault

```mermaid
sequenceDiagram
    autonumber
    participant FA as do_read_fault (mm/memory.c)
    participant VM as vm_ops (generic_file_vm_ops)
    participant FM as filemap_fault
    participant PC as page cache
    participant RA as readahead
    FA->>VM: fault(vmf) = filemap_fault
    FA->>FA: do_fault_around: map_pages over fault_around_pages
    Note over FA: PTEs batch-installed for already-cached folios
    FM->>PC: __filemap_get_folio(FGP_CREAT|FGP_FOR_MMAP)
    Note over FM: under mapping->invalidate_lock shared (excludes truncate)
    alt folio present and uptodate
        FM-->>FA: VM_FAULT_LOCKED — map PTE, unlock folio
    else miss
        FM->>RA: do_sync_mmap_readahead (read-around window)
        RA->>PC: alloc folio + read_folio
        FM-->>FA: VM_FAULT_LOCKED or VM_FAULT_RETRY (locks dropped)
    else read error
        FM-->>FA: VM_FAULT_SIGBUS (!uptodate after one sync retry)
    end
```

MAP_SHARED write faults add `page_mkwrite` (`filemap_page_mkwrite`):
lock folio, `folio_mark_dirty`, then `folio_wait_stable` — dirtying
*before* waiting, so writeback always sees the newest contents
(mm/filemap.c:3703-3727).

### 4.16 Directory creation, and directory traversal (getdents)

```mermaid
sequenceDiagram
    autonumber
    participant SY as sys_mkdir
    participant VFS as vfs_mkdir (namei.c:4236)
    participant FS as ext2
    SY->>VFS: filename_create: parent walk + exclusive i_rwsem
    VFS->>VFS: may_create (EEXIST check, MAY_WRITE|MAY_EXEC)
    VFS->>FS: i_op->mkdir(dir, dentry, mode)
    FS->>FS: ext2_new_inode (bitmap claim, Orlov)
    FS->>FS: ext2_make_empty: "." and ".." entries
    FS->>FS: ext2_add_link in parent (dir.c:476)
    FS->>VFS: d_instantiate_new
    Note over SY: ---- getdents64 ----
    SY->>SY: fdget_pos (f_pos_lock mandatory for iterate_shared)
    SY->>VFS: iterate_dir: down_read(i_rwsem) — shared, concurrent readers
    SY->>FS: f_op->iterate_shared = ext2_readdir
    FS->>FS: emit_dots, loop ext2_get_folio(dir, n) from page cache
    FS->>SY: dir_emit (filldir64 copies to user)
    SY->>SY: f_pos persisted, up_read
```

### 4.17 Unlink

```mermaid
sequenceDiagram
    autonumber
    participant SY as do_unlinkat
    participant VFS as vfs_unlink (namei.c:4446)
    participant DC as dcache
    participant FS as ext2
    participant IN as inode lifecycle
    SY->>SY: filename_parentat, inode_lock_nested(dir, I_MUTEX_PARENT)
    SY->>SY: lookup_one_qstr_excl, ihold(inode) — truncate outside dir lock
    SY->>VFS: may_delete: dir W+X, sticky bit, immutable
    VFS->>VFS: inode_lock(victim)
    VFS->>FS: i_op->unlink(dir, dentry)
    FS->>FS: ext2_find_entry + ext2_delete_entry (merge rec_len, inode=0)
    FS->>IN: inode_dec_link_count — nlink 0 recorded
    VFS->>DC: d_delete_notify → d_delete
    alt dentry refcount was 1 (only caller)
    DC->>DC: becomes NEGATIVE dentry (cached)
    else still referenced (open file)
    DC->>DC: just unhash
    end
    SY->>IN: iput(inode) — possibly outside dir lock now
    alt last reference and nlink==0
    IN->>IN: evict → ext2_evict_inode: dtime, truncate blocks, free inode+blocks
    end
```

### 4.18 Rename (same directory)

```mermaid
sequenceDiagram
    autonumber
    participant SY as do_renameat2
    participant VFS as vfs_rename (namei.c:4892)
    participant DC as dcache
    participant FS as ext2
    SY->>SY: both parents via filename_parentat
    SY->>SY: lock_rename → lock_two_directories (tree order, or s_vfs_rename_mutex cross-dir)
    SY->>SY: lookup both children (exclusive)
    SY->>VFS: may_delete/may_create, build renamedata
    VFS->>FS: i_op->rename(old_dir, old_dentry, new_dir, new_dentry, flags)
    FS->>FS: ext2_rename: victim unlink if overwrite, add new entry, delete old
    FS->>FS: if moving a directory: rewrite its ".." entry
    VFS->>DC: d_move(old, new) — swap name/parent under rename_lock write
    Note over DC: both d_seq counts written, RCU walkers retry
    SY->>SY: unlock in reverse order
```

### 4.19 Hard link and symlink resolution

```mermaid
sequenceDiagram
    autonumber
    participant SY as linkat/symlinkat
    participant VFS as vfs_link / vfs_symlink
    participant FS as ext2
    SY->>VFS: linkat: lookup target (no follow), create-path for new name
    VFS->>FS: inode_lock(target), dir->i_op->link(old, dir, new)
    FS->>FS: ext2_link: inc_links, ext2_add_link, d_instantiate (2nd alias)
    Note over FS: one inode, now two dentries (i_dentry list)
    SY->>VFS: symlinkat: i_op->symlink writes body
    FS->>FS: ext2_symlink: ≤60 bytes → i_link = i_block[] (fast), else page_symlink
    Note over SY: ---- resolution during a walk ----
    SY->>SY: pick_link: get_link, body[0]=='/' → nd_jump_root
    SY->>SY: push (path, deferred release) on nd->stack, MAXSYMLINKS=40
```

### 4.20 Inode allocation and eviction lifecycle

```mermaid
sequenceDiagram
    autonumber
    participant FS as filesystem
    participant IC as fs/inode.c
    participant SL as slab/LRU
    FS->>IC: iget_locked(sb, ino) (or new_inode)
    IC->>SL: alloc_inode → sb->alloc_inode or slab
    IC->>IC: hash insert with I_NEW (acts as fill-in mutex)
    FS->>IC: fill from disk, unlock_new_inode
    Note over IC: used: refcounted (i_count), unused: on s_inode_lru
    FS->>IC: iput ... last put → iput_final
    alt drop_inode says keep (nlink>0)
    IC->>SL: __inode_add_lru — cache it
    else delete (nlink==0 or unhash)
    IC->>IC: I_FREEING, evict()
    IC->>FS: evict_inode: truncate pages, free resources, clear inode
    IC->>IC: remove hash, destroy_inode
    IC->>SL: call_rcu(i_rcu) → free_inode after grace period
    end
```

### 4.21 Dentry allocation and reclamation

```mermaid
sequenceDiagram
    autonumber
    participant W as walker
    participant DC as fs/dcache.c
    participant SH as shrinker (memory pressure)
    W->>DC: d_alloc_parallel(parent, name)
    DC->>DC: __d_alloc: name inline or external, d_parent ref
    DC->>DC: hashed later by d_add/d_splice_alias
    Note over DC: dput: fast path lockref_put_return (cmpxchg)
    alt not last ref
    DC-->>W: done
    else last ref, hashed+cacheable
    DC->>DC: d_lru_add (or DCACHE_REFERENCED set)
    else unhashed / d_delete said kill
    DC->>DC: __dentry_kill: unhash, d_iput (inode ref dropped), d_release
    DC->>DC: call_rcu(d_free) — parent's ref dropped too (may cascade)
    end
    SH->>DC: prune_dcache_sb: LRU scan, REFERENCED rotated once
    SH-->>DC: kills unreferenced leaves, keeps in-use subtrees
```

### 4.22 BIO submission

```mermaid
sequenceDiagram
    autonumber
    participant SB as submitter (fs / page cache)
    participant BI as block/blk-core.c
    participant MQ as block/blk-mq.c
    SB->>SB: bio_alloc_bioset (mempool / per-cpu cache)
    SB->>SB: bio_add_page per segment (merge contiguous)
    SB->>BI: submit_bio(bio) → submit_bio_noacct (blk-core.c:751)
    BI->>BI: checks: RO, EOD, partition remap (bi_sector += bd_start_sect)
    BI->>BI: flush flags: strip PREFLUSH/FUA if no write cache
    BI->>BI: current->bio_list installed (recursion → iteration)
    BI->>MQ: __submit_bio → blk_mq_submit_bio (blk-mq.c:2940)
    MQ->>MQ: try merge: plug list, then scheduler hash
    alt merged
    MQ-->>BI: done (bio folded into an existing request)
    else new request
    MQ->>MQ: __blk_mq_alloc_requests (ctx = current CPU, tag from sbitmap)
    MQ->>MQ: blk_mq_bio_to_request
    alt op_is_flush
    MQ->>MQ: blk_insert_flush — flush state machine (blk-flush.c:382)
    else plugged (current->plug active)
    MQ->>MQ: blk_add_rq_to_plug (batch, merge more later)
    else direct
    MQ->>MQ: blk_mq_try_issue_directly → queue_rq
    end
    end
```

### 4.23 Request dispatch to device

```mermaid
sequenceDiagram
    autonumber
    participant PL as blk_finish_plug / run
    participant MQ as blk-mq dispatch
    participant SC as scheduler (elevator)
    participant DR as driver queue_rq (virtio-blk)
    PL->>MQ: blk_mq_run_hw_queue(hctx)
    MQ->>SC: blk_mq_sched_dispatch_requests
    SC-->>MQ: requests in dispatch order (hctx->dispatch first)
    loop per request
    MQ->>MQ: blk_mq_get_driver_tag (tag wait if needed)
    MQ->>DR: mq_ops->queue_rq(hctx, {rq, last})
    alt BLK_STS_OK
    DR->>DR: virtblk_queue_rq: build outhdr+sgl, virtqueue_add_sgs
    DR->>DR: kick doorbell (batched unless bd->last)
    else BLK_STS_DEV_RESOURCE
    MQ->>MQ: park on hctx->dispatch, rerun on next completion
    end
    end
```

### 4.24 Device I/O completion

```mermaid
sequenceDiagram
    autonumber
    participant HW as device IRQ
    participant DR as driver callback
    participant MQ as blk-mq
    participant BI as bio endio chain
    participant FS as filesystem / page cache
    HW->>DR: virtblk_done: drain virtqueue_get_buf
    DR->>MQ: blk_mq_complete_request(rq)
    MQ->>MQ: state=MQ_RQ_COMPLETE
    alt completer CPU == submitter CPU or polled
    MQ->>MQ: inline mq_ops->complete
    else remote CPU
    MQ->>MQ: IPI + per-CPU llist → BLOCK_SOFTIRQ
    MQ->>MQ: blk_complete_reqs (softirq) → complete
    end
    MQ->>MQ: blk_mq_end_request → blk_update_request
    loop each bio in request
    MQ->>BI: bio_endio(bio) — bi_status visible
    BI->>FS: bh->b_end_io = end_buffer_async_read/write
    FS->>FS: last buffer → folio_end_read / folio_end_writeback
    FS-->>FS: waiters woken (folio_wait_bit, wait_on_buffer)
    end
    MQ->>MQ: blk_mq_free_request: tag put, blk_queue_exit
```

### 4.25 Error handling and failure recovery (write path)

```mermaid
sequenceDiagram
    autonumber
    participant BL as block layer
    participant FS as filesystem aops
    participant PC as page cache
    participant E as errseq machinery
    participant SY as sys_fsync / sys_write
    BL-->>FS: bio completion with bi_status != OK
    FS->>PC: folio not marked uptodate (read) / stays dirty (write)
    FS->>E: mapping_set_error(mapping, errno)
    E->>E: __filemap_set_wb_err: mapping->wb_err errseq seen+advance
    E->>E: AS_EIO/AS_ENOSPC legacy bits
    Note over SY: write() already returned success — data was only cached
    SY->>E: later fsync: file_check_and_advance_wb_err
    E-->>SY: -EIO (once per fd, then next fd's turn)
    alt ext2-style: fs or device error at mount level
    FS->>FS: ext2_error: s_state=ERROR_FS, sync super,<br/>errors=panic|remount-ro|continue
    end
    Note over PC: PG_error + !uptodate reads later: SIGBUS/EIO short read
```

## 5. Complete function call chains

Notation: `fun()  ← file:line` for direct calls; `→ *op*` for an indirect
call through an operations table; `⟨async⟩` marks a boundary where control
returns and completion arrives later; locks are annotated where acquired.

### 5.1 `open("/a/b/c", O_RDONLY)` — success path

```
sys_openat                            fs/open.c:1399
 build_open_flags                     fs/open.c:1215     O_* → open_flags
 getname / getname_flags              copy path from user
 get_unused_fd_flags → alloc_fd       fs/file.c:485      files->file_lock held
 do_filp_open                         fs/namei.c:3952
  path_openat                         fs/namei.c:3913    LOOKUP_RCU first
   alloc_empty_file                   fs/file_table.c:191  f_count=1
   path_init                          fs/namei.c:2439    start point + m_seq/r_seq
   link_path_walk                     fs/namei.c:2343
    may_lookup → inode_permission     fs/namei.c:1754    MAY_EXEC per dir (RCU: MAY_NOT_BLOCK)
    hash_name                         fs/namei.c:2217    word-at-a-time hash
    walk_component                    fs/namei.c:2036
     lookup_fast                      fs/namei.c:1656    __d_lookup_rcu + d_seq + d_revalidate
     lookup_slow                      fs/namei.c:1742    inode_lock_shared → __lookup_slow
      d_alloc_parallel                fs/dcache.c:2471   concurrent-miss dedup
      → i_op->lookup                  ext2_lookup        fs/ext2/namei.c:56
       ext2_find_entry                fs/ext2/dir.c:342  page-cached dir scan
       ext2_iget → iget_locked        fs/inode.c:1401    I_NEW fill or cache hit
      d_splice_alias                  fs/dcache.c:3139   positive instant
     handle_mounts                    fs/namei.c:1552    mount crossings (RCU: m_seq retry)
     step_into / pick_link            symlink handling, nd->stack[40]
   open_last_lookups                  fs/namei.c:3647    inode_lock_shared (no create)
   do_open                            fs/namei.c:3730
    complete_walk                     fs/namei.c:883     try_to_unlazy if still RCU
    may_open                          fs/namei.c:3328    type + MAY_OPEN|acc_mode
    vfs_open                          fs/open.c:1083
     do_dentry_open                   fs/open.c:907      path_get; f_op=fops_get(i_fop)
      → f_op->open                    (per-description hook)
      f_wb_err = errseq_sample(...)   errseq cursor for async errors
  fd_install                          fs/file.c:588      RCU-publish into fdt->fd[fd]
```

Error propagation: every layer returns `ERR_PTR(-errno)`; `path_openat`
retries the whole walk on `-ECHILD` (drop RCU) and on `-ESTALE`
(LOOKUP_REVAL) (fs/namei.c:3943-3948).

### 5.2 `read(fd, buf, n)` — buffered

```
sys_read → ksys_read                  fs/read_write.c:701
 fdget_pos                            fs/file.c:1153     f_pos_lock if shared
 vfs_read                             fs/read_write.c:549
  rw_verify_area                      fs/read_write.c:448 count/pos + security
  → f_op->read_iter (new_sync_read)   fs/read_write.c:478  sync kiocb + iov_iter
   generic_file_read_iter             mm/filemap.c:2792  DIO split happens here
    filemap_read                      mm/filemap.c:2610
     filemap_get_pages                mm/filemap.c:2523
      filemap_get_read_batch          mm/filemap.c:2321  RCU xas batch, stop at !uptodate
      page_cache_sync_readahead       mm/readahead.c:538 on miss
       page_cache_ra_unbounded        mm/readahead.c:205  alloc all folios first
       → a_ops->readahead             mpage_readahead   fs/mpage.c:362
        per block: get_block()        ext2_get_block     fs/ext2/inode.c:783
        submit bios                   ⟨async⟩
      filemap_create_folio            mm/filemap.c:2463  single-folio path
       filemap_add_folio → __filemap_add_folio  mm/filemap.c:851  locked insert
       → a_ops->read_folio            block_read_full_folio  fs/buffer.c:2365
        submit_bh per buffer          fs/buffer.c:2775  ⟨async⟩
      filemap_update_page             mm/filemap.c:2407  wait PG_locked, re-read if needed
     copy_folio_to_iter               usercopy; fault-in handled by iov_iter
     folio_mark_accessed              workingset/LRU touch
```

The synchronous/asynchronous boundary: everything above
`submit_bh`/`mpage_submit_bio` runs in the reader's context; folio I/O
completes in softirq/IRQ context and calls `folio_end_read`, which wakes
the waiting `filemap_update_page`.

### 5.3 `write(fd, buf, n)` — buffered

```
sys_write → ksys_write                fs/read_write.c:656
 fdget_pos
 vfs_write                            fs/read_write.c:663
  file_start_write                    sb_writers (freeze protection)
  → f_op->write_iter
   generic_file_write_iter            mm/filemap.c:4172
    inode_lock                        i_rwsem EXCLUSIVE
    generic_write_checks              size/limits/APPEND
    __generic_file_write_iter
     file_update_time / file_remove_privs
     generic_perform_write            mm/filemap.c:4015
      balance_dirty_pages_ratelimited mm/page-writeback.c:2144   throttle here
      → a_ops->write_begin            block_write_begin fs/buffer.c:2219
       __filemap_get_folio(FGP_WRITEBEGIN)   locked folio (created if new)
       __block_write_begin_int        fs/buffer.c:2086
        create_empty_buffers          attach bh ring to folio->private
        get_block(inode, iblock, bh, create=1)   ext2_get_block: allocate + indirects
        bh_read_nowait + wait_on_buffer          pre-read partial blocks
      copy_folio_from_iter_atomic     usercopy into the folio
      → a_ops->write_end              block_write_end → __block_commit_write
        mark_buffer_dirty per bh → dirty_folio → __folio_mark_dirty
        XArray DIRTY tag under xa_lock_irqsave
      (short copy → halve chunk and retry)
    inode_unlock
```

### 5.4 `fsync(fd)`

```
sys_fsync → do_fsync                  fs/sync.c:206
 vfs_fsync_range                      fs/sync.c:180
  → f_op->fsync
   ext2: generic_buffers_fsync        fs/buffer.c:637
    file_write_and_wait_range         mm/filemap.c:779
     __filemap_fdatawrite_range(WB_SYNC_ALL) → do_writepages → writepages
     __filemap_fdatawait_range        wait PG_writeback for the range
    sync_mapping_buffers → fsync_buffers_list   fs/buffer.c:774
     write_dirty_buffer(bh, REQ_SYNC) → sync_dirty_buffer (submit + wait_on_buffer)
    file_check_and_advance_wb_err     mm/filemap.c:735   report once per fd
```

### 5.5 `unlink("/a/b")`

```
sys_unlinkat → do_unlinkat            fs/namei.c:4497
 filename_parentat                    resolve parent + last component name
 mnt_want_write                       fs write-count
 inode_lock_nested(dir, I_MUTEX_PARENT)
 lookup_one_qstr_excl                 dcache, then → i_op->lookup under lock
 ihold(inode)                         keep victim alive past dir unlock
 vfs_unlink                           fs/namei.c:4446
  may_delete                          fs/namei.c:3056   W+X, sticky, immutable
  inode_lock(victim)
  → i_op->unlink                      ext2_unlink  fs/ext2/namei.c:272
   ext2_find_entry + ext2_delete_entry  merge rec_len, de->inode = 0
   inode_dec_link_count               nlink-- on disk
  d_delete_notify                     fsnotify + d_delete (negative or unhash)
  (unlock victim; unlock dir)
 iput(inode)                          possibly ⟂ dir lock
  iput_final → evict → → s_op->evict_inode   ext2_evict_inode fs/ext2/inode.c:72
   i_dtime set; ext2_truncate_blocks(0) — free direct+indirect chains
   ext2_free_blocks / ext2_free_inode (bitmaps, group descs)
```

### 5.6 `rename(old, new)` — cross-directory case

```
sys_renameat2 → do_renameat2          fs/namei.c:5052
 filename_parentat ×2 (both parents)
 mnt_want_write
 lock_rename(new,old)                 same dir: single lock; else
                                      s_vfs_rename_mutex → lock_two_directories
                                      (tree order; trap = common ancestor)
 lookup_one_qstr_excl ×2              source must exist; target may not
 vfs_rename                           fs/namei.c:4892
  may_delete / may_create
  dget(new); lock children per classes (I_MUTEX_CHILD etc.)
  → i_op->rename                      ext2_rename fs/ext2/namei.c:317
   victim: ext2_delete_entry + dec links (if overwrite)
   ext2_add_link in new dir; ext2_delete_entry in old
   moving a dir: rewrite its ".." entry
  if victim died: shrink_dcache_parent + S_DEAD + detach_mounts
  d_move(old, new)                    fs/dcache.c:2779  rename_lock write seqcount
 (unlock in reverse)
```

### 5.7 Deferred writeback (the async half of 5.3)

```
trigger: dirty thresholds exceeded | 5 s timer (dirty_writeback_interval)
         | fsync (WB_SYNC_ALL)       | reclaim (wbc->for_reclaim)
wb_workfn on bdi_wq (per backing device)
 writeback_sb_inodes → __writeback_single_inode
  do_writepages                       mm/page-writeback.c:2672
   → a_ops->writepages                ext2_writepages = mpage_writepages
    writeback_iter                    mm/page-writeback.c:2532
     tag_pages_for_writeback          TOWRITE tag if WB_SYNC_ALL (livelock guard)
     filemap_get_folios_tag           batch of DIRTY/TOWRITE folios
     folio_prepare_writeback
      folio_clear_dirty_for_io        mm/page-writeback.c:2987
       folio_mkclean                  write-protect PTEs (rmap); re-dirty if needed
      folio_start_writeback           PG_writeback + WRITEBACK tag
    per folio: get_block → bio → submit_bio   ⟨async⟩
     completion: folio_end_writeback  wakes fdatawait / fsync waiters
     on error: mapping_set_error → wb_err errseq  (reported at next fsync)
```

### 5.8 Direct I/O (ext2 via iomap, 6.12)

```
→ f_op->write_iter with IOCB_DIRECT
 ext2_dio_write_iter                  fs/ext2/file.c:212
  i_rwsem EXCLUSIVE (ext2 policy; ext4 may differ)
  iomap_dio_rw → __iomap_dio_rw       fs/iomap/direct-io.c:559
   kiocb_invalidate_pages             mm/filemap.c:2760
    filemap_write_and_wait_range      flush conflicting dirty pages first
    invalidate_inode_pages2_range     drop clean cached copies
   iomap_iter loop:
    → iomap_ops->iomap_begin          ext2_iomap_begin  fs/ext2/inode.c:806
     ext2_get_blocks(...)             extent mapping (holes → -ENOTBLK → buffered fallback)
    iomap_dio_bio_iter                build bios: bio_iov_iter_get_pages (user pages pinned)
    submit_bio                        ⟨async⟩  REQ_FUA if IOCB_DSYNC
   iomap_dio_complete                 wait (sync), i_size fixup, end_io fs hook
  short/unaligned tail → generic_perform_write  fallback to buffered
```

### 5.9 Bio → disk → completion (the hardware round trip)

```
submit_bio                            block/blk-core.c:886
 submit_bio_noacct                    block/blk-core.c:751   checks, remap, flush filter
  __submit_bio                        block/blk-core.c:604   blk_start_plug wrapper
   blk_mq_submit_bio                  block/blk-mq.c:2940
    merge attempts (plug list, scheduler)
    __blk_mq_alloc_requests           tag from sbitmap; ctx = current CPU
    blk_mq_bio_to_request
    blk_insert_flush                  if PREFLUSH/FUA (blk-flush.c:382)
    blk_add_rq_to_plug | blk_mq_try_issue_directly
 blk_finish_plug → blk_mq_flush_plug_list   block/blk-core.c:1195
  blk_mq_dispatch_plug_list           group by (hctx, ctx)
  blk_mq_sched_dispatch_requests
   blk_mq_dispatch_rq_list            block/blk-mq.c:1992
    blk_mq_get_driver_tag
    → mq_ops->queue_rq                virtio_queue_rq  drivers/block/virtio_blk.c:427
     virtblk_add_req (sgl) + virtqueue_kick   ⟨async — DMA in flight⟩
 ... device completes, MSI-X IRQ ...
 virtblk_done                         drivers/block/virtio_blk.c:351
  blk_mq_complete_request             block/blk-mq.c:1226
   (IPI + BLOCK_SOFTIRQ if remote CPU)
  blk_complete_reqs → → mq_ops->complete → virtblk_request_done
   blk_mq_end_request                 block/blk-mq.c:1049
    blk_update_request                per-bio: bio->bi_status; bio_advance; bio_endio
     → bio->bi_end_io                 e.g. end_buffer_async_read (fs/buffer.c:245)
      last bh → folio_end_read        sets uptodate, unlocks, wakes reader
    blk_mq_free_request               tag put, blk_queue_exit
```

### 5.10 Things that deliberately do *not* pass through every layer

- `O_DIRECT` never populates the page cache (only invalidate/flush around
  the range) — it goes `read_iter → iomap → bio` directly.
- ramfs has no block layer at all: `a_ops` are `simple_*` stubs and pages
  *are* the storage (fs/libfs.c:993-998).
- DAX bypasses the page cache entirely into the device's memory.
- `stat` on a cached inode stops at the VFS (`generic_fillattr`) — no
  filesystem, no I/O.
- Mount traversal during a walk touches only the mount hash and dcache —
  no locks, no I/O (RCU mode).

## 6. Object lifecycles and state machines

### 6.1 Inode

```mermaid
stateDiagram-v2
    [*] --> Allocated: alloc_inode / sb->alloc_inode<br/>inode_init_always (i_count=1)
    Allocated --> Filling: hash insert with I_NEW<br/>(iget_locked miss)
    Filling --> Cached: unlock_new_inode<br/>(I_NEW cleared — waiters wake)
    Allocated --> InUse: new_inode (pseudo, unhashed)
    Cached --> InUse: __iget under i_lock<br/>(dentry alias, file, walk ref)
    InUse --> Cached: iput, refs remain
    Cached --> Cached: reclaim rotates if I_REFERENCED
    Cached --> Evicting: last iput AND drop_inode()==delete<br/>(nlink==0 or unhashed) → I_FREEING, evict()
    InUse --> Evicting: last iput + delete condition
    Evicting --> Evicting: write_inode_now if dirty (I_WILL_FREE dance)
    Evicting --> RCUFree: destroy_inode → call_rcu(i_rcu)
    RCUFree --> [*]: free_inode after grace period
    note right of Filling
        I_NEW is a completion:
        concurrent iget of the same
        (sb,ino) sleeps in wait_on_inode
    end note
    note right of Evicting
        evict_inode (fs hook) truncates
        pages + frees on-disk
        resources BEFORE memory free
    end note
```

Transitions and invariants (fs/inode.c:700-757, 1837-1906): a hashed inode
with `i_count==0` sits on `sb->s_inode_lru` and is only reclaimable if
clean (the shrinker `prune_icache_sb` skips referenced/dirty ones);
`I_FREEING` makes it invisible to new `iget`s; memory freeing is RCU-deferred
because RCU-walkers may still read `i_mode` etc. without refs.

### 6.2 Dentry

```mermaid
stateDiagram-v2
    [*] --> InLookup: d_alloc_parallel<br/>(in_lookup_hashtable, DCACHE_PAR_LOOKUP)
    [*] --> Unhashed: d_alloc (creation path)
    InLookup --> Hashed: i_op->lookup returns → d_splice_alias + d_lookup_done<br/>(loser threads woken)
    Unhashed --> Hashed: d_add / d_instantiate_new
    Hashed --> HashedNegative: unlink → d_delete as sole user
    Hashed --> UnhashedDead: d_delete with refs>0 (just unhash)
    HashedNegative --> Hashed: create same name → instantiate
    Hashed --> LRU: dput to zero refs (retain_dentry)
    LRU --> Hashed: dget again before kill
    LRU --> Dying: shrinker/prune picks unreferenced entry
    UnhashedDead --> Dying: last dput
    HashedNegative --> Dying: prune
    Dying --> RCUFree: __dentry_kill: unhash, d_iput (inode ref out), d_release
    RCUFree --> [*]: call_rcu(d_free); parent ref dropped (may cascade)
```

The negative state is a cache of "this name does not exist" — cheap to
keep, consulted before any filesystem call, and the reason repeated
misses (PATH scans) don't touch disk (fs/dcache.c:359-372, 2394-2412).

### 6.3 File (open file description)

```mermaid
stateDiagram-v2
    [*] --> Allocated: alloc_empty_file (f_count=1)
    Allocated --> Installed: fd_install (ref owned by the fd slot)
    Installed --> Installed: dup/fork/fget (+ref) / close(-ref)
    Installed --> DeferredClose: last fput → task_work_add(____fput)
    DeferredClose --> Releasing: at return to userspace
    Releasing --> [*]: f_op->release, dput, mntput, file_free
    note right of DeferredClose
        context rule: __fput sleeps and
        takes i_rwsem — illegal in IRQ;
        kernel threads use delayed_fput
    end note
```

### 6.4 Superblock

```mermaid
stateDiagram-v2
    [*] --> Nascent: alloc_super (s_umount held, s_active=1)
    Nascent --> Born: fill_super OK + fc->root set<br/>super_wake(SB_BORN)
    Born --> Active: SB_ACTIVE on first mount (vfs_get_super/get_tree_bdev)
    Active --> Active: more mounts: s_active++
    Active --> Dying: last deactivate_locked_super<br/>→ kill_sb → generic_shutdown_super
    Dying --> Dead: kill_super_notify (SB_DEAD)
    Dead --> [*]: put_super → call_rcu(destroy_super_rcu)
    note right of Nascent
        concurrent mounters wait in
        super_lock on SB_BORN|SB_DYING
    end note
```

### 6.5 Mount

```mermaid
stateDiagram-v2
    [*] --> Created: vfs_create_mount (s_active++, mnt_root dget)
    Created --> Attached: attach_recursive_mnt: hash(parent,mountpoint),<br/>DCACHE_MOUNTED on the dentry
    Attached --> Attached: mntget per path/file ref (per-cpu mnt_count)
    Attached --> Detached: umount_tree: unlink namespace, mnt_ns=NULL<br/>(MNT_DETACH = lazy: still walkable by holders)
    Detached --> Freeing: last mntput_no_expire → MNT_DOOMED (deferred)
    Freeing --> [*]: cleanup_mnt: dput(mnt_root), deactivate_super,<br/>call_rcu(free_vfsmnt)
```

### 6.6 Folio (page-cache unit)

```mermaid
stateDiagram-v2
    [*] --> LockedNew: filemap_add_folio (PG_locked, inserted in XArray)
    LockedNew --> ReadInFlight: read_folio/readahead submits bios
    ReadInFlight --> Uptodate: folio_end_read(ok=true) — unlock
    ReadInFlight --> Error: folio_end_read(false): !uptodate, unlocked
    Uptodate --> Dirty: dirty_folio / write_end copy<br/>(XArray DIRTY tag, accounting)
    LockedNew --> Dirty: write_begin+write_end on a new folio
    Dirty --> WritebackInFlight: folio_clear_dirty_for_io + start_writeback<br/>(DIRTY→WRITEBACK tag, folio_mkclean write-protects PTEs)
    WritebackInFlight --> Uptodate: folio_end_writeback (ok)
    WritebackInFlight --> DirtyAgain: write error → stays/resumes dirty<br/>mapping_set_error(wb_err)
    Uptodate --> Mapped: filemap_map_pages / finish_fault (PTEs installed)
    Mapped --> Dirty: user writes → page_mkwrite / wp fault re-dirties
    Uptodate --> Evicted: reclaim / truncate: unmap, remove from XArray
    Evicted --> [*]: folio_put frees; shadow entry left for workingset
```

The two-tag discipline (DIRTY, WRITEBACK) in the XArray is what lets
*anyone* answer "does this mapping have outstanding work" in O(1)
(`mapping_tagged`) — fsync, sync, and reclaim all rely on it.

### 6.7 jbd2 transaction

```mermaid
stateDiagram-v2
    [*] --> TRunning: first handle (jbd2_journal_start)<br/>credits reserved on t_outstanding_credits
    TRunning --> TLocked: commit begins; new handles wait/join next txn
    TLocked --> TSwitch: j_running_transaction detached to committing
    TSwitch --> TFlush: data-writeback hook (ordered mode: ext4 data first)
    TFlush --> TCommit: metadata written to log: descriptor+images,<br/>buffers move to t_shadow_list
    TCommit --> TCommitDFlush: fs-device flush (external journal)
    TCommitDFlush --> TCommitJFlush: wait all log I/O
    TCommitJFlush --> TCommitCallback: commit block written PREFLUSH+FUA
    TCommitCallback --> TFinished: checkpoint hand-off:<br/>logged buffers → checkpoint lists
    TFinished --> [*]: last checkpoint written home + tail advanced (FUA)
    note right of TCommitJFlush
        durability rule: commit block is
        written only after every log
        block completed — atomicity point
    end note
```

### 6.8 bio / request

```mermaid
stateDiagram-v2
    state bio {
        [*] --> Built: bio_alloc + bio_add_page
        Built --> Submitted: submit_bio — bio_list guard, remap, split
        Submitted --> Completed: bio_endio sets bi_status, calls bi_end_io
        Completed --> [*]: bio_put to mempool or cache
    }
    state request {
        [*] --> IDLE: allocated from static pool with tag
        IDLE --> IN_FLIGHT: blk_mq_start_request, timeout armed
        IN_FLIGHT --> COMPLETE: driver IRQ → blk_mq_complete_request
        COMPLETE --> [*]: blk_mq_end_request → free tag
        IN_FLIGHT --> IDLE: requeue on BLK_STS_DEV_RESOURCE
        IDLE --> FLUSHSTAGES: flush machine parks or requeues it per REQ_FSEQ
        FLUSHSTAGES --> COMPLETE: sequence done
    }
```

### 6.9 Lifecycle rules that generalize

1. **Last-put does the heavy lifting, in a safe context**: file →
   task_work; mount → task_work/delayed work; inode/dentry/sb → RCU
   callbacks; all because teardown can sleep and take locks.
2. **Existence in a cache ≠ reference from a user**: dentries, inodes, and
   negative dentries live past their last user on LRU/shrink lists, killed
   only under memory pressure or namespace events.
3. **On-disk reclamation precedes memory reclamation**: `evict_inode`
   frees blocks before `destroy_inode` frees the object — the reverse
   order would leak disk resources.
4. **Every deferral has a wake-up path**: `I_NEW` waiters, `d_wait_lookup`
   parks, folio wait-bit queues, flusher wakeup conditions.

## 7. Concurrency and synchronization

### 7.1 The lock hierarchy (acquire in this order, roughly outer → inner)

```mermaid
flowchart TD
    L1["freeze / sb_writers (percpu_rwsem)<br/>sb_start_write — outermost for any write syscall"]
    L2["i_rwsem of directories<br/>(lock order: parent → child → grandchild;<br/>two dirs only under s_vfs_rename_mutex)"]
    L3["invalidate_lock (mapping rwsem)<br/>truncate vs fault/insert exclusion"]
    L4["folio lock (PG_locked)<br/>one cache unit at a time"]
    L5["XArray xa_lock / i_pages<br/>(irq-safe spinlock) + marks"]
    L6["i_private_lock (buffer lists)<br/>d_lock / i_lock (short spinlocks)"]
    L7["sbitmap / queue / ctx locks<br/>(block layer internals)"]
    L1 --> L2 --> L3 --> L4 --> L5 --> L6 --> L7
```

Specific ordering rules with sources:

- `inode->i_lock` **before** `dentry->d_lock`; parent dentry **before**
  child (fs/dcache.c:40-75).
- Two directory `i_rwsem`s are taken only under `s_vfs_rename_mutex`, in
  ancestor-first order via `lock_two_directories` (fs/namei.c:3123-3168);
  two non-directories by address order (`lock_two_nondirectories`,
  fs/inode.c:1202-1215).
- Buffered writes: `i_rwsem` exclusive → folio lock → xa_lock inside
  `__folio_mark_dirty` (documented order mm/filemap.c:99).
- Truncate vs fault: `invalidate_lock` exclusive vs shared — the lock that
  makes "no new folio appears after I started removing them" true
  (mm/filemap.c:2476-2488).
- Block layer: `queue_lock` and per-ctx/hctx spinlocks are leaves; queue
  freeze (`q_usage_counter` percpu_ref kill) is the coarse barrier that
  stands above them (block/blk-mq.c:123-197).

### 7.2 Reference counting (the primary lifetime mechanism)

| Object | Count | Raise | Drop → what happens at zero |
|---|---|---|---|
| file | `f_count` (atomic_long) | open/dup/fget | deferred `__fput`: release + path_put |
| dentry | `d_lockref` (lock+count fused) | dget, walk hits | `retain_dentry`: LRU or kill cascade |
| inode | `i_count` (under `i_lock`) | `__iget` (alias/file/walk) | `iput_final`: LRU or `evict()` |
| superblock | `s_active` (atomic) | mount/clone | `deactivate_locked_super` → kill_sb |
| mount | per-cpu `mnt_count` | mntget per path | deferred `cleanup_mnt` |
| folio | `_refcount` | cache insert adds `nr_pages` refs | last put frees the page |
| bio | `__bi_cnt` (pin) | bio_get | bio_put → mempool |

Two disciplines make these counts safe: **counts change under their
object's lock or via atomic primitives only** (so a lookup can either find
the object with a count or not find it), and **the zero-transition defers
destructive work** to contexts allowed to sleep (task_work / RCU /
workqueue — see §6.9).

### 7.3 RCU and deferred reclamation

RCU is used for *read-mostly structure walks that must not pay a
refcount*:

- **RCU path walk** (fs/namei.c:758-767): instead of pinning each
  component, the walk samples per-dentry `d_seq` seqcounts, the mount
  seqlock (`m_seq`), and `rename_lock` (`r_seq`); any mismatch →
  `try_to_unlazy` (legitimize into real refs) or restart (`-ECHILD`).
  Rationale: d_lock/dget per component serialized all walkers on one
  cacheline; store-free walking scales.
- **Deferred free**: dentries (`call_rcu(d_free)`), inodes (`i_rcu`),
  superblocks, mounts, external dentry names — all because an RCU reader
  may still hold a bare pointer.
- `SLAB_TYPESAFE_BY_RCU` for the file cache and bio slabs: the object
  memory can be reused immediately after a grace period, so users must
  re-validate identity (e.g. `get_file_rcu`).

### 7.4 Seqcounts and per-object small locks

- `rename_lock` (seqlock): writers are renames/mount-marking; readers are
  `d_lookup` retries and `d_walk` subtree scans.
- `d_seq` per dentry: write-held whenever name/parent/inode mutate; the
  interlocking validation is what makes the lockless walk sound
  (fs/dcache.c:2176-2182).
- `i_dir_seq` per directory inode: the seqlock that lets
  `d_alloc_parallel` detect "directory contents changed while parking".
- `lockref` on dentries: cmpxchg lets an uncontended `dput` skip the
  spinlock entirely (fs/dcache.c:758-816).
- Per-CPU counters everywhere in writeback accounting (free blocks in
  ext2, dirty stats in bdi) — approximate reads, exact zero-checks at
  boundaries.

### 7.5 Read/write asymmetry

Almost every hot path is read-heavy, and the structures mirror it:
`i_rwsem` is a rwsem (shared for lookups/readdir, exclusive for creation
and write serialization); `s_umount` shared for "sb usable" vs exclusive
for mount/umount; `invalidate_lock` shared for faults, exclusive for
truncate; percpu-rwsem `s_writers` for freeze; RCU for walks. The pattern
to copy: *choose the narrowest writer set, give readers the cheapest
mechanism that excludes exactly that set*.

### 7.6 Race prevention highlights

- **Concurrent miss of one name**: `d_alloc_parallel` parks the loser on a
  waitqueue keyed by the winner dentry (fs/dcache.c:2471-2578) — one
  `->lookup` per name per directory state.
- **Writeback vs re-dirty livelock**: TOWRITE tag snapshot
  (`tag_pages_for_writeback`) — the set to write is frozen even if the
  writer keeps dirtying (mm/page-writeback.c:2411-2431).
- **Truncate vs fault**: invalidate_lock plus the "mapping changed under
  us → retry" re-validation after folio lock.
- **Unlink vs walk**: d_delete under d_lock; walkers holding refs keep a
  valid negative dentry; inodes survive via dentry's inode ref until
  eviction.
- **DIO vs buffered**: write-and-wait + invalidate the range before DIO;
  `-EBUSY` on failure falls back to buffered.
- **Directory consistency during rename**: parent locks +
  `s_vfs_rename_mutex` + `take_dentry_name_snapshot` (the name memory
  itself may be swapped by `d_move`).

### 7.7 Deadlock prevention

- Documented lock orderings instead of runtime checks (plus lockdep in
  debug builds, stamping per-filesystem classes: `s_lock_key`,
  `i_mutex_key`, ... in `file_system_type`, fs.h:2536-2564).
- `current->bio_list` converts recursive submission (fs submitting bio
  from within a bio completion) into iteration.
- Bio mempools with the "one bio in flight before allocating the next"
  rule guarantee forward progress (fs/buffer.c:479-499 rationale,
  block/bio.c:479-484).
- Per-task plug flushing at `schedule()` — a task holding plug-batched
  requests cannot block on memory those requests would free
  (blk-core.c:1126-1146).
- Freezing (`s_writers`) taken *above* `i_rwsem` and `s_umount`
  (fs.h:1843-1849) so fsync/writeback cannot starve freeze.

### 7.8 Asynchronous I/O, interrupts, and workers

- Completion context discipline: IRQ → IPI/softirq → driver `complete` →
  `blk_mq_end_request`; anything that must sleep defers itself (bio
  dirty-page handling defers via `bio_check_pages_dirty`, block/bio.c:1539-1631).
- Work queues: `bdi_wq` (flushers), kblockd (hctx run, requeue, timeout —
  `WQ_MEM_RECLAIM|WQ_HIGHPRI`, blk-core.c:1253-1254), `s_dio_done_wq`,
  jbd2's kjournald2 kernel thread.
- Memory allocation rules: GFP_NOFS contexts inside filesystems (must not
  recurse into the fs), mempools for I/O-critical objects, GFP_ATOMIC only
  on true IRQ-adjacent paths (RCU-walk stack growth,
  fs/namei.c:638-649).

### 7.9 What is essential vs. over-engineered for a small SMP OS

| Linux mechanism | Verdict for AetherOS-scale (2 CPUs, one disk) |
|---|---|
| Refcounted objects + deferred last-put | **Essential** — correctness, not performance |
| Per-superblock / per-inode locks (i_rwsem shape) | **Essential** — the global mutex must die; rwsem split is cheap to approximate |
| Dentry-cache with LRU + negative entries | **High value** even unhashed-from-LRU: name→node memo removes most I/O; full LRU/shrinker machinery can wait |
| `d_alloc_parallel` wait protocol | **Keep the idea** (single-flight lookup per name), implement simply with a mutex per directory |
| RCU-walk + seqcounts | **Skip** — ref-walk with per-dir locks is sufficient at this scale; revisit if profiling shows walk contention |
| Per-CPU counters | **Skip initially** — plain atomics |
| errseq per-fd cursors | **Defer** until writeback exists; then adopt the concept (per-description error cursor) |
| Freeze/writers, quotas, cgroup writeback, namespaces | **Skip** — no users yet |
| Tag-based (DIRTY/WRITEBACK) cache-state queries | **Adopt** as soon as writeback exists; it is the simplest correct scheduler |
| blk-mq (per-CPU sw queues, tags, schedulers) | **Simplify drastically**: keep bio + request + tag concepts; one queue, no scheduler initially (see §10.7) |
| Flush/FUA sequencing | **Adopt the contract** (`REQ_PREFLUSH`/`REQ_FUA` semantics) even if the driver emulates it with a flush command |

## 8. Testing and validation strategy

### 8.1 How Linux tests this subsystem (ecosystem survey)

*(Framework-level facts, not source-cited — the test trees were not part of
the studied snapshot; names and purposes are stable, well-documented
upstream.)*

| Tool | Layer | What it does |
|---|---|---|
| **KUnit** | unit | in-kernel white-box tests of individual functions (e.g. xarray, iomap) with mocked dependencies |
| **kselftest** | integration | userspace suites per subsystem (filesystems, block) run against a live kernel |
| **xfstests** | end-to-end fs | the industry suite: per-filesystem and generic groups (generic/001…), covers create/unlink/rename/mmap/holes/attrs, quota, race matrices; contains `fsstress` (random op storm) and `fsx` (fuzzed vs model I/O) |
| **blktests** | block layer | device-level: flush/FUA ordering, scheduling, partitions, remove while I/O |
| **fio** | performance/benchmark | job-spec I/O engine: iodepth, sizes, direct/buffered/mmap mixes |
| **lockdep** | concurrency | runtime lock-order validator; fs code ships explicit lock classes (`file_system_type` key fields) |
| **KASAN / KCSAN / KFENCE** | memory / races | use-after-free and data-race detection; RCU and refcount bugs surface here |
| **fault injection** | error paths | `fail_page_alloc`, `fail_bio` / `make-it-fail` (debugfs), dm-error, dm-flakey — force -ENOMEM/-EIO at chosen rates |
| **dm-log-writes / power-loss** | crash consistency | record every write; replay to arbitrary points; verify fs consistency after each cut |
| **e2fsck / fsck suites** | on-disk validity | structural checkers double as oracles for corruption tests |

The structural lesson from Linux: tests live at *every* layer boundary, and
the powerful ones operate through the *public* seams (files, block devices,
crash points) rather than internal APIs — which is exactly what keeps them
valid across refactors.

### 8.2 AetherOS current state (verified)

- **ktest**: boot-time in-kernel suites with counted assertions
  (`KTEST_ASSERT`, kernel/test/ktest.c; summary line parsed by CI). FS
  suites: `test_vfs` (resolution edge cases incl. the overlong-path
  regression, 200-entry directory growth past the 12-direct boundary,
  3-thread × 10-round concurrent open/read stress with a wall-clock
  deadline), `test_vfsperm` (uid-1000 denial matrix on `/etc/passwd` and
  `/bin/sudo`), `test_cache` (inode-cache identity, delete-eviction,
  zero-device-read second passes via `stat_reads`, write-through
  coherence), `test_ramblk` (bounds, counters, write journal, fault
  injection), `test_gpt` (label parsing and both GPT checksums),
  `test_ext2oracle` (every ext2 mutation re-verified on disk by an
  independent checker, through full-disk and full-inode-table exhaustion),
  `test_dcache` (the name cache and every hook that keeps it true, the
  single resolution for `O_CREAT`, trailing separators, names too long,
  and a new file that takes the inode number of a deleted file still open).
  Total 21309 assertions per boot.
- **Boot + userland tests in CI**: QEMU scripts drive a real login session
  and `/bin` programs over serial (Makefile `boot-test`,
  `userland-test`).
- **Block-driver legs**: the boot test runs on both AHCI and USB/xHCI
  hardware paths, so driver regressions surface.
- **Host tools as an outside oracle**: after a session on the real image,
  `e2fsck -fn build/disk.img?offset=1048576` must be clean, and `debugfs`
  is how on-disk fields AetherOS writes are read back independently.

Gaps that remain: no crash/power-loss harness (the crash-cut suite belongs
to phase 6, where deferred writes make cuts meaningful), no negative-cache
or concurrency torture beyond the one stress suite, no fault injection
*inside* ext2 yet (ramblk can fail the Nth I/O, but no ext2 case exercises
a mid-operation failure), and the residual ~2-in-100-boots lost-timer class
(docs/audit-2026-08-14.md, resolution note) still wants an NMI-watchdog
probe before phase 4 raises cross-CPU exposure.

### 8.3 Proposed strategy (design only — nothing implemented)

#### 8.3.1 Layered test environment

1. **Unit level (ktest)**: test each module against fakes —
   `vfs_walk` against a scripted in-memory `vfs_node_ops_t` table;
   page-cache eviction against a fake `readpage` that counts calls; ext2
   bitmap math against a memory image.
2. **Loopback block device (`ramblk`)**: a `blkdev_t` whose
   read/write memcpy into a PMM-resident image. This is the single most
   valuable prerequisite: it makes fs tests hermetic, fast, and
   deterministic, and enables fault injection (a wrapper that fails the
   Nth write) and crash simulation (stop mid-sequence, then re-mount the
   image and check invariants). Precedent: Linux tests filesystems on
   loop/brd devices for the same reason.
3. **Integration (ktest on ramblk)**: full mount → ops → unmount →
   fsck-oracle cycles without hardware.
4. **End-to-end (existing QEMU boot/userland tests)**: unchanged role.

#### 8.3.2 What must be tested, per subsystem

**Path resolution / namespace**

- walk: absolute/relative, `.`/`..`, trailing slashes, ENAMETOOLONG
  boundaries, ENOTDIR/EISDIR cases, permission denials on every component
  (existing) *plus*: same-name concurrent create (single-flight), unlink
  during walk, rename of an ancestor during walk (once locking is split),
  negative-then-create flip, deep nesting to the path limit.
- Invariant: a resolved path's node outlives the walk (refcount held);
  no permission check may be skipped for kernel context except when
  explicitly kernel-initiated.

**Inode/page cache**

- identity: repeated iget returns one node; forget evicts; deleted inode
  never resurrects (existing — keep).
- eviction under memory: LRU cap enforced; dirty pages never dropped
  (write-through today; with writeback: dirty pages only dropped after
  writepage succeeds or by explicit invalidate).
- coherence: write → invalidate → read-back (existing), truncate drops
  tail, rename keeps data pages with the inode.
- torture: N threads × random (read|write|truncate|unlink|create) on one
  file with a final model comparison (a miniature `fsx`).

**ext2 on-disk invariants (the fsck oracle)**

After every op-sequence (and after every simulated crash), an in-kernel
checker should verify: every allocated inode reachable from a dirent or
the reserved set; free-bitmap bits match walks; `i_blocks`/`i_size`
consistent with block walks; directory rec_len chains cover blocks
exactly; no entry crosses a block; link counts match dirent references
(catch the known rename bug, kernel/fs/ext2.c:1391-1457, which misses
parent link-count adjustment).

**Writeback / fsync (when built)**

- fsync returns only when data+metadata are on the *device image*
  (ramblk), including the error path: injected write failure must surface
  as -EIO to the *next* fsync/write on that description, exactly once
  (errseq semantics).
- ordering: with a write-journaling recorder on ramblk, replay must show
  directory entries never pointing at uninitialized inodes, and (post
  journal) commit records after their transactions.

**Crash / power loss**

- Test type: `crash(cut_point)` — ramblk wrapper records writes; test
  cuts the sequence at every k-th write boundary, remounts, runs the fsck
  oracle + read-back of previously fsynced data. **Pass criterion:
  fsynced data always recoverable; unfsynced data may vanish but never
  corrupts unrelated files.** This is the Litmus test for every writeback
  or journaling phase of the roadmap.

**Block layer (when built)**

- bio assembly: merge/split correctness, sector arithmetic with
  partition offsets (a partition-at-LBA-x test must catch off-by-one
  remaps), max-transfer clamping.
- completion: out-of-order completions, error status propagation to
  bi_end_io, flush/FUA ordering (recorder asserts flush barriers).
- back-pressure: queue full → BLK_STS_RESOURCE → retry path terminates.
- driver contract: queue_rq never sleeps; complete from "remote CPU"
  simulated by delivering completion on another core.

**Resource / lifecycle**

- refcount torture: a debug mode where every get/put logs
  (node, ref) pairs; suite asserts balanced at unmount (leak = node still
  hashed with ref>0; over-put = panic). Linux analog: KASAN +
  `CONFIG_DEBUG_OBJECTS`-style state machines.
- fd table: fill to MAX, close racing with get (once fds are shared),
  spawn inheritance matrix.
- ENOSPC: fill a small ramblk; assert short writes, ENOSPC on create,
  and no on-disk invariant violations (half-extended files handled).
- OOM: fail the k-th allocation in every fs op (fault injection hook in
  kmalloc path under a test flag); assert rollback leaves the fs
  consistent — this is the audit's "write failed mid-extension" class.

#### 8.3.3 Performance benchmarks (smoke-level)

- sequential read/write throughput on ramblk (no DMA noise), 4 KiB and
  1 MiB payloads; page-cache hit rate on repeated reads (`stat_reads`
  already exists — keep it as the primary metric);
- files/sec create+unlink (dir growth path), path-walk latency for deep
  paths before/after dentry cache;
- boot-time block-read count (already the milestone-3 acceptance metric).

#### 8.3.4 Coverage matrix (requirements → suites)

| Requirement / invariant | Existing | Planned suite |
|---|---|---|
| Path bounds & normalization | test_vfs | + symlink/loop cases |
| Permission model | test_vfsperm | + sticky/exec-bit matrix |
| Inode-cache identity/eviction | test_cache | + refcount balance log |
| Page-cache hit/miss/coherence | test_cache | + torture (mini-fsx) |
| Directory growth > 12 blocks | test_vfs | + fsck oracle |
| Rename semantics incl. cross-dir | partial | + link-count oracle |
| Crash consistency (write-through today) | — | crash-cut harness on ramblk |
| fsync/writeback error paths | — | fault-injected writeback |
| ENOSPC handling | — | small-disk suite |
| Concurrent walk/op races | 1 stress suite | torture matrix + (pre-SMP) single-CPU interleaving hooks |
| Block bio/request correctness | — | ramblk bio unit suite |
| Partition remap arithmetic | implicit | gpt + remap units |
| Driver contract (sleep-free, IRQ-safe) | boot legs only | contract asserts in ramblk + drivers |
| Leak-free unmount | — | balance-log at kill_sb |
| Boot/userland regression | CI scripts | unchanged |

## 9. Comparison with the current operating system

### 9.1 AetherOS today, in one picture

```mermaid
flowchart TB
    subgraph SYSA["AetherOS syscall layer (kernel/syscall/syscall.c)"]
        SA["read/write/open/close/stat/creat/mkdir/rmdir/<br/>unlink/rename/chmod/chown/chdir/getcwd/<br/>listdir (text) / diskinfo — 512 B bounce buffers"]
    end
    subgraph VFSA["VFS core (kernel/fs/vfs.c) — ONE GLOBAL MUTEX"]
        RES["vfs_resolve: 512-byte string normalize (. and .. collapsed)"]
        WLK["vfs_walk: per-component cred X check + ops->lookup"]
        IC2["inode cache: 32 buckets per sb,<br/>refcounted nodes, dead-flag eviction"]
        OFD2["vfs_file_t open descriptions<br/>(offset/flags/ref)"]
        REG2["fs-type registry (ext2 only)"]
    end
    subgraph PCA["Page cache (kernel/fs/pagecache.c)"]
        MAP2["vfs_mapping per inode (32 hash buckets)<br/>global LRU, cap 1024 pages (4 MiB),<br/>write-through, clean-only eviction"]
    end
    subgraph EXT2A["ext2 driver (kernel/fs/ext2.c)"]
        SCR["fs->scratch single block<br/>(inode/BGD reads) + per-call PMM bounce pages"]
        BIT["bitmaps read-modify-written per alloc;<br/>4 sync writes per allocation"]
        DIR2["dir reads via page cache;<br/>dir mutations via raw blocks + invalidate"]
    end
    subgraph BLKA["Block layer (kernel/block/)"]
        BD2["blkdev_t: synchronous bool read/write,<br/>must be direct-map memory"]
        GPT2["gpt_read: magic check only, ≤4 partitions"]
    end
    subgraph DRVA["Drivers (kernel/drivers/)"]
        AH["AHCI: polling, ≤8 sectors/cmd"]
        NV["NVMe: polling, PRP1 only"]
        US["USB MSC: IRQs off across transactions"]
    end
    SA --> WLK
    WLK --> IC2
    SA --> OFD2
    OFD2 -->|"node ops read/write"| MAP2
    WLK --> EXT2A
    MAP2 --> EXT2A
    EXT2A --> BD2
    BD2 --> DRVA
```

### 9.2 Structure-by-structure mapping

| Linux (v6.12) | AetherOS (working tree) | Verdict |
|---|---|---|
| `file_system_type` + `fs_context` | `vfs_fs_type_t` `{name, mount, kill_sb, next}` (vfs.h:111-123) | **Retain**, extend with `init/check` split later; fs_context is premature |
| `super_block` + `s_umount`/`s_active`/LRUs | `vfs_sb_t` `{type, ops, dev, part_lba, root, node_cache}` (vfs.h:288-296) | **Redesign**: add refcounted lifetime, per-sb lock, mount table entry |
| `inode` + `i_rwsem`, `i_state`, hash, LRU | `vfs_node_t` `{ops, sb, ino, ref, mode/uid/gid/size, dead, mapping}` (vfs.h:304-316) | **Retain shape**, add lock, LRU/shrink, statfs coupling |
| dentry cache (name→inode, negative, LRU) | *nothing* — every walk re-lookups names | **Introduce** (simplified: no RCU, no parallel-wait protocol initially) |
| `path` {mnt, dentry} | path *string* everywhere | **Replace** with walk cursor + node refs |
| mount tree / namespaces | single static `s_root`, content-probed root (vfs.c:185-209) | **Redesign**: explicit root selection (kernel cmdline/config), mount table, but no namespaces |
| `file` + fdtable (RCU, growable) | `vfs_file_t` + fixed `fds[32]` (fd.h:9-18) | **Retain** description concept (already matches POSIX), grow table, add dup/fcntl |
| `address_space` + XArray + folios + marks | `vfs_mapping_t` (32-bucket hash, LRU, dirty-range) (pagecache.h:64-70) | **Retain**; add DIRTY/WRITEBACK query bits when writeback comes |
| aops (`read_folio`…`writepages`…) | `vfs_as_ops_t` `{readpage, writepage}` (pagecache.h:49-61) | **Retain + extend** exactly along the writeback milestones |
| buffer_head/iomap block mapping | `get_block` callback handed to `block_read_full_page` | **Retain** the get_block seam (Linux kept it for ext2 too) |
| bio / request / queues / tags / schedulers | `blkdev_t` synchronous 8-sector read/write (blkdev.h:8-19) | **Replace** (staged): bio→request→driver with IRQ completion |
| gendisk/block_device/partition objects | GPT parsed once into `{first_lba, last_lba, guid}` (gpt.h:9-13) | **Introduce** device objects when the block layer is rebuilt |
| ext2 driver | ext2 driver (1 KiB images, bitmaps, indirects, dir.c-like layout) | **Retain format**, restructure around the new core |
| jbd2 journal | none — write-through call-order only | **Decide later** (roadmap phase 7): a simple write-ahead journal is the goal, not jbd2's full feature set |
| `errseq` per-fd error cursors | none | **Introduce concept** with writeback |

### 9.3 Problem inventory (verified, categorized)

*This inventory describes the baseline tree named at the top of the file,
and its `file:line` cites refer to that tree. Phase 1 (§11) has since
resolved items 14, 15, 16, 19 and 20, both defects phase 0's oracle had
confirmed, and several more found while fixing them; what is still open is
listed at the end of the phase-1 status note.*

**Architecture / boundaries**

1. The VFS core contains block-driver adapters and the boot probe order
   (vfs.c:22-111, 252-289) — layering leak; drivers should register
   devices, not be named by fs code.
2. Root filesystem selected by *content probe* (`/bin/login` /
   `/etc/passwd`, vfs.c:185-189): the generic core encodes userspace
   layout and performs speculative I/O through trial mounts.
3. Path-string API: every operation re-parses; O_CREAT does two full
   walks (vfs.c:646-653); no `struct path` equivalent to hold a resolved
   position.
4. No mount abstraction at runtime: single static root; `kill_sb` exists
   but is only exercised for rejected probes; no unmount, no sync at
   shutdown.

**Abstractions**

5. `listdir` is a text-format node op returning `name\n` lines with
   entries silently dropped on overflow and 0-meaning-error (vfs.h:269-279,
   syscall.c:704-719) — no cookie iteration, no `iterate` file op
   (milestone 5 unfinished).
6. `read`/`write` are *node* ops (thin wrappers over the page cache)
   rather than file ops; streams bypass them — dispatch point is split.
7. Missing ops: symlink, link, getattr-by-inode hooks, `fsync`,
   `fallocate`-class, `readdir` iterate — the syscall surface (no lseek
   number at all, no dup/fcntl/fstat/getdents/fsync/mmap) tracks this
   (syscall.c:72-110).

**Lifecycles / ownership**

8. Inode cache is unbounded with no shrinker — nodes evicted only on
   delete (vfs.c:368-378); `node_count` is a stat, not a limit.
9. The `dead`-flag + `cache_lock` re-verify dance handles close-without-
   mutex correctly, but is the *only* concurrency refinement; everything
   else is the global mutex.
10. No deferred-destruction discipline: last-put work runs wherever it
    lands (fd close), forcing the re-verify rather than a scheduled
    teardown.

**Concurrency**

11. One global `vfs_lock` serializes walks, all node ops, the page cache,
    and — because drivers poll — *milliseconds of device polling*, on
    every CPU (vfs.c:126-153). The shared `fs->scratch` buffer and the
    polling drivers are the two stated reasons both.
12. USB MSC holds `spinlock_acquire_irqsave` across entire BOT
    transactions — interrupts off on a CPU per disk I/O
    (usb_msc.c:123-135); AHCI/NVMe busy-poll similarly burn the CPU and
    skew timers (audit P17).
13. Known ~1/15-boots mutex lost-progress bug (audit:698-765) makes any
    *increase* in fs concurrency exposure risky until root-caused —
    a hard prerequisite flagged by docs/procs.md:32-35.

**Correctness edges**

14. ext2 mounts any 0xEF53 volume without checking `s_feature_incompat`
    (ext2.c:705) — an ext4 extents volume would be silently corrupted by
    writes (audit P19, open).
15. `rename` of a directory does not adjust either parent's link count
    (ext2.c:1391-1457) — on-disk inconsistency e2fsck would fix.
16. stat `size` is 32-bit with `i_dir_acl` high bits ignored
    (ext2.c:1145); uid/gid truncated to 16 bits on chown (ext2.c:1491).
17. No timestamps exist at all (no RTC, mtime always 0); no atime/ctime.
18. `open` ignores `mode`; creations hardcode 0644/0755; no umask; no
    O_EXCL/O_NONBLOCK (syscall.c:210, ext2.c:1233).
19. Error fidelity: `sys_err` collapses EIO/ENOSPC/EPIPE to -1; `stat`
    maps every failure to ENOENT (syscall.c:143-157, 736).
20. GPT CRCs not verified; ≤4 partitions (gpt.c:40-99).
21. Console fallback for empty fds 0/1/2 baked into read/write
    (syscall.c:170-183) — magic behavior at the syscall layer.

**Performance**

22. Metadata path is raw: two scratch-block reads per inode touch,
    bitmap+BGD+super re-read and rewritten per allocation (four sync
    device writes), `write_super` on every alloc (ext2.c:284-412) —
    audit P18's 30-reads-per-stat class, now fixed for data but not
    metadata.
23. No readahead; 512-byte syscall bounce buffers chunk large I/O
    (syscall.c:188).
24. Max 4 KiB per device command, single contiguous buffer, no
    scatter-gather anywhere (audit P17).

**Tests**

25. Strong boot suite, but: no fault injection, no crash-cut harness, no
    fsck-oracle, no ENOSPC/leak/torture coverage (§8.2). The rename
    link-count bug (15) and the ext4-misprobe (14) are exactly the class
    an oracle suite would catch.

### 9.4 What to keep, and why

AetherOS's *recent* direction is sound and should be preserved: the
refcounted-node/inode-cache core, the open-file-description model (already
POSIX-shaped), the fs-type registry, the page cache's mapping/aops shape
with `get_block` as a parameter, cred-checked single-pass walking, and the
ktest discipline with counted assertions and CI legs on two hardware
paths. These match Linux's load-bearing abstractions; the rewrite's job is
to *complete and re-found* them, not to discard them.

## 10. Proposed architecture

Everything in this chapter is a **proposal** for AetherOS, derived from the
Linux research but cut to AetherOS's actual scale: 2 CPUs today (64
structured for), one disk, one filesystem, no unprivileged mount
operations, no quotas, no namespaces. Linux-specific machinery is included
only with a stated justification.

### 10.1 Subsystem boundaries and module organization

```mermaid
flowchart TB
    subgraph N1["kernel/syscall — ABI only"]
        S1["fd get/put, bounce buffers, errno fidelity"]
    end
    subgraph N2["kernel/fs — VFS core"]
        V1["namei: walk cursor, dcache, single-flight lookup"]
        V2["inode cache + lifecycle"]
        V3["file table: descriptions, per-fd error cursor"]
        V4["mount table (root selection, unmount)"]
    end
    subgraph N3["kernel/fs/pagecache — caching"]
        P1["mappings, pages, dirty/writeback state"]
        P2["generic read/write over a_ops (existing, extended)"]
        P3["flusher thread + fsync rendezvous"]
    end
    subgraph N4["kernel/fs/ext2 — on-disk truth"]
        E1["layout, allocation, metadata (via page cache)"]
        E2["get_block + a_ops"]
    end
    subgraph N5["kernel/block — device I/O"]
        B1["bio + completion (end_io)"]
        B2["request ring + tags (driver back-pressure)"]
        B3["device registry: capacity, flush, partition remap"]
    end
    subgraph N6["kernel/drivers — hardware"]
        D1["AHCI / NVMe / USB: IRQ completion, ≥64 KiB transfers"]
    end
    S1 --> V1 & V3
    V1 --> V2 --> E1
    V1 --> V4
    V3 --> P2
    P2 --> P1 --> E2
    P3 --> P1
    E1 & E2 --> B1
    P1 --> B1
    B1 --> B2 --> D1
    B3 --> B1
```

Dependency rule (identical to Linux's, and currently violated only by the
driver adapters): **strictly downward** — syscall → VFS → page cache →
filesystem → block → driver. The VFS core stops naming drivers and stops
probing for `/bin/login`; root selection becomes an explicit
configuration/boot-script decision (kernel arg or first GPT partition with
a type GUID, validated by magic only).

### 10.2 Core structures (conceptual)

No code — field intent only; names chosen to echo the Linux counterparts
they generalize.

| Structure | Owns | Key fields (intent) | Lifetime rule |
|---|---|---|---|
| `mount` | one mounted fs instance | superblock ref, root node ref, back-pointers (parent, mountpoint), flags | refcounted; detach defers teardown to a safe context |
| `superblock` | fs instance state | type, ops, device, inode-cache heads, dirty-node list, per-sb mutex | alive while `refs>0` (mounts + node refs); last drop runs `kill_sb` |
| `node` (inode) | file identity + metadata cache | ops, sb, ino, refs, mode/uid/gid/size/nlink/mtime, mapping, hash links, lock, state bits (`filling`, `dead`) | hashed while fs says live; unused → LRU; last-put + unlinked → evict (fs frees on-disk first) |
| `dent` (dentry) | one *(parent, name)* | name bytes + len, parent ref, node ref-or-negative, sibling/children links, state (negative, referenced) | child holds parent ref; unused negative/positive on LRU; kill unhashes then frees |
| `file` (description) | one open's state | ops, node ref, offset, flags, error cursor, refs | last put defers close work to syscall-return context |
| fd table | per-process names | growable array of file refs, bitmap | RCU-free at first — one spinlock, resize on demand |
| `mapping` / `page` | inode's cached bytes | per-inode hash index → pages; page: index, refs, state (`locked`, `uptodate`, `dirty`, `writeback`), dirty range, back-ref | clean pages evictable under cap; dirty only after writeback or invalidate |
| `bio` | one device I/O | device, first sector, page list, direction, flush/FUA bits, `end_io`+`arg`, status | caller-owned until submitted; completion owns it |
| `request` | driver-visible I/O | bio chain, tag, state, deadline | from a fixed per-queue pool (tags); driver may not sleep in `submit` |
| `blkdev` | one openable unit | driver ops (`submit`, `flush`, `capacity`), geometry, partition offset/size, stats | registered by drivers at discovery; fs opens units by (device, partition) |

### 10.3 Ownership and lifecycle model

Adopted wholesale from Linux because it is scale-independent:

1. **References always point upward-to-downward**: fd → file → (node,
   mount); dent → node; child dent → parent dent; mount → superblock →
   device. No back-pointers without a ref.
2. **The final put does the destructive work in a legal context.** With
   no task_work infrastructure yet, the contexts we can guarantee are:
   syscall-return paths, the flusher thread, and a dedicated deferred-
   free list drained by the scheduler idle path. Until one exists, the
   existing `dead`-flag + re-verify pattern stays — it is honest about
   the constraint.
3. **On-disk reclamation before memory reclamation** (evict frees blocks,
   then the node) — already true in AetherOS's `unlink_in`; keep it a
   stated invariant with a test.
4. **Cache entries without users live on LRU lists, not in hashes
   alone** — nodes and dents both get a cap and a clean-entries-first
   shrink, driven first by explicit limits, later by memory pressure.

### 10.4 Concurrency model

- **One mutex per superblock** for namespace mutation + metadata
  consistency (replaces the global `vfs_lock` the moment `fs->scratch`
   and raw metadata writes are gone — the same dependency Linux's ext2
  satisfies with per-inode locks; our ext2 mutations all already funnel
  through per-op paths that can take an sb lock instead).
- **Per-directory mutex for single-flight lookup** (the
  `d_alloc_parallel` idea without the waitqueue parallelism): a second
  walker of the same (dir, name) either finds the in-progress dent and
  blocks on it, or proceeds.
- **Per-page lock bit + state flags** (locked/uptodate/dirty/writeback)
  with the existing wait-queue primitives — this is where the waitqueue-
  select plan (docs/waitqueue-select-plan.md) plugs in for `poll`.
- **Spinlocks only for cache hashes and refcounts**, with the existing
  documented order: sb mutex → directory mutex → page lock → hash
  spinlock. Written down in a header comment, checked by a torture test.
- **No RCU, no seqcounts, no lockless walks** in the first cut. Ref-walk
  with refs taken per component under the parent's directory mutex is
  correct and fast enough at this scale; the design leaves room to add
  seqcount validation later without changing call shapes.
- **Deferred last-put** as in §10.3(2).

### 10.5 Error handling strategy

- Negative errno end to end; delete `sys_err`'s collapse-to--1 and the
  stat-maps-all-to-ENOENT special case; every syscall returns the VFS's
  actual error.
- With writeback: a per-description **error cursor** (errseq semantics:
  record-and-advance, each open fd sees each async failure exactly once),
  reported by `fsync`/`close`/next-`write`. This is the one Linux
  mechanism that must be copied *exactly* rather than approximated,
  because every approximation either loses errors or reports them twice.
- Device errors are `blk_status`-style small enums at the block layer,
  errno at the fs boundary.

### 10.6 Memory-management integration

- The page cache stays keyed by node (mapping), pages taken from PMM and
  accessed via the direct map — unchanged, and already DMA-friendly.
- **mmap** (late phase): file vm_ops hooking `readpage` (read-only
  mappings first); MAP_SHARED writes via a `mkwrite`-style hook that
  dirties-then-waits, the ordering rule that keeps writeback coherent.
  Truncate unmaps first (needs the existing TLB shootdown machinery).
- Writeback throttling: a single global "dirty page budget" check on the
  write path (counter + waitqueue) — not Linux's bandwidth feedback
  control; enough to bound memory under the cap.

### 10.7 Storage device abstraction

The block layer is rebuilt in two contracts:

1. **`bio` + completion**: `{device, sector, page-vec, op+flush/FUA,
   end_io}`. Upper layers may still *block* on a waitqueue tied to the
   bio (compatibility façade) — but the layer itself is asynchronous, so
   drivers can complete from interrupts and multiple bios can be in
   flight.
2. **Driver `submit(request)` + `complete`**: fixed request pool with
   tags (back-pressure = return `busy`, rerun on next completion —
   the `BLK_STS_DEV_RESOURCE` pattern), scatter-gather of up to a full
   page-chain per request, capacity enforced, and a real **flush**
   command so fsync/journal ordering means something.

Drivers move from polling to IRQ completion (AHCI `ie=1`, NVMe MSI-X,
USB as feasible), each behind the same contract; the boot tests keep both
legs honest. Partitions become openable units sharing the device queue,
with remap at submit time — one line, as in Linux.

### 10.8 Testing architecture

As §8.3: `ramblk` loopback device with a write journal and fault
injection is the foundation; the fsck-style oracle checks ext2 invariants
after every suite and after every crash-cut; ktest remains the harness;
CI legs unchanged. **Every roadmap phase below names its tests as part of
its definition of done.**

### 10.9 Extensibility requirements

- A second filesystem (ramfs/tmpfs for `/tmp`) must be addable with zero
  core changes — that is the acceptance test for the VFS split (Linux's
  ramfs is the yardstick: an inode constructor + libfs generics).
- The `get_block`-as-parameter seam stays, so future extent-based or
  journaled filesystems reuse the generic page-cache paths.
- The block contract must not leak 512-byte/8-sector assumptions (NVMe
  already differs); transfer limits are device properties.

### 10.10 Deliberately excluded (with rationale)

Mount namespaces, idmapped mounts, fs_context parameter machinery (keep
the one-call mount until options exist), RCU/lockless walking, per-CPU
counters, cgroup writeback, quotas, io_uring, splice, readahead heuristics
beyond "sequential fault → read next page", large folios, iomap-style
extent iterators (until a second fs needs them), DIO (until mmap exists),
and jbd2-class journaling internals (a minimal WAL is the target instead).
Each of these has a one-line trigger condition under which it should be
revisited — recorded in §12.

## 11. Implementation roadmap

Dependency-ordered; each phase is independently testable and leaves the
boot/userland CI green. Sizes are guesses for sequencing only. The rows keep
their original numbers, but phases 2 and 3 are taken the other way round —
see the order note under the table.

| Phase | Name | Depends on | One-line outcome |
|---|---|---|---|
| 0 | Prerequisites | — | **done:** mutex bug root-caused+fixed, ramblk + fault injection + write journal, ktrace failure diagnostics, ext2 oracle in ktest (crash-*cut* replay itself lands with phase-6 writeback, where cuts become meaningful) |
| 1 | ext2 correctness hardening | 0 | **done:** feature-flag gate, rename link counts, size-high word + 32-bit owner ids, GPT CRCs, errno fidelity — oracle-verified |
| 2 | Path resolution + dentry cache | 0 (taken after 3) | **done:** the walk as a position with a single resolution for O_CREAT, a (parent, name) cache with negative entries and an LRU cap, and the hooks that keep it true |
| 3 | Metadata through the page cache | 0 | **done:** metadata and pointer blocks in a per-mount page cache, one write-back per operation; boot reads 30,345 → 453 sectors |
| 4 | Locking split | 3 | global VFS mutex → per-sb mutex + directory single-flight + documented order; torture test |
| 5 | Block layer rebuild | 0 (parallel to 2-4) | bio/request/complete contract, IRQ drivers, flush op, capacity, SG; blocking façade for old callers |
| 6 | Writeback + fsync | 3,4,5 | dirty pages, writepages, flusher thread, fsync + error cursors; crash-cut suite green |
| 7 | Syscall surface completion | 2 | lseek, dup/dup2/fcntl, fstat/fchmod, cookie-based getdents (listdir ABI kept as shim), umask, O_EXCL |
| 8 | Mount table + ramfs | 4,7 | runtime mount/unmount, tmpfs for /tmp via registry, root selection without content probe |
| 9 | mmap (read-only, then shared) | 6,8 | file-backed VMAs over readpage; truncate/fault coherence |
| 10 | Journal (optional) | 6 | minimal write-ahead log for metadata; power-loss suite |

*Order note (2026-12-01).* Phase 3 is taken before phase 2. The table used
to make 3 depend on 2, but nothing in phase 3's text uses the dentry cache,
and after phase 1 the case for the order had reversed:

- Phase 3 is the larger win and the contained one. Every inode read was two
  raw device reads through the shared scratch buffer, at 22 call sites --
  each path component, each `stat`, each create, unlink and write -- and
  phase 1 added more of them. A dentry cache only removes lookups of names
  already resolved.
- Phase 2 is the riskier work: stale-name coherence, and invalidation
  hooks in every mutator. Phase 3 touches one driver's I/O helpers.
- Phase 4 needs phase 3 either way: the scratch buffer and the raw metadata
  writes are what keep the global mutex in place.

Details per phase (objectives, components, tests, acceptance, risks):

**Phase 0 — prerequisites and test foundation.** Objectives: remove the
two blockers that would poison everything later. Components: root-cause
fix for the 1/15-boots mutex bug (audit:698-765); `ramblk` blkdev with
configurable capacity, a write journal, and an injectable "fail Nth
write" hook; ext2 oracle suite (§8.3.2). Tests: existing suites
unchanged-green on ramblk; oracle passes on a pristine image; a deliberate
corruption is detected. Acceptance: CI green across a long boot soak.
Risks: the mutex bug may be a scheduler bug in disguise — timebox and
escalate rather than work around.

*Status: **implemented** (2026-11-24).*

- **Mutex bug root-caused and fixed.** The timer could preempt a sleeper in
  the window between storing `THREAD_BLOCKED` and releasing the mutex's
  internal spinlock; `schedule()` then parks it (correctly — it looks
  asleep) with the spinlock still held, and the only wakeup source
  (`mutex_unlock`) needs that spinlock: deadlock. Diagnosed with a new
  lock-free event tracer (`kernel/test/ktrace.{c,h}`, dumped only on
  failing assertions) which caught it on the first instrumented boot —
  full write-up in the resolution note in docs/audit-2026-08-14.md. Fix:
  irqsave spinlock sections in `mutex_lock`/`mutex_unlock`/`mutex_try_lock`.
- **`kernel/block/ramblk.{c,h}`** — memory-backed `blkdev_t` with exact
  read/write counters, a write journal (first 64 writes: lba+count), and
  1-based fault injection for reads and writes that fails *before* touching
  the image. `kernel/test/test_ramblk.c` covers bounds rejection, counters,
  journal fidelity, and both injection hooks.
- **`kernel/test/test_ext2oracle.c`** — builds a tiny ext2 image with an
  in-kernel mkfs, mounts a *private* instance via `ext2_fs_type` (exposed
  by ext2.h for exactly this), mutates it through the node ops (create,
  8 KiB and 20 KiB writes — the latter exercising the indirect tree —
  mkdir, cross-parent file rename, unlink, rmdir, truncate), and after
  every step re-verifies the on-disk image with an independent checker
  (own struct definitions, own raw reads): free-count↔bitmap agreement,
  dirent validity and exact block coverage, dot/dotdot correctness, link
  counts, `i_blocks` accounting, block ownership (no double allocation,
  no ghosts), reachability, and leak freedom. Three corruption canaries
  prove the checker detects real damage. A tiny-filesystem leg exercises
  block and inode exhaustion with the oracle green at each stopping point.
- **Findings the oracle confirmed as real (phase-1 work):** cross-parent
  directory rename does not adjust parent link counts (excluded from the
  suite by name); `alloc_block`'s `blocks_in_group` omits
  `first_data_block`, so a full group's last bit maps one block past the
  image (the exhaustion leg stops one block short and documents why).
- Boot count 8602 → 14576 assertions; AHCI and USB legs both green.
- **Residual follow-up (not phase 0, not the fixed bug) — classified.** Soaks
  showed ~2 failures per 100 boots of a distinct class: one CPU occasionally
  stopped taking timer interrupts entirely (`sched_cpu_quiet_ms` captured
  `cpu0=241ms, cpu1=0ms` at a failure), stranding whatever it was running
  (heap-stress threads, smp-distribution probes, and one full-suite hang).
  The NMI-watchdog probe this note asked for now exists
  (`kernel/arch/x86_64/nmi_probe.c`): the healthy CPU sends an NMI — which
  lands even with IF clear — and the handler records the interrupted
  RIP/flags and the LAPIC's in-service/request bitmaps, which the report
  prints as a named verdict.  The three quiet-CPU diagnostic sites in the
  [sched] and [vfs] suites fire it automatically, and a [sched] self-test
  section proves it lands (with IF clear, with a pending timer tick in
  IRR, and cross-CPU).

  It caught the failure on its first 30-boot soak (boot 2, AHCI leg):
  quiet_ms=5000, and the probe's verdict — **timer pending undelivered,
  executing with interrupts disabled** — with in-service empty, the timer
  alive and counting in the background.  Neither of the two suspected
  classes was right: the timer never stops, and the CPU is not stuck in a
  handler.  It was parked at the same RIP 5 seconds apart, symbolized to
  the "Never reached" park loop of `thread_exit` — a dead thread was
  re-dispatched after its exit yield, fell into `hlt` with IF clear, and
  silenced its CPU for good.  (An `hlt` with IF clear never wakes, so one
  mistake there is a dead CPU rather than a loud failure.)

  What remains is the root cause of that re-dispatch, and the suspects are
  named: `thread_exit` stores `THREAD_DEAD` without `rq_lock` — the only
  state writer outside it; a corpse that is also still linked in the run
  queue (a timer preempting `thread_exit` before its `cli`) is
  double-tracked by `reap_pending[cpu]` and the dispatch path's DEAD
  filter, and freed twice; and the park loop should `sti` before halting
  so the failure is diagnosable in any future occurrence.  Phase 4's
  cross-CPU exposure makes all three worse, so the fix belongs in front
  of it.

**Phase 1 — ext2 hardening.** Reject unknown `s_feature_incompat` flags
(ext2.c:705); fix rename parent link counts (ext2.c:1391-1457); honor
`i_dir_acl` size-high + 16→32-bit uid/gid decision (either full RO_COMPAT
32-bit uids or a documented 16-bit policy); GPT CRC verification; remove
`sys_err` collapsing. Tests: oracle + a crafted ext4 image must be
refused at mount; rename link-count oracle case. Risks: low; image-format
compatibility with the host tools must be re-verified after size/uid
changes.

*Status: **implemented** (2026-12-01).*

- **Feature gate.** `ext2_mount` refuses a volume carrying any feature bit
  outside three explicit allowlists — incompat: FILETYPE; ro_compat:
  SPARSE_SUPER, LARGE_FILE; compat: EXT_ATTR, RESIZE_INODE, DIR_INDEX —
  whatever the revision level says, before a block of it is written, and
  prints the offending bits. Unlike Linux the compat set is screened too:
  a clean journal (HAS_JOURNAL) is still a journal this driver would write
  past. The superblock struct now parses the feature words at all (it was
  1026 bytes long and stopped at `s_inode_size`).
- **Geometry.** Mount also refuses a zero per-group count and an inode size
  that is zero, larger than a block, or not a power of two. That was not a
  nicety: against the old driver, a superblock with `s_inode_size = 0`
  panics the kernel with a divide fault on the first inode it reads — at
  boot, during root probing (verified by running the new suite on the old
  driver).
- **Rename.** Moving a directory between parents now moves its ".." link
  with it: old parent −1, new parent +1 (the phase-0 finding). A directory
  can no longer move into itself or its own subtree, which used to detach
  it from the root and close a loop of ".." links. A file replaced by a
  rename is released only once the move has succeeded. One thing the test
  for that taught: the path cannot fail for lack of space, because the entry
  being replaced is the entry being added, so it is defensive only.
- **Inode hygiene.** A freed inode is an all-zero slot, and a new one starts
  from an all-zero slot — the whole slot, 256-byte inodes included, so a
  reused number cannot inherit in-inode attributes. AetherOS has no clock to
  stamp `dtime` with, so it takes the other form Linux and e2fsck accept as
  deleted: mode 0 (v6.12 fs/ext2/inode.c:1422). Host `e2fsck -fn` on
  `disk.img` after the old kernel had run: 201 × "Deleted inode has zero
  dtime". After the new one: clean.
- **Allocator and counters.** `alloc_block`'s group bound subtracts
  `first_data_block` (the phase-0 finding: the last bit of a full group
  named one block past the image), and `bg_used_dirs_count` is kept by
  mkdir/rmdir.
- **Owners and sizes.** uid/gid are 32 bits in both directions, through the
  osd2 high halves — which v6.12 uses unconditionally, so no feature is
  involved (§12.4 is decided). A regular file's size is read from both
  words. The stat ABI keeps its 32-bit size word; widening it is a phase-7
  syscall change. Files this driver writes cannot reach 4 GiB (the mapping
  stops at the doubly-indirect tree), so the high word is only ever read.
- **Error fidelity.** `ENOSPC` where the disk or the inode table is empty
  (create reported `ENOMEM`; a failed directory growth reported `EIO`),
  `EFBIG` past the mapping, `EIO` only for device faults. A short write now
  reports exactly what reached the device: `writepage` leaves the inode
  describing the blocks it allocated and the size it really reached, and
  lowers the page's `dirty_to` to the persisted span for the generic layer.
  Fixing that path fixed three accounting bugs on it: blocks claimed inside
  a hole never updated `i_blocks`; blocks allocated by a failed page write
  were leaked; the in-memory size claimed bytes the disk never took.
- **Syscall layer.** `sys_err` passes VFS errnos through (they are the
  ABI's numbers); its switch is over the enum with no default, so a new code
  that is not passed on fails the build. `stat` and `chmod` report the
  walk's real error instead of `ENOENT` for everything. `read` and `write`
  release the description reference on their error exits; they leaked it.
- **GPT.** Both checksums are verified before any entry is believed — the
  header over its `HeaderSize` bytes with the CRC field zeroed, and the
  whole entry array — on a header that also satisfies the geometry rules
  (`MyLBA`, header size, entry size and count).
- **Tests.** Boot count 14576 → 15099 assertions. The oracle gained two
  invariants (A10 directory count, A11 zeroed free inodes), a corrected A8
  for sparse files, and cases for every item above; `test_gpt` covers the
  label parser with a table-driven CRC as independent oracle. The extended
  suite was run once against the old driver: every new case fails on the
  assertion it was written for. The test `mkfs` itself was leaving copies of
  the root inode in "free" slots, which A11 exposed.
- **Host-tool compatibility**, the risk this phase named, re-verified in
  both directions with `debugfs`: ids AetherOS writes read back correctly
  on the host and ids the host writes read back correctly in AetherOS;
  `e2fsck` is clean after a login session.
- **Verified:** 15099 run, 0 failed on the AHCI and USB legs; userland
  session test passes.
- **Still open from this phase:** the external attribute block of a deleted
  file is not released (nothing here creates one; a host image that did
  would leak it); a directory another kernel hashed is grown linearly,
  leaving its index stale for e2fsck to rebuild; a corrupt primary GPT
  header is refused rather than recovered from the backup; the full-
  indirect-block branch of directory growth (`EFBIG`) and the syscall-layer
  changes have no unit test — the userland session is what covers them.

**Phase 2 — path resolution + dcache.** Introduce the walk cursor
(start node + remaining string, cred attached), single resolve for
O_CREAT (drop the second walk), and the dent cache: (parent, name) →
node-or-negative, hash + global LRU with caps, invalidate hooks in every
mutator (create instantiates, unlink flips negative, rename moves).
Tests: repeated-path lookup issues zero `lookup` ops (counter assert like
`stat_reads`); negative caching measured; torture: unlink-vs-walk races
under the per-directory mutex. Risks: cache coherence bugs surface as
stale names — the invalidation hooks are the review focus; keep the cache
correct-but-small rather than clever.

*Status: **implemented** (2026-12-02).*

- **What it is.** A name cache per superblock: (directory, name) maps to
  the node it names, or to a remembered miss.  Entries hold a reference
  on the directory and, when positive, on the node; at most 512 per
  superblock, the least recently used dropped first.  They are keyed by
  the parent NODE, not arranged as a tree of dentries the way 10.2
  sketches: when a directory is renamed, nothing below it has to be found
  and fixed, and dropping an entry is no tree surgery.  No RCU and no
  lockless walk; the VFS mutex covers all of it, which is phase 4's
  problem to change.
- **The walk is a position.** `vfs_walk_start` walks down to the
  directory of the path's final name and holds it, with the name and the
  caller's credentials; `vfs_walk_name` resolves the name in it.  So
  `open(O_CREAT)` resolves a path once: the lookup that found the name
  missing was made in the directory it is created in.  It used to walk the
  path a second time — three lookups handed to the filesystem where there
  is one.  The five operations that change a name each began with the same
  "walk to the parent, refuse the root, require write and search"; that is
  one helper now.
- **The hooks.** Each operation that changes a name updates the cache
  once it has succeeded, in the core, which is the only caller of those
  operations: create and `open(O_CREAT)` remember the node; mkdir forgets
  a remembered miss; unlink turns the name into a miss; rmdir does that
  and drops every name cached under the directory, since they hold a
  reference on it; rename forgets both names, which needs no special case
  for a rename onto itself.  Two guards stand behind the hooks: the search
  check on a directory is made before its entries are consulted, and an
  entry found holding a dead node is dropped, not returned.  A run with
  the unlink and rename hooks deliberately disabled fails the [vfs],
  [cache] and [dcache] suites.
- **Two resolution defects fixed**, both on this phase's test list:
  - `file/` and `file/.` resolved to the file, and `unlink("file/")`
    deleted it.  A trailing separator now means a directory: ENOTDIR for a
    file in lookups, stat, unlink and rename; a directory keeps its
    separators; creating `name/` is EISDIR.
  - A path too long to resolve was cut to fit, and a component's length
    wrapped at 256, so a 257-character name was searched for under its
    first character.  Both are ENAMETOOLONG.  (The "overflow guard" meant
    to catch the first could never fire: a cut path always fit.)
- **A bug the hooks exposed, older than this phase.** The inode cache
  handed out dead nodes.  Unlink a file while a descriptor holds it open
  and its node stays in the cache, dead, until the last close.  The next
  file created takes the same inode number, and `vfs_node_iget` returned
  the old node for it: the new file was the old one, with its size and its
  cached pages — one byte written to it read back as four, `bAAA`.  The
  cache is now searched by number for live nodes only.  Nothing about
  names was involved; what surfaced it was the mutation run above.
- **Measured.** A boot hands the filesystem 569 names to look up in their
  directory and answers 602 from memory (printed at the end of every boot).
  The misses are mostly names seen once — the suites create hundreds of
  distinct files — and the hits repeated paths.  This phase removes no
  device I/O, since after phase 3 a lookup no longer reached the device;
  what it removes is the directory scan, which was CPU.  Boot I/O reads
  453 → 465 sectors and writes 4,324 → 4,832 only because the new suite
  creates and deletes files of its own.
- **Tests.** Boot count 20632 → 21300.  `test_dcache` covers names
  answered from memory with zero filesystem lookups, remembered misses,
  every hook, the search check before the cache, the single resolution,
  the cap and eviction, trailing separators, names too long, and the
  still-open deleted file.  The hooks are judged by the reference an entry
  holds — whether the dead node left the inode cache — because the walk
  refuses a dead node whether or not a hook ran.
- **The [sched] failure on the USB leg was the test's own race.** One
  boot in 51 failed `sleeper_resumed == 0U`: the sched suite kills a
  thread while it sleeps and asserts the code after its sleep never ran.
  Every interleaving of `sched_kill` against a sleeper traced out safe,
  and the failure's shape — no diagnostic from the kill, boot otherwise
  green — left one candidate: delaying the kill by 100 ms reproduced it
  on every boot.  The counter started when the victim flagged itself,
  and the test had to observe the flag, yield eight times, and reach
  `sched_kill` inside the victim's 40 ms sleep; on a 2-CPU TCG boot a
  vCPU can stall longer than that, the victim woke legitimately, ran the
  "unreachable" code, and the kill landed on a thread that had already
  exited.  The victim now cycles its 40 ms sleep forever, counting
  completed cycles, and the test requires the count to freeze after the
  kill — a kill landing mid-cycle concedes the one cycle the victim is
  already in, where a resurrection cycles every 40 ms.  The same
  artificial delay that failed the old test on every boot now passes,
  and the count is 21301.  (The 25-per-tree soaks before the fix were
  clean, which is what made a test window look like a scheduler
  intermittent.)
- **Not in this phase.**  The plan's torture test, unlink against walk
  under the per-directory mutex, waits for phase 4: under one mutex there
  is no race to run.  `..` is still collapsed in the string before the
  walk, so `/file/..` resolves to the parent where POSIX would say
  ENOTDIR.  And a descriptor left open on a deleted file is still a
  hazard of its own: unlink frees the file's blocks at once, so a write
  through that descriptor lands in blocks that may already belong to
  someone else (10.3 defers the last-put work that would fix it).

**Phase 3 — metadata via page cache.** Map inode-table blocks, bitmaps,
BGD blocks, and the superblock through the directory-mapping pattern that
already exists (`dir_block_data` + dirty); delete `fs->scratch` and the
per-call PMM bounce pages; batch bitmap/BGD/super dirty state with one
writeback point per op instead of four synchronous writes (write-through
semantics preserved — this phase only changes *what is re-read*, not when
data hits disk). Tests: allocation counters (device-write count per
create drops); crash-cut still green because ordering is unchanged in
call order. Risks: medium — the subtle part is keeping write-through
ordering while reads come from cache; the write journal verifies.

*Status: **implemented** (2026-12-02).*

- **What it is.** A per-mount cache of up to 64 partition pages — PMM
  pages, which the device reads and writes in place — holding everything
  on the volume that is not file or directory data: the superblock, the
  group descriptors, both bitmaps, the inode table, and the blocks of
  block pointers. `fs->scratch` is gone, and so is the PMM page allocated
  for every raw block read and write; one bounce page per mount remains,
  for a directory's new block. This is not the "directory-mapping pattern"
  the paragraph above names: metadata got its own cache rather than
  sharing the data pages' global LRU, because it should not compete with
  file data for those 1024 pages and needs a dirty bitmap to put
  neighbouring blocks of a page in one write.
- **Write-back is per operation.** Mutators edit the cache and mark
  blocks dirty; a wrapper around every entry point (`op_flush`) writes
  each dirty run back before returning, so a returned call is still on
  disk. The paragraph above is wrong where it says the phase "only
  changes what is re-read, not when data hits disk" and that "ordering
  is unchanged in call order". Within an operation, data blocks reach the
  device as each page is written and all of the metadata at the end. A
  cut inside an operation can therefore leave it partly applied — a file
  whose newest data reads back as a hole, blocks allocated but
  unreferenced — which is repairable, and the same class of state a cut
  between two fields produced before. The crash-cut harness that would
  measure it is phase 6's.
- **Pointer blocks are cached too**, which the paragraph did not list.
  They were the expensive part: every block of every page of a file past
  its direct blocks re-read its pointer block, four device reads per
  4 KiB page.
- **Directory entries are edited in place**, in the directory's own
  page-cache pages, instead of reading the block raw and dropping the
  cached copy afterwards.
- **Blocks are no longer zeroed at allocation.** Every caller writes the
  block it takes, in full, before anything can read it: the write path
  writes whole blocks and fills a partially written page with zeros
  wherever it has no block; new directory blocks are written whole; new
  pointer blocks are zeroed, and written to the device, before anything
  can name them. A block's cached copy from an earlier role is never
  consulted, since data is only read through the page cache and a block
  is zeroed in the cache by the time it becomes a pointer block again.
  No block is dropped from the cache when freed or allocated. The oracle
  now walks a block through each of those changes of role.
- **Measured**, on the AHCI and USB legs, identical across three boots:

  | | before | after |
  |---|---|---|
  | sectors read during boot | 30,345 | 453 |
  | sectors written during boot | 4,982 | 4,324 |

  Per operation on a warm ramblk image (device calls, read / written):

  | Operation | before | after |
  |---|---|---|
  | lookup, stat | 5 / 0 and 2 / 0 | 0 / 0 |
  | create | 14 / 6 | 0 / 4 |
  | write 4 KiB to a new file | 16 / 21 | 0 / 6 |
  | write 20 KiB | 79 / 101 | 1 / 24 |
  | unlink that file | 76 / 68 | 0 / 4 |

  Under QEMU the boot itself is about a second faster, 9 s to 8 s at the
  boot script's one-second granularity: the emulated disk answers in
  microseconds, so most of the boot was never I/O. On real hardware, where
  every read is a polled command, the gain should be larger; not measured.
- **Tests.** Boot count 15099 → 20632. The oracle asserts each
  operation's device cost; walks one block through its changes of role
  (pointer block, data block behind a hole, directory block); and writes,
  reads back and frees a file with 140 second-level pointer blocks — more
  than the cache holds pages, so the walk evicts pages it is reading
  through — with the oracle green at each step. `vfs_report_boot_io`
  prints the yardstick at the end of every boot. `test_cache`'s delete
  test compared node addresses across a free and read the freed node's
  fields; it compares attributes now.
- **What this leaves phase 4.** The cache has no locking of its own; the
  global VFS mutex is what makes it safe, so the locking split has to
  give it one before that mutex goes. Page 0 is pinned, because the
  superblock lives in it; the rest is least-recently-used, and there are
  no cache statistics. The split's stated precondition — the scratch
  buffer and the raw metadata writes gone — is met; the lost-timer bug is
  the remaining one.

**Phase 4 — locking split.** Replace the global mutex with per-sb mutex
(+ the directory single-flight from phase 2, + page/hash spinlocks
already present). Write the lock-order header comment; add the torture
matrix (2 threads × mixed ops × N minutes, ktest). Risks: high — this is
where latent races in ext2's cached-attribute updates appear; the phase-0
mutex fix is the reason it's attempted at all. Acceptance: torture green
across ≥100 boots; no correctness oracle regressions.

**Phase 5 — block layer.** bio with page-vec and `end_io`; request pool
with tags and busy-return; device registry (capacity, block size, flush
capability, partition remap); drivers converted (AHCI IRQ first —
simplest ring; NVMe; USB last, and even permanently-polling USB is
acceptable behind the contract if IRQs prove impractical); blocking
façade (`bio_submit_wait`) for unconverted callers; remove the
IRQs-off-across-transaction pattern. Tests: bio unit suite on ramblk
(merge/split/remap/flush ordering via the write journal); boot legs on
all three drivers. Risks: driver bring-up time; contract violations
(sleeping in submit) — add contract asserts.

**Phase 6 — writeback + fsync.** Page dirty state with per-mapping dirty
query (the tag idea: one bitmap per mapping suffices), `writepages`
batching, flusher thread (interval + threshold + fsync-triggered),
`fsync`/`fdatasync` syscalls, per-fd error cursor. Tests: crash-cut suite
moves from "call-order" to "fsync-boundary" semantics — fsynced data
always recoverable at every cut; ENOSPC/fault-injected writeback surfaces
errors exactly once per fd. Risks: semantic — userland tests assumed
write-through; stage with a mount flag (`sync`) to bisect failures.

**Phase 7 — syscall surface.** Mechanical, each item independently
testable: lseek (kernel `vfs_file_seek` already exists), dup/dup2/fcntl
(needs growable fd table), fstat/fchmod (kernel fns exist), cookie-based
directory iteration with the text `listdir` kept as a shim during
transition, umask + open mode honored, O_EXCL. Risks: ABI churn for
userland — coordinate libc + /bin programs in the same change sets.

**Phase 8 — mount table + ramfs.** Runtime mount/umount (per-sb
teardown path: flush dirty, evict nodes, kill_sb), `/tmp` as tmpfs
(the registry's payoff and the VFS-split acceptance test), root selection
via explicit boot parameter or partition-type GUID instead of the content
probe. Tests: mount/umount stress; tmpfs filled to cap; registry
unit test. Risks: lifecycle bugs in teardown — the deferred-put
discipline from §10.3 is the mitigation.

**Phase 9 — mmap.** Read-only file mappings over `readpage` first (VMA
per mapping, fault → page cache, fault-around optional), then MAP_SHARED
writes with dirty-on-fault; truncate unmaps (TLB shootdown exists).
Risks: MM interaction is the widest-blast-radius change in the plan;
read-only first bounds it.

**Phase 10 — journal (optional, decide by evidence).** Only if crash-cut
testing of phase-6 writeback shows unacceptable repair windows: a minimal
WAL (descriptor + entries + commit per transaction, checksums, revoke on
free-and-realloc) with the flush op from phase 5 for the commit barrier.
Goal: metadata-only atomicity at ext2's cost profile, not jbd2's feature
set. Risks: large; the phase-6 sync-flag escape hatch stays available.

## 12. Unresolved questions

1. **Timestamps**: no RTC exists. Boot-time epoch from... the hypervisor?
  A compiled-in default? Needed for any build tool / package-like
  userland; blocks atime/mtime/ctime work. (Linux gives every inode
  `a/m/ctime`; ext2 stores seconds.)
2. **Deferred-destruction context**: adopt a task-work-style hook at
  syscall return, a dedicated kernel thread, or keep the `dead`-flag
  re-verify pattern into the per-sb-lock world? Decided per phase 4's
  experience.
3. **USB MSC interrupts**: whether xHCI IRQ delivery is feasible for the
  BOT transactions, or USB stays polling behind the async contract
  permanently.
4. **ext2 on-disk compat**: adopt RO_COMPAT 32-bit uids and
   `i_dir_acl`-high sizes now (host-tool compatible), or fix AetherOS's
   ABI to 16/32-bit fields and stay with mke2fs defaults? (Phase 1 must
   pick.) — *Decided in phase 1, and the premise was wrong:* 32-bit
   uid/gid is not a feature at all. v6.12 reads and writes the osd2 high
   halves unconditionally (fs/ext2/inode.c, short of a `nouid32` mount
   option), so truncating to 16 bits was simply a bug. The driver now uses
   both halves and reads `i_dir_acl` as the size-high word of a regular
   file; the stat ABI keeps a 32-bit size until phase 7.
5. **Writeback or write-through-by-default**: whether the sync mount flag
  should be the default during a long soak period after phase 6.
6. **Negative-dentry LRU cost**: cap policy (count vs bytes) and whether
  referenced-again dents should age (DCACHE_REFERENCED-style second
  chance) — decide from torture metrics.
7. **DIO**: excluded until mmap exists; revisit if a workload (network
  stack? database-ish userland toy?) justifies it.
8. **Second block filesystem**: ext4 read-only compatibility (feature
  gate from phase 1 makes detection reliable) vs a native simple fs —
  explicitly out of scope for this roadmap but the registry allows it.
