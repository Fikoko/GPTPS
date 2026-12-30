# GPTPS add-ons

Optional modules built on the public GPTPS API. They are **not** part of the core
library — take only what you use.
What each add-on's operations cost, against the best possible for the same goal, is
tabulated in [docs/COMPLEXITY.md](../docs/COMPLEXITY.md#add-ons); where each sits among the
capabilities a task processor is expected to have, in
[docs/CAPABILITIES.md](../docs/CAPABILITIES.md).

## Two tiers, and the one question that decides which

> **Does the host have to call *into* the module?**
> **Yes → compiled-in module.** It needs a header, so it needs your build. It links
> core symbols directly and can do anything the public API can — own threads, own a
> whole engine, ship platform code.
> **No → binary plug-in.** It needs only the versioned host table, so it needs only
> your *process*. Named in a TOML `addons = [...]` line, `dlopen`'d at runtime,
> configured by an operator through settings. It links **no** core symbols, which is
> exactly what lets one `.so` work against a static, shared or amalgamated host.

That rule explains every module below without special-casing any of them, and it is
not a ranking: most are compiled-in *by necessity*, because their whole point is an API
the host calls — `gptps_dq_submit()`, `gptps_orch_after()`, `gptps_tui_run()`.
`addons/gptps_gpu_quota_plugin.c` ships the same policy as `gptps_gpu_quota.c` in the
other tier — the diff between those two files is the clearest available description of
the difference.

Three of them are not add-ons in the loader's sense at all: **`pool`, `balance` and
`xport` are composition libraries**. They use no host table and sit *above* the engine
rather than inside it (`pool` owns N whole engines; `balance` owns the queue in front
of them; `xport` owns N worker processes). Naming that plainly is more useful than
calling everything an add-on.

| Add-on | Tier | Seam(s) used | Platform | CMake target | pkg-config |
|---|---|---|---|---|---|
| `adapt` | module | observer + settings (writes the `tasks.<name>.mem_bytes` setting) | all | `gptps::adapt` | `gptps-adapt` |
| `await` | module | observer | all | `gptps::await` | `gptps-await` |
| `balance` | *composition* | observer (on each shard) — routes above `pool` | all | `gptps::balance` | `gptps-balance` |
| `dedup` | module | observer + settings | all | `gptps::dedup` | `gptps-dedup` |
| `durable_queue` | module | observer | all | `gptps::durable_queue` | `gptps-durable_queue` |
| `failsafe` | module | observer + its own thread (optional) | all | `gptps::failsafe` | `gptps-failsafe` |
| `gpu_quota` | module | *(named resources)* | all | `gptps::gpu_quota` | `gptps-gpu_quota` |
| `gpu_quota_plugin` | **plug-in** | *(named resources + settings)* | all | *(MODULE, `.so`)* | — |
| `keyed` | module | constraint + observer + settings | all | `gptps::keyed` | `gptps-keyed` |
| `orch` | module | observer | all | `gptps::orch` | `gptps-orch` |
| `pool` | *composition* | none — public API only | all | `gptps::pool` | `gptps-pool` |
| `ratelimit` | module | constraint + observer + settings | all | `gptps::ratelimit` | `gptps-ratelimit` |
| `remote` | module | none — wire codec | all | `gptps::remote` | `gptps-remote` |
| `retry` | module | observer + constraint + settings | all | `gptps::retry` | `gptps-retry` |
| `sched` | module | scheduler (EDF, aging; fair share adds an observer) + constraint (shed late) | all | `gptps::sched` | `gptps-sched` |
| `stats` | module | observer | all | `gptps::stats` | `gptps-stats` |
| `statslog` | module | none — host calls + settings (reads a `stats` object) | all | `gptps::statslog` | `gptps-statslog` |
| `timer` | module | observer + settings (+ submits with start times and tags; one thread of its own if asked) | all | `gptps::timer` | `gptps-timer` |
| `tui` | module | observer + settings | all | `gptps::tui` | `gptps-tui` |
| `wasm_exec` | module | task | all | `gptps::wasm_exec` | `gptps-wasm_exec` |
| `xport` | *composition* | observer (on each worker's own engine) — owns an engine per worker | **POSIX** | `gptps::xport` | `gptps-xport` |
| `ledger` | module | observer (asks `gptps_item_state` about late events) | all | `gptps::ledger` | `gptps-ledger` |
| `watchdog` | module | observer + settings + its own thread (optional) | all | `gptps::watchdog` | `gptps-watchdog` |
| `ring` | module | none — public API only (`gptps_submit_ex`) | all, freestanding too | `gptps::ring` | `gptps-ring` |

## Getting one

Three supported ways — see [`docs/PACKAGING.md`](../docs/PACKAGING.md) for the detail:

```cmake
# installed package, a subset by name
find_package(gptps 1.0 REQUIRED COMPONENTS durable_queue pool)
target_link_libraries(myapp PRIVATE gptps::durable_queue gptps::pool)
```

```sh
# pkg-config
cc -std=c99 myapp.c $(pkg-config --cflags --libs gptps-durable_queue gptps-pool) -o myapp

# amalgamation: no build system, no clone - one .c/.h pair per add-on
sh tools/amalgamate.sh out --addons durable_queue,pool
cc -std=c99 myapp.c out/gptps.c out/gptps_durable_queue.c out/gptps_pool.c -Iout -lpthread -ldl
```

---

## adapt — memory declarations from measured peaks

`gptps_adapt.c` / `gptps_adapt.h`. Admission budgets what a task *declares*; since ABI 2.5
every process job also reports what it *used*. The core never connects the two — a
measurement changing a declaration is policy, with knobs a mechanism should not pick. This
add-on is that policy, on the observer seam:

```c
gptps_adapt *a = gptps_adapt_open(e, NULL);         // BEFORE you submit anything
...
gptps_adapt_report r = { sizeof r };
gptps_adapt_get(a, "mrp", &r);                      // r.peak, r.samples, r.cap_hits, r.suggested
gptps_adapt_apply(a, "mrp");                        // -> tasks.mrp.mem_bytes
... gptps_shutdown(e); gptps_adapt_close(a);        // close AFTER shutdown
```

- **The rule.** No cap hit: the largest `mem.peak` plus `headroom_pct` (25%), once
  `min_samples` (5) attempts were measured. A cap hit (`mem.cap_hit`, or a process job that
  failed with `GPTPS_E_NOMEM`): at least the declaration that was hit plus `grow_pct` (50%),
  at once — a job that hits its cap fails every time. Rounded up to a MiB, raised to
  `floor_bytes`. It goes down as well as up.
- **Nothing changes unless asked.** `gptps_adapt_apply` writes one task's suggestion to
  its live setting (so `gptps_settings_save` keeps it); `cfg.auto_apply = 1` writes each
  suggestion as it changes.
- **One method per task** (MEASUREMENTS.md: never mix methods): the first `mem.peak`
  method seen is the one a task's evidence is kept in; peaks measured another way are
  counted in `other_method`, not folded in.
- **Settings** (live; [docs/CONFIG.md](../docs/CONFIG.md#adapt)): `adapt.auto_apply`,
  `.headroom_pct`, `.min_samples`, `.grow_pct`, `.floor_bytes`. A change works every
  suggestion out again at once from the evidence kept; it writes no declaration itself —
  with `auto_apply` on, a task's next measured attempt does.
- **Limits.** Only process jobs are adapted — an in-process task has no
  memory measurement (at most its thread's CPU time, with `measure.inproc_cpu`).
  Only the task type's default declaration is written: a task with a `cost()` function
  declares per item, and that wins.

## await — block until a handle finishes

`gptps_await.c` / `gptps_await.h`. The core is event-driven by design and "futures /
promises in the engine" is a stated non-goal, on the grounds that a blocking
`wait(handle)` is a small amount of code on the observer seam. This is that code, so
the claim is backed by something you can link.

- **Install before you submit.** In THREADED mode a task can finish *before*
  `gptps_submit` returns its handle; the observer is registered up front and unclaimed
  completions are retained, which is the only place that race can be closed.
- **Retention is bounded** — a fixed ring that evicts oldest, not the process-lifetime
  growth `orch` documents. Size it with `gptps_await_install_ex`, and always pass a
  timeout you can live with.
- **Two statuses, deliberately:** the return says whether the *wait* succeeded,
  `*out_status` says whether the *task* did. A task that failed is a successful wait.
- **Not for use inside a task body or callback** — blocking a worker on another item's
  completion invites deadlock.
- **Ordering:** `gptps_await_close()` after `gptps_shutdown()`.
- **Cost:** a terminal event finds its waiter through a bucket of its handle and wakes
  that one thread (each waiter has its own condvar, on its own stack); quiesce callers
  are looked at only once the count reaches the lowest target. Many threads waiting on
  many items no longer wake each other: it was one broadcast per event, O(W^2) wake-ups
  for W waiters.

```c
gptps_await *aw = gptps_await_install(engine);      /* BEFORE submitting */
gptps_submit(engine, "resize", buf, len, &h);
gptps_await_wait(aw, h, 5000, &res, &rlen, &task_status);
free(res);
gptps_shutdown(engine); gptps_await_close(aw);
```

`gptps_await_quiesce(aw, n, ms)` covers "tell me when N things are done" — it needs no
retention at all, so it is the right call for bulk work and benchmarks.

## balance — late-binding load balancer above pool

`gptps_balance.c` / `gptps_balance.h`. `pool` routes each submit to a shard as it
arrives — round-robin or by key. Right for uniform work, wrong for mixed sizes: one
shard can hold three long items while its neighbours idle, and nothing can move them,
because an item inside an engine's queue belongs to that engine (the public API has
no "give me back a queued item", and should not — that queue is the engine's admission
ledger). This module keeps the queue where it *can* be re-routed: in the router. Work
waits here, in one priority queue; each shard is handed only what it can run now plus
a bounded depth; when a shard finishes something (observer seam) the next item goes to
whichever shard has the least outstanding. Join-shortest-queue with late binding —
work-stealing in effect, since idle shards pull — and it adapts to any task size
without knowing sizes in advance: a shard running one long item simply stops being the
shortest queue.

**Submit options (1.8).** `gptps_balance_submit_opts` takes `gptps_submit_options` — priority, policy, timeout and due time — and hands them to the shard at dispatch, the due time as what is left after waiting in the router. Open with `GPTPS_BALANCE_BY_DEADLINE` to have the router's own queue order by due time too: under a backlog most work waits there, where an EDF scheduler on the shards cannot see it. A tag (`GPTPS_SUBMIT_TAG`, ABI 2.12, passed in a `gptps_submit_ext`) is forwarded to the shard and put on the router's own events (`QUEUED`, a cancel in the router, close); a start time is not forwarded.

```c
p = gptps_pool_open(4, &cfg); gptps_pool_register_task(p, &def);
b = gptps_balance_open(p, NULL);              // BEFORE submitting; NULL cfg => depth 2x workers
gptps_balance_set_event_cb(b, on_event, ud);  // events carry BALANCE handles
gptps_balance_submit(b, "resize", buf, len, &h);
gptps_balance_submit_ex(b, "resize", buf, len, /*priority*/ 5, &h);
... gptps_pool_close(p); gptps_balance_close(b);   // close AFTER the pool
```

- **Events:** the host sees the engine's lifecycle events for balanced work with the
  handle rewritten to the balance handle, plus a `QUEUED` emitted here at submit (the
  item queued *here*) and a terminal `DEAD_LETTERED` / `DROPPED` for an item this module
  could not hand over (shard refused the submit, or close with work still queued).
  Every balance handle reaches exactly one terminal event — enforced *here*, not
  merely inherited: the router drops its shard-handle mapping on the first terminal
  event, so a later one for the same shard handle finds nothing and is not forwarded.
  That makes the guarantee hold even for a `GPTPS_TASK_SERVICE`, whose handle emits
  one terminal event per run. **A service is refused** (`GPTPS_E_INVAL` at submit):
  taking its first run-end for the item finishing would leave the router counting a
  free slot that does not exist — and, worse, would drop the item from the list
  `gptps_balance_close` cancels, so close would free the balancer with the instance
  still running and its observer still registered. That is a use-after-free, not a
  skew, which is why it is refused at the boundary rather than accounted for. Start
  services on the pool's shards directly (`gptps_pool_shard`); a balancer is for work
  items. Work submitted straight to a shard is neither seen nor counted.
- **`shard_depth`:** how many items may occupy a shard at once (running + waiting to
  run in *its* queue). Snoozed items, failed ones waiting out a `retry_backoff_seconds`
  that is not 0 and attempts pending on `gptps_complete` do not count, so a shard may hold more;
  `gptps_balance_shard_load` includes them.
  Deep enough that the engine's skip-to-fit and starvation guard still
  have something to order; shallow enough that a late-arriving long item cannot bury a
  shard. Set it to `max_concurrent_tasks` for no prefetch at all.
- **Priority** orders the router queue (then FIFO) and is passed to the shard on
  dispatch, so the engine's ordering agrees with the router's.
- **`gptps_balance_queued()`** / **`gptps_balance_shard_load(i)`** are the gauges;
  install `stats` on the shards for everything else.
- **Cost:** one lock and one hash lookup per event, and one O(1) `gptps_engine_counts`
  when a shard is full or holds snoozed, backing-off or pending items while work is queued here; a
  copy of the payload while the item waits here (the engine copies again at dispatch).
  A submit checks the type on
  shard 0 with one `gptps_task_lookup` (one engine lock, not two); a cancel in the router
  takes the item out of its heap in O(log n) and frees its payload at once; the router's
  heap and hash tables shrink as they empty, so memory follows the current backlog, not
  its peak.
- **THREADED shards only**: dispatch is driven from their dispatcher threads.
- **Measured — and where it does NOT help.** `examples/bench_balance.c` runs the same
  heavy-tailed workload (1 in 32 items 100× longer) through round-robin `pool` and
  through `balance` on the same 4 shards. On a 32-thread machine, makespan vs ideal:

  | items | round-robin | late binding | balance / rr |
  |---:|---:|---:|---:|
  | 200 | 1.98× | 1.44× | **0.73** |
  | 1,000 | 1.54× | 1.07× | **0.69** |
  | 20,000 | 1.01× | 0.98× | 0.96 |

  The last row is the honest one: on a long, stationary stream the law of large
  numbers balances round-robin for free, and this module buys nothing. It earns its
  place for **batches and bursts** — "render these 40 thumbnails", "process this
  upload" — where a few long items landing on one shard is the whole makespan, and
  for **per-item wait**, where a short item is no longer stuck behind a long one.
  Task bodies spin, so the bench needs ≥ 4 free cores to mean anything.
- **Not** cross-process (`xport` in engine mode is a fine thing to put behind a
  shard) and **not** a scheduler for the shards' own queues.

## dedup — one item per key: coalescing submit and a recent window

`gptps_dedup.c` / `gptps_dedup.h`. Submit under a key; if an item with that key is
queued or running, nothing is submitted and you get **its** handle back. A constraint
hook could refuse the duplicate instead, but its refusal is `DENY`, which dead-letters
the duplicate with `GPTPS_E_DENIED` and never tells the submitter which handle is doing
the work.

```c
gptps_dedup *dd = gptps_dedup_install(engine, NULL);       /* BEFORE submitting */
gptps_dedup_outcome how;
gptps_dedup_submit(dd, "invoice-4711", "render", buf, len, NULL, &h, &how);
/* how: GPTPS_DEDUP_NEW (submitted now), _INFLIGHT (h is the running one's),
 *      _RECENT (h ended within recent_ttl_ms) */
gptps_shutdown(engine); gptps_dedup_close(dd);
```

- **Keys:** a string (`gptps_dedup_submit`, up to `max_key_len` bytes, the item's tag
  left alone) or the ABI 2.12 tag itself (`gptps_dedup_submit_tag`, which submits the
  item with that tag, so the key shows on every event and in `gptps_ctx_tag`).
- **A key is freed by the item's terminal event** — FINISHED, DROPPED, DEAD_LETTERED or
  FAILED/`GPTPS_E_CANCELLED`. A failed attempt with a retry ahead, a backoff, a
  REQUEUE, a snooze, a preempt or a pending completion keeps it. Service types are
  refused (`GPTPS_E_INVAL`): their handle ends once per run.
- **Submitting a key again from your event callback:** that callback runs before the
  add-on sees the event, so call `gptps_dedup_on_event(dd, ev)` first in it. Without the
  call, a resubmit made on the item's `FINISHED`, or on the `FAILED` of an item cancelled
  while it ran, is answered `GPTPS_DEDUP_INFLIGHT` with the item that just ended.
- **Recent window:** `recent_ttl_ms` keeps a key after a FINISHED item, so a retried
  request inside the window gets `GPTPS_DEDUP_RECENT` instead of running again;
  `GPTPS_DEDUP_REMEMBER_FAILED` keeps every ending. `gptps_dedup_lookup` says how it
  ended; `gptps_dedup_forget` frees a key early.
- **The submit/finish race is closed without holding a lock across `gptps_submit`:** an
  end that arrives before the submit returns is kept in a small ring and claimed by
  the submit; if the ring overflowed, the submit asks `gptps_item_state` and frees the
  key (outcome unknown, so not remembered). No key is ever stranded. A second thread
  submitting the same key meanwhile waits for the first (bounded, then
  `GPTPS_E_BUSY`).
- **Bounded:** `max_keys` entries (default 1024) and their key storage are allocated
  at install, nothing later. A new key with the table full evicts the oldest recent
  key; with every entry a key in flight it is refused with `GPTPS_E_FULL` — never
  submitted untracked. Every call is O(1) expected; `gptps_dedup_get_counts` reports
  coalesced, recent hits, evictions and refusals.
- **Settings** (live; [docs/CONFIG.md](../docs/CONFIG.md#dedup)): `dedup.recent_ttl_ms`
  applies to the keys remembered already too, counted from when their items ended (a key
  whose time was up stays free); `dedup.remember_failed` to the items that end after it.
  Neither touches a key in flight.
- **With `durable_queue`:** route new submits through `gptps_dq_submit_ex` with the
  config's `submit` hook, and after a restart put recovered items back under their keys
  with `gptps_dedup_adopt` from the queue's resubmit callback. The table itself is in
  memory: the recent window does not survive a crash.

Example: [`examples/coalesced_sync.c`](../examples/coalesced_sync.c) - one sync at a time per customer, no edit missed.

## durable_queue — crash-durable submission

`gptps_durable_queue.c` / `gptps_durable_queue.h`. Submit through `gptps_dq_submit()`
instead of `gptps_submit()`: the `(task, payload)` is written to an append-only journal
and `fsync`'d **before** the task is enqueued, so a crash afterward is recoverable. The
module registers an observer that closes a record when its task finishes or is dropped,
and quarantines it when the task is dead-lettered; `gptps_dq_recover()` re-submits
anything a prior run left pending.

- **Guarantee:** at-least-once — task bodies must be idempotent.
- **Options survive a restart.** `gptps_dq_submit_ex` (and `gptps_dq_submit_batch_ex`,
  one set for the whole batch) take `gptps_submit_options` and journal them with the
  record: priority, failure policy, timeout and due time (`GPTPS_SUBMIT_DEADLINE`). The
  due time is journaled on the **wall clock**, since the engine's clock does not outlive
  the process, and recovery turns it back into "due in N ms" — an item whose due time
  passed while the host was down comes back due now, where `gptps_sched_shed_late` can
  refuse it. A start time (`GPTPS_SUBMIT_NOT_BEFORE`, passed in a `gptps_submit_ext`)
  is journaled the same way: recovered before its start, a record waits for what is
  left of it. A tag (`GPTPS_SUBMIT_TAG`) is journaled with the options too, so recovered
  work keeps it. Journals stay readable both ways: one written without options recovers as
  before, and an older build skips the options and recovers the work.
- **Set-aside runs** (ABI 2.12): a `GPTPS_EV_SNOOZED` - the body snoozed, or the item
  was preempted - closes the run as a `FAILED` does (the record is no longer in flight,
  so a crash before its next run is not counted against it) and leaves the record open:
  the item runs again. A body's `GPTPS_EV_PROGRESS` journals nothing and takes no lock.
- **Journaling does not stall the engine.** Only the submitting thread waits for the
  disk: no lock the engine's threads need is held across the fsync, and submits made at
  the same time share one fsync (group commit). To journal many items from one thread,
  `gptps_dq_submit_batch` pays one fsync for all of them.
- **Which handle a recovered record runs under.** Events carry no payload, so set
  `gptps_dq_set_resubmit_cb` before `gptps_dq_recover`: it reports each record the queue
  hands back to the engine with its new handle.
- **On macOS** the fsync is `F_FULLFSYNC`, the only one there that flushes the drive's
  cache; a plain `fsync` can still lose data to a power cut.
- **Compact when the engine is quiet:** a compaction holds the queue while it rewrites
  and fsyncs the journal.
- **Compaction bounds the journal, not memory.** A record gives back its name and
  payload as it closes, and closed records leave the in-memory table once they are half
  of it, so memory follows the open and quarantined records; only the file grows until
  `gptps_dq_compact()`. The event path (an 'S' and a closing marker per task) allocates
  nothing and makes one write per marker.
- **Quarantine drains are at-least-once too.** `gptps_dq_drain_quarantine()` compacts
  the drained records out of the journal afterwards; until that compaction is durable
  they can still be read back, so a restart hands them to your callback **again**. Fine
  for an idempotent callback, not fine for one that bills or emails — use
  `gptps_dq_drain_quarantine_ex()`, which reports the compaction status separately from
  the drained count.
- **`GPTPS_E_IO` means it did not happen.** A submit, batch or retraction that returns
  `GPTPS_E_IO` leaves nothing a restart or a power cut can bring back: the queue cuts
  its write back out of the journal, and makes the cut durable, before it answers. If
  even that fails, the queue *breaks*: what those calls wrote may still come back, every
  later durable call fails, and an error goes to the log sink, until
  `gptps_dq_compact()` succeeds. A directory the queue cannot sync at all — one it may
  write but not read, or on a file system with no fsync for a directory — is not an
  error, but there a power cut can still undo a compaction.
- **Cancelling:** `gptps_cancel()` stops the current execution only. The record stays
  pending, and the next run's `gptps_dq_recover()` re-submits it. To withdraw the work
  itself, call `gptps_dq_cancel(dq, handle)`: it makes the retraction durable, then
  cancels.
- **Shutdown is not a verdict.** Work the engine gives up on at teardown stays pending
  rather than being quarantined or dropped: whatever a MANUAL host leaves unstepped,
  running work the grace cancels, work still queued or in backoff when
  `limits.shutdown_grace_ms` expires, and a requeue item the drain will not start again.
  The next run recovers it.
  Teardown's dead letters and drops are marked `GPTPS_EV_FLAG_SHUTDOWN`; a body that
  itself returns `GPTPS_E_SHUTDOWN` gets that status without the flag, and is judged by
  its failure policy like any other failure. A body that returns `GPTPS_E_CANCELLED`
  itself (`GPTPS_EV_FLAG_SELF_CANCELLED`) ended its own work: its record closes.
- **Recovering under backpressure.** `gptps_dq_recover()` may be called again: each call
  offers only the records with no execution in this run yet, so with
  `limits.max_intake_depth` set it re-submits what fits and a later call offers the
  rest.
  Stop when a call re-submits nothing although the engine has drained — a record whose
  type is not registered is refused every time.
- **Crash loops end.** A task that takes the whole process down — a segfault, an abort,
  the OOM killer — is never dead-lettered, so it used to be recovered by every run and
  kill every run. The journal now notes when each attempt starts and ends. A record
  that was running when the process died twice becomes a *suspect*, and suspects go
  back one at a time, so the next death points at one record rather than at everything
  that ran beside it. At three deaths it is quarantined at open, with a warning to the
  log sink. Any attempt that ends clears the count. A suspect that snoozes, or fails and
  is retried, has had its turn: the next one goes, and a death while both run
  quarantines neither.
- **A damaged journal is not destroyed.** A record torn at the end of the file — what a
  crash leaves — is dropped silently, as before. Damage anywhere else is skipped and
  every valid record after it kept; the original is copied to `<journal>.corrupt` first
  (`.corrupt.1` to `.corrupt.9` when that is taken, and once all ten are, over the
  oldest), and a warning goes to the log sink. A record that claims more bytes than the
  file holds looks like a torn write, so the valid records after it are kept in the
  copy only: if no copy can be made, `gptps_dq_open()` returns NULL and leaves the
  journal as it was. A record that verifies but that no writer makes is damage too: a
  submitted record numbered at or below one before it, or any record numbered past
  2^63-1.
- **`GPTPS_E_FULL` from a durable submit** is usually `gptps_submit`'s: a bounded
  engine or the intake is full, and a retry can succeed. It also means the queue has
  used its last record number, 2^63-1, which only a damaged journal brings about: then
  nothing is written, every submit returns it until the journal is opened again
  without that record, and the open says so in the log.
- **Not for services that exit cleanly.** A `GPTPS_TASK_SERVICE` without
  `GPTPS_TASK_RETIRE_ON_OK` reports `FINISHED` each time its `run()` returns `GPTPS_OK`,
  so its first clean exit closes the record. One that runs until stopped keeps it.
- **Ordering:** call `gptps_dq_close()` **after** `gptps_shutdown()`.
- **Portability:** Linux/macOS/Windows (via the `addon_compat` mutex + fsync shim).

```c
gptps_dq *dq = gptps_dq_open(engine, "queue.journal");
gptps_dq_recover(dq);                              /* replay prior-run survivors */
gptps_dq_submit(dq, "resize", buf, len, &handle);  /* durable submit */
gptps_shutdown(engine);
gptps_dq_close(dq);
```

## gpu_quota — admission quota over a named resource

`gptps_gpu_quota.c` / `gptps_gpu_quota.h`. Caps total in-flight GPU usage so the engine
never *starts* more GPU work than your budget allows.

**Read this one first if you are learning the named-resource API.** It is a thin wrapper
over `gptps_define_resource` / `gptps_set_task_resource_cost` / `gptps_resource_usage`
and carries no counter, no lock, and no bookkeeping — about 90 lines, most of them
comment. "GPU units" is not a mechanism, it is a *name* for one: swap the string and the
same code caps licence seats, IO bandwidth, or a per-tenant quota. That is why the core
has no idea what a GPU is.

- **Scope:** admission-level *oversubscription prevention*, not driver-level VRAM
  enforcement (that needs vendor APIs). Pair it with an OOP/cgroup memory cap for hard
  limits.
- **Careful with the budget's meaning:** the engine admits when
  `reserved + cost <= budget`, so a budget of **zero** with a non-zero cost admits
  **nothing** — it is the most restrictive setting, not "unlimited".
- **Ordering:** the engine owns the budget, so `gptps_gpu_quota_close()` only releases
  the handle.

```c
gptps_gpu_quota *q = gptps_gpu_quota_install(engine, /*total*/ 8, /*unused*/ 0);
gptps_register_task(engine, &def);
gptps_gpu_quota_set_task_units(q, "infer", 2);   /* each item costs 2 units */
gptps_shutdown(engine);
gptps_gpu_quota_close(q);
```

Before ABI 2.0 this was a constraint + observer pair with its own counter, keyed off a
`gptps_cost.gpu_units` field. It had to infer releases from the event stream by task
name, which leaked the budget on any terminal path the observer did not see — and there
was one. Reserving through the core deletes the failure mode instead of patching it.

## gpu_quota_plugin — the same policy, as a binary plug-in

`gptps_gpu_quota_plugin.c`. Same behaviour, other tier: the host calls **nothing**. Load
it by path and configure it entirely through settings —

```toml
addons = ["/usr/local/lib/gptps/gpu_quota_plugin.so"]
[tasks.render]
"gpuq.units" = 2
```
```sh
gpuq.total_units = 4     # or set live via gptps_settings_set
```

Namespaced `gpuq`, so it cannot collide with anything else — including with the Tier-A
`gpu_quota` above, whose resource is called `gpu`. Both can be loaded at once.

## keyed — per-key concurrency limits and per-key ordered strands

`gptps_keyed.c` / `gptps_keyed.h`. The core limits concurrency per task type (slots,
memory, named resources); "at most two jobs per customer", "one job per account" and
"this device's commands in order" are limits per *key*, which is policy over the item:

```c
gptps_keyed *k;
gptps_keyed_config c;
memset(&c, 0, sizeof c); c.struct_size = sizeof c; c.limit = 2;
gptps_keyed_install(e, &c, &k);                       /* setup time */

/* limit: a plain submit, keyed by its tag (ABI 2.12) - at most 2 per tenant */
x.base.flags |= GPTPS_SUBMIT_TAG; x.tag = tenant_id;
gptps_submit_ex(e, "job", p, n, &x.base, &h);

/* strand: one at a time per key, strictly in submit order */
gptps_keyed_submit(k, device_id, "cmd", p, n, NULL, &h);
/* ... */
gptps_shutdown(e);
gptps_keyed_close(k);                                 /* after shutdown */
```

**Limit.** Each item admitted gets a key - from a key function you pass (it may also
give the item a limit of its own, a tenant's plan say), or from the `keyed.key` setting:
`tag` (the default; an untagged item is not limited), `task` or `task+tag`. An item whose
key has `keyed.limit` attempts in flight is DEFERred and asked again `keyed.recheck_ms`
later. The count is per attempt in flight: taken at admission, given back when that
attempt ends (`FINISHED`, `FAILED`, `SNOOZED`, `DEAD_LETTERED`, `DROPPED`), so an item
backing off or snoozing holds none and a pending one (`gptps_complete_later`) does. The
first ask after a failed attempt never admits: the item comes back 1 ms later, or when
every other constraint's wait is over, so one waiting out a `gptps_retry` delay holds no
count either, in either install order. The count
is held per handle, so a re-admission of the same attempt (another constraint DEFERred
it after this one admitted it; a preempt gave it back before it started) is not counted
twice, and an end with no count gives nothing back.

**Strand.** `gptps_keyed_submit(k, key, ...)` takes the place in line first, then
submits with the add-on's own tag (top bit set). Guarantee: a strand item is not
admitted until every item submitted before it through `gptps_keyed_submit` with the same
key has reached its terminal event - not merely ended an attempt. So one runs at a time
per key, in the order the calls took the add-on's lock, whatever the priorities; a head
that retries, snoozes or waits for a start time holds its line; a cancelled item still
in line leaves it; other keys go on. Do not strand work that never ends (`REQUEUE`
items, services): it blocks its key. A dead-lettered strand item goes back with
`gptps_keyed_redrive(k, dl, &h)` from a `gptps_dead_letter_drain` callback: under its old
key, at the end of that key's line. Resubmitting it with `gptps_submit_ex`, as for other
work, would run it outside the line, beside the item its key has running.
`gptps_keyed_key_of_tag(k, dl->tag, &key)` tells the key; dead-lettered items' keys are
kept in the strand entries they used, so size `max_strand` for them too.

**Cost.** Admission and an attempt's end are O(1) expected (hash lookups under one leaf
lock). A held-back item is re-asked every `keyed.recheck_ms` (default 10 ms): a DEFER
is a wait in time and nothing wakes it early, so a freed key is taken up within that
interval and a strand of short items runs at most about one item per interval. Every
table is sized at install (`max_keys`, `max_running`, `max_strand`) and never grows; a
full table fails safe - the item waits rather than run over its limit
(`gptps_keyed_stats.overflow`, one WARN), and `gptps_keyed_submit` returns
`GPTPS_E_FULL`. MANUAL and THREADED. No core change. Tested by `test_keyed`.

Example: [`examples/tenant_limits.c`](../examples/tenant_limits.c) - two jobs at once per tenant, commands in order per device.

## ledger — what became of each handle

`gptps_ledger.c` / `gptps_ledger.h`. The core pushes state as events and answers
`gptps_item_state` only while an item is inside it; "what happened to handle 4711",
"what of tenant 7 is still waiting" and "cancel everything tagged batch 12" need a
table the host keeps. `examples/item_ledger.c` writes one by hand; this is that table,
generalised: one row per handle with its task, tag (ABI 2.12 `GPTPS_SUBMIT_TAG`), state
(queued, running, waiting, finished, cancelled, dead-lettered, dropped), attempt, runs,
snoozes, last status, last progress report and its queue / start / end times.

- **No host lock around submit.** Rows are made by whichever event arrives first, and
  a late event never moves a row backwards (a late `QUEUED` only fills in the time, a
  `RETRIED` after the cancel that ended the item changes nothing); a service
  is `WAITING`, and live, between its runs.
- **Bounded, with a stated eviction order.** `capacity` rows allocated at install, none
  per event. Ended rows go first, the one that ended longest ago first; a live row only
  when none has ended, counted in `evicted_live` (0 is the proof the table is big
  enough). A late event of a row already dropped makes no ghost row: the late `QUEUED`
  is matched against the handles dropped before their `QUEUED` arrived, any other
  against `gptps_item_state`.
- **Search and bulk cancel by predicate.** `gptps_ledger_find` copies the rows a
  predicate selects (live first, oldest first); `gptps_ledger_cancel_where` cancels the
  live ones (`gptps_cancel_ex` flags: 0, or `GPTPS_CANCEL_REQUEUE` to preempt), outside
  the ledger's lock, so each still gets exactly one terminal event, the engine's.
- **Costs:** every event and lookup O(1) expected (a `FINISHED` adds one
  `gptps_task_flags`); find and cancel_where O(rows held).
- **Ordering:** install before you submit; `gptps_ledger_close()` after `gptps_shutdown()`.

```c
gptps_ledger *lg;
gptps_ledger_install(engine, 4096, &lg);              /* BEFORE submitting */
gptps_ledger_get(lg, h, &row);                         /* row.state, row.tag, ... */
gptps_ledger_cancel_where(lg, is_batch12, NULL, 0, &n);
gptps_shutdown(engine); gptps_ledger_close(lg);
```

No core change. Tested by `test_ledger` (MANUAL ordering cases, eviction, forced late
events, a THREADED service and a THREADED burst).

Example: [`examples/cancel_batch.c`](../examples/cancel_batch.c) - a job table, and a batch cancelled by its tag.

## orch — run-after / fan-in dependencies

`gptps_orch.c` / `gptps_orch.h`. Gate a submission on a set of handles and release it
once they have all reached a terminal state. Built entirely on the observer seam plus
`gptps_submit`, which is the proof that task dependencies belong on top of GPTPS rather
than in the dispatcher.

**Submit options (1.8).** `gptps_orch_after_ex` takes `gptps_submit_options`. A held gate keeps them, and its due time counts from the call, not the release, so work that waited past its due time behind its dependencies is submitted due now.

- **What counts as terminal:** `FINISHED`, `DROPPED`, `DEAD_LETTERED`, or `FAILED`
  carrying `GPTPS_E_CANCELLED`. A plain `FAILED` is **not** terminal — it is emitted
  after every failed *attempt*, and a dependency that merely retries must not release
  your gate. Terminal is not success: a dependency that dead-letters or is dropped
  releases the gate too. A step that may run only after its prerequisite succeeded
  takes the `GPTPS_ORCH_ALL_SUCCESS` rule (below), or is gated in the host on that
  handle's own `FINISHED`, as [`examples/success_gate.c`](../examples/success_gate.c)
  shows.
- **Two shapes do not terminate like a one-shot**, and they fail in opposite
  directions. A task type with `GPTPS_ON_FAILURE_REQUEUE` never terminates while it
  keeps failing, so a gate on it waits — correctly — until shutdown dead-letters it.
  A `GPTPS_TASK_SERVICE` instance terminates too *often*: under the default always-up
  policy every clean exit emits a `FINISHED` before the restart, so a gate on one
  releases on the first run to end, not when the service stops.
- **Retention is bounded on request.** Completed handles are remembered so a gate
  created *after* a dependency finished still resolves. `gptps_orch_install` keeps them
  for the process lifetime; `gptps_orch_install_ex(e, cap)` drops the set once it
  reaches `cap`, and `gptps_orch_prune(o)` drops it on demand. Dropping is always safe
  — no *unreleased* gate reads the set — and its only cost is that a gate created
  afterwards which names an already-finished handle waits forever, which is the same
  outcome as creating a gate too late.
- **A gate that never gets submitted is visible.** A gate whose deps are all satisfied
  is submitted at once, and that submit can be refused (type paused, intake full, name
  never registered, cost that can never fit). The orchestrator retries the transient
  cases a bounded number of times and then gives up, so such a gate never holds
  `gptps_orch_pending()` above 0 — which is what makes it a usable drain predicate (for
  gates on handles this engine issued and still remembers, see the retention bullet
  above; a dependency handle of 0 is refused with `GPTPS_E_INVAL`), and also what would
  otherwise hide the failure. `gptps_orch_stalled()` counts the gates it gave up on,
  `gptps_orch_stalled_at()` names one and reports the status it was refused with, and
  `gptps_orch_retry()` re-submits them all once you have fixed the cause, or
  `gptps_orch_discard_stalled()` frees them unrun.
- **Memory follows the gates that are left.** A gate's task name, payload copy and
  dependencies are freed when it is submitted; the orchestrator keeps only gates still
  waiting and abandoned ones (and, for a `gptps_orch_gate` gate, a small record while
  its task runs), so a long-running host gating thousands of jobs a night does not
  keep their payloads.
- **A terminal event costs O(1 + k)** (2.12), k = the gates waiting on that handle: a
  reverse index maps each awaited handle or gate id to its waiting gates, so an event
  no gate names is one lookup, not a walk over every gate held. Gates whose submit was
  refused transiently wait on an explicit READY list, retried in creation order on each
  terminal event. `gptps_orch_pending()` and `gptps_orch_stalled()` are O(1).
  `tests/test_orch_perf.c` holds the curve to linear.

**Graphs (2.12).** `gptps_orch_gate(o, &spec, &id)` makes a gate with an id at once,
and an id is accepted anywhere a dependency handle is (by `gptps_orch_after` too), so a
graph of any depth is declared up front. A dependency must name an id issued before the
gate, so a cycle cannot be declared at all.

- **Trigger rules** (`spec.trigger`): `ALL_DONE` (the default, `gptps_orch_after`'s
  rule), `ALL_SUCCESS`, `ANY_FAILED`, `ANY_DONE`, `ANY_SUCCESS`, `NONE_FAILED`,
  `ALL_FAILED`. Each decides as early as it can, and a gate whose rule can no longer be
  met is **SKIPPED** - an outcome its own dependents see, which is how a failure runs
  down a graph: an `ALL_SUCCESS` chain behind a failure is skipped level by level, an
  `ANY_FAILED` cleanup gate fires, a `NONE_FAILED` gate treats skipped as fine.
- **Data passing**: `spec.combine` builds the released task's payload from its parents'
  captured `FINISHED` results. Both copies are bounded: at most `capture_max` bytes per
  parent (default 4096), at most `combine_cap` bytes out.
- **Latches**: `gptps_orch_latch` makes a gate with no task that the host opens
  (`gptps_orch_open`, SUCCESS or FAILED): a start switch to declare a whole graph
  behind, or a dependency on something outside the engine.
- **Cancel and inspect**: `gptps_orch_cancel(o, id)` resolves a waiting gate FAILED /
  `GPTPS_E_CANCELLED` (its dependents react by their rules) or cancels its item in the
  engine once submitted; `gptps_orch_gate_state` says where a gate is, and
  `spec.notify` delivers RELEASED (with the item's handle) and RESOLVED notes, outside
  the orchestrator's lock.

```c
gptps_handle go, a, b, c, bc[2];
gptps_orch_spec s = { sizeof s };
gptps_orch_latch(o, &go);
s.task = "fetch";  s.deps = &go; s.ndeps = 1; gptps_orch_gate(o, &s, &a);
s.task = "parse";  s.deps = &a;  s.trigger = GPTPS_ORCH_ALL_SUCCESS; gptps_orch_gate(o, &s, &b);
s.task = "report"; s.deps = &a;  gptps_orch_gate(o, &s, &c);
bc[0] = b; bc[1] = c;
s.task = "alert";  s.deps = bc; s.ndeps = 2; s.trigger = GPTPS_ORCH_ANY_FAILED; gptps_orch_gate(o, &s, NULL);
gptps_orch_open(o, go, GPTPS_OK);   /* now it runs */
```

```c
gptps_orch *o = gptps_orch_install(engine);
gptps_submit(engine, "A", ..., &hA);
gptps_submit(engine, "B", ..., &hB);
gptps_handle deps[2] = { hA, hB };
gptps_orch_after(o, "C", ..., deps, 2, NULL);   /* C runs after A and B */

/* did anything fail to launch? */
if (gptps_orch_stalled(o)) {
    char task[64]; gptps_status why;
    gptps_orch_stalled_at(o, 0, task, sizeof task, &why);
    fprintf(stderr, "gate on '%s' never ran: %s\n", task, gptps_strerror(why));
    /* ... fix it (resume the type, register the name), then: */
    gptps_orch_retry(o);
}
gptps_shutdown(engine); gptps_orch_close(o);
```

## pool — scale UP by composition

`gptps_pool.c` / `gptps_pool.h`. The core is a single-writer engine — one lock, one
dispatcher — which is simple, correct, and the single-node throughput ceiling. Rather
than complicate the core, this runs **N independent engine shards** (each its own lock,
dispatcher and worker pool) and routes each submit to one. It needs **no engine change
at all**, which is the whole point: that file is the proof that scale-by-composition
works.

**Submit options (1.8).** `gptps_pool_submit_ex` and `gptps_pool_submit_keyed_ex` take `gptps_submit_options` and hand them to the chosen shard unchanged — a due time included, since every shard shares the process's clock.

- **Sizing:** with N shards you get N independent budgets, so set `cfg->limits` so the
  shards *sum* to what the machine can bear. A NULL cfg auto-tunes each shard to the
  whole machine, which oversubscribes for N > 1.
- **Routing:** `gptps_pool_submit` is round-robin; `gptps_pool_submit_keyed` pins a key
  to a shard (per-tenant locality, or order among items sharing a key).
- Register the **same** task types on every shard — a submit may land on any.

Measured on a 32-core box: aggregate tiny-task throughput ~15k/s at 1 shard to ~290k/s
at 8 (see `examples/bench_pool.c`).

## ratelimit — token-bucket rate limits at admission

`gptps_ratelimit.c` / `gptps_ratelimit.h`. "At most N starts per period, bursts of up
to B" — per task type (the default), per item tag (`GPTPS_SUBMIT_TAG`, ABI 2.12: per
tenant, per API key), for the whole engine, or per a key the host's function computes
(which may also exempt an item):

```c
gptps_ratelimit *rl;
gptps_ratelimit_install(e, NULL, &rl);            /* setup time; limits nothing yet */
gptps_ratelimit_set(rl, "fetch", 10, 1000, 5);    /* "fetch": 10 a second, bursts of 5 */
gptps_ratelimit_set(rl, NULL, 1, 60000, 1);       /* every other type: one a minute */
/* ... */
gptps_shutdown(e);
gptps_ratelimit_close(rl);                        /* after shutdown */
```

Each start of a run takes a token — a first attempt, a retry, a service restart, a run
after a snooze. An item with no token is answered `GPTPS_DEFER` with `retry_after_ms`
set to exactly when the next token is due: it waits in the delayed queue holding no
slot, memory or budget, and nothing polls. The bucket is GCRA in integer units of
1/count ms, so a rule is a whole count over a whole period and never drifts: over any
window of t ms there are at most burst + floor(t · count / period) starts.

A token is held for its item until the item's `STARTED`, so a constraint consulted
after this one that denies the item, a cancel, or a preempt before it runs, does not
waste one: an item that ends without starting gives it back. Tokens are not saved up,
though. An item back at admission because another constraint deferred it gives its old
token back and takes one for that moment, so when an outage ends or a quota opens the
held items start at the rule's rate, in either install order, and not all at once. If
others of its key are waiting meanwhile, a held-back item steps aside so that it does
not keep the tokens from them, and may start later than the other constraint alone would
have let it: by an eighth of the time it was held back, or one interval if that is more.
The bound assumes an admitted item starts promptly; one admitted and not yet started when
the next token comes can start together with that token's item.
Rules change live through the settings
`ratelimit.rate` / `ratelimit.burst` (the default rule) and
`tasks.<name>.ratelimit.rate` / `.burst` (registered by the first `gptps_ratelimit_set`
for that type - call it with count 0 to leave a type's limit to the operator's file),
written `10/s`, `5/250ms`, `100/2m`, `1/h`, `3/d`, or `0` for unlimited.

Bounded: every table is allocated at install (`max_keys` buckets, `max_rules`,
`max_charges` held tokens; 1024 / 64 / 1024 by default), nothing after. A full bucket is
recycled first, which loses nothing; when none is, a new key waits until the soonest
fills (fail closed), or with `GPTPS_RATELIMIT_FAIL_OPEN` runs unlimited — counted
either way in `gptps_ratelimit_get_stats`. Cost: an admission is one hash lookup (O(L)
for a task name of L bytes); d items waiting on one key cost O(d) answers per token,
because each token wakes them all and the engine's priority order picks the one that
takes it. `GPTPS_RATELIMIT_BOOK` makes that O(1) by booking the next token for each
deferred item, at the price of serving the items of one key first-deferred
first-served. A booked item asked after its time (every slot was busy) waits for the
next token or goes to the end of the line, so passed bookings are not started together
(`late` counts them). Works in MANUAL and THREADED mode; thread-safe (one leaf mutex). No core
change. Tested by `test_ratelimit` (an engine: MANUAL, THREADED, settings, another
constraint in both orders, the O(d) vs O(1) shape) and `test_ratelimit_unit` (the
arithmetic, and a small engine model, on a hand-set clock).

Example: [`examples/api_rate_limit.c`](../examples/api_rate_limit.c) - a per-type rule that the operator's TOML file overrides.

## remote — the cross-host wire protocol (codec; transport pending)

`gptps_remote.c` / `gptps_remote.h`. `xport` says the local socketpair "is the only
thing standing between this and cross-MACHINE execution: swap it for a TCP socket and
the same protocol reaches another host." That is true of the *shape* and false of the
*details*, and this module exists to make the details honest.

**Today it is the codec only, deliberately.** A wire format is a second
forever-contract standing beside ABI 2.0 — once one peer anywhere speaks version 1,
every future version must interoperate with it, and unlike a C ABI there is no
compiler to catch a violation and no way to recall a deployed peer. So the bytes are
defined, exhaustively tested and reviewable on their own, before a socket exists to
hide bugs behind.

What a network commits to that a socketpair does not, and what this fixes:

- **Byte order.** `xport` writes raw native-endian integers — free on one machine,
  silent corruption between a little-endian client and a big-endian server. Everything
  here is explicitly big-endian, written byte by byte: never a `memcpy` of an integer,
  never a cast of the buffer to a struct pointer (which is also an alignment fault on
  strict targets). The tests assert the **actual bytes**, not a round trip — a round
  trip passes just as happily on a native-endian codec.
- **`gptps_status` values become wire-visible.** The enum fixes only `GPTPS_OK = 0`;
  the rest are positional. The wire carries its own stable codes, and one from a newer
  peer degrades to `GPTPS_E_IO` rather than being reinterpreted.
- **A request id**, so a transport *can* multiplex. `xport` now carries one too (its
  links are multiplexed, `max_in_flight` per worker); the codec here defines the same
  idea with a fixed width and byte order a foreign peer can rely on.
- **A length cap that is a defence.** `xport` allows 256 MiB, reasonable against your
  own forked child; from an unauthenticated peer it is one-packet memory exhaustion.
  Default here is 1 MiB, per-link configurable, and checked *before* the caller is
  told how many bytes to read.

**Security, plainly:** the `task` field of a request is a dispatch key chosen by the
peer. On a listening socket that is remote code *selection* by whoever can connect.
There is no authentication and no encryption here by design — run it inside a trusted
boundary (loopback, WireGuard, a TLS terminator, an SSH tunnel), never on an open port.

## retry — retry rules, backoff and jitter

`gptps_retry.c` / `gptps_retry.h`. The core retries every failure the same way, after
a constant `retry_backoff_seconds`; which failures are worth retrying, and how long to
wait, is policy. A program's exit code usually says: a vendor's convention might be 1
retry, 2 bad input (never), 3 licence server (retry, much later). An in-process body
says it with its status. This add-on maps either to a decision, per task type or for
every type:

```c
gptps_retry *r;
gptps_retry_rule x;
gptps_retry_install(e, &r);                          /* setup time */
gptps_retry_on_exit(r, NULL, 2, GPTPS_RETRY_NEVER);  /* any task: 2 is final */
gptps_retry_on_exit(r, "mrp", 3, 3600000);           /* "mrp": 3 waits an hour */
gptps_retry_on_status(r, NULL, GPTPS_E_INVAL, GPTPS_RETRY_NEVER);  /* any exec kind */

memset(&x, 0, sizeof x);                             /* "fetch": 100 ms, 200, 400 ... */
x.struct_size = sizeof x; x.task_name = "fetch";     /*   up to 30 s, full jitter     */
x.match = GPTPS_RETRY_MATCH_ANY; x.wait_ms = 100; x.multiplier_pct = 200;
x.max_wait_ms = 30000; x.jitter = GPTPS_RETRY_JITTER_FULL;
gptps_retry_set(r, &x);
gptps_retry_seed(r, seed);                           /* reproducible waits */
/* ... */
gptps_shutdown(e);
gptps_retry_close(r);                                /* after shutdown */
```

It reads each attempt's `FAILED` (observer seam) - its status, its attempt number, and
for a `PROGRAM` its `exit.code` or `start.error` - and decides the item's next attempt
at admission (constraint seam): `GPTPS_RETRY_NEVER` refuses it, dead-lettering the item
with `GPTPS_E_DENIED` (the dead letter keeps its stderr tail); a wait holds it that much
longer, as a constraint `DEFER`; `0` is an explicit "as the policy says", so one task
can opt out of an all-tasks rule.

- **Backoff.** A `gptps_retry_rule` waits `wait_ms * (multiplier_pct/100)^(k - from)`
  after failed attempt `k`, capped at `max_wait_ms`, then `GPTPS_RETRY_JITTER_FULL`
  (uniform in `[0, w]`) or `_EQUAL` (`w/2` plus uniform in `[0, w/2]`). The draws come
  from the add-on's own splitmix64: `gptps_retry_seed` makes them reproducible, and a
  seed from a clock spreads a fleet. The wait is drawn once, at the `FAILED`.
- **With the core's backoff.** The total wait is the policy's `retry_backoff_seconds`
  plus this add-on's: set the policy's to 0 for the rule to be the whole wait (and for a
  `NEVER` to dead-letter on the next dispatcher pass rather than after the backoff).
- **Which rule.** A task's own rule wins over an all-tasks one; then an exit code or
  start error over a status over `GPTPS_RETRY_MATCH_ANY`; then the highest
  `from_attempt` not above the failed attempt - "two quick retries, then never" is two
  rules. A `FAILED` / `GPTPS_E_CANCELLED` ends the handle and is never decided.
- **Bounds.** It never adds a retry the policy does not allow, so "retry much later"
  needs `max_retries` of at least 1. It keeps at most 4096 pending decisions, in a hash
  table by handle (O(1) expected per `FAILED`, admission and terminal event); past that
  it drops the oldest (that item retries as its policy says), counts it in
  `gptps_retry_forgotten`, and logs one WARN.
- **Settings** (live; [docs/CONFIG.md](../docs/CONFIG.md#retry)): the `MATCH_ANY` rule from
  the first attempt is also `retry.wait_ms` (-1 = never retry), `.multiplier_pct`,
  `.max_wait_ms` and `.jitter` for every task type, and `tasks.<name>.retry.*` for a type
  the program gave such a rule. A change applies to the failures after it; a retry that
  waits already keeps its wait. Rules by exit code, start error, status or a later attempt
  stay the program's, and still win over a `MATCH_ANY` rule for the same types.

No core change. Tested on POSIX and Windows by `test_retry_addon` (exit codes, start
errors), `test_retry_backoff` (status, attempt, backoff, jitter, the table against a
reference), its bound by `test_retry_forget`, and its cost by `test_retry_perf`.

## sched — EDF, aging and fair-share orderings; shed late work

`gptps_sched.c` / `gptps_sched.h`. The scheduler seam has always promised that
deadline-first, fair-share and aging "compose without a core fork". These are those
disciplines, written once, plus the policy a due time is usually wanted for:

```c
gptps_sched *s, *late;
gptps_sched_edf(e, &s);                 // or gptps_sched_aging(e, 50, &s), gptps_sched_fair(...)
gptps_sched_shed_late(e, 100, &late);   // a constraint: composes with any of them
gptps_submit_options o = { sizeof o };
o.flags = GPTPS_SUBMIT_DEADLINE; o.deadline_in_ms = 250;
gptps_submit_ex(e, "frame", buf, len, &o, &h);
... gptps_shutdown(e); gptps_sched_close(s); gptps_sched_close(late);   // AFTER shutdown
```

- **EDF** — items with a due time (`GPTPS_SUBMIT_DEADLINE`, ABI 2.6) first, earliest
  first; the rest after, by priority. The key never moves while an item waits.
- **Aging** — `priority * ms_per_level - enqueue_ms`: one level of priority is worth
  `ms_per_level` of waiting, so low-priority work is delayed, never starved, and the
  score is stable from pass to pass (what the starvation guard needs).
- **Weighted fair share** — start-time fair queuing between tenants named by a function
  of the item (default: the task name). Each item is tagged when first seen, so one pass
  that fills several slots still interleaves tenants; virtual time follows what starts,
  so a tenant that was idle comes back at par instead of with banked turns.
  `gptps_sched_fair_weight` sets a tenant's share (`gptps_sched_task_tenant(name)` is a
  task type's id under the default tenant function). Past `max_tenants`, further tenants
  share one extra share, warned of once and counted by `gptps_sched_fair_overflow`. A
  share of *admissions*, not CPU time.
- **Shed late** — a constraint: an item more than `grace_ms` past due when it comes up
  for admission is refused (dead-lettered, `GPTPS_E_DENIED`); items without a due time
  never are. `gptps_sched_shed_count` counts them.
- **Linear at depth.** All three keep an item's score fixed while it waits, so they
  install with `GPTPS_SCHED_STABLE`: the engine asks for a score once per item, not on
  every admission pass. `sched_perf` gates it.
- **Owning the seam.** The three orderings install without `GPTPS_SCHED_REPLACE` and return
  `GPTPS_E_BUSY` if the scheduler seam is taken — the rule `gptps_set_scheduler_ex` sets
  for add-ons. None of them changes the mechanism: skip-to-fit, budgets and the
  starvation guard apply as before.

## stats — counters, gauges and latency on the observer seam

`gptps_stats.c` / `gptps_stats.h`. The README's non-goals table promises "aggregate in an
observer add-on" and then, until now, no such add-on existed. This is it: one observer
per engine keeps **totals** (queued / started / finished / failed / retried /
dead-lettered / dropped / cancelled), **live gauges** (pending in the queue, in flight),
and **latency** (queue wait, and run time per attempt: sum, max, sample count) — for the
engine and per task type. A snapshot is a plain struct; exporting it to Prometheus,
statsd, OTel or a log line is the host's ten lines, which is exactly what keeps this
module from dating the library to a wire format.

```c
gptps_stats *st = gptps_stats_install(e);          // BEFORE you submit anything
...
gptps_stats_counters c;
gptps_stats_total(st, &c);                          // c.pending, c.in_flight, c.run_ms_sum / c.run_samples ...
gptps_stats_task(st, "resize", &c);                 // one task type
... gptps_shutdown(e); gptps_stats_close(st);       // close AFTER shutdown, like await
```

- **Measurements** ([docs/MEASUREMENTS.md](../docs/MEASUREMENTS.md)): what process jobs
  actually used — `mem.peak`, `cpu.user_ms`, ..., any add-on's names too — folds into
  rows per task type and for the engine, keyed by name **and method**, each with count,
  sum, min, max and the latest value: `gptps_stats_measure_get(st, "mrp", "mem.peak",
  "cgroup.job.resident", &m)`, or enumerate with `gptps_stats_measure_count` /
  `_at`. Fixed memory per task type (`GPTPS_STATS_MEASURE_ROWS` rows); what cannot be
  folded is counted in `measures_dropped`. Measurements that arrive any other way — a
  `gptps_xport` reply's — fold in with `gptps_stats_measure_fold`, into a
  `gptps_stats_open()` object where the process has no engine of its own.
- **Scaling:** one `gptps_stats` per engine. With `gptps_pool`, install one on each
  `gptps_pool_shard(p, i)` and fold them with `gptps_stats_merge()` (and
  `gptps_stats_measure_merge()` for measurement rows) — the sum is the pool. With
  `gptps_xport` in engine mode, install it from the `child_init` hook; each worker
  process then has its own.
- **Order-independent:** events come from several threads, and beyond what `gptps.h`
  documents as ordered nothing orders them. So a fast task can report `STARTED` (or
  `FINISHED`) before its own `QUEUED`, and a cancel can end a retried handle before the
  `RETRIED` that announced its next attempt reaches this observer. (The engine no
  longer starts a retry before its `RETRIED` is delivered; the module does not depend
  on that.) Every transition is keyed on the handle's current
  state and on the attempt an event names, never on arrival order: a `RETRIED` for an
  attempt that already started or ended moves nothing, and a handle that ends early
  waits for the event still owed to it before it is forgotten. A wait sample carried
  off by an out-of-order event is taken from the late one instead, as a lower bound.
  `tests/test_stats_order.c` runs 17 handle lifecycles - retries, cancels, REQUEUE
  cycles, snoozes - through every order their events can arrive in.
- **Percentiles and the oldest wait** (ABI 2.12): each row also keeps a histogram of its
  queue waits and one of its run times (`wait_hist`, `run_hist` in
  `gptps_stats_counters`), and `gptps_stats_percentile(&c, GPTPS_STATS_LAT_RUN, 0.99,
  &ms)` reads a quantile off any counters struct — a getter's, a snapshot row, shards
  folded with `gptps_stats_merge`. The layout is log-linear (HDR-style): every value
  below 8 ms has its own bucket, every power of two above is split in 4, 128 buckets up
  to 2^33 ms. A quantile is the top of its bucket clamped to the row's max, so it is
  **never under the true figure and less than 25% over it** (exact below 8 ms; q = 1 is
  the max). Fixed memory — 2 KiB a row, from a pool made at install
  (`gptps_stats_config.hist_tables`, 32 by default; a row past it keeps its sums and
  max, counted in `health.hist_tables_refused` and WARNed; `GPTPS_STATS_NO_HISTOGRAMS`
  keeps none) — and O(1) per sample: one bucket index, two increments. Why this shape:
  latency spans orders of magnitude and what matters is the relative error, which is
  exactly what a fixed-size log-linear histogram bounds; exact quantiles would need
  every sample. Two histograms of one layout merge by adding counts, so a pool's shards
  fold exactly — a mean or a per-shard p99 could not. `oldest_pending_age_ms` is how
  long the row's longest-waiting pending handle has waited (QUEUED, or the RETRIED /
  SNOOZED that queued it again): each row keeps its pending handles in a list threaded
  through the handle table in the order they started waiting, so keeping it and reading
  it are O(1) (the engine row's is the largest of the rows', O(rows) on a read). A type
  that is starving shows there before it shows in any mean.
  `gptps_stats_hist_bucket(i, &lo, &hi)` gives the bounds an exporter needs:
  [`examples/stats_prometheus.c`](../examples/stats_prometheus.c) turns a snapshot into
  Prometheus text (cumulative `_bucket{le=...}` at each power of two, `_sum`,
  `_count`, and the quantiles), host code with no sockets. `gptps_tui`'s percentile
  columns use the same bucket layout code (`addons/addon_hist.h`, inlined into each
  shipped add-on) with no sub-buckets, its plain log2 histogram.
- **Snoozes and preemptions** (ABI 2.12): a `GPTPS_EV_SNOOZED` ends a run, not the
  handle. It takes a run-time sample, moves the handle from in flight back to pending,
  and starts its next queue wait; it is no failure and counts in no total. An attempt
  pending on `gptps_complete` stays in flight until it completes.
- **Progress** (ABI 2.12): a body's `GPTPS_EV_PROGRESS` moves nothing, and neither does
  any kind the add-on does not know - they are dropped before the lock, so a later
  engine's kind can never take a handle-table entry as if it were a live event.
- **Cost:** one lock and one hash lookup per event, plus a hashed task-row lookup (FNV-1a,
  one probe and one compare, whatever the number of types) on a handle's first event.
  The event path allocates nothing (1.12): the task rows, the handle table and the
  measurement tables are made at install, sized by `gptps_stats_install_ex(e, &cfg)`
  (`gptps_stats_config`: `max_tasks` 256, `handles` 1024, `handles_max` 1<<20,
  `measure_tables` 8, `hist_tables` 32 by default — about 0.35 MiB; out-of-range values are refused, never
  clamped). What does not fit is counted and WARNed, at most once a minute per condition,
  never grown into and never evicted: a task type past `max_tasks` counts in one
  `(other)` row (always enumerated last, so its index moves up while real rows are
  added; `GPTPS_STATS_ROW_OTHER` in a snapshot); a handle that finds every live entry
  taken is not tracked for the rest of its life, counted once (the gauges undercount);
  markers for handles whose `QUEUED` never came — work submitted before install, a
  service's later runs — are bounded to the newest 64, the oldest dropped and counted.
  The last 256 dropped or untracked handles are remembered, so a late `QUEUED` /
  `RETRIED` for one moves no gauge (`late_absorbed`); one older than that still leaves
  `pending` at +1 until the next resume. The handle table grows only outside the event
  path: `gptps_stats_reserve(st, n)`, or any read (total, task, snapshot, health) that
  finds it over half full or refusing, up to `handles_max` — allocated with the lock
  released, swapped in under it, the old one freed after. So a host that submits more
  than `handles` items before its first read (a start-up burst, a MANUAL engine filled
  then stepped) must size the table with `install_ex` or `gptps_stats_reserve`: before
  1.12 the table grew on the event path and such a burst was counted exactly. When a
  burst did not fit, the WARN and the health give the exact figure (1.13): `"a burst of
  N live handles past a table of C: gptps_stats_reserve(s, P) ... or
  GPTPS_STATS_GROW_ON_EVENT"`, where `P` (`health.handles_needed`) is the next power of
  two at or above the peak of live handles (`health.handles_peak`: table entries plus
  refused handles not yet ended, each counted once however its events interleave —
  STARTED before QUEUED, retries). The event path's WARN speaks at the burst's start
  (the figure so far); the first read after it repeats it with the final figure. With
  the flag below on and the table stopped at `handles_max`, the WARN names "a
  cfg.handles_max of at least that" instead of the flag.
- **Growth on the event path (1.13, opt-in):** `GPTPS_STATS_GROW_ON_EVENT` in
  `gptps_stats_config.flags` lets the observer grow the full table itself, doubling up
  to `handles_max`, so a pre-read burst is tracked exactly. It trades the
  zero-allocation event path for exact counts: the event that finds the table full
  unlocks, allocates, relocks, re-checks (another thread may have grown it, or switched
  the observer off), swaps the rehashed table in and frees the old one after unlocking —
  the lock is never held across `calloc` / `free`. A failed allocation is counted
  (`nomem`) and WARNed, and that handle stays untracked exactly as without the flag;
  no tracked entry is lost. `health.grows_on_event` counts these growths. Default off;
  a 1.12 library refuses the flag (install returns NULL with a WARN).
- **Switch:** `gptps_stats_set_enabled(st, 0)` makes the observer return before its lock
  (a flag read); nothing is counted while off, so the totals miss those events.
  Switching on again drops the handle table and zeroes the gauges: the gauges (and
  samples) then cover only work queued after the resume, which
  `gptps_stats_health` says (`resumes`, `gauges_since_ms`). Both transitions WARN.
  `GPTPS_STATS_START_DISABLED` installs it off — observers are registered before the
  first submit, so this is how a host makes stats optional at run time.
- **Health:** `gptps_stats_health(st, &h)` — enabled, table capacity, live entries,
  markers, handles untracked, markers dropped, late events absorbed, growths (and, 1.13,
  those on the event path), the peak of live handles and the reserve that holds it
  (1.13), rows in use, types folded,
  measurement tables used and refused, failed allocations (`nomem`: a growth, a host
  fold's table) and the memory held.
- **Snapshot:** `gptps_stats_snapshot(st, &total, &health, rows, sizeof rows[0], cap,
  &needed)` reads the totals, the health and every task row under ONE lock acquisition,
  so the rows add up to the totals (separate getters are each consistent, not with each
  other). `GPTPS_E_FULL` with `needed` when `cap` is short.
- **`struct_size`:** every getter fills the caller's struct only as far as its
  `struct_size` says (1.12; before, the whole current struct): a 1.2–1.6 caller's size
  gets the 1.2 fields, and a value below the 1.7 size — a caller that never set it —
  gets the 1.7 fields, which every caller since has room for. The new structs
  (`gptps_stats_config`, `_health_info`, `_row`) require theirs; a snapshot's row stride
  is the caller's `row_size`.
- **Not settings.** The counters are deliberately not registered in the settings
  registry: there is no `gptps_unregister_setting`, so a registered read callback
  would outlive `gptps_stats_close`. If a host wants them in the TUI, that is the
  accessor argument the non-goals table asks for.

## statslog — statistics history on disk

`gptps_statslog.c` / `gptps_statslog.h` (1.15; needs `stats`). GPTPS keeps every
statistic in memory. This add-on is the optional way to keep their **history**: each
`gptps_statslog_write()` takes one `gptps_stats_snapshot` and appends it as one JSON line
to a file, with optional rotation and retention. It is mechanism only — the host picks
every value, and nothing runs unless the host opens it. It observes no event, owns no
thread and keeps no global state: all its work happens inside the calls the host makes,
so the engine pays nothing.

```c
gptps_stats *st = gptps_stats_install(e);              // BEFORE you submit anything
gptps_statslog_config c = { sizeof c };
c.dir = "/var/lib/myapp/stats";                         // must exist; never created
c.rotate = "1d";                                        // a file a day, from midnight UTC
c.keep = "30d";                                         // delete files that ended > 30 days ago
gptps_statslog *lg = gptps_statslog_open(e, st, &c);   // NULL + a WARN naming the bad field
... from the host's own timer:  gptps_statslog_write(lg);
gptps_shutdown(e);
gptps_statslog_write(lg);                               // optional: the final totals
gptps_statslog_close(lg);                               // AFTER shutdown, BEFORE the stats object
gptps_stats_close(st);
```

- **Files**: `<prefix>-YYYYMMDDTHHMMSSZ.jsonl` (then `.1.jsonl`, `.2.jsonl`... when
  `rotate_bytes` splits a period), the stamp always a UTC instant: the period's start, or
  with no `rotate` the second the file began. A restart appends to the file it would be
  writing; a line a crash cut short gets its newline first.
- **The line** (format `v: 1`): `ts` (UTC, ms), `unix_ms`, `uptime_ms`, `line` (a gap is a
  lost line), `totals`, the stats object's own health (`stats`: untracked handles, folded
  types, ...), `tasks` — one row per task type by name, all from one snapshot, so they
  add up — `tasks_missing` (0 unless memory ran out; never cut silently) and the add-on's
  own failure counts (`log`). Every key is listed in the header. With ABI 2.12 each
  counters object also carries `oldest_pending_age_ms` and the latency percentiles
  `wait_p50_ms` / `_p90_ms` / `_p99_ms` and `run_p50_ms` / ... (present when that
  histogram has a sample), and `stats` carries `hist_tables_refused` — keys appended,
  so the format stays `v: 1`.
- **Durations** (`rotate`, `keep`): strictly `N` + `s` / `m` (minutes) / `h` / `d` / `w`, or
  `month` / `Nmonth`; no 0, no sign, no fraction, no space, at most 100 years. Anything else
  is refused with a message naming the value — at open and through the settings — never
  clamped.
- **Alignment**: periods are multiples of the duration from Monday 1970-01-05 00:00, so
  `6h` starts at 00/06/12/18, `1d` at midnight, `1w` on Mondays, `month` on the 1st; in
  UTC, or local time with `GPTPS_STATSLOG_LOCALTIME` (a period is then local wall-clock
  time: a 23 h or 25 h day at a daylight-saving change).
- **Retention**: by age (`keep`: a file whose period ended — the next newer file began —
  more than that long ago, by the stamps in the names, never mtime) and by count
  (`keep_files`: the newest N); either limit deletes. It deletes **only** entries of `dir`
  whose names parse exactly as this prefix's names (a strict parse, not a glob), never the
  current file, and never anything that is not a regular file (that is counted and WARNed
  instead). The directory is listed only when a file starts, a limit changes, or the next
  file is due to age out.
- **Settings**: `statslog.rotate`, `.rotate_bytes`, `.keep`, `.keep_files`, `.localtime`
  change live (at the next write, read back exactly as set); `statslog.dir` and `.prefix`
  — what retention may delete — are fixed while the log is open (a config file may set
  them at open). Keys in [docs/CONFIG.md](../docs/CONFIG.md#statslog).
- **Never silent**: every failure — a file that will not open, a short write, a rotation
  that cannot start the next file, a directory that cannot be listed, a delete that
  fails — is counted (`gptps_statslog_health`: lines, lines lost, files started / resumed
  / deleted, each failure kind, the last error, the current file) and WARNed at most once a
  minute per condition, and that write returns an error status. Write, health and the
  settings are thread-safe (the add-on's own mutexes; a health call never waits for disk).

Tested by `test_statslog` (fake clock and local zone, decoy files, failure injection,
threads) on POSIX and Windows; [`examples/stats_log.c`](../examples/stats_log.c) is a
ctest.

## timer — interval and cron schedules

`gptps_timer.c` / `gptps_timer.h` (ABI 2.12). Recurring work: a schedule submits one
named task, with its own payload, at a series of **release times** — every P ms
(`gptps_timer_add_interval`), or on a 5-field cron spec (`gptps_timer_add_cron`).
Schedules are added and removed at runtime.

```c
gptps_timer *tm = gptps_timer_create(e, NULL);        // BEFORE you submit anything
gptps_timer_job j = { sizeof j };
j.task_name = "report"; j.payload = "daily"; j.len = 5;
j.overlap = GPTPS_TIMER_OVERLAP_SKIP;                   // or ALLOW (default), QUEUE_ONE
gptps_timer_add_cron(tm, &j, "30 2 * * *", 0, &id);     // 02:30 UTC every day
gptps_timer_add_interval(tm, &j, 60000, 0, &id2);       // every minute, from now
gptps_timer_start(tm);                                  // THREADED: one timer thread
...                                                     // MANUAL: gptps_timer_tick before gptps_step
gptps_timer_stop(tm, 0);                                // BEFORE shutdown
gptps_shutdown(e); gptps_timer_close(tm);               // close AFTER shutdown
```

- **Drift-free.** Release k of an interval schedule is `t0 + k*P`, computed from `t0`
  on the engine's monotonic clock — never from the previous run's end — so a slow body
  or a late tick does not move the grid.
- **Submitted ahead, with a start time.** Each occurrence is submitted up to `lead_ms`
  (1000) before its release with `GPTPS_SUBMIT_NOT_BEFORE`, so it waits in the engine's
  delayed queue holding no slot or budget, and the engine's dispatcher — not the timer
  thread — admits it at the release; it never starts early. At most one occurrence per
  schedule waits for its release. Each carries `GPTPS_SUBMIT_TAG` = (schedule id << 32) |
  occurrence number (`GPTPS_TIMER_TAG_ID` / `_SEQ`), which is how a body or an observer
  tells which schedule it is, and how the timer's observer finds its own items in O(1).
- **No catch-up storm.** Releases missed (a host that did not tick, a suspended
  machine) are settled in one go: `GPTPS_TIMER_MISFIRE_COALESCE` (default) runs **one**
  occurrence for all of them, `GPTPS_TIMER_MISFIRE_SKIP` runs none; then the schedule
  continues on its grid. A release up to `misfire_grace_ms` (1000) late is just run.
  `missed` / `misfires` count them.
- **Wall-clock steps.** Cron follows the wall clock. Set forward, the releases passed
  over are misfires; set back, the schedule goes on at the next match of the new time, and
  a release that ran is not repeated if the clock is behind it by no more than the
  schedule's own period and 3 hours. Interval schedules do not use the wall clock.
- **Overlap.** An occurrence is outstanding until its terminal event. `ALLOW` submits
  regardless; `SKIP` skips a release reached while the previous is outstanding;
  `QUEUE_ONE` holds one such release and submits it the moment the previous ends, and
  skips any further one — at most one run is ever owed.
- **Cron subset.** `minute hour day-of-month month day-of-week`; `*`, `N`, `A-B`, `/S`
  steps, lists, `JAN..DEC` and `SUN..SAT`, `0` or `7` for Sunday, Vixie's OR rule when both
  day fields are restricted, and `@yearly @monthly @weekly @daily @hourly`. UTC plus a fixed
  offset in minutes; daylight-saving local time is deliberately not offered (it makes
  some local times happen twice and others never). A spec over 255 bytes, outside the
  subset, or that no date can match (`0 0 30 2 *`) is `GPTPS_E_INVAL`;
  `gptps_timer_cron_next` validates and computes without a timer. The parser is fuzzed
  (`tests/fuzz/fuzz_cron.c`, corpus replayed as `fuzz_corpus_cron`).
- **Bounded.** `max_schedules` slots (64, up to 65535) and `max_payload` bytes (4096)
  per schedule, set at create; nothing is allocated per occurrence. Schedules sit in a
  binary heap by next decision time: an idle tick is O(1), a due one O(log S) per
  schedule; add and remove are O(log S). A submit the engine refuses (`GPTPS_E_FULL`, a
  type not registered) is counted in `submit_errors` and that release is lost — never
  retried at every tick.
- **Remove** stops a schedule and cancels its occurrence still waiting for its release
  (one `FAILED`/`GPTPS_E_CANCELLED`, as any cancel); released ones run on. It never
  waits, so it may be called from anywhere, including a task body or an event callback.
  `gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL)` does the same for every schedule.
- **MANUAL / tickless.** `gptps_timer_tick` returns ms until it next has work;
  `gptps_timer_next_ms` after the step (a step's terminal events can make a held
  `QUEUE_ONE` occurrence due), combined with `gptps_next_wake_ms`, gives the sleep.
- **Settings** (live; [docs/CONFIG.md](../docs/CONFIG.md#timer)): `timer.lead_ms`, for the
  occurrences not submitted yet, and `timer.misfire_grace_ms`, for the schedules whose job
  named no grace. No release moves. Schedules have ids and no names, so there is nothing
  per schedule: what runs, and when, is the program's.
- **Test clocks.** `gptps_timer_config.mono_ms` / `wall_ms` replace the clocks, which is
  how `test_timer` runs every case deterministically; in production `mono_ms` must be the
  engine's clock, since start times are handed to it as "ms from now".

Tested by `test_timer` (MANUAL, fake clocks: cron against a brute-force oracle,
drift, misfires, every overlap policy, 300 schedules on one heap, a wall-clock jump),
`timer_perf` (an idle tick is O(1) in the number of schedules) and `test_timer_threaded`
(its own thread on a THREADED engine and the real clock: no occurrence starts before its
release).

Example: [`examples/recurring_jobs.c`](../examples/recurring_jobs.c) - a poll that skips overlaps, and a weekday-night report.

## tui — real-time terminal dashboard

`gptps_tui.c` / `gptps_tui.h`. A live, portable terminal dashboard over a running
engine, built on the observer seam — ANSI/VT escapes only (no ncurses; Windows VT
enabled automatically). Panes/metrics:

**Submit options (1.8).** `gptps_tui_add_task_ex` binds a hotkey that submits with `gptps_submit_options` — a due time counting from each press — or with a `gptps_submit_ext`, its tag and its start time (from each press) included (1.17). Re-running the dead-letter view (`r`) re-submits each item with the options it was first given (`gptps_dead_letter.options`), except a due time that has passed.

- header: uptime (`cfg.clock` / `tui.clock` / `gptps_tui_set_clock`: `off`, `minutes` — the
  default, `up <1m`, `up 42m` — or `seconds`) + **throughput**: `done/s` over the last
  `cfg.rate_window_s` (10 s by default; 1.10 averaged since install), `-` until there is
  anything to measure against, `n/a` at `off`; the in-flight `peak` covers the last one to two
  windows (1.10: ever). A title that starts with `GPTPS` is not prefixed with it again;
- counts (queued/started/finished/failed/retried/dead/dropped) + an **in-flight gauge
  bar**;
- per-task table: run / ok / fail / dead / drop, **success rate (ok%)**, and **average
  queue→finish latency (ms)**, plus the task's hotkey;
- a **scrollable** recent-events log (timestamped) — `k`/`j` scroll older/newer. It is
  two journals merged by time: **PROBLEMS** (`FAILED`, `RETRIED`, `DEAD_LETTERED`,
  `DROPPED`, each with why) and **ACTIVITY** (`QUEUED`, `STARTED`, `FINISHED`, and the
  2.12 `SNOOZED` that ends a run set aside - it leaves the in-flight gauge and counts as
  no failure; 24 bytes a record; a body's 2.12 `PROGRESS` goes to the `now:` line, and any kind it
  does not know is left out), so the lifecycle flood of a busy engine never pushes a failure out. Each
  journal is sized on its own (`cfg.recent_lines` / `cfg.activity_lines`, at runtime
  `gptps_tui_set_recent`, `tui.recent`, `tui.activity`: 0..4096, 0 = off and freed), and
  what was overwritten before any frame showed it is counted exactly by sequence number
  — `N not shown` on the RECENT line, `gptps_tui_health.journal_not_shown`, and the
  `lost:` line for problems. **Age** (1.17): `tui.recent_keep_s` (`cfg.recent_keep_s`,
  `gptps_tui_set_recent_keep`) cleans lines older than that many seconds from both journals;
  0, the default, keeps a line until newer ones push it out. It is done at a frame — nothing
  on the event path, and an idle live loop wakes for it — and a cleaned line is not a lost
  one; the totals and TASKS keep counting it.
- **what the work is doing** (1.17), shown only when there is something to say. Under the
  totals, `waiting: 3 held, 2 snoozed, 1 external`: held by
  `gptps_set_task_dispatch_paused`, set aside by `gptps_snooze`, pending on
  `gptps_complete`. Under the TASKS rows, `now: work 40/100 (40%), next waits (slot)`: the
  last `gptps_progress` of a running item of the type, and why the item last queued,
  retried or snoozed has not started (`gptps_item_state`: slot, memory, resource, reserved, held, deferred, start
  time, backoff, snoozed).
- the **tasks pane** (`t`): `a` pauses / resumes a type's submits, `h` (1.17) holds /
  releases its queued work, `c` / `n` / `d` clone, make and delete a type. Deleting a held
  type that still has work lifts the hold, so the queued jobs run; the confirmation says so
  before you agree.

- **Cost is a budgeted knob** — the dashboard runs on the engine's worker threads, so
  its own CPU/RAM is tunable **at runtime**:
  - **KPI tier** (`gptps_tui_set_kpi` or `tui.kpi`; `m` steps what is shown) — a ladder, each tier the
    one below plus exactly one layer, in order of what it costs per event:

    | tier | `tui.kpi` | adds | per event | measured | memory it adds (default) |
    |---|---|---|---|---|---|
    | 0 | `off` | leaves the event path: the observer returns *before* the lock, every part is freed | ~1 ns | 2-3 ns | — |
    | 1 | `minimal` (or `count`) | totals: queued, started, finished, failed, retried, dead, dropped, cancelled | one mutex + increments | 7-9 ns | — |
    | 2 | `gauge` | the in-flight / pending gauges (`~`), bar and peak | ~0-2 ns more | 9-10 ns | — |
    | 3 | `problems` | the PROBLEMS journal, with why (≤ 512 B scanned) | 0 on a success | 10 ns | `recent_lines` × ~300 B (2.4 KiB) |
    | 4 | `tasks` | the per-task TASKS table (`(other)` row) and `peak MB` | one hash probe | 18-21 ns | (`max_tasks` + 1) × ~250 B + index (~19 KiB) |
    | 5 | `normal` (or `activity`) | the ACTIVITY journal | one 24 B store | 18-24 ns | `activity_lines` × 24 B |
    | 6 | `latency` | the handle table: avg ms and max ms (shown 88+ columns wide), **exact** gauges | one hash op | 23-38 ns | 32 B a slot, ~4/3 × (window + 64) rounded up to a power of two (64 KiB) |
    | 7 | `full` (the default) | latency percentiles p50/p95/p99 (log2-ms buckets, shown when the terminal is 109+ columns wide) | one increment | 23-38 ns | 256 B a row (16 KiB) |

    *Measured*: a `QUEUED`/`STARTED`/`FINISHED` mix of one task type, the observer called
    on one thread (gcc -O2, x86-64 Linux), the defaults; the low end is nothing in flight,
    the high end of `latency`/`full` is 512 in flight. No tier has a per-event term that
    grows with the window, the task types or a stderr tail (`tests/test_tui_perf.c` gates
    each as a ratio, label `perf`), but cache misses still show: ~50-70 ns at 500k in
    flight in a 1<<20 window, ~50-60 ns at 1000 task types, ~90-170 ns for a FAILED
    event with a stderr tail. With several threads emitting, `minimal` and up also wait
    for one another on the dashboard's one lock (no atomics in the drop-in build). 1.12
    measured lock stripes as the remedy and did not ship them: through a real engine at 8
    threads the whole dashboard's cost to throughput is within run-to-run noise at every
    tier, and an upper-bound model of stripes won nothing back, because the engine's own
    lock serializes first
    (docs/MEASUREMENTS.md, "Dashboard lock stripes").
    `off` is the tier for leaving the dashboard in place after you have stopped looking
    at it (counters do not advance while off); `minimal` and up still take one mutex per
    event. The released names and values are kept (`gptps_tui_kpi` 0..4); the new tiers
    are appended (`GAUGE` = 5 ... `LATENCY` = 9). Each part exists only at its tier and
    up: it is allocated with the lock released, swapped in under it, and **freed when you
    drop below its tier** (the per-task counts start again when the table is rebuilt); the
    event path never allocates. `cfg.show_tasks` / `cfg.show_recent` < 0 also stop
    collecting what they hide. `m` steps what is **shown** up the ladder, `minimal` → `gauge` → … →
    `full`, then back to `minimal` — never *into* `off`, so a stray keypress cannot blind
    the dashboard (from `off` it goes to `minimal`). Below the tier that runs it changes the
    view only (1.18.1): the RECENT log and the TASKS counts are kept, and the line reads
    `kpi:minimal (collecting full)`. Above it, it raises the tier. To collect less, set
    `tui.kpi`.
  - **Latency window** (`gptps_tui_set_latency_window`, or `tui.latency_window`): the
    live handles the **handle table** of `latency` and `full` tracks (1.11: a hash table, one hash operation
    an event at any size; 64 KiB at the default 1024, 64 MiB at the 1<<20 cap). Size it
    to your in-flight **depth**, not your throughput. An entry lives from `QUEUED` to the
    item's terminal event (`FINISHED`, `DEAD_LETTERED`, `DROPPED`, or `FAILED` with
    `GPTPS_E_CANCELLED`); past the window a new item is **not tracked** — no tracked one is
    ever evicted — which is counted under the TASKS table and in `gptps_tui_health`, and
    logged (a WARN once per window size, naming the depth reached). `avg ms` covers
    `FINISHED` items only. The table also makes the **pending / in-flight gauges exact**
    (below `latency` they come from the counters, which cannot tell a cancelled attempt that
    ran from an item cancelled while queued, and the frame marks them `~`). Exact covers
    the work queued *after* the table was built: a new table (install, a raise to `latency`, a
    resize) and one a handle found full show `>=` (a lower bound) until the engine reports
    nothing queued or running — on an idle engine at once; an engine that is never idle,
    such as one with an always-up service, keeps `>=`, which stays true. Event-order inversions are handled with `gptps_stats`'
    rules (tests/test_tui_order.c replays its order matrix against the dashboard); the
    markers of ends whose `QUEUED` never comes are bounded by a 64-entry FIFO.
  - **Task types** (`cfg.max_tasks`, 1..4096, default 64): TASKS rows are found by a
    hash of the name; a type that arrives once every row is taken counts in an
    `(other)` row, and the types folded there are counted and shown.
  - **Health** (`gptps_tui_health`): what the dashboard has lost (types folded, items not
    tracked, frames truncated, allocations failed, unmatched ends), the bytes each part
    holds, and the live loop's paints, skipped frames, bytes and wakes. A `lost:` line appears
    on the frame once something is.
  - **Cadence** (`gptps_tui_set_mode`, or `p` live): `CONTINUOUS`, `ON_DEMAND`,
    `PAUSED`. `gptps_tui_snapshot()` renders one frame on demand.
  - **Idle costs nothing** (1.11). `gptps_tui_run` blocks on stdin and a wake handle (a
    self-pipe on POSIX, an event on Windows — made only while `run` runs) until the earliest
    deadline of what the frame shows: `refresh_ms` after a change, a toast's expiry, the
    clock's next tick, `done/s` and `peak` settling, a RECENT line coming of age, or — while the
    engine holds waiting or external work — another look at why (every `cfg.pane_refresh_ms`;
    at doubling intervals while work only runs). `PAUSED` and an idle `ON_DEMAND` make no
    wake, no frame and no write; an idle `CONTINUOUS` looks every `refresh_ms` and makes no
    frame (`frames_skipped`). The observer signals the loop only when the state turns dirty
    while it waits in `ON_DEMAND`, after dropping its lock — at most one signal a frame
    interval. A frame goes out in **one write**, with only the lines that changed (`ESC[row;1H`
    … `ESC[K`; an unchanged frame is 0 bytes), in a buffer that grows from 16 KiB to 256 KiB.
    The TASKS table and the tasks pane fit the terminal's height (`+N more`). The dashboard
    pane copies what it shows out under its lock and formats it with the lock released.
    `gptps_tui_wake(t)` is async-signal-safe, for a host's own `SIGWINCH` handler — the
    add-on installs no handler (the host owns its process). Without one, `CONTINUOUS`
    still follows a resize within `refresh_ms`, but an idle `ON_DEMAND` or `PAUSED` loop
    (which waits with no timeout) notices it only at its next frame — 1.10 looked every
    `refresh_ms` in every mode. On Windows a console resize repaints by itself (the loop
    turns on `ENABLE_WINDOW_INPUT` while it runs).
  - **Engine-reading panes** (1.11). The tasks, settings and detail panes read the
    engine, one call per task type or setting, each in the engine's lock. Before ABI 2.9
    `gptps_task_get_info` walked every queue to count (~1 ms a call at 64 types and 100k
    queued; 1.10 read every row on every frame — 116 ms a frame, 46% of the time at
    250 ms); since 2.9 (1.12) it reads counters, O(1), so a pass costs microseconds a type
    and the 1% rule below now rarely binds. An open pane reads the engine in **one pass into a cache**: when
    it opens, after a change made from it, on `R`, and every `cfg.pane_refresh_ms` (2 s) —
    or, when a pass is slow, 100× what the last one took, so the panes hold the engine's
    lock **at most 1% of the time**. Frames and `j`/`k` read only the cache, and the pane
    says how old it is: `core counts: 19.0 ms, every 2.0 s, age 1 s`. A pass is one call
    per task type or setting (1.10 walked the settings registry two or three times a
    frame); an edit reads its setting fresh by key, so it lands where you chose even when
    the registry changed since the pass. The cache is freed back on the dashboard
    (`gptps_tui_health`: `pane_reads`, `pane_read_us`, `pane_every_ms`, `bytes_panes`).
    The dashboard's frames keep the same 1% for their own look at the engine (to clear the
    gauges' `>=`): each look is timed and the next waits 99× as long, and a frame is due
    when that wait ends. `gptps_tui_health` always looks, at the rate the host calls it.
    Since 1.12 that look is one `gptps_engine_counts` call (O(1)) instead of a
    `gptps_task_get_info` walk per type.
  - **Pressure: report, and opt-in degrade** (1.12; `cfg.adapt`, `tui.adapt` =
    `off` | `report` (default) | `degrade`). Nothing is added to the event path: once a
    rate window (`cfg.rate_window_s`, 10 s), when a frame is made or health is read, the
    dashboard compares the counters it already keeps with the window's start. A condition
    shows a `PRESSURE:` line naming the setting to change, logs a WARN (at most one a
    minute per condition) and sets `gptps_tui_health.pressure` (`GPTPS_TUI_P_*`):

    | condition | when | suggestion |
    |---|---|---|
    | PROBLEMS lost | a failure record overwritten before any frame showed it | raise `tui.recent` (report-only) |
    | ACTIVITY lost | lifecycle records lost unseen at ≥ 1000/s | `tui.activity=0` |
    | untracked | the latency table was full for a QUEUED | raise `tui.latency_window` |
    | folded | a new type folded into `(other)` | raise `cfg.max_tasks` (report-only) |
    | truncated / no memory | a frame cut at 256 KiB / an allocation failed | lower `tui.recent`, `tui.activity` / `tui.kpi` |
    | render | a frame took more than 1/10 of `refresh_ms` to make | raise `tui.refresh_ms` |
    | pane | a pane pass slow enough to stretch past `cfg.pane_refresh_ms` | raise it, or leave the pane |
    | cost | the **estimated** observer cost over `tui.cost_budget_pct` (default 5% of one core) | the highest `tui.kpi` that fits |
    | budget (1.13) | a frame buffer's growth stopped at `tui.budget_kb` (see the memory budget below) | raise `tui.budget_kb`, or a lower `tui.kpi` |

    The cost is an estimate, labelled `est.`: the window's event rate × a unit cost per tier
    (off 3, minimal 9, gauge 10, problems 10, tasks 21, normal 24, latency 38, full 38 ns;
    35 at latency/full with the ACTIVITY journal off) — the upper end measured on one thread
    with `tests/test_tui_perf.c`'s harness. An event takes nanoseconds and `gptps_now_ms`
    has millisecond resolution, so it cannot be timed; contention is not in it. At 5%,
    `full` reaches the budget near 1.3 million events a second.
    `degrade` is the one opt-in exception to "report, never act", and it acts only when a
    frame is made or health is read — with no viewer nothing acts. When conditions a step
    relieves (`GPTPS_TUI_P_SHEDDABLE`) last **3 windows in a row**, one step is shed, a WARN
    each: of the steps, in this fixed order, the **first that would change what runs and
    relieves one of the window's conditions** (1.13; 1.12 acted on activity lost, render and
    cost only, and took the next step in the order whatever it relieved):

    | step | what goes | relieves |
    |---|---|---|
    | `-pane` (1.13) | the tasks / settings / detail panes read the engine half as often (doubled from what runs, up to 60 s; repeatable) — no data is lost | pane |
    | `-activity` | the ACTIVITY journal | activity lost, cost (3 ns of the estimate), render and truncated (its RECENT rows), no memory, budget |
    | `-percentiles` | the histograms (`full` → `latency`) | render (the per-row p50/p95/p99), no memory, budget — not cost: `full` and `latency` estimate the same 38 ns |
    | `-latency` | the handle table, and the percentiles with it (→ `normal` while the journal runs, else `tasks`) | untracked, cost (38 → 24 ns), no memory, budget |
    | `-tasks` | the TASKS rows and all above `problems` | cost, render, truncated (the TASKS rows), no memory, budget |

    Truncated acts for dashboard frames only (a frame is rows of at most the width, so only
    fewer rows shorten it), and only for frames cut after the header, where the rows begin —
    in any buffer: `gptps_tui_run`'s and `gptps_tui_snapshot`'s (grown to 256 KiB, or as far
    as memory allowed) or a host's `gptps_tui_render` one. A frame whose header alone did not
    fit — a host's small render buffer (a status widget, say), or a title longer than the
    frame — is counted and reported but never shed for: no step shortens the header. No memory counts a failed
    allocation anywhere in the dashboard — the journals and tables, the frame buffer, the
    tasks / settings pane caches — and sheds down the ladder, one step per 3 windows, until
    allocations stop failing: every tier step frees heap, which a failing allocation
    anywhere can use, so where it failed does not choose the step (`-pane` frees nothing,
    so it never answers it). **Report-only** — never shed for, and their `PRESSURE:` text
    says so: *PROBLEMS lost* (PROBLEMS is the floor, and no step changes how many failures
    arrive: raise `tui.recent` or look more often) and *folded* (folding into `(other)` is
    already the cheap fallback, the totals stay exact; the only step that would end it,
    `-tasks`, drops every row to save merging a few). `GPTPS_TUI_P_SHEDDABLE` grew from
    `0x142` to `0x3f6` (budget, `0x200`, included; `GPTPS_TUI_P_REPORT_ONLY` is the rest); it is a macro, so a caller
    built against 1.12's header sees the old mask. A step that would change nothing is
    passed over; `problems` is the floor (the totals, gauges and PROBLEMS journal are never
    shed; a WARN says when nothing left relieves the pressure). **Sticky**: nothing comes
    back when the pressure goes. What you asked for is kept — `tui.kpi` and `tui.activity`
    read back the request, so `w` saves it, not the degraded state — and what runs is shown
    in `gptps_tui_health` (`kpi`, `kpi_requested`, `shed`, `shed_pressure`,
    `shed_pressure_all`, `pane_shed_ms`, `degrade_steps`) and under the header: `DEGRADED:
    -activity -percentiles (pressure: render) - 'u' restores full`. Only an operator clears
    it (and the pane interval goes back to `pane_refresh_ms`): `u`, `gptps_tui_set_kpi` (any
    level), a `tui.kpi` write, `gptps_tui_set_adapt` or a `tui.adapt` write build the request
    again; `m` clears it too when it steps above what runs (`full` degraded to
    `problems`, then `m`, gives `tasks`).
- **A memory budget: `tui.budget_kb`** (1.13; `cfg.budget_kb`, `gptps_tui_set_budget_kb`; 0,
  the default, is none). What the dashboard holds is computed by an exact formula from its
  sizes — the dashboard itself, its `add_task` entries and their payloads, and each tier's
  parts (TASKS rows, the journals, the handle table, the percentiles) as they are held; 110
  KiB at the defaults — documented under MEMORY in `gptps_tui.h` and reported as
  `gptps_tui_health.footprint_bytes` (`tests/test_tui_budget.c` holds it to the allocator,
  byte for byte, at every tier). With a budget, every change that would take the footprint
  of the *request* past it is **refused** — `GPTPS_E_INVAL`, one WARN naming what it needs
  (`tui.kpi=full needs 110 KiB (112256 bytes: the dashboard 7736, TASKS 19720, ...), over
  tui.budget_kb 64 (65536 bytes): refused, nothing changed`), counted
  (`budget_refusals`, `budget_need_bytes`) and nothing changed: install (NULL), `set_kpi`,
  `set_recent`, `set_latency_window`, `add_task`, `m`, the `tui.*` writes, and a budget below
  the footprint. Never a silent clamp. The buffers a frame is made in (the view, a pane's
  cache, `run`'s and `snapshot`'s frame buffers: `runtime_bytes`) grow only while footprint +
  buffers stays within the budget; past it a growth **stops**, counted (`budget_stops`), a
  WARN once a minute naming the budget that would fit, and the frame says what it lacks (cut,
  "no room in tui.budget_kb"). The dead letters the dead-letter view holds are outside the
  budget (refusing them would lose them). With `tui.adapt`, a stop is the *budget* pressure
  condition: `report` shows it, `degrade` sheds for it like *no memory* — every tier step
  lowers the footprint, making room for the buffers. A refusal never sheds, and a budget is
  checked against the request, not what a degrade left running, so `u` always fits.
  In a settings file the order of the keys does not matter (core ABI 2.10, `gptps.h`
  *THE FILE'S ORDER*): at install the `tui` settings are defined together
  (`gptps_settings_hold`), so `tui.kpi` is checked against the file's `tui.budget_kb`,
  and at a reload a key the budget refuses is tried again after the file's other keys —
  provisionally, so that try counts no refusal and logs no WARN. A file that raises or
  lowers both the footprint and the budget applies whole in either order; one whose
  footprint cannot fit its own budget is refused once (one WARN, one count, one ERROR,
  `GPTPS_E_CONFIG`) and the rest of it applies.
- **Collect only while someone looks: `tui.arm = on_view`** (1.13; `cfg.arm`,
  `gptps_tui_set_arm`; `always`, the default, is 1.12's behaviour). For a headless host
  that rarely looks: the totals and the gauges always run, and the layers above `gauge` —
  the PROBLEMS journal, the TASKS rows, the ACTIVITY journal, the handle table and the
  percentiles, each of which holds per-event memory and adds work to every event — run only
  from a view (a frame: `render`, `snapshot`, each frame of `run`; or a key) until
  `tui.disarm_ms` (`cfg.disarm_ms`, `gptps_tui_set_disarm_ms`; 60000 by default) after the
  last one. The totals stay on because they cannot catch up later. Arming builds the request
  (less what `tui.adapt = degrade` shed) through the storage protocol — allocated with the
  lock released, swapped in under it — never on the event path; an arm with no memory for a
  part runs without it, counted (`arm_failures`, `alloc_failures`), shown ("no memory for:")
  and WARNed. Disarming is decided only by `gptps_tui_health` (no timer, no thread), once no
  view has come for `disarm_ms` and no `gptps_tui_run` loop runs (a live loop is a view while
  it runs); it only frees, and journal records no frame showed are counted as not shown.
  While disarmed nothing of the layers above `gauge` is recorded: no failure's why (the
  totals still count it), no per-task counts, no lifecycle log, no avg ms, no percentiles,
  and the gauges are approximate (`~`). Transitions are in `gptps_tui_health` (`armed`,
  `record_ms`, `views`, `view_age_ms`, `arms`, `disarms`) and on the frame: "recording since
  first view (4m ago) - tui.arm=on_view, off 60.0 s after the last view". A shed survives a
  disarm and an arm (only the operator clears it), and the budget is checked against the
  request, so an arm is never refused and never passes `tui.budget_kb`. The frame buffers
  of an `on_view` dashboard are checked against what an arm builds (the request less the
  shed), since `snapshot` and `run` make theirs before the frame that arms — so with
  `tui.adapt = degrade` a shed for a buffer stopped at the budget makes room for it, as with
  `always`. `tui.arm = on_view` set before any view since install starts disarmed, as
  `cfg.arm` does — so from a settings file it does whenever the file's value arrives (also
  at a host's outer `gptps_settings_hold` let-go, or an add-on setup's loader); set after a
  view it counts as one, and on an `on_view` dashboard it only restarts the `disarm_ms`
  timer.
- **A hint for a headless FULL install** (1.13). An install that runs `full` with
  `tui.arm = always` and no terminal for the live dashboard (the output or stdin is not one)
  logs one WARN naming what it collects for frames only `render` / `snapshot` show and the
  settings that lower it; `gptps_tui_run` with `cfg.interactive = 0`, which returned
  silently, now says so (one WARN a dashboard; the not-a-terminal WARN at most once a
  minute), and every `run` that returns at once is counted in `gptps_tui_health.run_noops`.
  The hint is decided at install: when the host holds settings (`gptps_settings_hold`)
  around `gptps_tui_install`, or installs it inside an add-on's setup, the file's `tui`
  values apply after install returns, so the hint goes by `cfg` alone (set `cfg.arm` there
  to keep it quiet; the arming itself follows the file either way).
- **A host's numbers: `gptps_tui_source`** (1.12). A host that already aggregates — it
  runs `gptps_stats`, say — can let the dashboard *show* its totals, gauges and TASKS rows
  instead of counting the same events again: `gptps_tui_set_source(t, &src)` (NULL: back
  to its own collection), then run the dashboard at `tui.kpi = off` (one flag read an
  event, no lock) or `problems` (for the failure journal). The interface is one read-only
  callback that fills a snapshot (`gptps_tui_source_totals` and an array of
  `gptps_tui_source_row`, each read as far as its size); there is no reset and no close
  in it, so the dashboard can never reset or close what the host owns. It is read once a
  dashboard frame, before the copy-out, with the dashboard's lock released — never on the
  event path, never by health or the other panes; while one is set the live loop polls it
  every `refresh_ms`. A failed read is counted (`gptps_tui_health.source_errors`,
  `source_status`), that frame shows the dashboard's own counts with a line saying so, and
  a WARN is logged at most once a minute. Once `set_source` (or close) has returned, the
  old source is never called again. done/s and peak start again when the totals change
  hands. There is no link dependency: the `gptps_stats` adapter is
  [`examples/dashboard_stats.c`](../examples/dashboard_stats.c) (`gptps_stats_snapshot`:
  every row and the totals under one lock; avg / max ms there are run time), built and
  run headless as the `example_dashboard_stats` test. Close order: `gptps_shutdown`,
  `gptps_tui_close`, then `gptps_stats_close`.
- **Host profiles.**

  | host | suggested | why |
  |---|---|---|
  | embedded / `GPTPS_RUN_MANUAL` (render or snapshot only) | `minimal` or `gauge`, `cfg.clock = OFF` with the stub HAL's clock | no thread, no pipe, no timer — `done/s`, `peak` and the clock advance inside render; neither tier holds per-event memory |
  | a server at 100k events/s | `ON_DEMAND`; `latency_window` = the in-flight depth; `activity_lines = -1` when the lifecycle log is not read | every tier is O(1) an event (23-38 ns at `full`: ~0.2-0.4% of a core at 100k/s), but `minimal` and up take one mutex an event on every emitting thread; `ON_DEMAND` wakes at most once a frame interval; failures stay in PROBLEMS; the tasks pane is safe to leave open |
  | Task Scheduler / a service / headless | `off`, or what `gptps_tui_snapshot` needs, or `tui.arm = on_view` (1.13) | `run` returns at once (no console) and makes no pipe; `off` costs ~2 ns an event and no lock — raise it when someone looks; `on_view` keeps the totals and gauges and collects the rest from the first snapshot until `disarm_ms` after the last (a health call on the host's cadence disarms) |
  | an operator's console | the defaults (`full`, `CONTINUOUS`, clock in minutes), or `ON_DEMAND` | idle, it writes nothing and repaints the header once a minute; `ON_DEMAND` makes no frame between changes |

- **Testable split:** `gptps_tui_render()` returns the frame as a string and
  `gptps_tui_press()` applies a key — both unit-tested headlessly; `gptps_tui_run()` is
  the blocking live loop (and self-skips without a TTY).
- **Ordering:** `gptps_tui_close()` after `gptps_shutdown()`.

Live keys: hotkeys submit their task (a refused submit says why) · `k`/`j` scroll ·
`m` steps the KPI tier shown up, `minimal` → `gauge` → `problems` → `tasks` → `normal` →
`latency` → `full` → `minimal` (the rule: up one tier, wrapping to `minimal`, never into
`off`; from `off` it goes to `minimal`) · `u` undoes a degrade (the requested tier
again) · `p` pauses/resumes · `s` settings · `t` tasks ·
`l` dead letters · `?` help · `q` quits. In the tasks, settings and detail panes `R` (or
`r`) reads the engine again now; in the dead-letter view `r` re-submits all.

- **Task states (`t`).** Each task row ends in its state: `on`; `paused` (submits refused,
  `gptps_set_task_enabled`); `held` (submits taken, none started,
  `gptps_set_task_dispatch_paused`, ABI 2.12 - its queue only grows); `paused+held`; or
  `draining` (being removed).
- **Dead letters (`l`).** Draining is the only way to read the engine's dead letters, and
  it takes them, so the view shows their number until you load them (`g`; `r`/`D` load
  them too). Loaded, the dashboard holds them and shows each one's task, status and why
  (exit code or start error, last stderr line): `r` re-submits all, `e` the selected one,
  `x` discards it, `D` discards all. A re-submit the engine refuses (paused, gone, full,
  denied) stays held with the reason instead of being lost.
- **Untrusted text.** A job's stderr, a setting's key, value, default, description and
  choices, task names and labels, and the status line (which repeats a value you
  committed) are shown as printable, valid UTF-8 only — no control bytes, encoded C1
  controls, malformed sequences or bidi overrides reach your terminal — and fitted to
  the width, so a long line never wraps the frame. The editors take UTF-8 (non-ASCII
  paths, argv, env) and backspace whole characters; bytes that are not UTF-8 (a
  terminal set to Latin-1) are left out, and the status line says so. Setting keys and
  task names are read from copies the engine takes under its lock (ABI 2.8), so a task
  unregistered while the dashboard draws is safe. `gptps_tui_run` needs both stdin and
  the output on a terminal.

```c
gptps_tui_config cfg = { sizeof cfg };
cfg.title = "image pipeline";
cfg.color = cfg.interactive = cfg.unicode = -1;   /* auto: on when stdout is a terminal.
                                                     0 (as zero-init leaves them) means OFF:
                                                     no colour, and gptps_tui_run returns at once */
gptps_tui *ui = gptps_tui_install(engine, &cfg);
gptps_tui_add_task(ui, "resize", "Resize", 'r', NULL, 0);  /* [r] submits resize */
gptps_tui_run(ui);          /* live dashboard until 'q' (no-op without a TTY) */
gptps_shutdown(engine);
gptps_tui_close(ui);
```

**Warnings off the frame** (1.18). The library writes its WARNs to stderr, which on the same
terminal is the middle of the frame. `gptps_set_log_sink(gptps_tui_log_sink, NULL)`, once
before `gptps_open`, shows them on the status line while the live loop runs and writes the
last 16 to stderr when it returns. It covers the library's messages, not what your program or
a job prints itself.

See [`examples/dashboard.c`](../examples/dashboard.c) for a runnable demo.

## wasm_exec — run WebAssembly modules as tasks (bring-your-own-runtime)

`gptps_wasm_exec.c` / `gptps_wasm_exec.h`. A `.wasm` module is portable, sandboxed task
code — "write one task, run it on any hardware." A wasm *interpreter*, though, is a heavy
dependency, so this add-on owns the GPTPS-side integration (admission, cost/priority,
retries/timeout, result delivery, and — in OOP mode — OS-enforced memory caps +
hard-kill) and leaves the **runtime pluggable**: you supply one `gptps_wasm_run_fn` that
drives wasm3 / wasmtime / WAMR / etc.

- **Why pluggable:** keeps the core dependency-free and portable. (Zero-glue
  alternative: `GPTPS_EXEC_PROGRAM` with a runtime CLI, e.g.
  `argv = {"wasmtime", "module.wasm", NULL}`.)
- **Modes:** in-process (all platforms) or OOP (forked, OS-capped, hard-killed; POSIX
  only — the runtime must be fork-safe).
- **Cancel in-process is cooperative, and needs the ctx.** A `gptps_wasm_run_fn` is not
  given one, so a module run in-process through it cannot be cancelled: a cancel, its
  timeout or a draining shutdown waits until it returns. Install with
  `gptps_wasm_install_ex` instead and the callback (`gptps_wasm_run_ex_fn`) gets the
  item's `gptps_ctx`: poll `gptps_is_cancelled(ctx)` between epoch/fuel slices, in a host
  import, or from a watchdog that interrupts the instance, and return
  `GPTPS_E_CANCELLED`. On Windows in-process is the only mode, so use `_ex` there.
- **Ordering:** `gptps_wasm_close()` after `gptps_shutdown()`.

```c
gptps_wasm *w = gptps_wasm_install(engine, run_wasm3, NULL);
gptps_wasm_register(w, "resize", "/modules/resize.wasm", /*oop*/ 1, NULL, NULL);
gptps_submit(engine, "resize", jpeg, jpeg_len, &h);   /* runs the module, sandboxed */
gptps_shutdown(engine);
gptps_wasm_close(w);
```

## watchdog — stop runs that stopped beating

`gptps_watchdog.c` / `gptps_watchdog.h`. A timeout bounds how long a run may take; it
cannot tell a slow run from a stuck one. A heartbeat can: bodies say they are alive -
any ABI 2.12 `gptps_progress` report is a beat, and so is `gptps_watchdog_beat(wd,
ctx)` - and a run silent for its task's **stale interval** is cancelled (or, by
config or a per-run `on_stale` callback, requeued with `GPTPS_CANCEL_REQUEUE`, or
spared for another interval). A run that keeps beating may run as long as it needs.

- **Per task type:** `default_stale_ms` for every type, `gptps_watchdog_set_task(wd,
  name, ms)` to override one (0 = never watch it).
- **Driven by a thread or by you:** `period_ms > 0` starts the add-on's own ticking
  thread; 0 leaves it to `gptps_watchdog_tick`, whose `out_next_ms` says when the next
  run could go stale (for a tickless or MANUAL host).
- **Pending attempts** (`gptps_complete_later`) stay watched after the body returns;
  whatever completes them beats with `gptps_watchdog_beat_handle`, or the watchdog ends
  them. Process jobs cannot beat from the child: for them the interval bounds the run.
- **Settings** (live; [docs/CONFIG.md](../docs/CONFIG.md#watchdog)):
  `watchdog.default_stale_ms` and, for a type `gptps_watchdog_set_task` named,
  `tasks.<name>.watchdog.stale_ms` (-1 = the default) apply to the runs that start after a
  change; `watchdog.action` to the next run found silent; `watchdog.period_ms`, there only
  with the add-on's own thread, at once.
- **Cancel is cooperative in-process,** as every cancel is: a body must poll
  `gptps_is_cancelled`. A run is acted on once, not at every tick.
- **Bounded:** `capacity` runs watched at once, allocated at install; one past it is
  counted `unwatched`, never refused. A tick is O(runs watched), a beat O(1).
- **Ordering:** `gptps_watchdog_stop()` before `gptps_shutdown()` (it joins the thread,
  which calls the engine), `gptps_watchdog_close()` after.

```c
gptps_watchdog_config c = {0};
c.default_stale_ms = 30000; c.period_ms = 1000;
gptps_watchdog_install(engine, &c, &wd);             /* BEFORE submitting */
gptps_watchdog_set_task(wd, "stream", 0);           /* never watched */
/* in a body: gptps_progress(ctx, done, total);  or  gptps_watchdog_beat(wd, ctx); */
gptps_watchdog_stop(wd); gptps_shutdown(engine); gptps_watchdog_close(wd);
```

No core change. Tested by `test_watchdog` (MANUAL host ticks on pending attempts,
spare / requeue, capacity, and the THREADED ticking thread).

Example: [`examples/stuck_job.c`](../examples/stuck_job.c) - a silent download is stopped, a slow import is not.

## failsafe — a hardware watchdog that knows the work is done

`gptps_failsafe.c` / `gptps_failsafe.h`. A hardware watchdog resets the machine unless
software kicks it in time. This add-on kicks only while every check passes. At the first
that does not it **trips**: it never kicks again and calls your `safe_state` function once
(outputs off); the hardware then resets the machine. You supply `kick` and `safe_state`,
usually a line or two each. (`watchdog` above is another thing: it stops one silent run
and the program goes on.)

- **Checks:** a task type must *finish* at least every `max_gap_ms`
  (`gptps_failsafe_watch_task`; a run that fails does not count), a checkpoint must be
  beaten that often (`gptps_failsafe_add_checkpoint` / `gptps_failsafe_beat`), and your
  code may trip it (`gptps_failsafe_trip`). What you do not name is not checked. Holding or
  pausing a watched type, from the dashboard too, trips.
- **Independent of the engine:** once started it takes no lock and does not call the
  engine, so an engine frozen in a hook still ends in `safe_state`.
- **Driven by a thread or by you:** `period_ms > 0`, or `gptps_failsafe_poll` from one
  thread. Polled by the loop that runs the bodies, a hung body means a reset without
  `safe_state`.
- **No settings, on purpose:** the limits cannot be changed once it has started.
- **Limits:** it shares the program's memory, so it is no isolation; outputs must be safe
  across a reset too. A building block, not a [safety certification](../docs/SAFETY.md).
- **Ordering:** `gptps_failsafe_start()` after the tasks are registered,
  `gptps_failsafe_stop()` before `gptps_shutdown()`, `gptps_failsafe_close()` after.

```c
gptps_failsafe_config c = {0};
c.kick = kick; c.safe_state = outputs_off; c.period_ms = 100;
gptps_failsafe_install(engine, &c, &fs);
gptps_failsafe_watch_task(fs, "control", 250);      /* finishes every 250 ms or less */
gptps_failsafe_start(fs);
/* ... */
gptps_failsafe_stop(fs); gptps_shutdown(engine); gptps_failsafe_close(fs);
```

No core change. Tested by `test_failsafe` with simulated hardware, not on a real board.

Example: [`examples/safe_state.c`](../examples/safe_state.c) - a broken sensor switches a heater off.

## xport — scale OUT by composition (POSIX)

`gptps_xport.c` / `gptps_xport.h`. Where `pool` scales up inside one process, this scales
out: it forks N persistent worker **processes** and ships each request to one over a
socketpair, marshalling the result back. Work runs in a separate address space —
crash-isolated and independently capped. Two modes:

**Submit options (1.8).** `gptps_xport_submit_opts` and `gptps_xport_submit_async_opts` send `gptps_submit_options` with the request, and the worker's engine applies them (engine mode; handler mode has no engine and ignores them). Install a deadline-first scheduler from `child_init` and the due time orders work inside each worker.

- **Engine mode** (`gptps_xport_open_ex` with a task table): **every worker runs its own
  GPTPS engine.** The worker pool, memory and named-resource budgets, retries, timeouts,
  dead-letter and all four seams apply per worker process, exactly as in-process. The
  reply carries the item's terminal status: `GPTPS_OK` + result on `FINISHED`, the
  failure status on `DEAD_LETTERED` / `DROPPED`, `E_CANCELLED`. A `child_init` hook runs
  in each worker between open and the first request — define resources, register
  constraints, install `stats` or `durable_queue`, even set the engine's event callback
  there (replies go out through an observer); `child_init_ex` does the same and can
  fail. Each worker reports its setup before `gptps_xport_open_ex` returns: one that
  fails (a duplicate task, an `engine_cfg` the engine rejects, `child_init_ex` refusing)
  fails the open with an ERROR naming the step, instead of leaving a dead link. A link
  that breaks later, and a worker that does not exit cleanly, are logged. This is the mode that makes
  scale-out *keep* what GPTPS is for; `pool` and `xport` are now the same pattern at two
  levels (engines behind a router; engines behind a link).
- **Handler mode** (`gptps_xport_open`, unchanged): a bare handler per request, no engine.
  Plain crash-isolated RPC, for hosts that want exactly that.

```c
gptps_xport_config cfg = { .struct_size = sizeof cfg, .nworkers = 4,
                           .engine_cfg = &per_worker_limits, .tasks = table, .ntasks = n,
                           .child_init = install_stats };
gptps_xport *xp = gptps_xport_open_ex(&cfg);
gptps_xport_submit(xp, "resize", buf, len, &res, &rlen, &task_status);          // blocks
gptps_xport_submit_async(xp, "resize", buf, len, on_reply, ud, &request_id);    // returns at once
gptps_xport_close(xp);                                                           // graceful drain
```

- **Measurements come back with the reply.** A worker's engine measures what each
  process job used ([docs/MEASUREMENTS.md](../docs/MEASUREMENTS.md)), and the reply
  carries the item's last attempt's measurements — the FINISHED one, or the last FAILED
  one before a dead letter — unknown names included. `gptps_xport_submit_ex` fills a
  `gptps_xport_reply` (free it with `gptps_xport_result_free`);
  `gptps_xport_submit_async_ex` hands one to the callback. The plain calls are
  unchanged and ignore them.
- **So does the failure's stderr tail** (ABI 2.8). A task with `stderr_tail_bytes`
  set has the last bytes of its last failed attempt's stderr on the reply
  (`stderr_tail` / `stderr_tail_len`), across the process boundary like the
  measurements. A reply struct from before the field is still accepted and gets none.

- **Multiplexed links.** Every request carries an id; a reader thread per link matches
  replies to waiters; up to `max_in_flight` requests (default 64) may be outstanding per
  worker, beyond which submit returns `GPTPS_E_FULL` — the same backpressure shape as the
  core's `limits.max_intake_depth`. A worker with 8 engine threads therefore receives 8
  concurrent requests, which is what makes engine mode useful. (The old transport held a
  lock across the whole round-trip: one request per link.)
- **Sizing, engine mode:** a `NULL engine_cfg` auto-tunes *each* worker to the whole
  machine, which oversubscribes for N > 1 — set `engine_cfg` so the workers *sum* to
  what the box can bear, exactly as with `pool` shards. The worker's
  `limits.shutdown_grace_ms` bounds how long `gptps_xport_close` waits for its drain.
- **A broken link retires its worker, and the rotation skips it.** Everything
  outstanding on it fails with `GPTPS_E_IO`, and is never resent: it may have run.
  `gptps_xport_count()` is the pool size and never changes; `gptps_xport_live()` is the
  capacity up right now. At 0, every submit returns `GPTPS_E_IO`.
- **Respawn is opt-in (2.12).** Set `respawn_max` (and, if the defaults of 100 ms
  doubling to 10 s do not suit, `respawn_backoff_ms` / `respawn_backoff_max_ms`) and a
  dead worker's slot is refilled after a backoff, up to `respawn_max` times per slot;
  `gptps_xport_respawns()` counts the replacements. `fork()` from a parent that now has
  reader threads is not safe, so the replacement does not come from the parent: open
  forks a *spawner* first, before any worker or thread, and that single-threaded process
  forks each replacement from its open-time image and hands the link back over the
  socket (`SCM_RIGHTS`). A replacement sets up exactly as a first worker does (engine
  mode: a fresh engine, the task table, `child_init`, `child_init_ex`); one whose setup
  fails is discarded, logged as an ERROR, and counts as an attempt. Close never waits on
  a respawn: it ends a backoff, kills a replacement still in its setup, and logs how
  replacements that did not exit cleanly ended. The cost is one idle process, only with
  respawn on. Without it a worker is retired for good, as before.
- **Reply matching and wakeups.** Requests are appended to their link's list and replies
  matched from the oldest, so an in-order reply (handler mode always, engine mode
  usually) is found at the head: O(1), not O(in flight). A blocking submit sleeps on a
  condvar of its own, so a reply wakes only its own caller.
- **Graceful close.** `close()` shuts the request side of each link; a worker sees EOF,
  drains (engine mode: `gptps_shutdown`, bounded by its grace), sends what it still
  owes, and exits. Blocking submits outstanding at close get real answers; async ones
  get their callback. Only then are readers joined and pids reaped.
- **Consumes no seam.** It never calls into the *parent's* engine and does not use the
  add-on ABI; the child's engine is its own, opened fresh after the fork (the supported
  case in [docs/SECURITY.md](../docs/SECURITY.md)). The composition pattern needs
  nothing from the core, which is why the core offers it nothing.
- **POSIX only** (`fork` + `socketpair`), like `GPTPS_EXEC_OOP`.
- **Fork safety:** call `gptps_xport_open*` before you start other threads.
- **Wire format is native-endian and unversioned** — parent and child are the same
  forked binary, so there is no second peer that could disagree. A cross-host transport
  needs `remote`'s codec, and a request id (which this framing now has) is the first
  thing it would carry across.

## ring — wait-free intake from interrupts and real-time threads

`gptps_ring.c` / `gptps_ring.h`. `gptps_submit` takes the engine's mutex and may
allocate, so an interrupt handler must not call it, and a real-time thread that does can
block behind whoever holds the lock. This add-on puts a pre-sized ring of fixed-size
submit records in front of the engine: a producer pushes a record (a task *index*, up to
`GPTPS_RING_PAYLOAD` = 48 inline payload bytes, and optionally a priority and a 2.12
tag) without a lock, an allocation or an engine call, and the host's loop drains the
ring into `gptps_submit_ex`:

```c
static const char *const tasks[] = { "sample", "line" };
static union { unsigned char b[8192]; uint64_t a; } mem;   /* no heap needed */
gptps_ring_config rc = { sizeof rc };
rc.lanes = 2; rc.capacity = 16; rc.tasks = tasks; rc.task_count = 2;
gptps_ring_init(mem.b, sizeof mem.b, &rc, &r);   /* gptps_ring_bytes(&rc) says how much */

void adc_isr(void)  { gptps_ring_push(r, 0, 0, &reading, sizeof reading); }   /* lane 0 */
void uart_isr(void) { gptps_ring_push_ex(r, 1, 1, line, n, GPTPS_RING_PRIORITY, 10, 0); }

for (;;) {                                  /* the MANUAL main loop */
    gptps_ring_drain(r, e, 0, NULL);        /* before each step */
    do gptps_step(e, &ran); while (ran);
    /* sleep until an interrupt or gptps_next_wake_ms(e) */
}
```

- **Wait-free push, drop on overflow.** A push is one acquire load, a copy of at most
  48 bytes and one release store. A full lane does not wait: the push returns
  `GPTPS_E_FULL`, the record is dropped and counted (`gptps_ring_get_stats`: `dropped`).
  A bad task index or length is refused and counted as `invalid`.
- **Lanes, not MPSC.** The only atomics it assumes are the HAL's 32-bit acquire load
  and release store; several producers on one ring need a compare-and-swap that not
  every target has (a Cortex-M0 has none). So each lane is single-producer,
  single-consumer, and a ring has one lane per producer: per interrupt source, per
  real-time thread. An interrupt that can preempt another producer of the same lane
  needs its own. Records of a lane are submitted in push order; the drain serves the
  lanes round-robin.
- **One consumer.** `gptps_ring_drain` (or `gptps_ring_consume`, with the host's own
  sink) runs on one thread at a time: the MANUAL loop, or one host thread in THREADED
  mode. A drain takes what each lane held when it looked, so a call is bounded even
  while producers push. A record the engine refuses for good (unknown task, payload
  too large, ...) is consumed, counted as `rejected` and handed to `on_reject`; a
  refusal that may pass (`GPTPS_E_FULL`, `_NOMEM`, `_SHUTDOWN`, `_BUSY`) leaves it at
  the head of its lane for the next drain, so the engine's backpressure fills the
  lane and reaches the producer as counted drops.
- **Waking a THREADED host.** Nothing an interrupt does can signal a condition
  variable, so the host drains on a timer, on `gptps_ring_pending`, or from the
  optional `notify` hook, which a push calls after every record it stores (an RTOS
  semaphore given from the ISR, say).
- **Memory.** One block, fixed at init: `gptps_ring_init` lays it out in memory the
  host owns (a static array), `gptps_ring_create` / `_destroy` use malloc (left out
  with `-DGPTPS_RING_NO_HEAP`). A lane's producer and consumer indices sit
  `GPTPS_RING_CACHELINE` (64) bytes apart, so two cores do not share their line.
- **Portable.** GCC/Clang and MSVC atomics as the bundled HALs use them, or the HAL's
  own pair with `-DGPTPS_RING_USE_HAL` - which is how `freestanding/build.sh` builds it
  into the no-OS demo. No core change.

Tested by `test_ring` (single thread, MANUAL: drops, refusals, lanes, the 32-bit index
wrap) and `test_ring_stress` (two producer threads and a consumer, lossless and lossy,
and end to end into a THREADED engine; run under TSan in CI, where a missing ordering
shows as a data race). `examples/ring_isr.c` is a MANUAL firmware loop fed by two
"interrupts".

---

New add-on? `tools/check_addon_coverage.sh` holds this file, `addons/CMakeLists.txt` and
`tools/amalgamate.sh` to the directory listing, so an add-on cannot be added without
becoming buildable, obtainable and documented. It fails if any of the three drifts —
which is how three of them silently went undocumented before it existed.
