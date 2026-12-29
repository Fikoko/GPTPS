# What a general-purpose task processor does, and where GPTPS stands

"General-purpose task processing" covers several families of software that solve
overlapping problems. This map was built by listing what each family offers and checking
every row against GPTPS:

- **job queues**: Celery, Sidekiq, BullMQ, Oban, RQ and similar;
- **workflow engines**: Temporal, Airflow, Prefect, Hatchet, Inngest;
- **cluster and HPC schedulers**: Slurm, HTCondor, Kubernetes Jobs, Ray, Nomad;
- **in-process executors**: thread pools, TBB, GCD, Java executors, .NET TPL;
- **embedded and RTOS work queues**: Zephyr, FreeRTOS, OSEK/AUTOSAR;
- **cross-cutting concerns** that all of them share.

After merging duplicates, the tables below hold 113 rows, one capability each. Each row
says where GPTPS provides it, or why it does not.

Status takes one of these values, and a row that needs two of them names both (`add-on
sched + core`, `add-on orch + recipe`):

- **core**: in the library (`include/gptps.h`); the ABI version is given where it
  matters.
- **add-on `name`**: a module in `addons/`, one installable library each
  ([addons/README.md](../addons/README.md)).
- **recipe**: a few lines of host code on existing APIs. [Recipes](#recipes) shows each
  one.
- **non-goal**: deliberately not built. [Non-goals](#deliberate-non-goals) gives the
  reason and links to the Readme's table.
- **core seam**: the core provides the hook and the host plugs in the mechanism (for
  example `child_setup` for sandboxing).
- **partial**: some of it is there; the How column says which part is missing.
- **not done**: in scope but not built yet. [Not done](#not-done-and-why) says why and
  what it would take.

Each row was checked against the current headers and code. Several rows moved in the
ABI 2.12 batch. Where a capability used to be a recipe and is now an API, the row names
the API, and the recipe section says what it replaced. The cost of each mechanism is in
[COMPLEXITY.md](COMPLEXITY.md).

## The short answer

The core's mechanism is nearly complete. Most of what an audit found missing were
ready-made add-ons, not missing seams. The ABI 2.12 batch built them:

- `gptps_ratelimit`, `gptps_dedup`, `gptps_keyed`, `gptps_timer`, `gptps_ledger`,
  `gptps_watchdog` and `gptps_ring`;
- trigger rules, gate ids and data passing in `gptps_orch`;
- percentiles in `gptps_stats`;
- respawn in `gptps_xport`.

The few capabilities that could only be built in the core were added as append-only ABI
2.12 entries:

- start times (`GPTPS_SUBMIT_NOT_BEFORE`);
- a per-item tag and `gptps_ctx_handle` / `gptps_ctx_tag`;
- dispatch pause;
- per-type intake cap;
- cancel by type;
- `gptps_item_state`;
- snooze, external completion and preemption;
- `gptps_next_wake_ms`;
- worker thread hooks;
- progress reports;
- in-process CPU time.

What remains outside falls into two groups. One is cluster, broker or server territory,
which the project excludes by design. The other is work the host owns. A few small items
are still open and are listed under [Not done](#not-done-and-why).

## Submission and queueing

| Capability | Status | How |
|---|---|---|
| Fire-and-forget submit | core | `gptps_submit` / `gptps_submit_ex`; the unit is a registered task type plus a copied payload |
| Per-item priority, policy, timeout, due time | core | `gptps_submit_options` flags `PRIORITY`, `POLICY`, `TIMEOUT_MS`, `DEADLINE` |
| Delayed / not-before start | core (2.12) | `GPTPS_SUBMIT_NOT_BEFORE` + `gptps_submit_ext.not_before_in_ms`. The item waits in `delayed` holding no slot or budget; it can be cancelled; `gptps_shutdown_ex` hands it back with the time left |
| Per-item opaque tag (trace id, tenant, correlation) | core (2.12) | `GPTPS_SUBMIT_TAG`. The tag is echoed in events, scheduler and constraint input and dead letters; `gptps_ctx_tag` / `gptps_ctx_handle` read it inside the body |
| Named queues | core | task types are the named queues (priority, pause, cost, counts per type); full isolation is a separate engine or a `gptps_pool` shard |
| Per-queue depth cap | core (2.12) | `gptps_task_def.max_queued` / `tasks.<name>.max_queued` -> `GPTPS_E_FULL` |
| Bounded intake, backpressure | core | `limits.max_intake_depth` -> `GPTPS_E_FULL`; bounded mode (`docs/BOUNDED.md`). The default is unbounded, a documented choice (`docs/SECURITY.md`) |
| Blocking submit with timeout | recipe | retry on `GPTPS_E_FULL`, woken by `gptps_await_quiesce` or an observer |
| Batch submit | add-on `durable_queue` | `gptps_dq_submit_batch` shares one fsync. The core has no batch call: a submit is one lock and O(log n) |
| Wait-free intake from interrupts / RT threads | add-on `ring` | `gptps_ring_push` (one SPSC lane per producer, no lock, no allocation), drained with `gptps_ring_drain` before `gptps_step` |
| Deduplication / idempotency keys / unique jobs | add-on `dedup` | `gptps_dedup_submit` / `_submit_tag` return the in-flight item's handle instead of submitting again; an optional recent window |
| Coalescing / debounce | add-on `dedup` | the same submit, keyed by what should coalesce |
| Claim-check for large payloads | recipe | pass a pointer, path or id; use `gptps_result_set_nocopy` |
| Transactional enqueue (outbox) | recipe | [Outbox](#outbox) |
| Polyglot workers | core | `GPTPS_EXEC_PROGRAM` runs any executable; producers in other languages need bindings (separate repos) |

## Scheduling and admission

| Capability | Status | How |
|---|---|---|
| Strict priority, FIFO within a priority | core | per type and per item |
| Resource-aware admission (memory, slots, named budgets) | core | `max_memory_bytes`, `max_concurrent_tasks`, `gptps_define_resource`; a submit that can never fit is refused with `GPTPS_E_BUDGET` |
| Backfill without head-of-line blocking, anti-starvation | core | skip-to-fit with a bounded reservation (`scheduler.reserve_after_skips`; 0 = strict order) |
| Pluggable ordering | core | `gptps_set_scheduler` / `_ex` (one owner, declared) |
| EDF, aging, weighted fair share | add-on `sched` | `gptps_sched_edf`, `_aging`, `_fair` (+ `_fair_weight`), all installed `GPTPS_SCHED_STABLE` |
| Load shedding / TTL of queued work | add-on `sched` | `gptps_sched_shed_late` denies work already past its due time |
| Admission policy hooks (quota, time window, approval) | core | `gptps_register_constraint`: ADMIT / DENY / DEFER(ms) |
| Rate limiting (token bucket, per type / tag / key / engine) | add-on `ratelimit` | `gptps_ratelimit_install` (GCRA; `ratelimit.rate`, `tasks.<name>.ratelimit.*` settings, live) |
| Per-type concurrency cap, mutex | recipe | a named resource with budget N (or 1) and cost 1 ([recipe](#per-type-concurrency-cap-or-mutex)) |
| Per-key concurrency limit | add-on `keyed` | `gptps_keyed_install`, keyed by tag, type, both, or a key function |
| Per-key ordered strands | add-on `keyed` | `gptps_keyed_submit`: one key's items one at a time, in submit order |
| Per-tenant fairness and quotas | add-on `sched` + core | `gptps_sched_fair` with a tenant function; named resources as quotas; `gptps_keyed` for per-tenant caps keyed by tag |
| Reader/writer barrier | recipe | [recipe](#readerwriter-barrier) |
| Live reprioritisation of a queued item | recipe | a scheduler that reads a host map keyed by tag ([recipe](#live-reprioritisation)); there is no `set_item_priority` |
| Preemption (stop, requeue the same handle) | core (2.12) | `gptps_cancel_ex(e, h, GPTPS_CANCEL_REQUEUE)`; the run ends `GPTPS_EV_SNOOZED` + `GPTPS_EV_FLAG_PREEMPTED`, with no attempt spent |
| Per-item named-resource cost | partial | only `mem_bytes` varies per item (`cost_fn`); a named-resource cost is per type, so an item that needs 2 GPUs needs a cloned type or a constraint |
| Gang admission, duration-aware (EASY) backfill | non-goal | no named user; duration estimates were removed in ABI 2.0 |

## Time: timers, timeouts, recurrence

| Capability | Status | How |
|---|---|---|
| Per-attempt timeout | core | `timeout_seconds` / `GPTPS_SUBMIT_TIMEOUT_MS`; a hard kill for OOP/PROGRAM, a cooperative flag in-process |
| Queue-wait limit (schedule-to-start) | add-on `sched` | `gptps_sched_shed_late`, or a constraint comparing `deadline_ms` with `now_ms` |
| Total budget across retries | recipe | [recipe](#a-total-time-budget-across-retries) |
| Inactivity / heartbeat timeout | add-on `watchdog` | every `gptps_progress` report, and every `gptps_watchdog_beat`, is a beat; a run silent for its stale interval is cancelled or requeued |
| Hardware watchdog and safe state | add-on `failsafe` | kicks the hardware only while watched types finish and checkpoints beat in time; otherwise one `safe_state` call and no more kicks |
| Recurring: interval and cron | add-on `timer` | `gptps_timer_add_interval` (drift-free `t0 + k·P`), `gptps_timer_add_cron` (UTC plus a fixed offset), misfire and overlap policies, submitted ahead with `GPTPS_SUBMIT_NOT_BEFORE` |
| Durable delayed start | add-on `durable_queue` | the start time is journaled on the wall clock; recovery waits for whatever remains of it |
| Snooze / self-reschedule without spending an attempt | core (2.12) | the body returns `gptps_snooze(ctx, ms)` |
| Tickless MANUAL host | core (2.12) | `gptps_next_wake_ms` |
| Time-triggered static schedule tables | recipe | a `gptps_timer` schedule per slot, or a host tick before `gptps_step` |
| Daylight-saving-aware cron | not done | deliberately: local times that happen twice or never would need a time-zone database |

## Failure handling

| Capability | Status | How |
|---|---|---|
| Retries with backoff | core | `max_retries`, `retry_backoff_seconds` (constant, whole seconds) |
| Exponential backoff, jitter, per-attempt rules | add-on `retry` | `gptps_retry_set` with `multiplier_pct`, `max_wait_ms`, `GPTPS_RETRY_JITTER_FULL` / `_EQUAL`, `from_attempt`; seedable |
| Non-retryable errors, any exec kind | add-on `retry` | `gptps_retry_on_status(..., GPTPS_RETRY_NEVER)`; also by exit code and start error |
| Dead-letter queue, re-drive | core | `gptps_dead_letter_drain`; the original options, tag, stderr tail and measurements are kept; capped with counted eviction |
| Drop / requeue policies | core | `on_failure` = `dead_letter` / `drop` / `requeue` |
| Graceful shutdown, hand-back | core | `gptps_shutdown` always returns; `gptps_shutdown_ex` hands back every dead letter, the ones shutdown made included |
| Saga / compensation | recipe | `gptps_orch_gate` with `GPTPS_ORCH_ANY_FAILED` runs the compensating task |
| Crash containment | core | `GPTPS_EXEC_OOP` / `PROGRAM`; an in-process crash takes the host down, by design |

## Composition and workflows

| Capability | Status | How |
|---|---|---|
| Run-after / chains | add-on `orch` | `gptps_orch_after`, `gptps_orch_gate` |
| Multi-level DAG declared up front | add-on `orch` (2.12) | gate ids (`GPTPS_ORCH_ID_BIT`) accepted as dependencies; a cycle cannot be declared |
| Trigger rules (all/any success/failure) | add-on `orch` (2.12) | `spec.trigger`: `ALL_DONE`, `ALL_SUCCESS`, `ANY_FAILED`, `ANY_DONE`, `ANY_SUCCESS`, `NONE_FAILED`, `ALL_FAILED`; a gate that can no longer fire is SKIPPED |
| Data passing parent -> child | add-on `orch` (2.12) | `spec.combine` builds the child's payload from the parents' captured `FINISHED` results (bounded copies) |
| Fan-out / fan-in | add-on `orch` | N submits, then one gate on all N |
| Any-of / first completed | add-on `orch` + recipe | a gate on `ANY_DONE` / `ANY_SUCCESS`, then `gptps_cancel` the rest ([recipe](#any-of-first-completed)) |
| Human-in-the-loop / external signal | add-on `orch` (2.12) | `gptps_orch_latch` + `gptps_orch_open`; or a constraint DEFER on a host flag |
| Cancel a waiting step | add-on `orch` (2.12) | `gptps_orch_cancel` |
| Conditional branches, loops | recipe | host code on `FINISHED` ([recipe](#conditional-branches-and-loops)) |
| Blocking wait for a result | add-on `await` | `gptps_await_wait(aw, h, timeout_ms, ...)`; a timeout of 0 polls |
| Wait for "all done" | add-on `await` | `gptps_await_quiesce` (counts terminal events engine-wide) |
| Wait for a specific set | recipe | an `orch` gate with `notify`, or an observer counting the set ([recipe](#group-wait-over-a-specific-set)) |
| Async external completion (DMA, GPU callback, network reply) | core (2.12) | `gptps_complete_later` + `GPTPS_PENDING`, completed from any thread with `gptps_complete`; frees the worker, keeps the budget |
| Workflow DSL, event-sourced replay, versioned workflows | non-goal | see [Non-goals](#deliberate-non-goals) |

## Observability and introspection

| Capability | Status | How |
|---|---|---|
| Lifecycle events, exactly one terminal event per handle | core | observers + event callback; `tests/test_reconcile.c` |
| Progress reports | core (2.12) | `gptps_progress(ctx, done, total)` -> `GPTPS_EV_PROGRESS`, at most one every 100 ms per attempt; in-process bodies only |
| Lateness in events | core (2.12) | `gptps_event.deadline_ms` |
| Item state and why it waits | core (2.12) | `gptps_item_state`: phase + `gptps_wait_reason` (slots, memory, resource, reservation, pause, DEFER, start time, backoff, snoozed) |
| Per-handle history after the end | add-on `ledger` | bounded handle -> state table; `gptps_ledger_get`, `_find`, `_cancel_where` |
| Counters, gauges, latency percentiles, oldest wait | add-on `stats` | per type and per engine, mergeable across shards; `gptps_stats_percentile` |
| Metrics history on disk | add-on `statslog` | JSON lines, rotated and retained |
| Metrics export (Prometheus, statsd) | recipe | `examples/stats_prometheus.c`; the wire format is the host's (non-goal in the core) |
| Measurements per job | core | process jobs: peak memory, CPU, I/O, cap hit (`docs/MEASUREMENTS.md`); in-process: thread CPU time with `measure.inproc_cpu` (2.12) |
| Live dashboard | add-on `tui` | terminal UI with a task manager, settings editor and dead-letter pane; no server |
| Web UI, operator CLI against a live engine | non-goal | needs a server or an IPC surface ([SECURITY.md](SECURITY.md)) |
| Tracing | recipe | the tag carries a trace id; an observer emits spans |

## Lifecycle and control plane

| Capability | Status | How |
|---|---|---|
| Cancel one item (queued or running) | core | `gptps_cancel`; cooperative in-process, a hard kill for processes |
| Cancel every waiting item of a type | core (2.12) | `gptps_cancel_task_items` (`GPTPS_CANCEL_RUNNING` for running ones too) |
| Bulk cancel by predicate | add-on `ledger` | `gptps_ledger_cancel_where` |
| Pause intake of a type | core | `gptps_set_task_enabled(…, 0)` |
| Pause dispatch, keep the queue | core (2.12) | `gptps_set_task_dispatch_paused`; held work costs admission nothing, and a resume starts it at once |
| Register, clone, unregister at runtime | core | `gptps_register_task`, `gptps_clone_task`, `gptps_unregister_task` (reject / drain / cancel) |
| Blue/green rollout of a type | recipe | [recipe](#bluegreen-task-rollout) |
| Operating modes | recipe | [recipe](#operating-modes) |
| Supervised long-running services | core | `GPTPS_TASK_SERVICE` (restart on exit, stopped at shutdown) |
| Live configuration | core | typed settings registry, `provisional` / `hold` for atomic multi-key changes, strict TOML with suggestions |
| Worker thread setup (priority, affinity, name, TLS) | core (2.12) | `gptps_config.worker_start` / `worker_stop` / `worker_user` |
| Live autoscaling of threads | recipe | the thread count is fixed at open; throttle live with a "slots" resource ([recipe](#live-autoscale-and-throttle)) |

## Durability

| Capability | Status | How |
|---|---|---|
| Durable enqueue, at-least-once recovery | add-on `durable_queue` | fsync'd journal, group commit, crash-loop quarantine, compaction |
| Start time, tag and options survive a crash | add-on `durable_queue` (2.12) | the options record grew to 56 bytes; older builds read its first bytes and recover the work untagged, to start at once |
| Step checkpoints / resume mid-job | not done | [Not done](#not-done-and-why) |
| Pluggable storage backend, encryption at rest | not done | [Not done](#not-done-and-why) |
| Persisted dead letters | recipe | drain them into the host's store, or re-submit through `gptps_dq_submit` |

## Execution and isolation

| Capability | Status | How |
|---|---|---|
| In-process, forked, external program | core | `GPTPS_EXEC_INPROC` / `OOP` / `PROGRAM`; the enum is closed |
| Memory, CPU and I/O caps | core | cgroup v2 / RLIMIT / Job Object for process jobs |
| Sandboxing (seccomp, privilege drop, containers) | core seam | `child_setup`; a container runtime run as a `PROGRAM` |
| WebAssembly | add-on `wasm_exec` | bring your own runtime, or a runtime CLI through `PROGRAM` |
| GPU admission | add-on `gpu_quota` (also as a binary plug-in) | a quota over a named resource |
| Data-parallel loops | recipe | OpenMP / TBB inside a body, capped by a "cpu" resource ([recipe](#data-parallel-work)) |

## Scale

| Capability | Status | How |
|---|---|---|
| Scale up across cores | add-on `pool` | N engine shards, round-robin or keyed |
| Late-binding load balancing | add-on `balance` | join-shortest-queue above the pool |
| Scale out to worker processes | add-on `xport` | a persistent forked worker, each running its own engine |
| Worker respawn | add-on `xport` (2.12) | `respawn_max`, with backoff; outstanding requests fail with `GPTPS_E_IO` and are never resent |
| Cross-host transport to named remotes | not done | the wire codec exists (`gptps_remote`); a socket transport does not ([Not done](#not-done-and-why)) |
| Cluster scheduling, membership, HA, federation | non-goal | Readme Non-goals |

## Embedded and real-time

| Capability | Status | How |
|---|---|---|
| Run-to-completion, single-threaded | core | MANUAL mode (`gptps_step`) |
| No heap after start | core | bounded mode + allocator hook; a freestanding port with no OS |
| ISR hand-off | add-on `ring` | wait-free push, drained before each step (`examples/ring_isr.c`) |
| Tickless sleep | core (2.12) | `gptps_next_wake_ms` |
| Small stacks | core (2.12) | `-DGPTPS_PENDING_CAP=n` sizes the event buffer `gptps_step` keeps on its stack |
| Deterministic tests | core | MANUAL mode; the simulation HAL (`tests/hal_sim.c`) searches thread schedules ([HAL.md](HAL.md)) |
| Packaged sim HAL / injectable clock for host tests | not done | [Not done](#not-done-and-why) |
| Preemptive CPU scheduling, priority inheritance, RTOS primitives, stack watermarks, MPU | non-goal | kernel duties (the OS or RTOS underneath) |

## Recipes

Each recipe is host code on existing APIs. Several of them were recipes for missing
capabilities before ABI 2.12. Those name what replaced them, and the old workaround is
kept only where it still applies.

### Delayed start

**Now:** set `GPTPS_SUBMIT_NOT_BEFORE` and `not_before_in_ms` on a `gptps_submit_ext`,
then pass `&x.base` to `gptps_submit_ex`. To make it durable, submit through
`gptps_dq_submit_ex`. **Before 2.12:** a constraint returned `DEFER(T - now_ms)` with T
read from the payload. That still works, for example when T depends on state the host
reads at admission time.

### Rate limiting

**Now:** `gptps_ratelimit_install`, then set the default rule with
`ratelimit.rate = "10/s"`. For a rule of its own, a task type needs one
`gptps_ratelimit_set(rl, "fetch", 10, 1000, 5)`. That call also registers
`tasks.fetch.ratelimit.rate` and `.burst`; until it has run, those keys do not exist: a
config file's values for them limit nothing, and setting them live fails. To leave the
limit to the operator, call `gptps_ratelimit_set(rl, "fetch", 0, 0, 0)` for each type:
unlimited until a file or a live setting says otherwise. **Before:** a hand-written
token bucket in a constraint.

### Per-type concurrency cap or mutex

`gptps_define_resource(e, "lane.thumb", N)` and
`gptps_set_task_resource_cost(e, "thumb", "lane.thumb", 1)`. A budget of 1 makes it a
mutex. The budget is live: re-budget it to change the cap. For a cap per key instead of
per type, use `gptps_keyed`.

### Reader/writer barrier

Budget N; readers cost 1 and the writer costs N. Set `scheduler.reserve_after_skips = 0`
(live) for strict order, so readers submitted after the writer cannot backfill past it.

### Live autoscale and throttle

Open with the most workers you will ever want. Define a "slots" resource that every type
costs 1 against. A host loop reads `gptps_engine_counts` and re-budgets "slots". Idle
threads cost little.

### Pause dispatch without losing the queue

**Now:** `gptps_set_task_dispatch_paused(e, name, 1)`. **Before:** a constraint that
DEFERred the type while a host flag was set. That added up to `retry_after` of latency
on resume, and the held items stayed in the admission walk.

### Live reprioritisation

Tag each item (`GPTPS_SUBMIT_TAG`). Install a scheduler **without**
`GPTPS_SCHED_STABLE` that looks up `in->tag` in a host map from tag to priority. This
costs O(n log n) a pass ([COMPLEXITY.md](COMPLEXITY.md)), and the engine has one
scheduler slot. If items change priority rarely, cancel and resubmit instead (a new
handle).

### Success-only chaining

**Now:** `gptps_orch_gate` with `spec.trigger = GPTPS_ORCH_ALL_SUCCESS`, and
`spec.combine` to pass results along. **Before:** an observer on `FINISHED` that
submitted the next step (`examples/success_gate.c`), which is still the shape for a
branch.

### Conditional branches and loops

Use an observer, or the event callback, on `FINISHED`. Read `ev->result` and `ev->tag`
and submit the branch you want. A loop is the same thing, submitting again until done.

### Handle-keyed side tables

**Now:** the tag. Set `GPTPS_SUBMIT_TAG` to the host's own key, and every event,
constraint, scheduler call and dead letter carries it, so no table is needed for
correlation. For a table of item states, `gptps_ledger` keeps one without a host lock
around submit. **Before:** the host held its lock from before `gptps_submit` until it
had stored the handle, because `QUEUED`, and even the terminal event, could arrive first
(`examples/item_ledger.c`).

### Any-of, first completed

Use one `gptps_orch_gate` on the candidates with `GPTPS_ORCH_ANY_SUCCESS` (or
`ANY_DONE`). A gate always submits a task, so make that task the continuation, or a
no-op type, and add a `notify` callback. When the gate's RELEASED note arrives,
`gptps_cancel` the other handles.

### Group wait over a specific set

Use an `orch` gate with `GPTPS_ORCH_ALL_DONE` over the set. Its task is the join step,
or a no-op type, and its `notify` signals the host's condvar. Or use an observer that
counts the set's terminal events. `gptps_await_quiesce` counts engine-wide, not per
set.

### Preemption

**Now:** `gptps_cancel_ex(e, h, GPTPS_CANCEL_REQUEUE)`, which keeps the same handle and
spends no attempt. A policy that decides *when* to preempt is host or add-on code.
**Before:** cancel and resubmit, which gave a new handle.

### Blocking-IO isolation

Give blocking types a resource budget below `max_concurrent_tasks`, so compute keeps
its slots. Or put them on a second engine or a `gptps_pool` shard.

### Blue/green task rollout

`gptps_clone_task(e, "resize", "resize@v2")`, retune the copy, route submits to it, then
`gptps_unregister_task(e, "resize", GPTPS_REMOVE_DRAIN)`. Keep the old name registered
while `gptps_durable_queue` recovery may still replay it.

### Outbox

In its own database transaction, the host writes an outbox row. After the commit it
submits, and it marks the row done on the terminal event (the tag can carry the row id).
On restart it re-submits the rows not marked done. The library cannot own another
system's transaction.

### Claim-check for large payloads

Submit a pointer, a path or an id instead of the bytes. Return results the same way, or
with `gptps_result_set_nocopy`.

### Human approval, sensors

Declare the step behind `gptps_orch_latch`, and call `gptps_orch_open` when the approval
arrives. For a condition the host polls, use a constraint that DEFERs until a
host-cached flag is set. A constraint runs under the engine lock and must not block.

### Operating modes

Apply a set of enables, priorities and budgets under a settings hold
(`gptps_settings_provisional` / `gptps_settings_hold`), or `gptps_settings_reload` an alternative
TOML file.

### Metrics export

Render a `gptps_stats_snapshot` as Prometheus text in host code
(`examples/stats_prometheus.c`, with histograms and quantiles). Send errors to Sentry or
a similar service from an observer on `FAILED` / `DEAD_LETTERED`.

### A total time budget across retries

An observer notes the first `QUEUED` time of each handle, or reads it from a
`gptps_ledger` row. A host timer calls `gptps_cancel` once the budget is spent. The
per-attempt timeout is the core's; the total is policy.

### Interval loop

**Now:** `gptps_timer_add_interval`, drift-free and in milliseconds, with misfire and
overlap policies. **Before:** a `GPTPS_TASK_SERVICE` whose body did one tick and
returned. That gave a relative period in whole seconds that drifted.

### Data-parallel work

Run OpenMP or TBB inside a body. Define a "cpu" resource sized to the cores, and charge
each such task its thread count, so two parallel bodies do not oversubscribe.

## Deliberate non-goals

These are decided once, in the Readme's [Non-goals](../Readme.md#non-goals) table, and
not re-argued per feature:

- **Distributed scheduling**: membership, leader election, HA and replication,
  federation, cross-host work stealing. A cluster scheduler is a different product. A
  *transport* to named remotes is permitted as an add-on; see below.
- **A broker or a server**: an HTTP or gRPC API, a web UI, an operator CLI that attaches
  to a live engine, authentication / RBAC, wire encryption. Nothing GPTPS ships opens a
  socket ([SECURITY.md](SECURITY.md), "Non-guarantees").
- **Pluggable brokers and library-owned transactional enqueue.** The engine is the
  queue. An outbox is the host's (see [recipe](#outbox)).
- **Futures, promises, async/await and coroutine runtimes in the engine.**
  `gptps_await` is the blocking wait, on the observer seam.
- **DAG semantics in the dispatcher**, workflow DSLs, low-code authoring, event-sourced
  replay, continue-as-new, workflow versioning. Graphs live in `gptps_orch`'s handle
  space, and the engine keeps no history.
- **More executor kinds.** Containers and WASM run as an existing executor plus a
  runtime.
- **Language bindings and convenience wrappers** in this repository.
- **Metrics and trace wire formats, and a logging framework, in the core.**
- **Kernel duties**: preemptive CPU scheduling, time slicing, priority inheritance,
  RTOS primitives, stack watermarks, MPU isolation, schedulability analysis.
- **Fine-grained data-parallel primitives and per-worker work-stealing deques.** They
  conflict with exact global budget admission ([COMPLEXITY.md](COMPLEXITY.md), "One
  engine lock is forced by the contract").
- **Connectors, sensors, secrets stores, data staging, packaging.** These belong to the
  host or to external tools.
- **Gang admission, EASY duration-aware backfill, malleable jobs.** No named user asks
  for them, and duration estimates were removed in ABI 2.0.
- **Safety-certification artefacts.** These are a separate commercial product
  ([SAFETY.md](SAFETY.md)).

## Not done, and why

These are capabilities an audit raised that this batch did not build. None of them is
excluded on principle. Each waits for a reason the Readme's tie-break accepts: *does a
user with a name want this?*

| Item | Why not now |
|---|---|
| A socket transport to named remotes (and a remote wire v2 that carries submit options and the tag) | Building it creates a permanent version-1 peer, and a listening socket turns the peer-chosen `task` field into a dispatch key an attacker controls. [SECURITY.md](SECURITY.md) and the Readme's Scaling section say what it would take. `gptps_remote` is the codec only, and is deliberately not published as a release artifact. `gptps_xport` (same host, `socketpair`) carries the tag and start time already. |
| Per-item named-resource cost | It is an ABI addition with no named user. A cloned type, or a constraint, covers "this item needs 2 GPUs". |
| `gptps_set_item_priority` (reprioritise a queued item) | No named user. A tag-reading scheduler covers it ([recipe](#live-reprioritisation)). |
| Checkpoints in `gptps_durable_queue` (`gptps_dq_checkpoint`), a storage vtable, an encode/decode hook for encryption at rest | Each changes a hardened journal format or its recovery protocol. Do them together, when someone needs one. |
| `gptps_await_any` / a group wait object | `gptps_orch` trigger rules plus `notify` express it ([recipe](#any-of-first-completed)). |
| A packaged simulation HAL / injectable clock for hosts' own tests | `tests/hal_sim.c` exists and is used by CI, but installing it as a test component is packaging work with no requester yet. |
| Progress reports from an `EXEC_OOP` child | The child's only channel back is its result, written once at exit. A framed side channel was not worth reshaping that stream for. `gptps_progress` returns `GPTPS_E_INVAL` in a child. |
| Growing the worker thread count live | Bounded and embedded hosts want a fixed pool. Throttling with a resource covers the rest ([recipe](#live-autoscale-and-throttle)). |
| A per-engine "invoke wrapper" interceptor around every body | Wrapping each `run` function in the host does the same for in-process bodies. Process bodies have `child_setup`. |
| An execution-history journal (one JSON line per event) | `gptps_ledger` (in memory, bounded) and `gptps_statslog` (aggregates) cover the asks seen so far. An event journal would be a small observer modelled on statslog. |
| Daylight-saving local time in `gptps_timer` cron | Local times that happen twice or never would need a time-zone database. UTC plus a fixed offset is exact. |
| A core `gptps_submit_batch` | A submit is one lock and O(log n). Batching pays off where an fsync is shared, and `gptps_dq_submit_batch` does that. |
