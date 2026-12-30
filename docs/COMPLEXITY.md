# Theoretical costs

This document states what each operation in GPTPS costs and compares that with the best
cost possible for the same goal. The goal includes the guarantees the operation keeps:
strict priority, FIFO within a priority, exact shared budgets, one terminal event per
handle, no allocation after the seal in bounded mode, and no hang in the host. A cheaper
structure that drops one of these guarantees is a different product, and the tables say
so where it matters.

These are not measurements. [MEASUREMENTS.md](MEASUREMENTS.md) is about what process
jobs use, and the timings in the [Readme](../Readme.md) and [BOUNDED.md](BOUNDED.md) are
single-machine figures. A cost here is a bound on work done, written in the variables
below, and each claim can be checked against the source. Where a test enforces the
shape of a cost, the test is named. Those tests check the shape of a curve, for example
"doubling n doubles the time", not an absolute rate (see `tests/test_admission_perf.c`
for the pattern). Where the structures are large enough that doubling them leaves a
cache, a gate compares the same n in one structure and spread over several instead
(`tests/test_orch_perf.c`), so the memory is the same and only the size of the structure
each operation meets differs.

**Status** takes one of five values:

- **optimal**: matches the lower bound for the goal.
- **constant-factor**: asymptotically optimal; only a constant could still be improved.
- **fixed (2.12)**: an asymptotic gap that release 1.16.0 (ABI 2.12) closed. `CHANGELOG.md`
  `[1.16.0]` has the details and the test that enforces it.
- **accepted gap**: a cheaper structure exists for the same goal, and we chose not to
  use it. Each one carries its reason, and [Gaps we accept and why](#gaps-we-accept-and-why)
  collects them.
- **n/a**: no meaningful lower bound applies, for example because the cost is set by a
  contract or by the operating system.

## Variables

Each variable is defined once here and used with this meaning throughout.

| Symbol | Meaning |
|---|---|
| `n` | items in `intake`, queued and waiting for admission |
| `d` | items in `delayed`, parked until a time (backoff, REQUEUE, service restart, DEFER, snooze, start time) |
| `p` | attempts pending on `gptps_complete` (ABI 2.12) |
| `a` | attempts admitted or running; at most `max_concurrent_tasks` |
| `h` | live handles, i.e. every item the engine holds |
| `w` | worker threads (fixed at open) |
| `t` | registered task types |
| `L` | length in bytes of a name or key being looked up |
| `g` | named resources (`gptps_define_resource`) |
| `s` | queued items the admission walk passes before it finds one that fits |
| `k` | admission decisions in one dispatcher pass (admit, DEFER, DENY, strand) |
| `o`, `c` | registered observers and constraints |
| `b` | bytes in one payload or result |
| `N`, `P`, `R` | bounded mode: `max_items`, `max_payload_bytes`, `max_result_bytes` |
| `S` | settings in the registry |
| `B`, `E` | bytes and entries in a config file |
| `m` | records held by an add-on (its own table: dedup keys, ledger rows, journal records ...) |

"Expected" means expected over hashing or the treap's random priorities. It is never an
amortized average over an adversarial input. "A pass" is one run of the dispatcher's
loop (docs/ARCHITECTURE.md, "The dispatch loop"). A pass runs on every submit that can
change the outcome, and on every start, completion and cancel, so a per-pass cost
multiplies by the event rate.

## Core: queues and admission

| Operation | Goal | Cost now | Theoretical best for the goal | Status |
|---|---|---|---|---|
| Submit (`gptps_submit*`) | copy the payload, rank the item, index its handle | Θ(b) copy outside the engine lock, plus O(t·L) name lookup and O(log n) expected insert under it | Ω(b) for by-value semantics; Ω(log n) for a comparison-ranked queue with arbitrary int64 scores | constant-factor, apart from the name lookup (accepted gap, below) |
| Rank in `intake` | strict priority, FIFO within a priority, arbitrary scheduler scores | treap threaded through the items' own list links, O(log n) expected insert and unlink, O(1) head | Ω(log n) per operation for any comparison-based priority queue that supports arbitrary removal (the sorting bound) | optimal; the tree lives in the item, so it allocates nothing |
| `gptps_cancel` of a queued item | find it and remove it | O(1) expected handle lookup + O(log n) unlink | as above | optimal (`tests/test_cancel_perf.c`) |
| Admit the head | start the highest-ranked item that fits | O(1) + Θ(g) budget check + Θ(c) constraint calls | Θ(g + c): every budget and every constraint has to be consulted | optimal (`tests/test_admission_perf.c`) |
| Skip-to-fit admission | start the highest-ranked item that fits when the head does not | O(s + k) per pass to find the k decisions behind s items that do not fit; each skipped item is charged one skip | Ω(s) while each skipped item must be charged (see [the starvation guard](#the-admission-walk-costs-os-because-the-guard-charges-every-item-it-passes)) | optimal for the contract. **fixed (2.12)**: it was O(k·s), because the walk restarted from the head after every decision |
| A pass when nothing fits | find out that nothing can start | O(1): the admission memo records that a walk reached the end, together with a lower bound on queued memory, and is invalidated only by a release, an arrival that fits, or a rule change | O(1) | **fixed (2.12)**: it was O(n) a pass (`tests/test_saturation_perf.c`, `tests/test_admission_memo.c`) |
| Submit into a saturated engine | do not wake a dispatcher that cannot admit | no wakeup; whatever ends the saturation wakes it | O(1) | **fixed (2.12)**: it was one full pass per submit |
| Non-`STABLE` scheduler hook | re-rank everything on every pass | O(n) hook calls + O(n log n) re-sort per pass that could admit | Ω(n) hook calls, forced by asking the hook again; the re-sort could be O(n) only with integer keys (radix) | accepted gap (opt-in policy; `GPTPS_SCHED_STABLE` avoids it, `tests/test_sched_perf.c`) |
| `delayed`: park, cancel | hold work until its time | same treap, keyed by (due, order parked): O(log d) expected | Ω(log d) comparison; a timing wheel gets O(1) amortized only by giving up exact ms order | **fixed (2.12)**: it was an unsorted list |
| `delayed`: a pass with nothing due | know nothing is due | O(1): read the head | O(1) | **fixed (2.12)**: it was O(d) every pass (`tests/test_delayed_perf.c`) |
| `delayed`: promote q due items | move due work back to intake | O(q (log d + log n)) | Ω(q log n) to insert them into intake | optimal |
| Deadline enforcement, running attempts | flip the cancel flag of attempts past their deadline | O(a) walk per pass | O(1) per pass with a deadline-ordered structure | constant-factor: `a` is capped by the concurrency limit, not by the backlog |
| Deadline enforcement, pending attempts | time out attempts waiting on `gptps_complete` | deadline-ordered treap: O(1) when none is due, O(log p) per expiry | the same | optimal |
| Worker hand-off | give one admitted item to one worker | `fifo_push` to `ready` + one `cond_signal` per item | one wakeup per item | optimal (see [signal per item](#one-wakeup-per-item-signal-not-broadcast)) |
| Completion: release budgets | return memory, slot and named-resource reservations | Θ(g) from a snapshot taken at admission | Θ(g) | optimal: the snapshot means a live cost edit cannot unbalance the ledger |
| Retry, dead-letter, drop or requeue decision | apply the policy to a finished attempt | O(1) + O(log d) to park a retry | the same | optimal |
| Dead-letter store | capped retention with eviction | O(1) push, O(1) eviction of the oldest | O(1) | optimal |
| `gptps_item_state` | answer "where is it, and why is it waiting" | O(1) expected: index lookup plus a byte stamped when the item was parked, and one handle the admission pass keeps | O(1) | optimal (2.12) |
| `gptps_set_task_dispatch_paused` | hold one type without slowing the others | held work leaves `intake` for the type's own list, so admission costs nothing per held item; a resume costs O(j log n) for the type's j held items | Ω(j log n) to put j items back in rank order | optimal (`tests/test_pause_perf.c`) |
| `gptps_cancel_task_items` | cancel every waiting item of a type | one walk of the queues, O(n + d + held) | O(items of that type) with per-type intrusive lists (16 B per item) | accepted gap: a control operation, not a hot path |
| Per-type intake cap (`max_queued`) | refuse past a per-type depth | O(1) counter test | O(1) | optimal |
| Per-type and engine counts | `gptps_task_get_info` counters, `gptps_engine_counts` | O(1), maintained as items move | O(1) | optimal (ABI 2.9) |
| `gptps_next_wake_ms` | tell a tickless MANUAL host how long it may sleep | O(1): the value the pass computes anyway, plus a dirty mark | O(1) | optimal (2.12) |

## Core: handles, registry, events, results, shutdown

| Operation | Goal | Cost now | Theoretical best | Status |
|---|---|---|---|---|
| Handle -> item index | O(1) cancel, `item_state` and completion lookup | open addressing, linear probing, backward-shift deletion: O(1) expected, no tombstones. A classic engine trims the table as the queues shrink; a bounded engine allocates it once at the seal (load at most 1/2) | O(1) worst case with handles that encode a pool index and a generation | constant-factor (see [tombstone-free](#the-handle-table-never-needs-a-rebuild)); the index-handle form is an accepted gap |
| Task lookup by name (submit, pause, priority, lookup, `task_lookup`) | resolve a name to its type | linear walk of the registry, O(t·L), under the engine lock | O(L) expected with a hash | **accepted gap**: t is small (tens of types) in every known use; see [gaps](#gaps-we-accept-and-why) |
| `gptps_task_get_info(index)`, `gptps_addon_get_info(index)` | enumerate by index | walk to the index: O(t) per call, so listing all is O(t^2) | O(1) per index | accepted gap: a control and UI path; the counters it returns are O(1) |
| `gptps_task_lookup` (2.12) | exists + flags in one call | one O(t·L) lookup under one lock | O(L) | constant-factor: it halves the lock round trips that `exists` + `flags` made |
| Register / clone a type | check for a duplicate, publish its settings | O(t·L) duplicate check + O(q·L) for its q settings | O(L + q·L) | constant-factor (one-shot) |
| Unregister: detach queued work | remove one type's items | walk `intake` and `delayed`, then rebuild both treaps: O(n + d) | O(items of that type) with per-type lists | accepted gap: one-shot control operation |
| Unregister: wait for the drain | know when the type's in-flight work has ended | O(1) read of the per-type counts each time the dispatcher wakes the waiter | O(1) | **fixed (2.12)**: it was a walk of five queues after every pass for as long as the drain lasted |
| Event fan-out | deliver each event to the callback and every observer | Θ(1 + o) per event, emitted with the engine lock released | Θ(1 + o): each observer has to be called | optimal |
| Constraint fan-out | ask each constraint at admission | Θ(c) per decision, under the lock | Θ(c) | optimal |
| Event buffer (`GPTPS_PENDING_CAP`) | batch events so they can be emitted with the lock released | a stack array of the cap's size, about 54 KiB at the default 256 (216 bytes an entry on LP64) | O(cap), with the cap chosen by the host | **fixed (2.12)**: now a build-time knob (`-DGPTPS_PENDING_CAP=n`); the freestanding build uses 8 |
| Payload storage | keep the bytes for retries and dead-letter re-drive | one copy at submit, Θ(b), made outside the lock; the item keeps it | Ω(b) for by-value semantics | optimal ([one payload copy](#one-payload-copy)) |
| Result delivery | give a body's result to the `FINISHED` event | one copy into the thread's buffer, or none with `gptps_result_set_nocopy`; the event borrows it | zero copies are possible, and offered | optimal |
| Result space, bounded mode | guarantee room for every result without allocating | `(w + 1) · R` bytes, one buffer per executing thread | Ω((w + 1) · R): every executing thread can hold a result at once | optimal ([per-thread results](#results-need-one-buffer-per-thread-not-one-per-item)) |
| Progress reports (`gptps_progress`, 2.12) | report progress from an inner loop | O(1 + o) when one goes out; a call inside the 100 ms window costs O(1), takes no lock and emits nothing | O(1) to discard | optimal |
| Thread CPU time (`measure.inproc_cpu`, 2.12) | charge a body its own CPU time | two thread-clock reads per attempt, only when enabled | two reads | optimal |
| Shutdown | end every handle exactly once | Θ(h) | Ω(h): the contract owes each handle a terminal event | optimal |
| Callback re-entry guard | refuse `gptps_step` / `gptps_shutdown` from inside a callback | O(w) scan of engine thread ids + O(1) hashed lookup | O(1) | constant-factor; MANUAL has w = 0 |

## Memory and bounded mode

| Operation | Goal | Cost now | Theoretical best | Status |
|---|---|---|---|---|
| Allocator seam | redirect every allocation | one indirect call | one indirect call | optimal |
| `gptps_calloc` with a custom allocator | zeroed memory | malloc + memset | the same, unless the allocator zeroes | constant-factor |
| Bounded seal | allocate the whole working set once | Θ(N · (item + P + 8g) + index + (w + 1) · R + callback records), all at the first submit | the same set, sized by what setup actually defined | optimal: sealing late means the snapshot follows the resources that were really defined |
| Bounded take / free | an item from the pool | O(1) intrusive LIFO free list (with its own lock) | O(1) | optimal |
| Bounded payload slots | any free item accepts any legal payload | `N · P` rounded up to 16 B per slot | Ω(N · P) for that guarantee; the 16 B alignment lets a body read a payload as a struct | optimal |
| Per-item fixed size | ranking, both queues, index, policy, 2.12 state | `sizeof(gptps_item)` = 336 B on LP64, plus 32-64 B of index slots ([BOUNDED.md](BOUNDED.md) has measured totals) | a smaller layout, by splitting cold fields out | constant-factor; matters only at very large N on small-RAM targets |
| Handle index in bounded mode | O(1) lookup without rebuilds | fixed at the seal, at least 2N slots, never trimmed | no table at all with index+generation handles | accepted gap (handle format) |

## Config, settings and TOML

| Operation | Goal | Cost now | Theoretical best | Status |
|---|---|---|---|---|
| Setting get / set / type / has | find a setting by key | hash index by key: O(L) expected | Ω(L): the key has to be read | **fixed (2.12)**: it was O(S·L) |
| Register a setting | detect a duplicate | O(L) expected | O(L) | **fixed (2.12)**: registering 1,600 types took 8 s, almost all of it in this check (`tests/test_settings_perf.c`) |
| Unregister a type's settings | remove its k settings | per-owner chain: O(k + u), u being the host's own keys under `tasks.` | O(k) | **fixed (2.12)**: it walked all S |
| `gptps_settings_get_info(index)` | enumerate | position index: O(1) | O(1) | **fixed (2.12)**: it was a walk to the index, O(S^2) for a full listing |
| Per-setting memory | the entry itself | one allocation: struct, key, description and default stored at their own lengths | one allocation | **fixed (2.12)**: it was four allocations, one of them a 256-byte default buffer |
| Save (`gptps_settings_save`) | update a file in place, keeping its comments | O(B + S·L), every question asked of one table built per save | Ω(B + S·L): read the file, write every key | **fixed (2.12)**: it was O(F·S + A·F + A^2), quadratic even with no existing file |
| Parse a config file | strict TOML, detect keys set twice | index by dotted key as entries are read: O(B) expected | Ω(B) | **fixed (2.12)**: E keys cost O(E^2) (16k keys took 0.7 s) |
| Apply file values on registration | give a new type its values from the file | one scan of the file's unclaimed entries, testing the prefix in place before formatting anything; one lookup per applied key | O(entries for that type) with a prefix index | constant-factor (fixed in 2.12: formatting before the prefix test, and the double lookup per applied key) |
| Watcher notification | tell a setting's watchers | O(watchers), walked unlocked | the same | optimal |
| Value validation, numbers, typo suggestions | parse and format, and offer "did you mean" on errors | O(L); edit distance only on the error path | the same | constant-factor |
| Index memory failure | never refuse a setting because an index could not grow | the index is dropped and the list walked until the next add rebuilds it | n/a | by design: bounded-mode reads and writes allocate nothing |

## Exec and HAL

| Operation | Goal | Cost now | Theoretical best | Status |
|---|---|---|---|---|
| In-process attempt | run a body | a function call on a worker | the same | optimal |
| OOP payload delivery | give the forked child its input | none: the child reads it from copy-on-write memory | zero copies | optimal ([CoW](#the-forked-child-reads-its-payload-for-free)) |
| OOP result framing | return the child's result | `[int32 status][uint64 len][bytes]` on a pipe, one allocation of exactly `len` | Θ(b), one allocation | optimal ([length prefix](#length-prefixed-results-are-allocated-once)) |
| Start report (STARTED / EXEC / FAILED) | tell the parent the child started or could not | fixed records smaller than `PIPE_BUF`, so each write is atomic and needs no lock | O(1) | optimal |
| Start a PROGRAM or OOP child | a new process | `fork()`, O(A) in the host's address space A (page tables), under `g_execfd_m` | O(1) in A with `posix_spawn` / `vfork` + exec, for PROGRAM only | **accepted gap**: the child writes to process memory before exec (the fd-registry sweep, `environ`), which a shared-VM spawn would corrupt; on Linux, concurrent forks of one parent also serialize in the kernel (`dup_mmap`) |
| `DIE_WITH_HOST` watcher | kill a job if its host dies | a second fork per job, O(A), alive for the job's whole run; it sheds fds with `close_range`, otherwise one `close` per fd number up to min(RLIMIT_NOFILE, 65536) | one fork, or a kernel facility (pidfd, prctl) where available | accepted gap: portable, opt-in (docs/SECURITY.md, "When the host dies") |
| fd registry sweep in an OOP child | drop other executors' pipe ends, keep the host's fds | Ω(registered fds) | the same: both promises need it | optimal |
| Wait for a result, a deadline or a cancel | bounded waiting | poll in slices of at most 200 ms | event-driven wakeup through a wake fd | constant-factor latency: a cancel takes effect within one slice |
| Stop grace: is the process group alive? | do not leave survivors behind | Linux reads `/proc`, O(processes on the host) per check, only during a grace | O(1) with a cgroup or pidfd | accepted gap: a grace is rare and bounded, and a cgroup is used when one exists |
| stdout pump, stderr tail | collect output with a cap | one poll loop; the stdout buffer doubles up to 16 MiB; stderr keeps a clamped tail | Θ(output) | constant-factor: the clamp is what keeps stderr O(1) in space |
| Environment merge | build a child's environment | O(env size) | the same | constant-factor |
| Windows program I/O | the same jobs, without `poll` | one writer, one reader and one stderr thread per job | overlapped I/O on one thread | constant-factor |
| HAL mutex, condvar, atomics | portable synchronization | O(1); only a 32-bit acquire load and release store are required, with no CAS | O(1) | optimal ([no CAS](#the-hal-needs-no-compare-and-swap)) |
| Monotonic clock | time-outs and due times | O(1); Windows `GetTickCount64` has about 15.6 ms granularity | O(1) | optimal (the granularity fits the ms-level semantics) |
| Settings save: atomic replace | a durable update | temp file only the owner can open, then rename / `MoveFileEx` | the same | optimal |

## Add-ons

Each add-on is O(1) per event unless a row says otherwise. Each one sizes its tables at
install, or grows them only outside the event path, as its header states.

| Add-on: operation | Goal | Cost now | Theoretical best | Status |
|---|---|---|---|---|
| sched: EDF, aging | order by due time or by age | O(1) per item, installed `GPTPS_SCHED_STABLE`, so the core ranks in O(log n) | Ω(log n) | optimal ([stable keys](#edf-and-aging-are-exact-with-a-key-computed-once)) |
| sched: fair share | weighted virtual-time tags per tenant | O(1) expected per item; the tenant table is never more than half full; `max_tenants` is the exact cap | O(1) | **fixed (2.12)**: a full table cost Θ(T) per item, and an out-of-memory item ran uncharged |
| sched: shed-late | deny work that is already late | O(1), with a lock taken only on the deny path | O(1) | optimal |
| pool: route, cancel | shard selection and cancel without a table | O(1); the shard index is packed into the handle | O(1) time and O(1) space per item | optimal |
| balance: queue, cancel | late-binding join-shortest-queue | indexed binary heap: O(log n) push, pop and cancel; the heap and its tables shrink below a quarter full | O(log n) | **fixed (2.12)**: cancel was lazy, and payloads stayed until a pop |
| balance: shard choice | least loaded with room | O(shards) scan of a contiguous array | O(log shards) with a heap | constant-factor: shard counts are small. A submit into an empty router also reads the counts of each full shard, O(1) each |
| balance: submit-time check | is the type valid on shard 0 | one `gptps_task_lookup` (one lock) | one lock | **fixed (2.12)**: it was two locks |
| orch: terminal event | release the gates waiting on a handle | reverse index: O(1 + k), k being the gates touched | O(1 + k) | **fixed (2.12)**: it walked every gate, O(G·deps) per event (`tests/test_orch_perf.c`) |
| orch: remembered ends | answer dependencies on handles that already ended | a bounded set (`done_cap`, `gptps_orch_prune`) that keeps how each handle ended | O(in flight) with a high-water mark plus an in-flight set | accepted gap: the smaller form forgets how a handle ended, which the trigger rules need |
| await: wake a waiter | wake only the thread an event answers | per-waiter condvar on its stack, found through a bucket of its handle | one wakeup per answered waiter | **fixed (2.12)**: W waiters woke each other about W^2/2 times |
| await: unclaimed results | keep results nobody is waiting for yet | bounded ring, one copy per terminal result | no copy, with an API that declares interest before submit | accepted gap: the copy is the price of letting a caller wait after the fact |
| retry: pending decision | find the decision for a failed handle | hash by handle, backward-shift deletion, age order threaded alongside: O(1) expected | O(1) | **fixed (2.12)**: it was a scan of up to 4096 entries (`tests/test_retry_perf.c`) |
| retry: rule match | pick the most specific rule | O(rules) | O(1) with an index | constant-factor: rule counts are small |
| adapt: memory evidence | a streaming peak per task | O(1) space per task | O(1) | optimal |
| ratelimit: admission | one token per start, GCRA | one hash lookup, O(L); integer arithmetic, so a rule never drifts | O(L) | optimal |
| ratelimit: d waiters on one key | hand out a token | O(d) DEFER answers per token by default; O(1) with `GPTPS_RATELIMIT_BOOK` (first-deferred, first-served) | O(1) | optimal with BOOK; the default keeps the engine's priority order, and that is what costs O(d) |
| keyed: admission, end of attempt | per-key concurrency | O(1) expected, under one leaf lock | O(1) | optimal |
| keyed: wake on release | start the next item of a key | the held item is asked again every `keyed.recheck_ms` (DEFER) | an immediate wake | accepted gap: a DEFER is a wait in time, and the constraint seam has no wake-early call |
| dedup: submit / terminal | one item per key | O(1) expected + one `gptps_item_state` | O(1) | optimal |
| ledger: event, get | handle -> state | O(1) expected | O(1) | optimal |
| ledger: find, cancel_where | predicate search | O(m) | Ω(m) for an arbitrary predicate | optimal |
| watchdog: beat / tick | stop silent runs | beat O(1) expected; tick O(runs watched) | O(log runs) per tick with a deadline heap | constant-factor: runs watched are bounded by `capacity`, set at install |
| failsafe: beat / poll | kick while the critical work finishes | beat O(1); FINISHED and poll O(checks); no lock | O(1) per event with a name index | constant-factor: checks are bounded by `capacity`, set at install |
| timer: tick, add, remove | interval and cron releases | heap by next decision time: idle tick O(1), due O(log S_t), add and remove O(log S_t) for S_t schedules; a change of `timer.lead_ms` O(S_t) | the same | optimal |
| ring: push | intake from an ISR or a real-time thread | wait-free: one acquire load, one copy, one release store; no lock, no allocation | O(1) wait-free | optimal (SPSC lanes; [no CAS](#the-hal-needs-no-compare-and-swap)) |
| ring: drain | move records into the engine | O(records) submits, starting from a rotating lane | the same | optimal |
| durable_queue: submit | journal, then make durable | Θ(b) write + one fsync shared by every writer waiting at that moment | Ω(b) + 1/g fsyncs per submit for a commit group of g | optimal ([group commit](#group-commit-and-un-fsyncd-markers)) |
| durable_queue: markers S/F/D/Q | record an attempt's progress | one `write`, built on the stack, not fsync'd, under the journal lock | one write | **fixed (2.12)**: it was a malloc plus 2-3 system calls; the journal lock still serializes markers (constant factor) |
| durable_queue: memory | hold what recovery needs | names and payloads: open and quarantined records only (a closed record's are freed at once); headers: squeezed out once more than half are closed, but the array keeps its peak capacity (no reallocation on the engine's threads) until a compaction gives it back | O(open records) | **fixed (2.12)** for payloads, which grew with every byte submitted since the last compaction; headers are O(peak) between compactions (about 130 B each), O(open) after one: constant-factor, by choice |
| durable_queue: event -> record | find the open record | hash by handle + binary search by sequence | O(1) | constant-factor |
| durable_queue: replay, compaction | verify-everything recovery | Ω(F) in journal bytes | Ω(F) | optimal |
| durable_queue: checksum | detect a torn tail or damage | FNV-1a 32-bit, one byte at a time | a word-at-a-time hash | constant-factor (changing it changes the journal format) |
| stats: per event | counters, gauges, histograms | O(1), no allocation; a histogram sample is one bucket index and two increments | O(1) | optimal |
| stats: percentiles | p50 / p90 / p99 within bounded relative error | 128-bucket log-linear histogram, 2 KiB a row, mergeable across shards; never under the true value and less than 25% over it | a relative-error sketch of fixed size (HDR, DDSketch); exact quantiles need Ω(samples) memory (Munro-Paterson) | optimal for fixed memory (2.12) |
| stats: oldest wait | age of the longest-waiting handle | a pending list threaded through the handle table: O(1) | O(1) | optimal (2.12) |
| stats: per-handle table | gauges and latency need each live handle's state | O(h) space | O(t) if the core carried per-attempt times in events | accepted gap: it needs new per-item core storage and ABI fields |
| statslog: write | history of snapshots | Θ(rows) per line, `fflush` but no fsync (a statistics history is not a journal); `next_due` keeps directory scans off the steady state | Ω(rows) | optimal |
| xport: match a reply | find the pending request | appended at the tail and matched from the head: O(1) in order, O(in flight) otherwise | O(1) expected with a hash | **fixed (2.12)**: it was a walk on every reply; out of order is bounded by `max_in_flight` |
| xport: blocking submit | wake its caller | per-caller condvar | one wakeup | **fixed (2.12)**: a broadcast to every blocked submitter |
| xport: framing | ship a request | Θ(b) bytes, O(1) system calls per frame | the same | constant-factor |
| remote: codec | decode a frame | zero-copy decode; the length cap is checked before any allocation | the same | optimal |
| gpu_quota | a quota over a named resource | stateless | the same | optimal |
| wasm_exec | dispatch to a runtime | O(1), no copy of the result | the same | constant-factor |

## The dashboard (`gptps_tui`)

| Operation | Goal | Cost now | Theoretical best | Status |
|---|---|---|---|---|
| Event path | counters, row lookup, journals, handle table | O(L) expected to hash the task name, plus O(1) for the rest | Ω(L): `gptps_event` carries no task id, so the name has to be read | optimal |
| Handle table (LATENCY / FULL tiers) | per-handle start times | open addressing, backward-shift delete, block-hashed homes so 8 sequential handles share a cache line: O(1) expected | O(1) | constant-factor |
| PROBLEMS / ACTIVITY journals | recent history with an exact loss count | rings: O(1) appends; the lost-unseen count comes from implicit sequence numbers at no per-event cost | O(1) | optimal |
| RECENT view | merge the two journals by time | a merge of nearly sorted input | linear in the lines shown | optimal |
| Frame build | build a frame without blocking events | copy the view out under the lock, format with no lock held | the same | optimal |
| done/s, peak | rates over a window | sampled at render time, so they cost nothing per event | zero per event | optimal ([render-time sampling](#the-dashboard-samples-at-render-time)) |
| Latency percentiles | p50 / p99 per row | log2 histogram (`addons/addon_hist.h`, shared with stats) | fixed-memory relative-error sketch | optimal |
| Source rows: label and hotkey | label the rows a host source supplies | hash of the name | O(L) per row | **fixed (2.12)**: it was rows x entries `strcmp` per frame, under the lock the event path takes |
| Dead-letter pane: re-submit all | re-run every held item | one compaction pass | O(h_d) for h_d held items | **fixed (2.12)**: it was a memmove per item, about 1.6 GB of moves at the 4096-item cap |
| Terminal output | repaint only what changed | line-granularity diff | cell-granularity diff | constant-factor: lines are the unit that render and snapshot share |
| Locking | let many workers emit events | one mutex per event | sharded counters merged at render time | accepted gap: 23-38 ns an event at `full` (addons/README.md, tui) |
| Footprint | fixed memory | `sizeof(gptps_tui)` = 7736, view 16000, pinned by `tests/test_tui_budget.c` | the same | constant-factor |

## Optimal for a non-obvious reason

### One engine lock is forced by the contract

All queues, the admission ledger, the registry and the handle index sit behind one
mutex, `e->m`. That looks like a scalability bug until you list what admission
promises:

- strict priority;
- FIFO within a priority;
- skip-to-fit against budgets shared by every type;
- a reservation that stops the skipped item from starving.

Each decision reads the whole queue's order and the whole budget at once. A
linearizable priority queue and a set of exact shared counters have to serialize those
reads and updates at some point. Work stealing and relaxed concurrent priority queues
scale only by weakening the ordering, and then "the highest-priority item that fits"
stops being true. So the per-node design keeps one serialization point and makes the
work inside it O(1) or O(log n). Scale comes from composition: `gptps_pool` shards, each
a full engine with its own lock, and `gptps_balance` binds work late across them. On
the benchmark machine that gave 7.7x on 8 shards (Readme, Scaling). Throughput per shard
is the single-writer ceiling, by design.

### The treap lives inside the item

Both `intake` and `delayed` are one treap each. The tree is threaded through the
items' own link fields and kept beside the doubly linked list that iteration uses. An
item is never in both queues, so the two treaps share the fields. That gives O(log n)
expected insert and cancel, which meets the comparison lower bound for arbitrary
scheduler scores. It also allocates nothing, and bounded mode needs exactly that: a
heap stored in a separate array would need its capacity reserved for the worst case,
or would have to grow. A third treap, on the same item fields, keeps `pending` in deadline
order.

### The admission walk costs O(s) because the guard charges every item it passes

When the head does not fit, admission walks to the first item that does. With memory
and g named resources in play, "the first item in rank order that fits" is a
multi-dimensional dominance query, and no general structure answers it in sublinear
time while keeping O(log n) updates. With memory alone, a subtree-minimum augmentation
of the treap would find it in O(log n). But the starvation guard counts a skip on
*every* higher-ranked item it passes (`skips += 1`), and that count is what triggers a
reservation. Charging s items is Ω(s) whatever structure finds the fit. The walk
therefore costs exactly what the guard's accounting costs. Within a pass, the walk no
longer restarts after each decision (O(s + k), not O(k·s)). Across passes, the
admission memo skips it entirely while nothing can fit.

### One payload copy

`gptps_submit` copies the payload once, before it takes the lock. That is the minimum,
not an extra. The engine has to own the bytes, because a retry, a REQUEUE, a dead-letter
re-drive and `gptps_shutdown_ex` hand-back all reuse them after the caller's buffer is
gone. Bounded mode copies into a fixed slot, so it is still one copy. The only cheaper
design is to borrow the caller's buffer, and then every one of those paths would need
the caller to keep it alive for an unknown time. The claim-check pattern (pass a
pointer or an id as the payload) gives zero-copy to a host that wants it, without
weakening the default.

### Results need one buffer per thread, not one per item

A result is valid only during its `FINISHED` callback, and that callback runs on the
thread that produced the result. So a bounded engine needs one result buffer per thread
that can execute a body, the w workers plus one (the dispatcher in THREADED mode, or
the stepping thread in MANUAL mode). It does not need one per item. The `(w + 1) · R`
bound comes straight from the "valid only for this call" contract. An API that kept
results past the event would force `N · R`. A pending attempt (`gptps_complete`) holds
no buffer, because its thread has moved on, and its completion lends the result to the
event.

### The handle table never needs a rebuild

Handles are 64-bit sequence numbers, so a stale handle never aliases a new item and no
generation counter is needed. The index uses linear probing with backward-shift
deletion (Knuth's Algorithm R). A deletion moves later entries back instead of leaving
a tombstone. Open-addressing tables with tombstones slowly fill with dead slots and
have to be rehashed, which a bounded engine could not do, because it cannot allocate
after the seal. This table stays at load ≤ 1/2 forever with no maintenance.

### One wakeup per item: signal, not broadcast

Each admission pushes one item to `ready` and signals `cv_work` once. That wakes one
worker for one item, so the per-item path has no thundering herd. Broadcasts are kept
for the rare events where every worker must look: shutdown, a removal, cancelled
service instances. The same idea, one sleeper woken per answer, is what the 2.12 fixes
in `gptps_await` and `gptps_xport` brought to those add-ons.

### EDF and aging are exact with a key computed once

`gptps_sched` installs EDF, aging and fair share as `GPTPS_SCHED_STABLE`. The core asks
for an item's key once, as the item enters `intake`, and never re-sorts. That is exact,
not an approximation. An EDF key is the due time, which does not change while the item
waits. Linear aging gives item i the score `p_i + α (now - e_i) = (p_i - α e_i) + α·now`.
The `α·now` term is the same for every waiting item, so their relative order never
changes, and the key `p_i - α e_i` computed at entry ranks them correctly at every
later instant. Without that observation the scheduler would be a non-stable hook, and
re-scoring would cost O(n log n) a pass.

### Group commit, and un-fsync'd markers

`gptps_durable_queue` makes a `P` record durable before the item is enqueued. An fsync
runs with no lock held, started by whichever writer finds none running, and it settles
every writer whose record it covers. So the cost is one fsync per commit group, not one
per submit. The attempt markers (`S`, `F`, `D`, `Q`) are written but not fsync'd. Losing
one to a crash only replays a record, and replay is at-least-once already, so fsyncing
them would buy nothing that the guarantee promises. The result is one shared fsync per
task where the naive design pays three.

### The forked child reads its payload for free

An `EXEC_OOP` child is a `fork()` of the host, so the payload is already in its address
space, shared copy-on-write. It is never serialized or written to a pipe. The fork
itself is O(A) in the host's address space, and OOP cannot avoid that: it runs a
function from the host's own image.

### Length-prefixed results are allocated once

The OOP child writes `[status][length][bytes]`. The parent reads the length, checks it
against the 16 MiB cap before allocating anything, allocates exactly that many bytes,
and reads into the buffer. There is no growth and no realloc slack. A stream with no
length prefix would need amortized doubling, up to 2x the memory, and could not refuse
an oversize result before reading it.

### The HAL needs no compare-and-swap

The HAL asks a port for a mutex, a condition variable and one 32-bit acquire load and
release store. It asks for no CAS. That is why the core runs on cores without
LDREX/STREX or an equivalent. It is also why `gptps_ring` has one single-producer lane
per producer instead of a CAS-based MPSC ring: a lane needs only the acquire/release
pair to be wait-free, and the consumer rotates its starting lane so no lane starves.

### The dashboard samples at render time

done/s and the peak over a window are computed when a frame is drawn, from counters
the event path keeps anyway. Computing them on events would cost every event something
in order to serve a reader that looks a few times a second. The journals' "lost
unseen" count is exact at no per-event cost too: it comes from implicit sequence
numbers.

## Gaps we accept and why

The gaps below have a cheaper structure for the same goal. Each one was weighed and
left as it is. None of them is on a per-item hot path that grows with queue depth.

| Gap | Cheaper structure | Why it stays |
|---|---|---|
| Task lookup by name is O(t·L) on every submit, pause, priority change and lookup, under the engine lock | a hash by name: O(L) | t is tens in every known use, and the walk is over a short, cache-resident list. An O(1) variant without L would need a pre-resolved type id, which is a new ABI entry point. Worth doing only once someone registers hundreds of types and measures the submit path. |
| `gptps_task_get_info(index)` / `gptps_addon_get_info(index)` walk to the index | an array or position index | control and UI paths; the values themselves are O(1) since ABI 2.9 |
| Unregister detaches by walking `intake` and `delayed` and rebuilding both treaps, O(n + d) | per-type intrusive lists, O(items of the type), at 16 B per item | one-shot and rare. 16 B on every item, forever, is the larger cost. The drain wait, which repeated, is O(1) now. |
| `gptps_cancel_task_items` walks the queues | the same per-type lists | the same reason |
| A non-`STABLE` scheduler re-scores and re-sorts intake every pass that could admit: O(n log n) | none general; the n hook calls are inherent | opt-in policy. The flag exists so a hook that can be stable says so, and every bundled hook is stable. |
| Running-attempt deadlines: an O(a) walk per pass | a deadline-ordered structure | a is capped by `max_concurrent_tasks`, not by the backlog |
| Bounded mode keeps a handle index of at least 2N slots | handles that encode a pool index and a generation, with no table | the handle's format is part of the ABI, and `gptps_pool` already packs the shard into it |
| PROGRAM jobs start with `fork()`, O(A) | `posix_spawn` / `vfork` | the child writes to process memory before `exec` (the fd-registry sweep, the merged environment), which a shared-VM child would corrupt. On Linux, forks of one parent serialize in the kernel regardless. |
| `DIE_WITH_HOST` costs a second fork per job, plus a per-fd close loop where `close_range` is missing | pidfd / `PR_SET_PDEATHSIG`-style kernel facilities | portability across POSIX systems; the option is opt-in |
| Process-group liveness during a stop grace reads `/proc` | a cgroup or pidfd | only during a grace; a cgroup is used when one is available |
| Waits run in 200 ms slices | a wake fd | at most one slice of latency on a cancel; no fd per job |
| `gptps_durable_queue`: FNV-1a byte at a time; markers serialized by the journal lock | a word-wise hash; per-thread journals | changing the checksum changes a hardened journal format; per-thread journals change recovery order. Both are constants. |
| `gptps_stats` keeps a table of live handles, O(h) | O(t), if events carried per-attempt times | it needs new per-item core storage and ABI fields |
| `gptps_orch` remembers how each ended handle ended, within `done_cap` | high-water mark + in-flight set | the trigger rules (`ALL_SUCCESS`, `ANY_FAILED` ...) need the outcome, and that form forgets it |
| `gptps_keyed` re-asks a held item every `recheck_ms` | a wake-early signal from the constraint seam | the seam's DEFER is a wait in time; adding a wake call to a frozen seam was not worth it for a ≤ 10 ms latency |
| `gptps_await` copies a result into its ring for hosts that may never wait | interest declared before submit | that would be a different API; the ring is bounded |
| The dashboard takes one mutex per event | per-thread shards merged at render time | 23-38 ns an event at the heaviest tier; sharding multiplies its fixed memory |
| `sizeof(gptps_item)` is 336 B on LP64 | split hot and cold fields | it matters only at very large N on small-RAM targets |

What would change these verdicts is a measurement from a real workload, not a
benchmark built to show the gap. The tie-break in the Readme's
[Non-goals](../Readme.md#non-goals) applies here too.
