# Design: `struct task_struct` for AetherOS

Status: proposal. Research document only — no code changes accompany it.
The Linux references are pinned to **v6.12** (tag `v6.12` in
torvalds/linux) so every link resolves to the exact source discussed.

## 1. Current architecture

AetherOS splits the schedulable entity from the resource owner:

- `struct thread` (kernel/core/sched/thread.h) is the schedulable
  entity: saved `rsp`, the vmalloc'd kernel stack (`kstack`,
  `kstack_size`, `kstack_top`), `state` (READY/RUNNING/BLOCKED/DEAD),
  `tid`, `is_idle`, `is_user`, `on_cpu`, the **owning** `mm` reference
  and its `cr3` mirror, four intrusive list links (`run_next`,
  `wait_next`, `mutex_next`, `sleep_next`), `on_waitq`,
  `locks_held`/`kill_pending` (the deferred-kill protocol), the 512-byte
  FXSAVE area, `sleep_deadline`, and a `void *process` back-pointer.
- `struct process` (kernel/core/process.h) is the resource owner and
  user-visible identity: `pid`, `ppid`, `thread`, a **borrowed** `mm`
  pointer, a write-only `cr3` mirror and `resident_pages` counter, the
  embedded `fd_table_t fds` and `cred_t cred`, `exited`/`exit_status`,
  the `refs`/`reaped` table-lifetime pair, `wait_queue` (a list of
  `struct thread` blocked in waitpid), the Ctrl+C focus flags
  `in_waitpid`/`in_console_read`, `cwd[256]`, and `name[32]`.

### Creation and dispatch

- Kernel threads: `thread_create(fn, arg)` builds a 20-qword iretq
  frame (`thread_run_trampoline`) and enqueues immediately
  (thread.c:98). Callers: `vmap_reaper_thread`, `kernel_gui_thread`,
  `hid_poll_thread`, `net_thread_fn`, and the sched tests. No process,
  `mm == NULL`.
- Idle threads: `thread_create_idle`, per-CPU, never queued
  (thread.c:149); the BSP registers itself via `thread_create_current`.
- User tasks: `process_create_from_result` (process.c:254) allocates
  the process, wires stdio to the console, `cred_init`, then
  `thread_create_user` → `thread_create_user_ctx` builds the user iretq
  frame in C; `t->process` is set and the task is published parked —
  `process_start` enqueues it later, once creds/fds/name are final.
- `sys_fork` (syscall.c) reads the 15-qword syscall frame at
  `kstack_top` (`syscall_frame`), `mm_fork` clones the address space,
  `process_create_fork` (process.c:459) clones creds/cwd/name and
  `fd_table_clone`s the descriptor table.
- `sys_execve` swaps `t->mm`/`t->cr3`/`p->mm`/`p->cr3` plus the saved
  syscall frame inside one cli window and calls `sched_mm_replaced`
  (syscall.c:798-872).

### Scheduling, switching, lazy TLB

- `schedule()` (sched.c:314) is a single global run queue + sleep list
  under `rq_lock`, round-robin. The FPU swap happens after `rq_lock`
  drops; `sched_finish_switch` clears `prev->on_cpu` only once the asm
  stub is off the old stack.
- Address-space switching is lazy: `cpu_mm[cpu]` holds a reference on
  the loaded mm (sched.c:486-510). Kernel threads skip the block
  entirely and keep running on the last user mm — safe because the
  kernel half of every PML4 was prepopulated at boot. `mm->cpu_mask`
  (LAPIC-id indexed) targets shootdowns; `cpu_need_flush` records debt
  for CPUs that miss the IPI.
- `sys_execve`'s out-of-band CR3 swap is reconciled through
  `sched_mm_replaced` (sched.c:523).

### IDs

- `tid` comes from a `static uint32_t next_tid` in thread.c:15 —
  a counter disjoint from pids.
- `pid` comes from `alloc_pid_locked` over the `s_procs[MAX_PROCS=64]`
  table in process.c:24-29 under `proc_table_lock`; `next_pid` wraps and
  skips live pids. `process_find_ref`/`process_put`/`process_exists`
  manage lookup references (`proc->refs`, `proc->reaped`).

### Exit, kill, wait, reap

- `sys_exit` (syscall.c:357): close all fds, `process_orphan_children`,
  `process_mark_exited` (wakes the wait queue), `process_reap_if_orphaned`,
  then `cli` + `THREAD_DEAD` + yield. The mm is deliberately *not* torn
  down — the deferred reaper `mm_put`s it after CR3 has switched
  (sched.c:320-337).
- `process_kill` (process.c:349): self-kill performs the same teardown
  in the caller before dying; killing another task goes through
  `sched_kill`, which refuses to stop a lock-holder and instead sets
  `kill_pending` — the `syscall_dispatch` epilogue then calls
  `sys_exit(130)` (syscall.c:1487-1491). A victim blocked in a wait
  queue is marked DEAD but its struct leaks deliberately
  (sched.c:296-302).
- `sys_waitpid` (syscall.c:397): `process_find_ref`, `ppid` check,
  WNOHANG, then a poll loop watching Ctrl+C (`input_peek`/`in_waitpid`/
  `in_console_read`) around `process_wait_timeout(target,
  CTRLC_POLL_MS)`, then `process_reap` + `process_put`.
- `process_orphan_children` reparents survivors to ppid 0 and reaps
  zombies so a dying parent's children can never block a table slot.

### Who owns what

| Resource | Owner today | Borrowers |
|---|---|---|
| `mm` | `thread->mm` (the ref is put by the deferred reaper after CR3 switch) | `process->mm` (sys_mmap/#PF/exec), `cpu_mm[]` (lazy TLB) |
| `fd_table_t` | embedded in `struct process`; slots hold `vfs_file_t` refs | `fd_table_clone` gives the child fresh refs per slot |
| `cred_t` | embedded in `struct process` | `vfs_cred_current`, permission checks everywhere |
| `cwd` | embedded `char[256]` in `struct process` | `vfs_resolve`, `vfs_chdir`, `vfs_getcwd` |
| exit state | `struct process` (`exited`/`exit_status`/`wait_queue`) | waiters enqueue `struct thread`s on `wait_queue` |
| process struct | `s_procs[]` slot + `refs`; freed by reap∧refs==0 | `process_find_ref` holders, `t->process` readers |
| thread + kstack | the scheduler (reap_pending/zombie_head) | run/sleep/mutex/wait queue links |

Notable write-only fields: `process->cr3` (assigned, never read for a
switch — `t->cr3` drives `vmm_space_switch`) and
`process->resident_pages` (seeded, never read — documented as the
future Phase-7 budget's count).

## 2. The Linux model (v6.12)

`struct task_struct` ([include/linux/sched.h](https://github.com/torvalds/linux/blob/v6.12/include/linux/sched.h))
is the single object for every schedulable entity: user threads, kernel
threads, and the idle/init tasks are all `task_struct`s. A "process" is
not a separate object — it is a *thread group* viewed through its
leader.

### Identity and relationships

- `pid` (per-task id, i.e. TID) and `tgid` (thread-group id, i.e. what
  `getpid()` returns); `group_leader` points at the task whose pid is
  the tgid. A single-threaded process has `tgid == pid` and is its own
  leader.
- `real_parent`/`parent` pointers and `children`/`sibling` list heads
  give O(1) reparenting and wait scanning; `tasks` links every task
  into the global list walked by `for_each_process`.
- `thread_pid` is a `struct pid *` ([include/linux/pid.h](https://github.com/torvalds/linux/blob/v6.12/include/linux/pid.h)):
  a refcounted handle that maps to `task_struct` through `pids[]` lists
  keyed by `PIDTYPE_PID/TGID/PGID/SID`. `alloc_pid`/`free_pid`
  ([kernel/pid.c](https://github.com/torvalds/linux/blob/v6.12/kernel/pid.c))
  allocate numbers per PID namespace from an idr; `pid_task` resolves a
  `struct pid` back to a task without holding a task reference.

### Cloning — everything is a flag

`kernel_clone` → `copy_process` → `dup_task_struct` + `copy_*` calls in
[kernel/fork.c](https://github.com/torvalds/linux/blob/v6.12/kernel/fork.c).
`fork`, `vfork`, `clone` and `clone3` all funnel through the same body;
the `CLONE_*` bits ([include/uapi/linux/sched.h](https://github.com/torvalds/linux/blob/v6.12/include/uapi/linux/sched.h))
decide what is *shared* versus *copied*:

- `CLONE_VM`: share `mm` (threads) vs `dup_mm` CoW clone (fork).
- `CLONE_FILES`: share `files_struct` vs `dup_fd` (per-slot refs —
  AetherOS's `fd_table_clone` is already this shape).
- `CLONE_FS`: share `fs_struct` (root/pwd) vs copy.
- `CLONE_SIGHAND`/`CLONE_THREAD`: share `sighand_struct`/`signal_struct`
  and join the thread group.
- Credentials are a refcounted `struct cred` (`usage` counter;
  [include/linux/cred.h](https://github.com/torvalds/linux/blob/v6.12/include/linux/cred.h),
  [kernel/cred.c](https://github.com/torvalds/linux/blob/v6.12/kernel/cred.c));
  `copy_creds` shares under `CLONE_THREAD`, else copies.
- `files_struct` ([include/linux/fdtable.h](https://github.com/torvalds/linux/blob/v6.12/include/linux/fdtable.h),
  [fs/file.c](https://github.com/torvalds/linux/blob/v6.12/fs/file.c))
  and `fs_struct` ([include/linux/fs_struct.h](https://github.com/torvalds/linux/blob/v6.12/include/linux/fs_struct.h),
  [fs/fs_struct.c](https://github.com/torvalds/linux/blob/v6.12/fs/fs_struct.c))
  are refcounted objects hung off the task — *not* embedded.
- `task->mm` vs `task->active_mm`: a kernel thread has `mm == NULL` and
  borrows the previously loaded mm in `active_mm` during a context
  switch — the mechanism AetherOS's `cpu_mm[]` reproduces per-CPU.
  `mm->mm_users` counts task users; `mm_count` counts the lazy
  references too, so teardown waits for the lazy holders
  ([mm_types.h](https://github.com/torvalds/linux/blob/v6.12/include/linux/mm_types.h),
  `mmgrab`/`mmdrop`).

### The child's first frame

`copy_thread` ([arch/x86/kernel/process.c](https://github.com/torvalds/linux/blob/v6.12/arch/x86/kernel/process.c))
builds a `fork_frame`: an `inactive_task_frame` (callee-saved regs +
`ret_from_fork` return address) plus a `pt_regs` copy of the parent's
syscall frame, with `regs.ax = 0` producing fork's two return values.
`ret_from_fork` calls `schedule_tail`, runs `fn(fn_arg)` for kernel
threads, and returns through the syscall-exit path for user threads.
AetherOS's 20-qword frame + `thread_create_user_ctx` is the same idea
with different names.

### Exit and reap

`do_exit` ([kernel/exit.c](https://github.com/torvalds/linux/blob/v6.12/kernel/exit.c))
drops the task's resources in order — `exit_mm` (`mmput`; with
`exec_mmap`'s earlier handoff for exec), `exit_files`/`exit_fs`/
`exit_creds` (put the refcounted objects) — then `exit_notify` handles
reparenting (to init or the nearest ancestor, not "ppid 0") and wakes
the parent's wait queue. A user task becomes `EXIT_ZOMBIE`; the struct
survives until `wait4` → `release_task` unhashes it (`__unhash_process`,
`__exit_signal`) and frees pid, struct and stack. A kernel thread is
`EXIT_DEAD` and is freed without a wait. `do_wait`/`wait_consider_task`
implement waitpid options including `WNOHANG`.

### Scheduling core

`schedule()`/`context_switch()`/`try_to_wake_up()` live in
[kernel/sched/core.c](https://github.com/torvalds/linux/blob/v6.12/kernel/sched/core.c)
with per-CPU `struct rq`; policy lives in sibling files (`fair.c`,
`rt.c`). `__switch_to` ([arch/x86/kernel/process_64.c](https://github.com/torvalds/linux/blob/v6.12/arch/x86/kernel/process_64.c))
plus the `switch_to` asm do the register/FPU/TSS dance — the arch half
of what AetherOS splits between sched.c's C and sched_asm.asm. Kernel
threads come from `kthread` ([kernel/kthread.c](https://github.com/torvalds/linux/blob/v6.12/kernel/kthread.c)),
not a separate creation type. `current` is a per-CPU variable
(`this_cpu` read of `current_task`).

### Task lifetime and lookup safety

`task->usage` is the scheduler's refcount; `rcu_users` counts RCU
readers; `put_task_struct`/`put_task_struct_rcu_user` free only when
both are done. `tasklist_lock` protects the task list; lookups by pid go through
RCU-safe `find_task_by_vpid`/`pid_task`. This is the direct ancestor of
AetherOS's `refs`/`reaped` pair and its "reaper or last put frees"
rule.

### What matters now vs later

| Linux piece | Needed for the refactor | Deferrable |
|---|---|---|
| single `task_struct`, mm/files/fs/cred as referenced objects | yes — the point | |
| pid vs tgid, `group_leader` | yes — cheap and makes `getpid` semantics forward-compatible | full `struct pid` + namespaces |
| `EXIT_ZOMBIE`/`EXIT_DEAD` two-phase lifetime | yes — formalizes today's split teardown | `task->usage`/`rcu_users` split |
| `CLONE_*`-driven `copy_*` sequence | the *shape* (one clone path, flags) | most flags |
| `files_struct`, `fs_struct` refcounted objects | yes — prepares sharing | `CLONE_FILES`/`CLONE_FS` consumers |
| `signal_struct`/`sighand_struct` | no | yes — AetherOS kill is unconditional (SIGKILL-like); land with signals |
| per-CPU `rq`, CFS, `wake_q`, priorities | no | yes — keep the global round-robin queue |
| `struct pid`, pid namespaces, PGID/SID | no | yes — keep the table + `find_ref` |
| RCU task traversal | no | yes — `proc_table_lock` stays |
| `ret_from_fork`/`schedule_tail` | concept only | the exact asm shape |
| `kernel/kthread.c` infra | no — `thread_create` suffices | yes |

## 3. Proposed `task_struct` design

One object per schedulable entity, unifying `struct thread` and
`struct process`. For the common case today — one user thread per
process — the task *is* the process; a "process" is a thread group of
one, exactly as in Linux.

```c
struct task_struct {
    /* --- scheduling state (today's struct thread) --- */
    uint64_t       rsp;             /* saved kernel rsp */
    void          *kstack;          /* vmalloc'd stack base */
    uint64_t       kstack_top;
    uint32_t       state;           /* TASK_RUNNING/READY/BLOCKED/ZOMBIE/DEAD */
    uint32_t       flags;           /* TASK_IDLE | TASK_KTHREAD | TASK_KILL_PENDING | TASK_ON_WAITQ */
    pid_t          pid;             /* thread id */
    pid_t          tgid;            /* thread-group leader's pid */
    volatile bool  on_cpu;
    struct task_struct *run_next, *wait_next, *mutex_next, *sleep_next;
    uint64_t       sleep_deadline;
    uint32_t       locks_held;
    uint8_t        fpu_area[512 + 16];
    uint8_t       *fpu;

    /* --- identity / relationships (today's struct process) --- */
    struct task_struct *parent;     /* plus cached ppid for the ABI check */
    pid_t          ppid;
    char           name[32];        /* comm analog */

    /* --- resources: pointers to refcounted objects --- */
    struct mm        *mm;           /* owned reference; NULL = kernel thread */
    struct mm        *active_mm;    /* lazy-TLB bookkeeping (see below) */
    uint64_t          cr3;          /* mm->pgd mirror for the switch path */
    struct files_struct *files;     /* wraps today's fd_table_t */
    struct fs_struct    *fs;        /* wraps cwd[256] */
    cred_t             cred;        /* embedded — see §5 departures */
    uint64_t           resident_pages;

    /* --- exit / wait --- */
    volatile bool    exited;
    volatile int32_t exit_status;
    struct task_struct *wait_queue; /* tasks blocked in waitpid */
    uint32_t         refs;          /* find_ref users + table slot */
    bool             reaped;
    bool             kill_pending;

    /* --- console focus (AetherOS-specific, kept) --- */
    volatile bool    in_waitpid;
    volatile bool    in_console_read;
};
```

### Field map

| Today | Proposed | Notes |
|---|---|---|
| `thread.rsp/kstack*/state/tid` | `rsp/kstack*/state/pid` | one id space — `tid` disappears; kernel threads get real pids |
| `thread.is_idle` | `flags & TASK_IDLE` | |
| `thread.is_user` | `mm != NULL` (Linux rule); `flags & TASK_KTHREAD` for intent | `is_user` becomes a predicate, not a flag |
| `thread.mm` (owner) + `process.mm` (borrow) | `task->mm` (sole owner) | the borrowed/owned split vanishes |
| `thread.cr3` + `process.cr3` | `task->cr3` | `process->cr3` was write-only — drop it |
| `thread.on_cpu` | `on_cpu` | unchanged semantics |
| `thread.on_waitq`, `kill_pending` | flag bits | `on_waitq` still gates the sched_kill free |
| `thread.wait_next/mutex_next/sleep_next/run_next` | same-named links | separate links are deliberate (the shared-link corruption they prevent stays documented) |
| `thread.fpu_area/fpu` | same | |
| `thread.process` | — | identity — gone |
| `process.pid/ppid/name` | `pid` (+`tgid`), `ppid` (+`parent` ptr), `name` | `tgid == pid` while groups are singletons |
| `process.thread` | — | identity — gone |
| `process.fds` | `files` → `struct files_struct { refcount; fd_table_t; }` | pointer, not embedded: the Linux shape and the future `CLONE_FILES` seam |
| `process.cred` | `task->cred` embedded | §5 departure 1 |
| `process.cwd` | `fs` → `struct fs_struct { refcount; char cwd[256]; }` | pointer for the future `CLONE_FS`; vfs keeps a kernel `fs_struct` |
| `process.resident_pages` | `task->resident_pages` | keep the Phase-7 budget seed |
| `process.exited/exit_status/wait_queue` | same on task | |
| `process.refs/reaped` | `refs/reaped` | lifetime rules unchanged (see §3.3) |
| `process.in_waitpid/in_console_read` | same | Ctrl+C focus protocol unchanged |
| `s_procs[]`, `next_pid`, `proc_table_lock`, `proc_wait_lock` | `task_table[]`, `next_pid`, `task_table_lock`, `task_wait_lock` | structural rename; optional `struct pid` later |

### Ownership and lifetime rules

- **mm**: the task owns one reference (`task->mm`), put by the deferred
  reaper only after CR3 has moved off — unchanged ordering. `cpu_mm[]`
  holds the lazy reference exactly as now; `task->active_mm` mirrors
  what `cpu_mm[cpu]` last loaded and is updated at dispatch and by
  `sched_mm_replaced`, matching Linux's `mm`/`active_mm` distinction
  (a kernel thread has `mm == NULL`; `active_mm` records the borrowed
  space — today this lives only implicitly in `cpu_mm[]`).
- **files**: `task->files` is a refcounted object; `task_clone_files`
  either takes a reference (future `CLONE_FILES`) or `fd_table_clone`s
  into a fresh object (fork, today). `exit_files` closes all slots.
- **fs**: `task->fs` holds the cwd; kernel tasks point at a shared
  kernel `fs_struct` (replacing `s_kernel_cwd`'s special-casing).
- **cred**: embedded, copied on clone, mutated by set*id and exec's
  setuid tail — see §5 departure 1.
- **exit**: `do_exit`-shaped teardown — close files, reparent children,
  mark exited + wake waiters, self-reap if no parent can wait — then
  `THREAD_DEAD`→yield. The task becomes a **zombie**: struct + stack
  stay until *both* the scheduler reaper (frees kstack, drops `task->mm`)
  and the table reap (`reaped`, `refs == 0`) have run. This is exactly
  today's split between `reap_pending`/`zombie_head` and
  `process_reap`, formalized: previously the danger was `t->process`
  dangling; after the merge there is no second object, so the ordering
  constraint becomes "the zombie task outlives its stack," enforced by
  holding the task's table+refs until the reaper marks `stack_freed`.
  Concretely: reaper frees the stack and the mm ref, then
  `task_put_zombie` merges into the same refs/reaped rule; the kfree
  happens in whichever path finishes last.
- **kill**: unchanged — `sched_kill` (rename `task_kill`) marks DEAD
  unless `locks_held > 0`, in which case `kill_pending` fires at
  syscall return; the deferred victim does its own `do_exit`.
- **wait**: `task->wait_queue` holds waiter *tasks*; the
  Ctrl+C/foreground protocol and `WNOHANG` semantics are preserved
  verbatim.
- **kernel threads**: `task_create_kernel(fn, arg)` —
  `mm == NULL`, `tgid == pid`, `TASK_KTHREAD`. All current
  `thread_create` callers keep working via a compat macro or rename.
- **user tasks**: `task_clone` is the one creation path —
  `copy_mm` (fork: `mm_fork`; exec-from-scratch: `elf_load`+adopt),
  `copy_files`, `copy_fs`, `copy_creds`, then arch `copy_thread` for the
  initial frame. `spawn`/`fork` become flag sets, mirroring Linux.

### Thread groups later

`task->tgid`, `task->parent`, `tasks`-style table slots are present
from day one but hold single elements. `CLONE_THREAD` later adds
`thread_group`/`group_leader` list ops, a shared `signal_struct`
(exit code, tty/group state), wait-any-child semantics, and
`files`/`fs`/`sighand` sharing flags — all landing as *new sharing
flags on the same clone path*, not new object types.

## 4. Proposed source-tree layout

### Comparison with Linux v6.12

| Concept | Linux | AetherOS today | Proposed |
|---|---|---|---|
| task definition | include/linux/sched.h | core/sched/thread.h + core/process.h | **kernel/task/task.h** |
| scheduling core | kernel/sched/core.c | core/sched/sched.c | **kernel/sched/core.c** (+ sched.h) |
| task creation | kernel/fork.c | core/process.c (half) + core/sched/thread.c | **kernel/task/fork.c** |
| exit/wait/reap | kernel/exit.c | core/process.c (half) + syscall.c bodies | **kernel/task/exit.c** |
| pid management | kernel/pid.c | core/process.c (top) | **kernel/task/pid.c** |
| file table | fs/file.c + include/linux/fdtable.h | fs/fd.{c,h} | **kernel/fs/file.{c,h}** |
| fs context | fs/fs_struct.c | embedded `cwd` + `s_kernel_cwd` in vfs.c | **kernel/fs/fs_struct.{c,h}** |
| credentials | kernel/cred.c | core/cred.{c,h} | keep (already Linux-named inside core/) |
| arch task bits | arch/x86/kernel/process*.c | core/sched/thread.c (frame code) | **kernel/arch/x86_64/process.c** |
| context switch asm | arch/x86/entry/entry_64.S | arch/x86_64/sched_asm.asm | keep (correct layer) |
| syscall entry | kernel/sys.c + arch/x86/entry | syscall/syscall.c | keep; bodies move to task/ |
| kernel threads | kernel/kthread.c | thread_create() | `task_create_kernel` in task/fork.c |
| wait queues | kernel/sched/wait.c | ad-hoc lists | unchanged (open question 4) |

### Proposed tree (delta view)

```
kernel/
├── task/                     (new — Linux's kernel/{fork,exit,pid}.c trio)
│   ├── task.h                struct task_struct, TASK_* flags, task-state
│   │                         enum, find/wait/lifetime APIs; absorbs
│   │                         core/sched/thread.h and core/process.h
│   ├── fork.c                task alloc (dup_task_struct analog), kstack
│   │                         alloc, task_create_kernel/_user_ctx,
│   │                         task_clone (copy_mm/files/fs/cred), spawn and
│   │                         fork/exec image-adoption helpers moved here
│   ├── exit.c                do_exit analog: process_mark_exited,
│   │                         process_orphan_children, process_reap*,
│   │                         process_wait_timeout, process_kill, sys_exit
│   │                         and sys_waitpid bodies
│   └── pid.c                 task table, alloc_pid, find_ref/put/exists,
│                             process_ps
├── sched/
│   ├── sched.h               public scheduler API (was core/sched/sched.h)
│   └── core.c                run queue, sleep list, wake, task_kill,
│                             reaper (reap_pending/zombie_head), lazy-TLB
│                             mm switch, sched_ticks/diagnostics
│                             (was core/sched/sched.c)
├── fs/
│   ├── file.{c,h}            files_struct + fd ops (was fd.{c,h})
│   └── fs_struct.{c,h}       cwd object (extracted from process.h/vfs.c)
├── core/
│   ├── cred.{c,h}            unchanged (kernel/cred.c analog already)
│   ├── mutex|spinlock|panic  unchanged
│   └── sched/                deleted
│       ├── sched.{c,h}       → kernel/sched/
│       └── thread.{c,h}      → task/{task.h,fork.c} + arch/x86_64/process.c
├── arch/x86_64/
│   ├── sched_asm.asm         unchanged (context-switch asm)
│   └── process.c             (new) copy_thread analog: the 20-qword frame
│                             builder (alloc/IDX_* constants), syscall_frame
│                             accessor, struct user_ctx moved to an
│                             arch header here
└── core/process.{c,h}        deleted — split into task/{fork,exit,pid}.c
```

### Path mapping and include impact

| From | To | Include fallout |
|---|---|---|
| `core/process.h` | `task/task.h` | every `#include "core/process.h"` → `"task/task.h"` (syscall.c, sched.c, vfs.c, console.c, tests, process.c users) |
| `core/sched/thread.h` | `task/task.h` | `user_ctx` moves to `arch/x86_64/thread_info.h` or a new `arch/x86_64/task.h` (it is an x86 register layout) |
| `core/sched/sched.{c,h}` | `sched/{core.c,sched.h}` | `#include "core/sched/sched.h"` → `"sched/sched.h"` (mutex.c, syscall.c, process/task code, tests, drivers) |
| `core/process.c` | `task/{fork,exit,pid}.c` | none — .c files; split by function ownership (creation→fork, teardown→exit, table→pid) |
| `core/sched/thread.c` | `task/fork.c` + `arch/x86_64/process.c` | `alloc_thread`/frame constants are arch; stack alloc + caches are generic |
| `fs/fd.{c,h}` | `fs/file.{c,h}` | `fd_table_t` becomes a member of `struct files_struct`; `#include "fs/fd.h"` → `"fs/file.h"` |
| `struct process` users | `struct task_struct` | `sched_current_process()` → `current_process()`/`sched_current()` returning `task_struct*`; the `t->process` back-pointer disappears |
| `syscall.c` bodies | `task/fork.c`,`task/exit.c` exports | `sys_fork`/`sys_execve`/`sys_exit`/`sys_waitpid`/`sys_kill`/`sys_getpid` become thin calls onto `task_clone`, `task_execve`, `task_exit`, `task_wait`, `task_kill` |

Build rules: `KERNEL_C_SRCS` is an explicit Makefile list — every move
adds/removes entries there; object paths are `build/` + source path,
so nothing else changes. The asm sources are untouched. If a flat
`kernel/task/` feels too big a rename, `kernel/core/task/` is a viable
middle step — but the flat layout is the recommendation since `core/`
then shrinks to genuinely "everything else" (locks, panic).

## 5. Intentional departures

1. **`cred_t` stays embedded in the task.** Linux's `struct cred` is a
   refcounted pointer mainly so `keyctl`/LSM and `CLONE_THREAD` sharing
   work; AetherOS has neither. Copy-on-clone of an embedded struct is
   faithful (Linux copies creds on non-thread clone too). Revisit when
   thread groups or real_cred/subjective-cred split are needed.
2. **PID/TID share one number space**, and there is no `struct pid`
   object — the `s_procs` table + `find_ref`/`reaped` protocol already
   provides the UAF-safe lookup `struct pid` exists for. Adopt `struct
   pid` only when pid namespaces or PGID/SID lookups appear.
3. **No `signal_struct`/`sighand_struct`.** AetherOS's kill is
   unconditional and Ctrl+C is a console-focus mechanism, not signal
   delivery. The exit/wait state stays on the task; `signal_struct`
   arrives with real signals.
4. **Global round-robin queue and spinlock discipline stay.** No
   per-CPU `rq`, no CFS, no `wake_q`. The scheduler's contract
   (BLOCKED-only wake, DEAD terminal, `on_cpu` publication order) is
   preserved bit-for-bit.
5. **`ppid` stays a number, not only a pointer.** sys_waitpid's
   own-children check and orphan reparenting keep their current,
   audited semantics; `task->parent` is added alongside for the
   future children lists.
6. **Kernel threads share the pid space.** Today's disjoint
   `next_tid`/`next_pid` counters merge — Linux does this too (kthreads
   have real pids).

## 6. Staged migration

File moves first (pure renames keep diffs readable), then the struct
merge, then behavior. Every stage must build under `-Werror` and run
the same ktests.

**Stage 0 — headers/dirs, no code change.** *(implemented)*
Create `kernel/task/` and `kernel/sched/`; `git mv` sched.{c,h}→sched/,
fd.{c,h}→fs/file.{c,h}; split process.c into task/{fork,exit,pid}.c and
thread.c into task/fork.c + arch/x86_64/process.c — still operating on
`struct process`/`struct thread`. Makefile + include updates only.
*Validate:* full build; `make test` + `make userland-test`.

**Stage 1 — mechanical struct merge.** *(implemented)*
`struct thread` becomes `struct task_struct`; `struct process` fields
fold in; `t->process`/`proc->thread` deleted; `sched_current_process()`
→ `task_current_process()`; `is_user` → `mm != NULL`; flags bits for
idle/kthread/waitq/kill_pending/stack_freed; merge `tid`/`pid` into
`pid` (kernel tasks take ids from a separate high counter, never the
table).  Struct free requires `reaped && refs==0 && stack_freed` — the
last of process_reap/process_put/task_release_stack to run frees.
*No behavior change* — same allocation sites, same lists, same locks.
*Validate:* build; test_sched, test_proc, test_userspace, test_vfs;
`make test`, `BOOT_TEST_USB=1 make test`, `make userland-test` — spawn/
fork/exec/exit/waitpid/kill/Ctrl+C flows must be byte-identical.

**Stage 2 — resource objects.** *(implemented)*
`files_struct_t` (spinlock-guarded refcount + `fd_table_t`; `task->files`,
`files_alloc`/`files_get`/`files_put`/`files_clone`) in fs/file.{c,h} and
`fs_struct_t` (refcount + `cwd`; `fs_alloc`/`fs_clone`/`fs_get`/`fs_put`;
immortal `fs_kernel()` singleton replaces `s_kernel_cwd`) in
fs/fs_struct.{c,h}. `process_close_all_fds` is the exit_files analog —
atomic swap + `files_put`, last put closes. `task_free` in pid.c drops
`files`/`fs` as a backstop; vfs cwd paths read `task->fs->cwd`. *Validate:*
fd inheritance across fork/spawn, pipe EOF propagation, `cd` persistence,
vfs tests, file ktests' refcount accounting.

**Stage 3 — lifecycle semantics.** *(implemented)*
`task_clone(parent, flags, ctx, mm)` is the single Linux-shaped clone
path — CLONE_VM/CLONE_FILES/CLONE_FS select shared vs per-object copies
of mm/files/fs (sharing has no consumer yet), CLONE_CREDS selects
inherited vs fresh credentials; fork is `task_clone(parent, CLONE_CREDS,
ctx, NULL)` and spawn adopts its loaded image's mm with no flags.
`task_exit(status)` is the do_exit analog — files → fs → reparent →
mark → self-reap → DEAD, all user teardown with interrupts on; sys_exit
and process_kill's self path route through it. `tgid`/`parent` are
populated (tgid==pid singletons, getpid returns tgid); waitpid/orphan
matching uses the parent pointer, which orphans NULL out. `active_mm`
mirrors cpu_mm at every switch — borrowed for kernel tasks, equal to mm
for user tasks. Two-phase zombie unchanged: stack freed by reaper,
struct freed by reap∧refs==0∧stack_freed. *Validate:* the full
proc/sched/userspace suites, especially reap-parity, orphan
reparenting, waitpid WNOHANG, kill-deferral, and the page-parity
asserts in test_mm's fork section; boot + userland tests.

**Stage 4 (optional, deferred) — thread-group stubs.**
`tasks`/`children`/`sibling` list heads, `CLONE_*` flag surface on
`task_clone`, `struct pid` + PGID groundwork, generic wait queues.

### High-risk spots (call out in review)

- **Reaper vs reap ordering** — today safe because thread and process
  are separate objects; after the merge the zombie task must not be
  freed before the scheduler frees its stack. Keep `stack_freed`
  (or a split usage count) explicit.
- **cpu_mm references** — teardown of the mm happens on the last
  `mm_put`, which may now come from `cpu_mm` drop inside `schedule()`
  (IF-off context) — verify `mm_unmap_range`'s flush is the no-op
  `cpu_mask`-empty path there (it is today).
- **`sched_current_process` callers** — every syscall and vfs path;
  grep for `->process`, `->fds`, `->cred`, `->cwd`, `->mm` and convert
  mechanically; the compiler's type errors will find the rest.
- **`process->cr3` removal** — write-only; confirm no reader.
- **pid/tid merge** — ktests print/assert tids; kernel threads now
  consume pid space (MAX_PROCS accounting: do kernel threads occupy
  table slots? They must not — only user tasks waitable; keep
  non-task-table ids for kernel threads via a separate counter, or
  slot them but mark non-waitable — decide in open questions).

## 7. Open questions for maintainers

1. **Layout granularity** — flat `kernel/task/` + `kernel/sched/`
   (recommended, mirrors Linux) vs preserving `kernel/core/` grouping.
2. **Kernel-thread pids** — should kthreads consume table slots/pids
   (Linux-faithful, simplifies a future `/proc`) or keep a separate id
   counter (saves slots under MAX_PROCS=64)?
3. **`cred` embedded vs pointer** — embedded recommended now; pointer
   when `CLONE_THREAD`/signals land?
4. **Generic wait queues** — adopt a `wait_queue_head_t` abstraction
   (unifies mutex/process/event queues) or keep the ad-hoc link
   discipline? Deferred either way.
5. **`spawn` retirement** — keep `sys_spawn`/`sys_spawn_as` as-is, or
   reimplement them on `task_clone` + exec to reduce the number of
   creation paths?
6. **`resident_pages`** — keep the write-only counter for Phase 7, or
   drop it until the budget exists?
