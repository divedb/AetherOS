# Implementation plan: wait queues and `select()`

Status: planned, not implemented. Design grounded in Linux's wait-queue and
`select()`/`poll()` architecture, adapted to AetherOS's scheduler, and to the
`vfs_file_t` descriptor layer introduced by the VFS rework.

## Why

Every blocking operation in the kernel today is a polling loop:

| Site | Current behavior |
|---|---|
| `pipe_file_read` (`fs/pipe.c`) | `SCHED_YIELD()` spin while the pipe is empty |
| `pipe_file_write` | yield loop while the buffer is full |
| `sock_file_read` (`net/socket.c`) | 1 ms sleeps, capped by an arbitrary 30 s `SOCK_RECV_TIMEOUT_MS` |
| `console_file_read` (`drivers/tty/console.c`) | yield loop until a key arrives |
| `sys_waitpid` Ctrl+C watch | wakes every 50 ms to peek the console |

None of these can be fixed locally, because the kernel has no way for a
producer to wake a specific consumer: the only wait queues that exist are two
private implementations (`mutex_t.waiters` and the process `wait_queue`), and
neither is reachable from a file. The consequence is more than wasted CPU —
userland has no way to wait on two things at once, so the TCP stack the OS
already carries cannot back a server, and `wget` cannot have a real connect
timeout.

Linux's answer is the same in 1995 and today (see `include/linux/wait.h`,
`fs/select.c`, and the `poll` method in every `file_operations`): every
waitable object owns a wait queue; `poll()`/`select()` register one entry per
watched object and sleep once; producers call `wake_up()`. This plan ports
that architecture:

1. a generic, IRQ-safe wait-queue primitive in `kernel/sched/`,
2. a `poll` file op so pipes, sockets, and the console report readiness and
   take waiters,
3. a Linux-ABI `select(2)` for userland, then
4. migration of the polling loops above onto the same queues.

## Design

### 1. The wait-queue primitive — `kernel/sched/wait.c` + `include/aether/wait.h`

Linux's `wait_queue_head_t` is a spinlock plus a list of entries, each holding
a thread (and a callback, which we do not need). The entry — not the thread —
is what links into the queue; that is what will let one thread wait on many
files at once.

```c
typedef struct waitq_entry {
    struct thread      *thread;   /* woken when the queue fires */
    struct waitq_entry *next;
} waitq_entry_t;

typedef struct {
    spinlock_t      lock;         /* irqsave: wakers run in ISR context (PS/2) */
    waitq_entry_t  *head;
} waitq_t;

void waitq_init(waitq_t *q);
void waitq_add(waitq_t *q, waitq_entry_t *e);      /* e owned by the waiter   */
void waitq_remove(waitq_t *q, waitq_entry_t *e);
void waitq_wake_all(waitq_t *q);                   /* see "Herd" below        */
```

Semantics:

- Entries are allocated by the waiter (stack or embedded in a poll context)
  and removed only by the waiter. `waitq_wake_all` walks the list under the
  queue lock and calls `sched_wake()` on each entry's thread; it does not
  unlink, so wake and removal never fight over list shape.
- `sched_wake()` (sched.c:189) already tolerates everything this needs: it is
  IRQ-safe, refuses `THREAD_DEAD`, skips already-`READY` threads, and unlinks
  a sleeper from the sleep list — so "woken by data" and "woken by deadline"
  cannot double-enqueue.
- Deliberately separate from `thread.mutex_next` / `thread.wait_next` /
  `thread.sleep_next`: entries are standalone objects, so one thread can be
  in any number of queues at once without the linkage-collision hazard that
  `struct thread`'s comments already document.

Herd: `wake_all` rather than wake-one. With ≤ 2 test CPUs, ≤ 32 fds per
process, and woken threads that re-check and re-sleep cheaply, exclusivity is
not worth the complexity. Revisit if profiling ever cares.

### 2. The `poll` file op — `vfs_file_ops_t`

One new member, mirroring Linux's `file_operations->poll`:

```c
/// \brief Report readiness bits and, during registration, take a waiter.
/// \param f   the description to test.
/// \param wq  wait-queue entry container, or NULL for a pure readiness probe.
/// \return POLLIN/POLLOUT/POLLERR/POLLHUP bits (Linux values).
uint32_t (*poll)(vfs_file_t *f, struct poll_ctx *wq);
```

(Exact registration type finalized in milestone 2; conceptually it is "the
caller's entry, plus which wait queue to file it in".) The contract that makes
the whole design race-free, taken straight from Linux:

> The implementation must evaluate readiness and register the entry under the
> same subsystem lock, so a producer either sees the entry when it fires the
> queue, or the consumer's subsequent readiness re-check sees the produced
> data. Checking first and registering later opens a lost-wakeup window.

Per file kind:

| File | Ready when | Wait queue owned by | Woken by |
|---|---|---|---|
| pipe read end | `count > 0` (POLLIN) or `writers == 0` (POLLIN\|POLLHUP) | `pipe_t` | `pipe_write`, last `pipe_close_write` |
| pipe write end | `count < PIPE_BUF` (POLLOUT) or `readers == 0` (POLLERR) | `pipe_t` | `pipe_read` draining, last `pipe_close_read` |
| socket | buffered data (POLLIN), established (POLLOUT), closed (POLLHUP) | socket slot | TCP input path — runs in the `net_thread_fn` kernel thread (net.c), so thread context |
| console | `input_ready()` (POLLIN); always POLLOUT | input ring (`drivers/input/input.c`) | `input_push()` — **called from the PS/2 ISR**, which is why waitq locking is irqsave |
| regular file | POLLIN\|POLLOUT always | none | never blocks |

### 3. `select(2)` — `SYS_SELECT` (23), Linux ABI

Signature exactly as Linux: `select(nfds, readfds, writefds, exceptfds, timeout)`
with 128-byte `fd_set`s (1024 bits, matching `glibc`'s layout so future
software ports cleanly) and `struct timeval { long tv_sec; tv_usec; }`.
`nfds` above `MAX_FDS` (32) returns `-EINVAL`; that is the whole per-process
table, so nothing larger can name a descriptor.

Kernel flow (`sys_select` in kernel/sys.c, helper `do_select` in a new
`fs/select.c`):

1. Copy the three sets in (`copy_from_user`, NULL sets skipped). Allocate
   `waitq_entry_t ent[MAX_FDS]` and a per-fd `vfs_file_t *files[MAX_FDS]` on
   the stack — 64 KiB kernel stacks make this a non-issue.
2. **Pin every fd**: `fd_get()` each descriptor in any set. An fd that does
   not resolve is remembered as POLLNVAL and forces an immediate return
   (`-EBADF`, matching Linux `select` rather than `poll` semantics). Pinning
   is what makes it safe to sleep while another thread closes the descriptor:
   the entry keeps the `vfs_file_t` (and its queue) alive.
3. **Registration + readiness pass**: for each pinned fd call `fops->poll`
   twice — once with the registration context (entries filed into the
   pipes'/sockets'/console's queues under their locks), once for the current
   bits. Any set bit → collect, unset the others, go to step 5.
4. **Sleep**: compute a TSC deadline from `timeout` (NULL = none), set
   `THREAD_BLOCKED` + `sleep_deadline` exactly as `sched_sleep_ms` does,
   mark `on_waitq = true` (see "Kill semantics"), `cli`, `SCHED_YIELD`,
   restore flags. On wake, loop back to a plain readiness pass (no
   re-registration; entries are still filed); sleep again only if the
   deadline has not passed. The re-check loop is the other half of the
   lost-wakeup closure: spurious wakeups are handled by re-testing, not
   trusted.
5. **Tear down**: `waitq_remove` every entry, `vfs_file_put` every pin, copy
   the modified sets out, write the remaining time back to `*timeout`
   (Linux-compatible), return the count of ready fds (0 on timeout).

`exceptfds` is accepted and always reported empty — nothing generates
exception conditions yet; documented deviation.

### 4. Migrating the polling loops

With queues in place, each loop becomes the degenerate one-fd case of select:

- `pipe_file_read`: readiness = data-or-EOF; block on the pipe's read queue
  via one stack entry; on wake re-check (loop). The `SCHED_YIELD` spin goes.
- `sock_file_read`: same on the socket's rx queue; the 30 s cap becomes a
  deadline parameter, preserving current behavior but expressed as
  `wait-then-timeout` instead of `poll-1ms-forever`.
- `console_file_read`: block on the input ring's queue; `input_push` from the
  keyboard ISR performs the first in-kernel IRQ-context wakeup.
- `sys_waitpid`'s 50 ms console polling can later become "wait on the console
  queue plus a 50 ms deadline" — same information, no busy peeping. Deferred
  to a follow-up since its Ctrl+C *claiming* logic still needs the periodic
  look.

The mutex and the process wait queue are NOT migrated in this plan: their
linkage lives in `struct thread`, unifying them is attractive (three fields →
one primitive) but touches `sched_kill`'s carefully-documented free rules.
Listed under follow-ups with that caveat.

### Locking order

Wakers take subsystem lock → waitq lock → (inside `sched_wake`) rq_lock.
The only new rule is that no path may acquire a subsystem lock while holding
a waitq lock; `poll` implementations that register under the subsystem lock
must drop the waitq lock before returning (`waitq_add` is self-contained, so
this falls out naturally). Write this order into `waitq.h` when it lands.

## Correctness details

**Lost wakeup** — closed twice: register-under-subsystem-lock (so the
producer's wake sees the entry or the data is already visible), and re-check
after every wake (so a spurious or racy wake costs one extra pass, not a hang).

**Kill while selecting** — `sched_kill` frees a thread only if it was purely
asleep (`was_sleeping && !on_waitq`, sched.c:257). A thread blocked in select
must therefore set `on_waitq = true` even though its linkage is entries, not
`wait_next`: killed-in-select threads then follow the existing bounded-leak
policy for wait-queued corpses, and stale entries are inert because
`sched_wake` refuses DEAD threads. A select without timeout is not on the
sleep list either; it leaks exactly like a mutex waiter does today —
documented, bounded, and no worse than status quo. Entries live on the
selecting thread's stack, so they die with it.

**Descriptor lifetime** — entries point at wait queues owned by the file, so
the fds are pinned (`fd_get`) for the whole sleep and unpinned only after
`waitq_remove`. No close-on-another-CPU can free a queue with waiters filed.

**Time** — deadlines use the TSC via `apic_tsc_per_ms()` for the same reason
`sched_sleep_ms` switched off `g_ticks` (summed per-CPU ticks are not a clock;
see the comment there). Remaining-time reporting subtracts from the deadline.

## Milestones

Each lands buildable with tests green, in this order:

1. **`kernel/sched/wait.c` + `include/aether/wait.h` + `test_waitq.c`** — add/wake/remove; two
   threads blocked, both woken; wake of a READY thread is a no-op; wake from
   a kernel thread context. Acceptance: ktests pass, boot test unchanged.
2. **`poll` op + pipe/socket/console implementations** — readiness bits only,
   registration plumbed but unused. Acceptance: new ktests assert each
   object's bits in each state (empty/full pipe, closed writer, live socket,
   console with/without input); `make all` + boot test green.
3. **`sys_select` + tinylibc `select()`** — `user/libc` gains
   `sys/select.h` (fd_set macros) and the wrapper. Acceptance: ktest covers
   pipe-becomes-readable (blocked waker thread), timeout expiry with empty
   sets (single-threaded — no waker needed), `-EBADF` on a closed fd,
   two-fd readiness ordering; userland builds.
4. **Demo program + userland-test leg** — `/bin/selectdemo`: waits on stdin
   and a pipe simultaneously and reports which fired; driven by the existing
   serial-console harness (type a key while a background writer sleeps, then
   writes). Acceptance: `make userland-test` passes with the new assertions.
5. **Loop migration** — pipe/socket/console reads move onto wait queues;
   delete the yield loops and `SOCK_RECV_TIMEOUT_MS` polling (deadline
   retained). Acceptance: full CI set — boot test both legs, userland test,
   and the existing VFS/pipe concurrency suites, which now exercise wake
   paths instead of scheduling luck.

Estimated size: waitq ~120 lines, poll ops ~150 across three files,
`do_select` ~200, syscall+libc ~100, migration mostly deletions.

## Risks and open questions

- **IRQ-context `sched_wake`**: it exists in principle (rq_lock is irqsave)
  but no ISR has ever called it; the console wakeup in milestone 5 is the
  first. If the `on_cpu` pause in `sched_wake` spins long under IRQ, the
  PS/2 ISR latency suffers — bounded to a context-switch window, but worth
  watching in testing.
- **fd_set ABI drift**: 128-byte sets with 32 usable fds is
  forward-compatible but wastes copy bandwidth; acceptable (384 bytes max).
- **No signals**: Linux select is interruptible; ours is not, so a
  select-forever thread can only be killed via the leak path. Fine until
  signals exist — and a reason to keep the demo on timeouts.
- **USB HID path**: xHCI is polled, so USB-keyboard wakeups arrive from
  wherever that poll loop runs; verify it is thread context (expected) when
  wiring the console queue.

## Follow-ups (explicitly out of scope)

- `poll(2)` (Linux 167) — trivial once `do_select` exists; the pollfd array
  maps 1:1 onto the pinned-fd table.
- Unifying `mutex_next`/`wait_next`/sleep list onto `waitq` — a cleanup with
  real hazard; must preserve `sched_kill`'s free rules and the
  blocked-in-waitqueue leak semantics.
- Blocking `sock_connect` (currently a polling handshake in the TCP stack).
- `epoll`-style readiness lists if select ever shows up in profiles — the
  wait-queue layer is the piece it would build on, exactly as in Linux.
