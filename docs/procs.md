# Procfs and mount-aware VFS implementation plan

Status: design proposal, not yet implemented  
Repository baseline: `92181a0` (`master`)  
Research date: 2026-11-19

## 1. Outcome

Add a read-only procfs mounted at `/proc`, backed by a small mount-aware VFS
interface rather than by `/proc` conditionals in the existing ext2 wrapper. The
first useful version will provide:

```text
/proc/
  meminfo
  mounts
  uptime
  <pid>/
    status
```

`ps` will enumerate numeric directories and read each `status` file. `free`
will parse `meminfo`. The old `SYS_PS` and `SYS_MEMINFO` calls will remain for
one migration phase and then be removed after all in-tree callers and tests use
procfs.

This project should not add `/proc/diskinfo`. Linux obtains capacity and free
space through `statfs(2)`/`statvfs(3)`, not procfs. AetherOS should keep
`SYS_DISKINFO` until it has a real `statfs` syscall; `/proc/mounts` will report
mount topology only.

Before this work begins, fix the known intermittent lost-progress bug in the
mutex block/wake path. The global VFS mutex already exercises that path and
fails roughly once per 15-20 boots. Building another filesystem on an unstable
blocking primitive would make failures harder to attribute.
*(Fixed 2026-11-24, storage phase 0: the timer could preempt a sleeper that
had stored `THREAD_BLOCKED` but not yet released the mutex's internal
spinlock, parking it off-CPU with the spinlock held — see the resolution
note in docs/audit-2026-08-14.md. Mutex publication now runs under
`spinlock_acquire_irqsave`.)*

## 2. Research findings

### 2.1 What to copy from Linux

Linux procfs is a pseudo-filesystem: entries represent live kernel state rather
than stored blocks. It is mounted like another filesystem and reached through
normal `open`, `read`, directory iteration, and `stat` operations. The kernel's
procfs documentation describes it as an interface to internal kernel data and
organizes global and per-process information in a hierarchy ([Linux procfs
documentation](https://docs.kernel.org/filesystems/proc.html)).

The Linux VFS separates four concepts: a mounted filesystem/superblock, a named
object (dentry), an object with metadata (inode), and an open file description
with an offset and operation table ([Linux VFS
overview](https://docs.kernel.org/filesystems/vfs.html)). AetherOS does not need
Linux's dentry cache, inode cache, namespace machinery, or full object model,
but it does need the same two boundaries:

1. path resolution selects a mount and produces a backend object;
2. an open description stores that object, its current offset, backend-private
   state, and operations.

Linux's `seq_file` exists because generated files must behave correctly across
short and repeated reads. It tracks position and formats iterated kernel data
without assuming one read consumes the whole file ([`seq_file`
documentation](https://docs.kernel.org/filesystems/seq_file.html)). AetherOS's
first procfs is bounded enough to use a simpler equivalent: generate an
immutable, bounded snapshot when a file is opened and serve slices of that
snapshot according to the open file's offset. This gives correct partial-read
and EOF behavior without implementing a general iterator framework. A
`seq_file`-style iterator can be added later for unbounded tables.

Linux creates per-PID entries dynamically and takes task references while
working with them; its implementation checks again for tasks disappearing
during lookup and iteration ([Linux `fs/proc/base.c`](https://github.com/torvalds/linux/blob/master/fs/proc/base.c)).
AetherOS already has `process_find_ref()`/`process_put()`. Procfs must use those
APIs and never retain an unreferenced `struct process *`.

Relevant format and security conclusions are:

- `/proc/meminfo` is line-oriented `Name: value unit` data, conventionally in
  kB. Only fields AetherOS can measure honestly should be emitted
  ([`proc_meminfo(5)`](https://man7.org/linux/man-pages/man5/proc_meminfo.5.html)).
- `/proc/uptime` contains uptime and aggregate idle time in seconds
  ([`proc_uptime(5)`](https://man7.org/linux/man-pages/man5/proc_uptime.5.html)).
- `/proc/<pid>/status` is deliberately human-readable, with one labeled field
  per line ([`proc_pid_status(5)`](https://man7.org/linux/man-pages/man5/proc_pid_status.5.html)).
- Linux supports `hidepid` because command lines and process metadata can leak
  information between users. Modes 1 and 2 restrict or hide other users'
  process directories ([procfs mount-option
  documentation](https://docs.kernel.org/filesystems/proc.html#mount-options)).
- Linux command lines are NUL-separated rather than newline- or space-separated
  ([`proc_pid_cmdline(5)`](https://man7.org/linux/man-pages/man5/proc_pid_cmdline.5.html)).
  AetherOS currently discards its kernel copy of `argv` after constructing the
  child stack, so it cannot implement this file safely yet.
- `/proc/mounts` describes mounted filesystems, using the `fstab`-style format
  ([`proc_pid_mounts(5)`](https://man7.org/linux/man-pages/man5/proc_pid_mounts.5.html)).

### 2.2 Current AetherOS constraints

The present `kernel/fs/vfs.c` is an ext2-specific policy layer, not a
multi-filesystem VFS:

- `s_root_fs` is the sole filesystem instance and public VFS functions call
  `ext2_*` directly.
- `vfs_file_t` contains only `inode` and `offset`; there is no mount, operation
  table, open-private state, or release callback.
- `VFS_MAX_OPEN` is a 16-entry system-wide table. Process descriptors merely
  store an integer index into it.
- permission traversal, mutation checks, `stat`, `chdir`, and all metadata
  paths assume ext2 inode numbers.
- one global mutex covers the open table, path resolution, permission checks,
  ext2 scratch state, and synchronous device I/O.
- `listdir` is a custom path syscall returning newline-delimited names, not
  POSIX `getdents`; procfs must support it for current userland.
- `vfs_listdir` currently returns an unsigned count and uses zero for both an
  empty directory and failure. The backend-neutral interface should use a
  signed result so errors survive dispatch and empty directories remain valid.
- open permissions are checked by `sys_open` using one path lookup, followed by
  a second lookup in `vfs_open_ex`. This is the same class of time-of-check /
  time-of-use problem previously fixed in the exec path.
- `ext2_stat_t` is incorrectly exposed as the VFS-wide stat representation.
- the generated disk and USB images do not currently contain a `/proc` mount
  point.

Useful existing foundations are:

- normalized absolute paths and per-process current directories already exist;
- process objects have reference counting, PID, PPID, credentials, name, and
  exit state;
- PMM totals/free pages, online CPU count, calibrated TSC, ext2 capacity, and
  mount-device selection are already known in the kernel;
- user programs already consume files with repeated `read()` calls until EOF;
- kernel, SMP stress, boot, and scripted userland tests are available.

## 3. Scope

### 3.1 Version-one goals

- Two boot-time mounts: the ext2 root and read-only procfs at `/proc`.
- Component-boundary, longest-prefix mount routing.
- A backend operation table used by both ext2 and procfs.
- Generic lookup metadata and permission checks in VFS, including an atomic
  permission-check/open sequence.
- Correct `open`/short-read/repeated-read/EOF/close behavior for generated
  files.
- Dynamic root and per-PID directory listings through the existing `listdir`
  ABI.
- Safe process enumeration while processes concurrently spawn, exit, and reap.
- Migration of `ps` and `free` with no output regression required by CI.
- No persistent writes under `/proc`.

### 3.2 Explicit non-goals

- No user-facing `mount(2)` or `umount(2)` in this change. Mounts are installed
  once during boot and immutable afterward.
- No Linux-compatible dentry/inode cache, mount namespaces, bind mounts,
  polling, or writable `/proc/sys` controls.
- No `getdents`, `lseek`, `dup`, or descriptor inheritance refactor unless a
  prerequisite bug forces it. The design must leave room for them.
- No `/proc/<pid>/cmdline` until spawn retains a bounded canonical argument
  image.
- No `/proc/<pid>/fd` until open descriptions are reference counted and VFS has
  symlink/readlink semantics. Numeric entries without meaningful targets would
  be misleading.
- No `/proc/cpuinfo` until CPUID discovery is exposed through a stable kernel
  API rather than duplicated inside procfs.
- No promise of byte-for-byte Linux output. Field names selected from Linux
  should keep Linux units and meanings.

## 4. Proposed architecture

### 4.1 VFS objects

Move generic metadata to `kernel/fs/vfs.h` (or a new
`kernel/fs/vfs_types.h`) and stop exposing `ext2_stat_t` above the ext2 adapter:

```c
typedef struct {
    uint16_t mode;
    uint16_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint64_t size;
    uint32_t mtime;
} vfs_stat_t;

typedef struct {
    uint64_t id;              /* ext2 inode or procfs node cookie */
} vfs_node_t;

struct vfs_ops {
    int     (*lookup)(void *fs, const char *relative, vfs_node_t *out);
    int     (*getattr)(void *fs, vfs_node_t node, vfs_stat_t *out);
    int     (*open)(void *fs, vfs_node_t node, int flags, void **private_out);
    int64_t (*read)(void *fs, vfs_node_t node, void *private_data,
                    uint64_t offset, void *buf, uint32_t size);
    int64_t (*write)(void *fs, vfs_node_t node, void *private_data,
                     uint64_t offset, const void *buf, uint32_t size);
    void    (*release)(void *fs, vfs_node_t node, void *private_data);
    int     (*listdir)(void *fs, vfs_node_t node,
                       char *buf, uint32_t size, uint32_t flags);

    /* Namespace mutations remain path-oriented for now. */
    int (*create)(void *fs, const char *relative, uint32_t uid, uint32_t gid,
                  vfs_node_t *out);
    int (*mkdir)(void *fs, const char *relative, uint32_t uid, uint32_t gid);
    int (*unlink)(void *fs, const char *relative);
    int (*rmdir)(void *fs, const char *relative);
    int (*rename)(void *fs, const char *old_relative,
                  const char *new_relative);
    int (*chmod)(void *fs, vfs_node_t node, uint16_t mode);
    int (*chown)(void *fs, vfs_node_t node, uint32_t uid, uint32_t gid);
};
```

Unsupported callbacks return `-EROFS` for namespace/data mutation on a
read-only filesystem and `-ENOSYS` only for an operation genuinely absent from
the kernel. Introduce shared symbolic errno constants instead of adding more
literal `-1`, `-2`, and `-13` values.

An installed mount records:

```c
struct vfs_mount {
    bool in_use;
    char target[256];          /* "/" or "/proc" */
    char source[32];           /* e.g. "ahci0p0", "proc" */
    char fs_name[16];          /* "ext2", "proc" */
    uint32_t flags;            /* VFS_MOUNT_RDONLY */
    const struct vfs_ops *ops;
    void *fs;
};
```

Use a fixed table (eight entries is sufficient) because there is no runtime
mount syscall. Mount installation must validate that the target is normalized,
absolute, and is an existing directory in the parent mount. `/` is the one
special bootstrap mount.

An open file becomes:

```c
struct vfs_file {
    bool in_use;
    struct vfs_mount *mount;
    vfs_node_t node;
    uint64_t offset;
    int flags;
    void *private_data;
};
```

This is still a bounded global open table, but it provides the correct boundary
for a later reference-counted open-file-description refactor. `vfs_close` must
invoke `release` before clearing the slot.

### 4.2 Path and mount resolution

Keep normalization in one generic function, but make truncation an error rather
than silently returning a valid prefix. Given a normalized absolute path:

1. choose the longest mount target that matches on a path-component boundary;
2. remove that prefix;
3. present the backend with `/` for its root or an absolute path relative to
   that root.

Examples:

| Path | Mount | Backend-relative path |
|---|---|---|
| `/etc/passwd` | `/` | `/etc/passwd` |
| `/proc` | `/proc` | `/` |
| `/proc/12/status` | `/proc` | `/12/status` |
| `/procx/file` | `/` | `/procx/file` |

The `/proc` directory will be created in both image-building scripts. Requiring
a real mount point matches normal Unix mount behavior and makes `ls /` show
`proc` without inventing directory-entry overlay merging. An older image that
lacks the mount point should log a clear warning and continue booting without
procfs; release/test images must treat failure to mount procfs as a test failure.

`rename` across two mounts returns `-EXDEV`. Traversal checks must resolve each
directory prefix through the mount table, so `/proc/<pid>/status` checks `/`,
then the procfs root, then the PID directory. Mutation helpers operate only
within the selected mount and reject read-only mounts before calling a backend.

### 4.3 Ext2 adapter

Preserve the ext2 implementation and add an adapter rather than rewriting its
block/inode code:

- `lookup` calls `ext2_lookup` and stores the inode in `vfs_node_t.id`.
- `getattr`, `read`, `write`, and `listdir` delegate by inode.
- namespace mutation callbacks delegate using backend-relative paths.
- add inode-based chmod if necessary so VFS does not perform a second path
  lookup after permission checking.
- ext2 `open` sets no private state; `release` is a no-op.

First land this adapter with only the root mount and require all existing VFS,
permission, setuid, and userland tests to remain unchanged. That isolates VFS
regressions from procfs errors.

Move the existing open permission check from `sys_open` into the generic VFS
open transaction: resolve once, obtain metadata for that same node, check the
caller's requested access, strip set-ID bits on a writable open when required,
and open that node. This removes the current path-swap window.

### 4.4 Procfs node model

Procfs has no persistent inode allocator. Encode a node kind and optional PID in
the 64-bit node cookie:

```text
bits 63..56  node kind
bits 31..0   PID (zero for global nodes)
```

Initial kinds are root directory, `meminfo`, `mounts`, `uptime`, PID directory,
and PID `status`. Lookup parses complete components strictly:

- decimal PID components only, with overflow detection;
- no sign, whitespace, partial numeric parse, or leading path suffix;
- PID must exist when looked up;
- only the fixed child `status` exists below a PID directory.

Metadata policy:

| Node | Mode | Owner |
|---|---:|---|
| `/proc` | `0555` directory | root |
| global files | `0444` regular | root |
| `/proc/<pid>` | `0555` directory | process real UID/GID |
| `/proc/<pid>/status` | `0444` regular | process real UID/GID |

The permission values above are the visible permission bits. `getattr` must
also include `S_IFDIR` or `S_IFREG` in `mode`, and generated regular files
report size zero for Linux-like pseudo-file semantics; callers must read until
EOF rather than trust `st_size`.

Version one intentionally exposes only the same minimal fields already visible
through `ps`: name, PID, PPID, IDs, and coarse state. It exposes no arguments,
environment, memory contents, or descriptor targets. If sensitive per-process
files are added later, make them `0400`/`0500` and permit only the owner or
effective-root; add a `hidepid`-like policy before exposing command lines.

### 4.5 Generated-file reads

On opening a proc regular file, allocate a bounded snapshot object:

```c
struct proc_snapshot {
    uint32_t length;
    char data[];
};
```

Use a small bounded kernel writer (`append_string`, `append_char`,
`append_u64_dec`) that always tracks overflow. Do not use unbounded formatting,
and never copy unused heap bytes to userspace. Set per-file maxima explicitly:

- `meminfo`: 512 bytes;
- `uptime`: 64 bytes;
- `mounts`: 1 KiB with the initial fixed mount limit;
- PID `status`: 512 bytes.

`read` returns `min(request, length - offset)`, advances the generic VFS offset,
and returns zero at EOF. `release` frees the snapshot. Reopening produces fresh
data. This snapshot-on-open choice provides internally consistent partial reads
and prevents a PID-reuse mix within one open descriptor. It is intentionally
simpler than Linux `seq_file`; switch to an iterator only when an entry can
exceed a known small bound.

For a per-PID snapshot:

1. call `process_find_ref(pid)`;
2. copy/format only fields that remain valid while that reference is held;
3. do not hold `proc_table_lock` while allocating or formatting;
4. call `process_put()` on every success and error path.

The generated snapshot need not retain the process reference after formatting.
If the process exits after open, the already-open file remains readable as a
snapshot; a new lookup reflects current state. This is a documented AetherOS
semantic and avoids descriptors pinning process objects indefinitely.

Add a process snapshot API for directory enumeration instead of exposing
`s_procs[]` or its lock. It should copy at most `MAX_PROCS` PID values (or small
public records) under `proc_table_lock`, release the spinlock, sort by PID if
stable output is desired, and format outside the lock. Never allocate, call
VFS, or copy to userspace while holding that spinlock.

Likewise, add `pmm_stats_snapshot(total, free)` that acquires the PMM lock once.
The current separate `pmm_total_pages()` and `pmm_free_pages()` accessors read
shared counters without locking, and two calls need not describe one coherent
instant on SMP. `meminfo` should format a single locked snapshot.

### 4.6 File contents

`/proc/meminfo` initially reports only measurable values:

```text
MemTotal:        <pmm_total_pages * 4> kB
MemFree:         <pmm_free_pages * 4> kB
MemAvailable:    <same as MemFree initially> kB
```

Document that `MemAvailable == MemFree` until reclaimable caches exist. Do not
invent `Cached`, `Buffers`, or swap figures.

`/proc/uptime` uses the calibrated TSC, not `sched_ticks()`: scheduler ticks are
summed across CPUs and therefore are not wall time. Record a BSP boot-time TSC
after calibration and expose a monotonic milliseconds helper. Emit two
fixed-point values as Linux does. The second value may be `0.00` in version one
only if it is documented as unavailable; a better follow-up is per-CPU idle
entry/exit accounting and an aggregate idle-time snapshot.

`/proc/mounts` initially emits, for example:

```text
ahci0p0 / ext2 rw 0 0
proc /proc proc ro 0 0
```

The root source string must come from the device/partition actually selected by
`try_mount_root`, not be hard-coded to `/dev/sda0`. Because mounts are immutable
after initialization, procfs can safely snapshot the fixed table without a
recursive VFS lock. If runtime mount changes are later introduced, add mount
object references and a dedicated mount-table lock before allowing them.

`/proc/<pid>/status` initially uses:

```text
Name:   shell
State:  R
Pid:    2
PPid:   1
Uid:    0 0 0
Gid:    0 0 0
```

The three ID values are real, effective, and saved IDs. Use `Z` for an exited
process that is still present as a zombie and `R` for a live process until the
scheduler exposes a race-safe finer state snapshot. Do not dereference a thread
pointer merely to print its state: thread lifetime is separate from process
lifetime.

### 4.7 Locking and lifetime rules

For the first implementation, retain the global VFS mutex to serialize open
table access and ext2's shared scratch buffer. Keep callbacks non-recursive:
procfs must not call public `vfs_*` entry points while invoked by VFS. Provide a
read-only mount-table snapshot helper that does not reacquire the VFS mutex.

Required lock ordering is:

```text
VFS mutex -> proc_table_lock (brief process lookup/snapshot only)
VFS mutex -> PMM lock (existing meminfo counters)
```

Audit the tree for the reverse orders before landing procfs. In particular, no
code may hold `proc_table_lock` while closing a descriptor or calling VFS.
Snapshot generation must not sleep while holding a spinlock.

After procfs is stable, a separate performance change can split the global VFS
mutex into an open-table lock and per-mount locks. Do not combine that lock
redesign with initial procfs unless testing proves it necessary.

## 5. Implementation sequence

Each phase should be independently buildable and reviewable.

### Phase 0: stabilize the prerequisite

1. Instrument every writer of `thread->state`, as recommended by the existing
   audit, and fix the mutex lost-progress invariant.
2. Add a focused repeated mutex contention test that fails with diagnostics
   instead of timing out.
3. Require at least 20 repeated SMP boots plus thousands of in-boot contention
   rounds with no stranded blocked thread before proceeding.

Exit criterion: no thread can be `THREAD_BLOCKED` while absent from every wait
structure and the run queue; existing VFS stress is stable.

### Phase 1: make the existing VFS backend-neutral

1. Add symbolic kernel errno definitions and generic `vfs_stat_t`.
2. Add `vfs_node_t`, `vfs_ops`, `vfs_mount`, and the expanded `vfs_file`.
3. Implement the ext2 adapter; register it as the root mount.
4. Convert every public VFS operation to dispatch through the root mount.
5. Move permission checking into the same lookup/open transaction.
6. Ensure `release` runs on close and on every failed user-FD allocation path.
7. Make the internal/public VFS directory-list result signed and propagate
   backend errors through the already-signed syscall/libc return value.
8. Preserve existing successful syscall and userland behavior.

Exit criterion: only the adapter calls `ext2_*`; all current tests pass with no
procfs code linked.

### Phase 2: add mount routing

1. Implement mount installation and component-aware longest-prefix selection.
2. Validate an existing directory mount target and make mounts boot-immutable.
3. Route lookup, stat, open, listdir, chdir, and mutation through the selected
   mount.
4. Return `-EXDEV` for cross-mount rename and `-EROFS` for proc mutation.
5. Add `/proc` to `scripts/make-disk.sh` and `scripts/make-usb.sh`.
6. Store the selected root device/partition label for `/proc/mounts`.

Exit criterion: mount-routing unit tests cover `/proc`, `/proc/...`, `/procx`,
relative paths from `/proc`, normalization, missing mountpoints, and cross-mount
operations.

### Phase 3: implement procfs global nodes

1. Add `kernel/fs/procfs.c` and `kernel/fs/procfs.h`.
2. Implement fixed-node lookup, metadata, directory listing, snapshot open/read,
   and release.
3. Implement `meminfo`, `mounts`, and TSC-based `uptime` generators.
4. Mount procfs after root VFS initialization and before kernel tests/userland.
5. Add procfs sources to the Makefile.

Exit criterion: `cat` can read every global file in 1-byte, small-chunk, and
large-buffer patterns with identical concatenated output and correct EOF.

### Phase 4: add per-process nodes

1. Add bounded process enumeration/snapshot APIs to `process.c` without exposing
   the process table.
2. Implement numeric PID lookup and dynamic root listings.
3. Implement PID directory listing and `status` generation using process refs.
4. Define zombie/open-snapshot/PID-reuse behavior in comments and tests.
5. Add SMP stress that repeatedly lists/opens status files while workers spawn,
   exit, and are reaped.

Exit criterion: no UAF, leak, stale-PID alias, lock inversion, or malformed
listing under concurrent churn.

### Phase 5: migrate userland

1. Rewrite `free` to open and parse named fields from `/proc/meminfo`; ignore
   unknown fields so procfs can grow without breaking it.
2. Rewrite `ps` to list `/proc`, accept numeric names only, open each `status`,
   and tolerate a process disappearing between listing and open.
3. Preserve the current headings/output expected by scripts.
4. Extend the QEMU userland test with direct `cat` checks and migrated commands.
5. Mark `ps_list()` and `meminfo()` wrappers deprecated, then remove wrappers,
   syscall numbers, and kernel handlers after the migration phase is green.
6. Keep `diskinfo()`/`SYS_DISKINFO` until `statfs` exists.

Exit criterion: a source search finds no in-tree users of `SYS_PS` or
`SYS_MEMINFO`, and removing their handlers does not change test results.

### Phase 6: follow-on capabilities

In recommended order:

1. `statfs(2)` and migrate `df`, then remove `SYS_DISKINFO`.
2. Stable CPU topology/CPUID API and `/proc/cpuinfo`.
3. Retain a bounded NUL-separated argv image at spawn and add owner/root-only
   `/proc/<pid>/cmdline`.
4. Reference-counted open descriptions plus `dup`/`dup2`/`lseek`.
5. Symlinks/readlink, `/proc/self`, and meaningful `/proc/<pid>/fd` entries.
6. General generated-sequence helper if tables grow beyond bounded snapshots.
7. Runtime mount syscall, mount references, and synchronized unmount.

## 6. Expected file changes

| Area | Expected work |
|---|---|
| `kernel/fs/vfs.[ch]` | generic types, ops dispatch, mount routing, generic permission policy, open-private release |
| `kernel/fs/ext2/ext2.[ch]` or `ext2_vfs.c` | adapter and any missing inode-based metadata operations |
| `kernel/fs/procfs.[ch]` | procfs lookup, metadata, listing, snapshots, generators |
| `kernel/core/process.[ch]` | bounded safe process enumeration/snapshot API |
| `kernel/mm/pmm.[ch]` | coherent locked total/free statistics snapshot |
| `kernel/arch/x86_64/apic.[ch]` | monotonic time-since-boot helper or boot TSC epoch |
| `kernel/init/main.c` | procfs mount ordering and failure logging |
| `kernel/syscall/syscall.c` | preserve VFS errno; later remove PS/MEMINFO handlers |
| `include/os/errno.h` | shared symbolic errno values, if adopted by libc too |
| `user/bin/ps.c`, `free.c` | procfs consumers tolerant of races/unknown fields |
| image scripts | create the `/proc` mountpoint |
| `kernel/test/test_procfs.c` | focused VFS/procfs/lifetime/concurrency tests |
| `scripts/test-userland-qemu.sh` | end-to-end procfs and migrated-tool assertions |
| `Makefile`, test registries | compile and run new sources/tests |

## 7. Validation strategy

### 7.1 Functional kernel tests

- Root and PID directory listings contain exactly valid entries; `.`/`..`
  follow current `listdir` flags.
- Every node reports the correct type, mode, owner, and read-only behavior.
- Opening a directory for regular reads fails appropriately.
- Reads at offsets 0, middle, exact EOF, and beyond EOF behave correctly.
- Concatenating 1-byte reads equals one large read.
- Reopening `meminfo` observes a new snapshot after allocation/free activity.
- `/procx` and `/proc-old` never route to procfs.
- `/proc/0001` policy is explicit (recommended: accept and canonicalize to PID 1),
  while signs, overflow, and mixed alphanumeric names fail.
- `mkdir`, `creat`, write-open, unlink, rmdir, chmod/chown, and rename into procfs
  fail without mutating ext2.
- Cross-mount rename returns `EXDEV`.
- Relative lookup after `chdir("/proc")` works; `..` returns to root.

### 7.2 Lifetime, concurrency, and security tests

- Reap a process between root listing and status open: open may return ENOENT,
  never fault.
- Exit/reap after status open: the snapshot remains readable and close frees it.
- Reuse the PID after opening an old status file: old descriptor content never
  changes identity.
- Spawn/reap churn on multiple CPUs while repeatedly listing and opening status
  files.
- Run enough simultaneous opens to hit the global table limit; failure returns
  `EMFILE` and leaks neither snapshots nor process refs.
- Repeat open/read/close and compare PMM/heap high-water behavior after warm-up.
- Verify an unprivileged user cannot write any proc node and cannot access any
  future private PID node owned by another UID; root can read owner-only nodes.
- Fuzz normalized and overlong paths, numeric overflow, tiny listing buffers,
  and output-buffer boundaries.

### 7.3 Regression and end-to-end tests

Run, in order:

```sh
make
make disk iso
make boot-test
make userland-test
```

Extend the scripted session to verify at least:

```sh
/bin/cat /proc/meminfo
/bin/cat /proc/mounts
/bin/cat /proc/uptime
/bin/cat /proc/1/status
ps
free
/bin/ls /proc
```

Assertions should check field names and invariants rather than exact changing
values: total memory is nonzero, free does not exceed total, both mounts appear,
the login process PID/UID/name agree, and `ps` includes the shell. Continue to
fail on any panic, fault, or unhandled exception in the serial log.

Retain all ext2 permission, setuid, rename, large-directory, open/close leak,
and VFS SMP stress tests. Run a repeated-boot soak because the prerequisite
mutex defect is probabilistic and a single green boot is weak evidence.

## 8. Main risks and mitigations

| Risk | Mitigation |
|---|---|
| Existing mutex race strands VFS/proc readers | Fix and soak the scheduler invariant before Phase 1 |
| Ext2 regression during abstraction | Land ext2 adapter alone and keep behavior/tests unchanged before adding mounts |
| Mount prefix confusion (`/procx`) | Normalize once and require component-boundary longest-prefix matching |
| Process exits or PID is reused during access | Use references while generating and immutable per-open snapshots |
| Kernel data leak from oversized/partially filled buffers | Bounded writer, exact lengths, zero unused exposure, adversarial boundary tests |
| Permission TOCTOU | Perform lookup, metadata check, and backend open on the same node inside VFS |
| Deadlock from procfs calling VFS recursively | Backend callbacks never call public VFS; immutable mount snapshot for `mounts` |
| Misleading Linux compatibility | Emit only measurable fields with Linux meanings; document AetherOS-specific snapshot semantics |
| Global 16-open limit becomes visible to `ps` | Open one status at a time, close on every path, test exhaustion; refactor descriptions separately |
| Old images lack `/proc` | Graceful boot warning, but regenerate and enforce mountpoint in release/test images |

## 9. Completion criteria

The feature is complete when:

- ext2 and procfs both operate exclusively through the same VFS backend API;
- `/proc` is a real boot-time mount selected through generic path routing;
- global and per-PID files handle partial reads, EOF, permissions, exit races,
  and PID reuse without faults or leaks;
- `ps` and `free` use only ordinary filesystem calls;
- `SYS_PS` and `SYS_MEMINFO` are removed after the compatibility phase;
- `SYS_DISKINFO` remains intentionally tracked for replacement by `statfs`;
- all kernel, boot, userland, concurrency, and repeated-boot validation passes;
- no known lock-order or raw process-pointer lifetime violation is introduced.
