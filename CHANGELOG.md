# Changelog

All notable changes to GPTPS are recorded here. Format follows
[Keep a Changelog](https://keepachangelog.com/). As of 1.0.0 the project follows
semantic versioning; the ABI version (`GPTPS_ABI_VERSION_*`) moves independently of
the release version and is documented in `include/gptps.h`.

## [Unreleased]

## [1.19.0] - 2026-12-30

Tune on a PC, ship to a device with no files: a new tool turns a config file into a C
header. Also two dashboard fixes: a key press no longer erases the log. No core change:
the ABI stays 2.12, and nothing asks for a change in an existing host. (1.18.1 was
prepared but never published; its fixes are here.)

### Added

- **`tools/gptps_config_header`, a config file as a C header.** Tune with the dashboard and
  save with `w`, run the tool on the file, and compile the header into the program of a
  device that has no file system. The file is checked by a real engine first, so one
  `gptps_open` would refuse makes no header. The dashboard's own `[tui]` keys are left out.
  How to use it: [docs/HAL.md](docs/HAL.md#no-file-system).

### Fixed

- **The dashboard's `m` key no longer erases RECENT and the TASKS counts.** It now changes
  only what is shown, and the line says so: `kpi:minimal (collecting full)`. A level above
  the one collected is still collected from then on. To collect less and free the memory,
  set `tui.kpi`.
- **An empty RECENT no longer claims that nothing ran.** After the log is switched on or
  resized it says that it started empty, instead of "nothing in the last 10 min".

## [1.18.0] - 2026-12-29

A new add-on, `gptps_failsafe`, feeds a hardware watchdog only while the critical work gets
done, and calls your safe-state function once when it does not. Two dashboard fixes. No
core change: the ABI stays 2.12, and nothing asks for a change in an existing host.

### Added

- **`gptps_failsafe`, a new add-on for a hardware watchdog.** It kicks the hardware only
  while the task types you name finish, and the checkpoints you add are beaten, within
  their limits. Otherwise it calls your `safe_state` function once and stops kicking, so
  the hardware resets the machine. It takes no engine lock, so a frozen engine cannot stop
  it. New example `safe_state`. No core change; the ABI stays 2.12.
- **The library's warnings can stay off the live dashboard.** Call
  `gptps_set_log_sink(gptps_tui_log_sink, NULL)` before `gptps_open`: while the dashboard
  runs a warning is shown on its status line, and the last 16 are written to stderr when it
  ends. Without the call they still go to stderr, across the frame.

### Fixed

- **The dashboard's delete question keeps its answers on a short terminal.** The keys
  (`[y]`, `[x]`, `[n]`) and the type's name are now in the bottom line, which is never cut
  off, as they already were for a held type.

## [1.17.0] - 2026-12-25

The 1.16 features made visible and adjustable. The dashboard shows progress and why work
waits, holds and releases a task type, and can clean old lines from RECENT. Five more
add-ons (`gptps_watchdog`, `gptps_timer`, `gptps_dedup`, `gptps_retry`, `gptps_adapt`)
have live settings, and each add-on new in 1.16 has an example. The core ABI stays 2.12.
Two setters and two clock hooks have a new rule for hosts: see Changed.

### Added

- **The dashboard's RECENT can forget old lines.** `tui.recent_keep_s`
  (`cfg.recent_keep_s`, `gptps_tui_set_recent_keep`) cleans lines older than that many
  seconds from both journals. Totals and TASKS do not change, and an expired line is not
  counted as lost. 0, the default, keeps lines until newer ones push them out.
- **The dashboard shows progress and why work waits.** A `now:` line under TASKS gives
  the latest `gptps_progress` of running work and why the item last queued, retried or
  snoozed waits; a `waiting:` line counts held, snoozed or delayed, and externally
  pending items. Both appear only when there is something to say.
- **Hold and release a type from the tasks pane.** `h` holds a type's queued work or
  releases it. Resuming a type that is still held says so. Deleting a held type lifts the
  hold, so its queued jobs run; the confirmation says so before you agree.
- **Five more add-ons are configurable from the dashboard and the config file.**
  `gptps_watchdog`, `gptps_timer`, `gptps_dedup`, `gptps_retry` and `gptps_adapt` register
  their settings (`[watchdog]`, `[timer]`, `[dedup]`, `[retry]`, `[adapt]`), all live, as
  `gptps_statslog`, `gptps_ratelimit` and `gptps_keyed` do. With none set, nothing changes.
- **Per-task watchdog and retry settings.** `tasks.<name>.watchdog.stale_ms` and
  `tasks.<name>.retry.wait_ms`, `.multiplier_pct`, `.max_wait_ms` and `.jitter` exist once
  the program has given that type an interval or a `GPTPS_RETRY_MATCH_ANY` rule.
- **`gptps_keyed_redrive`: a dead-lettered strand item goes back into its key's line.**
  `gptps_keyed_key_of_tag` now also tells the key of a dead-lettered strand item, kept in
  the strand entry it used until every other one is taken. Re-driving with
  `gptps_submit_ex` ran the item outside the line, beside the one its key had running.
- **An example for each new add-on.** `examples/coalesced_sync.c` (dedup),
  `tenant_limits.c` (keyed), `cancel_batch.c` (ledger), `api_rate_limit.c` (ratelimit),
  `recurring_jobs.c` (timer) and `stuck_job.c` (watchdog) each solve one everyday
  problem, build with the amalgamation and check their own result as a ctest.
- **An example of waiting without a worker.** `examples/async_reply.c` ends attempts
  from an I/O loop with `gptps_complete_later` / `gptps_complete`, limits the requests
  in flight with a named resource, and waits for its inputs with `gptps_snooze`.

### Changed

- **The dashboard example keeps a statistics history.** On a terminal it writes to
  `./gptps-demo-stats`, with rotation and clean-up editable live in the settings pane. It
  also gains a job that reports progress and one that snoozes.
- **Add-on settings in the sample config.** `gptps.example.toml` now explains, commented
  out, the tables of the add-ons that have settings, `[statslog]` rotation and clean-up
  included, and says that the program must open the add-on for them to count.
- **`docs/CONFIG.md` lists the add-ons' per-task keys.** `tasks.<task>.ratelimit.rate` and
  `.burst` were missing.
- **A second instance of one of the five add-ons on an engine logs a WARN.** It runs on
  its own config; the settings belong to the first.
- **Two setters now register settings, so they need a live engine.** Do not call
  `gptps_watchdog_set_task`, or `gptps_retry_set` with a per-task
  `GPTPS_RETRY_MATCH_ANY` rule, after `gptps_shutdown` or from a hook that runs under the
  engine lock. In 1.16.0 a call after shutdown did nothing; now it uses a freed engine.
- **The host clocks of `gptps_timer` and `gptps_dedup` must not call the settings API.**
  They can run while a setting of the add-on is being changed.
- **The package check covers the new add-ons.** CI's out-of-tree consumer now links and
  calls dedup, keyed, ledger, ratelimit, ring, timer and watchdog from the install tree,
  through `find_package` and pkg-config, and checks that their files are installed.

### Fixed

- **PROBLEMS stayed at 8 lines on a tall terminal.** When ACTIVITY had already taken every
  blank row, PROBLEMS never grew, and a burst of failures was reported as lost on a screen
  with room for it. It now takes its half when it needs it.
- **`gptps_tui_add_task_ex` dropped the tag and the start time** of a `gptps_submit_ext`.
  A hotkey now submits with both.
- **`gptps_keyed_submit` no longer returns `GPTPS_E_FULL` with nothing in line.** Keys
  whose strand line had drained while a plain item still ran filled the key table; only
  `max_strand` items in line refuse one now.
- **`gptps_balance`: an item waiting out a `retry_backoff_seconds` gives up its place in
  the shard.** A retry's or a requeue's backoff no longer keeps a worker idle while work
  is queued. With a backoff of 0, the default, the item keeps its place as before, waits
  added by `gptps_retry` included.
- **A setting's write accessor that registers or reads a setting no longer hangs.**
  `gptps_register_setting` and `gptps_settings_get` return `GPTPS_E_BUSY` there
  (`GPTPS_E_DUP` when registering a key that exists) instead of waiting for themselves.
- **`gptps_xport`: a brief shortage no longer retires a worker slot for good.** A
  replacement that cannot be started for want of a process, descriptor or memory now
  costs one attempt of `respawn_max`, is logged, and is tried again after the backoff.
- **`gptps_ratelimit`: a cancelled item's token is no longer lost when the bucket was
  nearly full.** What the refill has not already returned goes back; with a slow rate
  that was almost a whole interval. `refunded` counts such partial refunds.
- **`gptps_ledger`: `attempt` follows a requeued item.** It stuck at the highest attempt
  of an earlier cycle; a late event still never moves a row backwards.
- **A dead letter no longer carries an earlier attempt's CPU time.** A pending attempt
  that failed by `gptps_complete` or by its deadline kept the previous one's measurements.
- **`gptps_retry`: a data race is gone.** The count of waiting delays was read without
  the lock; it is now an atomic load, as cheap as before.
- **`gptps_adapt`: a percentage near 2^32 no longer overflows.** A `headroom_pct` or
  `grow_pct` that large could wrap to a smaller suggestion, or divide by zero.

## [1.16.0] - 2026-12-24

More control over each item, and seven new opt-in add-ons (core ABI 2.12). The core gains
start times, per-item tags, a control plane (pause a type's dispatch, cap it, sweep it, ask
why an item waits), snooze, external completion, preemption, progress reports and
`gptps_next_wake_ms` for tickless hosts. The new add-ons are `gptps_dedup`, `gptps_keyed`,
`gptps_ledger`, `gptps_ratelimit`, `gptps_ring`, `gptps_timer` and `gptps_watchdog`;
`gptps_orch`, `gptps_retry`, `gptps_stats` and `gptps_xport` grow too. Several quadratic
paths are now linear. Nothing new runs until the host calls it, links it or turns it on,
apart from the speed work, the fixes, the statistics' percentiles and the dashboard's
display changes. Every released name, value and field offset keeps its place.

1.15.1 was never published as a release of its own: its dashboard fixes, listed under its
heading below, reach a release for the first time here.

### Added

- **A start time on a submit: `GPTPS_SUBMIT_NOT_BEFORE` (ABI 2.12).** Set the flag and
  `not_before_in_ms` on the new `gptps_submit_ext` and pass `&x.base` to
  `gptps_submit_ex`. The item is `QUEUED` and cancellable at once but waits in the
  delayed queue, holding no slot, memory or resource budget, and is admitted no earlier
  than that many ms after the submit - in MANUAL (`gptps_step`) and THREADED mode alike.
  With `limits.max_intake_depth` set, a start-later submit counts parked work against the
  bound. At shutdown it ends like queued work (`DEAD_LETTERED` / `GPTPS_E_SHUTDOWN`), and
  `gptps_shutdown_ex` hands it back with what is left of the wait in the new
  `gptps_dead_letter.not_before_in_ms`, so it can be re-submitted to start when it was
  meant to. `gptps_submit_ext` exists because `gptps_submit_options` cannot grow any
  more: `gptps_dead_letter` embeds it by value with fields after it. Options added from
  now on go in `gptps_submit_ext`, which starts with a `gptps_submit_options`, so
  `gptps_submit_ex`'s signature and the host table are unchanged.
- **`gptps_durable_queue` journals the start time** on the wall clock, as it does a due
  time: a record recovered before its start waits for what is left of it, and one whose
  start passed while the host was down starts at once. The options record grows from
  40 to 48 bytes; older builds read the first 40, ignore the flag and recover the work to
  start at once.
- **A per-item tag: `GPTPS_SUBMIT_TAG` (ABI 2.12).** Set the flag and `tag` on a
  `gptps_submit_ext` to attach an opaque 64-bit value to an item - a request or trace
  id, a pointer into the host's own table. The engine never reads it; it echoes it in
  `gptps_event.tag`, `gptps_sched_input.tag`, `gptps_constraint_input.tag` and
  `gptps_dead_letter.tag` (all appended), and a running body reads it with the new
  `gptps_ctx_tag(ctx)`, next to `gptps_ctx_handle(ctx)` (its own handle). It survives
  retries, `REQUEUE`, shutdown_ex hand-back and dead-letter re-drive, and an
  out-of-process child (`process_mode`) sees both. Plug-ins reach the two accessors
  through new host-table slots `ctx_handle` and `ctx_tag`; a table too short for them
  is an older host. A struct too short to hold `tag` has the flag ignored. A tag of 0
  given with the flag still counts as given (the dead letter keeps the flag).
- **`gptps_event.deadline_ms`** (appended): the item's due time on the engine clock, 0
  for none, so an event sink can measure lateness without keeping its own map.
- **The add-ons carry the tag.** `gptps_durable_queue` journals it (the options record
  grows from 48 to 56 bytes; shorter records recover untagged, and older builds read the
  first bytes and drop it); `gptps_balance` forwards it to the chosen engine and puts it
  on the router's own events; a `gptps_orch` held gate releases with it; `gptps_xport`
  carries it (and a start time) across the link; the TUI's dead-letter re-run keeps it.
- **`tests/test_tag.c`** (events, ctx, seams, retries, REQUEUE, dead letter and
  re-drive, cancel, shutdown_ex, a service across restarts; MANUAL and THREADED),
  **`tests/test_tag_proc.c`** (POSIX: the out-of-process child and a plug-in) and the
  `conformance_tag` run of the conformance harness on a plug-in that uses the new slots.
- **`tests/test_not_before.c`** (start time: order, cancel, depth bound, shutdown
  hand-back and re-drive, MANUAL and THREADED) and **`tests/test_delayed_perf.c`**, a
  complexity gate: a dispatcher pass over 8x the parked work costs the same, and parking
  stays O(log d).

- **Control plane (ABI 2.12): hold a type, cap it, sweep it, and ask why an item
  waits.**
  - `gptps_set_task_dispatch_paused(e, name, paused)` pauses a type's DISPATCH, the half
    of a pause `gptps_set_task_enabled` does not give: submits are still taken, and none
    of the type's queued work is admitted until it is resumed. Held work leaves the
    admission queue for a list of the type's own, so it blocks no other type - it is not
    walked, skipped, charged by the starvation guard or reserved for - and costs admission
    nothing however deep it is; a resume puts each item back where it was (O(log n) each)
    and wakes the dispatcher, so it starts at once. Work of the type waiting for a time
    is held when it falls due. Held work counts as queued (`gptps_task_info.queued`, the
    new `gptps_engine_totals.paused`) and against `limits.max_intake_depth`; cancel,
    `GPTPS_REMOVE_CANCEL` and shutdown end it as queued work (shutdown at once, handed
    back by `gptps_shutdown_ex`); a THREADED `GPTPS_REMOVE_DRAIN` resumes the type first.
    `gptps_task_info.dispatch_paused` (appended) reports it, and the TUI's task list
    shows such a type as `held`.
  - A per-type intake cap: `gptps_task_def.max_queued` (appended), live and in the config
    file as `tasks.<name>.max_queued`. Past it a submit of that type returns
    `GPTPS_E_FULL`, as the engine-wide `limits.max_intake_depth` does, so one lane that
    cannot drain stops taking work before it takes the whole bound from every other.
    It counts everything of the type that waits: queued, backing off, held.
    `gptps_task_info.max_queued` (appended) reports it.
  - `gptps_cancel_task_items(e, name, flags, &count)` cancels every waiting item of a type
    - queued, held, or waiting for a time - each with its one `FAILED` /
    `GPTPS_E_CANCELLED`, and with `GPTPS_CANCEL_RUNNING` asks its admitted and running
    items to stop too, as `gptps_cancel` would. One walk of the queues, and the host
    needs no handles.
  - `gptps_item_state(e, handle, &phase, &reason)`: `GPTPS_ITEM_QUEUED` / `DELAYED` /
    `RUNNING` / `GONE`, and while it waits why (`gptps_wait_reason`): slots, memory, a
    named resource, a reservation for a starving item, a dispatch pause, a constraint's
    DEFER, a start time, a backoff. O(1) through the handle index; a queued item's reason
    is read off the live budgets and one handle the admission pass keeps, so the hot path
    pays one store per pass and a byte stamped where an item is parked.
  - Plug-ins reach the three through new host-table slots `set_task_dispatch_paused`,
    `cancel_task_items` and `item_state`, after `ctx_tag`; `gptps_conformance`'s 2.12 rung
    covers them.
- **`tests/test_control_plane.c`** (the pause, its order and its effect on the guard; every
  wait reason; the cap; the sweep; shutdown and removal of held work; MANUAL and THREADED,
  with a per-handle terminal ledger) and **`tests/test_pause_perf.c`**, a complexity gate:
  admission beside 8x the held work costs the same, and a resume stays O(k log n).
  `tests/test_counts.c` now pauses and resumes dispatch and sweeps types in its random runs.

- **Snooze, external completion and preemption (ABI 2.12).** Three ways for an attempt to
  end without being spent or ended by its own return. None adds an exception to "every
  handle reaches exactly one terminal event".
  - `gptps_snooze(ctx, ms)`: a body returns it to run again on the same handle after
    `ms`, with no attempt spent and no FAILED or RETRIED. The run ends with the new
    non-terminal `GPTPS_EV_SNOOZED` (status `GPTPS_SNOOZE`, a status appended after
    `GPTPS_E_BUSY`). The item waits in `delayed` (`GPTPS_ITEM_DELAYED`, the new
    `GPTPS_WAIT_SNOOZED`) holding no slot, memory or resource budget, and each run gets
    a fresh attempt deadline. `gptps_ctx_snoozes(ctx)` counts the snoozes since submit.
    The engine does not bound them: a body that polls bounds itself with that count, as
    it would bound a retry loop. A cancel, a removal or a shutdown ends a snoozed item as
    they end other waiting work. In-process bodies only; services may snooze.
  - `gptps_complete_later(ctx, &token)` and `gptps_complete(e, token, status, result,
    len)`: a body takes a token, hands it to something asynchronous and returns the new
    `GPTPS_PENDING`. Its worker thread and concurrency slot are free at once. Its memory
    and named-resource reservations stay held until any thread completes the token,
    because the work is still in flight. The item is `GPTPS_ITEM_PENDING`, counted
    running, and the appended `gptps_engine_totals.pending` counts these items. The
    completion emits FINISHED or FAILED on the completing thread and the policy follows.
    The attempt's deadline still applies, and so do a cancel (synchronous), a removal,
    `gptps_cancel_task_items(RUNNING)` and the shutdown grace. A late or repeated
    completion gets `GPTPS_E_NOTFOUND`: a token is the handle plus a generation the item
    advances each time one is taken, so a token from an earlier attempt can never end a
    later one. A completion may come before the body has returned. In-process, non-service
    bodies only. In a THREADED engine whose shutdown grace is set to wait forever, a lost
    token holds `gptps_shutdown`, as a body that never returns does.
  - `gptps_cancel_ex(e, h, GPTPS_CANCEL_REQUEUE)`: preemption. It stops the item's
    current attempt and queues the same handle again, with no terminal event and no
    attempt spent. A PROGRAM or OOP child is stopped as a cancel stops it. An in-process
    body is asked to stop cooperatively, and if it returns `GPTPS_OK` anyway, that
    result stands. A pending attempt is set aside at once. The run ends with
    `GPTPS_EV_SNOOZED` carrying the new `GPTPS_EV_FLAG_PREEMPTED`. An admitted item that
    has not started is given back silently, and a waiting one is left as it is. A
    `gptps_cancel` that follows a preempt wins. With flags 0 the call is `gptps_cancel`.
  - Plug-ins reach the five through new host-table slots `snooze`, `ctx_snoozes`,
    `complete_later`, `complete` and `cancel_ex`, after `item_state`.
  - The bundled observers follow: `gptps_stats` and `gptps_tui` treat a SNOOZED as the
    end of a run, not of the handle. The dashboard's log names the event, and
    `gptps_durable_queue` stops counting a set-aside run as in flight.
- **`tests/test_snooze.c`, `tests/test_complete.c`, `tests/test_preempt.c`** (MANUAL,
  deterministic, and THREADED races between completion, cancel, the deadline and
  shutdown, with a per-handle terminal ledger) and **`tests/test_preempt_proc.c`**
  (POSIX: preempting PROGRAM and OOP children; snooze and completion refused in a child).
  `tests/test_stats_order.c` runs two snooze lifecycles through every delivery order.

- **`tests/test_tui_term.c` (POSIX):** the live dashboard on a real pty. It covers the
  alternate screen entered and left, the terminal given back on `q`, Ctrl-C, SIGTERM, a
  host's own SIGINT handler and Ctrl-Z under job control, the repaint at `fg`, and RECENT
  growing on a tall terminal.

- **`gptps_next_wake_ms(e, &ms)` (ABI 2.12): when a MANUAL host's next step has work.**
  A tickless host - an RTOS that sleeps on a programmed timer, an event loop - no longer
  has to poll `gptps_step`: after a step it asks how long it may sleep. `0` is step now
  (something was submitted, completed, cancelled, resumed or re-budgeted, or admitted
  work waits to run); `n` is the earliest start time, retry backoff, DEFER, snooze,
  service restart or pending attempt's deadline; `GPTPS_WAKE_NONE` is nothing scheduled.
  It is the value the dispatcher already sleeps on, kept by the pass, plus a mark set by
  everything that would wake the dispatcher - so intake held back by a budget a pending
  attempt holds is not reported as due. Not in the host table (stepping is the host's).
  `freestanding/demo_freestanding.c` now runs a tickless loop with no OS, and
  **`tests/test_next_wake.c`** covers idle, start times, snoozes, pending deadlines and
  budget-blocked intake.

- **Thread hooks: `gptps_config.worker_start` / `worker_stop` / `worker_user` (ABI 2.12,
  appended).** In THREADED mode each engine thread calls `worker_start(index, user)` as
  it starts, before it runs anything, and `worker_stop(index, user)` as its last act at
  shutdown - so a host can set scheduling priority, CPU affinity, a thread name or
  thread-local state for the threads that run its bodies without writing a HAL. Workers
  are indexed `0 .. n-1`; the dispatcher is `GPTPS_WORKER_DISPATCHER`. MANUAL mode starts
  no threads and calls neither. A struct too short for them has none.
  **`tests/test_worker_hooks.c`** checks one start and one stop per thread, on that
  thread, before `gptps_shutdown` returns, and every body on a started worker.

- **Progress reports: `gptps_progress(ctx, done, total)` and `GPTPS_EV_PROGRESS` (ABI
  2.12).** A running in-process body says how far it has got; the event carries
  `progress.done` and (unless 0, unknown) `progress.total` in `measures`, with the method
  `task.reported`, plus the item's handle, tag and attempt, and goes out on the body's
  thread between its run's `STARTED` and end. Rate-limited at the source to one per
  attempt per 100 ms (`GPTPS_PROGRESS_MIN_MS`, a build-time define): a call inside the
  window emits nothing and returns `GPTPS_E_BUSY`, so it is safe from an inner loop and
  costs no lock. Not terminal, moves no state. In an `EXEC_OOP` child it returns
  `GPTPS_E_INVAL`: the child's only channel back is its result, written once at exit, and
  a framed side channel was not worth reshaping that stream for; PROGRAM jobs have no
  ctx. Plug-ins reach it through the new last host-table slot `progress`.
  **`tests/test_progress.c`** covers order, rate limit, a flood, per-attempt limits,
  no observers and THREADED delivery.
- **In-process CPU time: `measure.inproc_cpu` (ABI 2.12).** Off by default. On, an
  in-process attempt's `FINISHED` / `FAILED` carry `cpu.user_ms` and `cpu.sys_ms`: the
  CPU time of the thread that ran the body, read just before and just after `run()`, so
  the engine's own work is not charged to it - the same names and units process jobs
  report, with the methods `rusage.thread` (Linux, FreeBSD), `mach.thread` (macOS) and
  `win.thread_times` (Windows). A dead letter keeps them, as a process job's does
  (bounded mode, which allocates nothing after open, excepted). Measured or absent: a
  platform that cannot split a thread's time into user and system time reports none.
  HAL ports add one OPTIONAL function, `gptps_hal_thread_cpu` (`return NULL;` is a
  complete implementation, as `freestanding/hal_stub.c` has it); the HAL conformance
  test checks it, or skips it for `NULL`. **`tests/test_inproc_cpu.c`** covers the
  setting, off, on in MANUAL and THREADED mode, an idle body, a failure and its dead
  letter.
- **The add-ons ignore event kinds they keep nothing of.** `gptps_stats` drops any kind
  that is not part of an item's life (or SAMPLE) before its lock - an unknown kind for a
  handle it did not hold used to take a table entry as a live event - and the TUI does
  the same; `gptps_durable_queue` skips SAMPLE and PROGRESS without its lock.
  `tests/test_stats_unit.c` holds stats to it.
- **`gptps_task_lookup(e, name, &flags)` (ABI 2.12).** `gptps_task_exists` and
  `gptps_task_flags` in one call: `GPTPS_OK` exactly when the type takes submits
  (registered, enabled, not draining), with its `GPTPS_TASK_*` flags; otherwise
  `GPTPS_E_NOTFOUND`, as `gptps_submit` would answer. One registry lookup under one
  engine lock, where checking both took the lock twice. Appended to the host table as
  `task_lookup`, with a poison stub in `tools/gptps_conformance`.

- **`gptps_keyed`, a new add-on: per-key concurrency limits and per-key ordered
  strands.** Keyed by the item's tag (ABI 2.12), its task type, both, or a key function
  that may also set the item's limit; an item whose key has `keyed.limit` attempts in
  flight waits (constraint DEFER, re-asked every `keyed.recheck_ms`). The count is held
  per handle and given back when the attempt ends, so retries, snoozes, preempts,
  cancels and another constraint's DEFER neither leak nor double-count it.
  `gptps_keyed_submit` runs one key's items one at a time, strictly in submit order, each
  only after the one before reached its terminal event. Tables are sized at install and
  never grow; a full one makes work wait, never run over its limit. Settings
  `keyed.limit`, `keyed.key`, `keyed.recheck_ms` (docs/CONFIG.md). Tested by `test_keyed`.
- **Recurring work: the `gptps_timer` add-on.** Interval schedules (release k at
  `t0 + k*P` on the engine's monotonic clock, so they never drift) and 5-field cron
  schedules (a documented subset; UTC plus a fixed offset - daylight-saving local time is
  deliberately not offered) that submit a named task with a payload. Each occurrence is
  submitted up to `lead_ms` ahead with `GPTPS_SUBMIT_NOT_BEFORE`, so the engine admits it
  at its release and it never starts early, and is tagged (`GPTPS_SUBMIT_TAG`) with its
  schedule and occurrence number. Missed releases never cause a catch-up storm
  (`MISFIRE_COALESCE` runs one, `MISFIRE_SKIP` none); an overlap policy (`ALLOW`, `SKIP`,
  `QUEUE_ONE`) decides what a release does while the previous occurrence is still
  outstanding. Driven by one thread of its own (`gptps_timer_start`) or by the host
  (`gptps_timer_tick` before `gptps_step`, with `gptps_timer_next_ms` for tickless loops).
  Schedules are added and removed at runtime; memory is fixed at create
  (`max_schedules`, `max_payload`), and schedules sit in a heap, so an idle tick is O(1)
  and a due one O(log S). The cron parser is bounded and fuzzed (`tests/fuzz/fuzz_cron.c`).
  Tests: `timer`, `timer_perf`, `timer_threaded`, `fuzz_corpus_cron`.
- **New add-on `gptps_ratelimit`: token-bucket rate limits at admission.** "At most N
  starts per period, bursts of up to B", per task type (the default), per item tag
  (`GPTPS_SUBMIT_TAG`), for the whole engine, or per a key a host function computes. An
  item with no token is answered `GPTPS_DEFER` until exactly when the next one is due,
  so it waits holding no slot or budget, and nothing polls. The bucket is GCRA in integer
  units of 1/count ms, so a rule never drifts. The limit is on starts: an item another
  constraint holds back gives its token up and takes a new one when it is asked again,
  and one cancelled before it runs gives it back; `gptps_ratelimit.h` states the two
  edge cases in which the limit can still be passed briefly. Rules are settings and change live:
  `ratelimit.rate` / `ratelimit.burst` for the default, `tasks.<name>.ratelimit.rate` /
  `.burst` per type, written `10/s`, `5/250ms`, `1/h`. Bounded: every table is allocated
  at install; past `max_keys` a new key waits for the soonest bucket to fill (fail
  closed) or, with `GPTPS_RATELIMIT_FAIL_OPEN`, runs unlimited. `GPTPS_RATELIMIT_BOOK`
  makes d waiters on one key cost O(1) per token instead of O(d), serving them
  first-deferred first-served. MANUAL and THREADED; no core change. Tested by
  **`tests/test_ratelimit.c`** and **`tests/test_ratelimit_unit.c`**; docs/CONFIG.md
  lists its keys, and the Readme's and docs/ARCHITECTURE.md's "rate limit" mentions of
  the constraint seam point to it.
- **`gptps_retry`: rules by status for any exec kind, by attempt, with exponential
  backoff and jitter.** `gptps_retry_on_status(r, task, status, wait_ms)` acts on the
  `FAILED` event's status, so an in-process or OOP body marks a failure final by
  returning a status with a `GPTPS_RETRY_NEVER` rule (dead-lettered with
  `GPTPS_E_DENIED`, retries unspent). `gptps_retry_set(r, &rule)` takes a
  `gptps_retry_rule` (`struct_size` first): match any failure, a status, an exit code or a
  start error; apply from an attempt on (`from_attempt`, so "two quick retries, then
  never" is two rules); grow the wait as `wait_ms * (multiplier_pct/100)^(attempt -
  from)` up to `max_wait_ms`; spread it with `GPTPS_RETRY_JITTER_FULL` or `_EQUAL` from a
  seedable splitmix64 (`gptps_retry_seed`), so the same seed and failures give the same
  waits. The wait is returned to the engine as a constraint `DEFER`, on top of the
  policy's `retry_backoff_seconds` - set that to 0 for the rule's wait to be the whole
  wait. A task's own rule still wins over an all-tasks one; then exit code / start error
  over status over any; then the highest `from_attempt`. `gptps_retry_on_exit` and
  `gptps_retry_on_start_error` are unchanged (they are rules of this form).
  `tests/test_retry_backoff.c`.
- **New add-on `gptps_dedup`: one item per key.** `gptps_dedup_submit(dd, key, ...)`
  submits only if no item with that key is in flight; otherwise it submits nothing and
  returns the existing item's handle (`GPTPS_DEDUP_INFLIGHT`) - where a constraint
  hook's `DENY` would have dead-lettered the duplicate. Keys are strings or the ABI 2.12
  tag (`gptps_dedup_submit_tag`, which also tags the item). A key is freed by its item's
  terminal event, not by a failed attempt, backoff, requeue, snooze or preempt; an
  optional recent window (`recent_ttl_ms`) keeps FINISHED keys for a time
  (`GPTPS_DEDUP_RECENT`), all endings with `GPTPS_DEDUP_REMEMBER_FAILED`. An item that
  ends before its submit returns is claimed from a small ring, or found gone through
  `gptps_item_state`, so no key is stranded and no lock is held across
  `gptps_submit`. Memory is fixed at install (`max_keys`, default 1024): a full table
  evicts the oldest recent key, and refuses with `GPTPS_E_FULL` only when every entry
  is in flight. A `submit` hook and `gptps_dedup_adopt` let it sit in front of
  `gptps_durable_queue` and re-key recovered items. `tests/test_dedup.c`.
- **`gptps_orch` graphs: gate ids, trigger rules, data passing.** A held gate had no
  handle until released, so A -> B -> C could not be declared up front.
  `gptps_orch_gate(o, &spec, &id)` gives a gate an id at once (`GPTPS_ORCH_ID_BIT`
  set, so it never collides with an engine handle), and an id is accepted as a
  dependency by `gptps_orch_gate` and `gptps_orch_after` alike, so a graph of any depth
  is declared before any of it runs. A dependency must name an id already issued, so a
  cycle cannot be declared; an id no longer remembered is refused with
  `GPTPS_E_NOTFOUND` instead of waiting forever. `spec.trigger` picks the rule -
  `ALL_DONE` (the old one), `ALL_SUCCESS`, `ANY_FAILED`, `ANY_DONE`, `ANY_SUCCESS`,
  `NONE_FAILED`, `ALL_FAILED` - each deciding as early as it can; a gate that can no
  longer fire is SKIPPED, which its dependents see, so a failure propagates down the
  graph. `spec.combine` builds the child payload from the parents' captured `FINISHED`
  results, with bounded copies (`capture_max` per parent, `combine_cap` out). Also new:
  `gptps_orch_latch` / `gptps_orch_open` (a host-opened gate, to declare a graph behind
  or wait on something outside the engine), `gptps_orch_cancel` (a waiting gate
  resolves FAILED/`GPTPS_E_CANCELLED`, a submitted one is cancelled in the engine),
  `gptps_orch_gate_state`, and RELEASED / RESOLVED notes through `spec.notify`, which
  carry the item's handle. Add-on only; no core change. `tests/test_orch_dag.c`.
- **Latency percentiles and the oldest wait in `gptps_stats` (with ABI 2.12).** Each row
  (and the engine's) keeps a log-linear histogram of its queue waits and one of its run
  times - 128 buckets of ms, exact below 8 ms, every power of two above split in 4, up
  to 2^33 ms - appended to `gptps_stats_counters` as `wait_hist` / `run_hist`, so every
  getter and `gptps_stats_snapshot` copies them and `gptps_stats_merge` adds them
  exactly across `gptps_pool` shards. The new `gptps_stats_percentile(&c, which, q,
  &ms)` reads any quantile (p50 / p90 / p99, q = 1 the max) off any counters struct:
  never under the true figure and less than 25% over it. `gptps_stats_hist_bucket`
  gives a bucket's bounds for exporters. Fixed memory - 2 KiB a row from a pool made at
  install (`gptps_stats_config.hist_tables`, default 32; a row past it is counted in
  `health.hist_tables_refused` and WARNed; `GPTPS_STATS_NO_HISTOGRAMS` keeps none) - and
  O(1) per sample. `oldest_pending_age_ms` (appended too) is how long each row's
  longest-waiting pending handle has waited, kept in O(1) by a list of pending handles
  threaded through the handle table. A caller whose `struct_size` is the 1.7 size gets
  exactly what it got before.
- **`gptps_statslog` writes them:** each counters object gains `oldest_pending_age_ms`
  and `wait_p50_ms` / `wait_p90_ms` / `wait_p99_ms` / `run_p50_ms` / `run_p90_ms` /
  `run_p99_ms` (when that histogram has a sample), and `stats` gains
  `hist_tables_refused` - appended keys, the line stays format `v: 1`.
- **`examples/stats_prometheus.c`:** a snapshot as Prometheus text - counters, gauges,
  the oldest wait, cumulative histogram buckets at each power of two, `_sum` / `_count`,
  quantiles - in host code with no sockets; a ctest.
- `tests/test_stats_hist.c`: the bucket layout and its error bound, percentiles against
  exact quantiles, merging, fixed memory with no allocation over a million samples, the
  pool, and the oldest wait against a brute-force scan through random lives, deletes and
  rehashes.
- **New add-on `gptps_ledger`: what became of each handle.** A bounded handle -> state
  table on the observer seam - task, tag (`GPTPS_SUBMIT_TAG`), state (queued, running,
  waiting, finished, cancelled, dead-lettered, dropped), attempt, runs, snoozes, last
  status, last progress report and queue / start / end times - with `gptps_ledger_get`,
  predicate search (`gptps_ledger_find`) and bulk cancel by predicate
  (`gptps_ledger_cancel_where`, through `gptps_cancel_ex`). It generalises
  `examples/item_ledger.c` without that example's host lock around submit: rows are made
  by whichever event arrives first and never moved backwards by a late one. `capacity`
  rows are allocated at install; ended rows are evicted first, oldest ended first, a
  live row only when none has ended (counted), and a late event of a dropped row makes
  no ghost row. Every event and lookup is O(1) expected. **`tests/test_ledger.c`.**
- **New add-on `gptps_watchdog`: heartbeats.** Bodies beat - every ABI 2.12
  `gptps_progress` report is a beat, and so is `gptps_watchdog_beat(wd, ctx)` (or
  `_beat_handle` from whatever completes a pending attempt) - and a run silent for its
  type's stale interval (`default_stale_ms`, `gptps_watchdog_set_task`) is cancelled, or
  requeued with `GPTPS_CANCEL_REQUEUE`, or spared, as the config or a per-run `on_stale`
  callback says. Ticked by the add-on's own thread (`period_ms`) or by the host
  (`gptps_watchdog_tick`, which also says when the next run could go stale). `capacity`
  runs watched, allocated at install; a tick is O(runs watched), a beat O(1).
  **`tests/test_watchdog.c`.**
- **`gptps_ring`: wait-free intake from interrupt handlers and real-time threads (new
  add-on).** `gptps_submit` takes the engine's mutex and may allocate, so an interrupt
  handler could not hand work to the engine at all. A producer now pushes a fixed-size
  record (task index, up to `GPTPS_RING_PAYLOAD` = 48 inline bytes, optional priority and
  tag) into a pre-sized ring with `gptps_ring_push` / `_push_ex` - one acquire load, one
  copy, one release store: no lock, no allocation, no engine call. A full lane drops the
  record and counts it (`GPTPS_E_FULL`, `gptps_ring_get_stats`) instead of waiting. The
  host drains with `gptps_ring_drain(r, e, max, &n)` into `gptps_submit_ex` before each
  `gptps_step` (MANUAL) or from one host thread (THREADED), or with `gptps_ring_consume`
  into a sink of its own; records the engine refuses for good are counted and handed to
  `on_reject`, transient refusals stay queued. It relies only on the HAL's 32-bit
  acquire/release pair, so producers get one single-producer lane each rather than a
  CAS-based MPSC ring, and it lives in host-owned memory (`gptps_ring_init`; or
  `gptps_ring_create`) - the freestanding demo builds it in with no heap. Tested by
  `test_ring`, `test_ring_stress` (two producers and a consumer, under TSan in CI) and
  `examples/ring_isr.c`.
- **`gptps_xport` can respawn a crashed worker (opt-in).** `gptps_xport_config` gains
  `respawn_max`, `respawn_backoff_ms` and `respawn_backoff_max_ms` (appended; a struct
  ending at `child_init_ex` still opens, with respawn off). With `respawn_max` > 0 a slot
  whose link breaks is refilled after a backoff that doubles per attempt (100 ms to 10 s
  by default, reset once a worker has stayed up a whole maximum), up to that many times.
  The fork comes from a spawner process that open forks first, before any thread exists,
  so a replacement is born exactly as the first workers were; one whose setup fails is
  discarded and counts as an attempt. Requests outstanding on the dead worker still fail
  with `GPTPS_E_IO` and are never resent - they may have run. `gptps_xport_close` cuts a
  backoff short and kills a replacement stuck in its setup, and reports how replacements
  exited, like the first workers. New `gptps_xport_respawns()` counts replacements;
  `gptps_xport_live()` now rises again as they come up. `tests/test_xport_respawn.c`.

- **docs/COMPLEXITY.md, "Theoretical costs".** Each subsystem's operations (core queue,
  admission, delayed work, handles, registry, events, results and shutdown; memory and
  bounded mode; settings and TOML; exec and HAL; every add-on; the dashboard) in a table
  of goal, cost now, the best cost possible for that goal under the library's
  guarantees, and a status: optimal, constant-factor, fixed in this release, or a gap
  accepted with its reason. Then the cases that are optimal for a non-obvious reason
  (one engine lock forced by strict priority plus shared budgets, the treap inside the
  item, one payload copy, per-thread result space, the tombstone-free handle table,
  STABLE keys for EDF and aging, group commit, and others) and the gaps accepted.
- **docs/CAPABILITIES.md, "What a general-purpose task processor does, and where GPTPS
  stands".** The capabilities of job queues, workflow engines, cluster schedulers,
  in-process executors and RTOS work queues, grouped, each marked core, add-on, recipe
  or non-goal with how; the recipes, updated for the ABI 2.12 APIs and add-ons; the
  deliberate non-goals; and what an audit raised that was not built, with the reason.
  The Readme links both from its Contents and Reference lists, and its Status section
  now names the ABI 2.12 core APIs and the new add-ons.

### Changed

- **perf(settings): the settings registry and the config file stop being quadratic.**
  Each was a walk of everything already there. A setting's key is now found through a
  hash index, so a get, a set and the duplicate check of every registration are O(L)
  expected for a key of L bytes, not O(s L) for s settings: registering 1,600 task types
  took 8 s, nearly all of it in that check (made again for each cost setting a resource
  definition publishes per task). Unregistering a type walks its own chain of settings,
  O(k), not all s; `gptps_settings_get_info(index)` is O(1), not a walk to the index, so
  listing every setting is O(s), not O(s^2). A save is O(B + s L) for a file of B bytes:
  placing additions, finding a key's table and its siblings, and grouping the tables a new
  file adds were scans of the other additions and lines, O(s^2) even with no file there.
  The config parser indexes the keys it reads by their dotted form, so a file parses in
  O(B) expected where E keys cost O(E^2) (16k keys took 0.7 s; a generated file of a
  million, hours). A task registration's sweep of the file's values tests each entry's
  prefix in place before formatting it under the engine lock, and applying a file value
  looks its setting up once, not twice. Each setting is one allocation, its key,
  description and default stored after it at their own lengths, where it was four with a
  256-byte default buffer. The indexes grow only where a setting is added, so settings
  reads and writes still allocate nothing (bounded mode); an index that cannot grow is
  dropped for a walk of the list until it can, so no setting is ever refused for it.
  Order, messages and the ABI are unchanged. `tests/test_settings_perf.c` gates each
  shape, and `tests/test_settings_index.c` checks the indexes against the list under
  random adds and removals, also with their memory refused.
- **perf(engine): the delayed queue is kept in due order.** Retries in backoff, REQUEUE
  cycles, service restarts, constraint DEFERs and start-later submits wait in `delayed`,
  which every dispatcher pass used to walk in full to find what was due - and a pass runs
  on every submit, start, completion and cancel. With d items parked that was O(d) per
  pass, so a parked backlog made the engine's total cost quadratic. It now shares the
  intake queue's treap, threaded through the same item fields (an item is never in both,
  so it costs no memory and allocates nothing, and bounded mode is unaffected), keyed by
  (due time, order parked): the next wake is O(1), a pass with nothing due costs O(1),
  parking and cancelling are O(log d). Equal due times keep FIFO order. One visible
  difference: items that fall due in the same pass are now promoted earliest due first
  rather than in the order they were parked, which shows only between items of equal
  priority or score.
- **perf(engine): admission remembers that nothing fits.** When memory or a named
  resource, not slots, was what bound, every dispatcher pass - one per submit, start,
  completion and cancel - walked all of intake to find that nothing fit: O(n) a pass
  for nothing, so 80k queued items cost 4.2 s of dispatcher time, quadratic. A pass
  that walks intake to the end without a fit now records it, with a lower bound of the
  queued items' memory, and later passes skip the walk until something can change the
  answer: a release, an arrival that fits (or can never fit), or a change of the rules -
  `limits.max_memory_bytes`, a resource's budget or a type's cost, a new resource, a
  dispatch pause or resume, a removal, a new scheduler, shutdown. A queue saturated by
  memory now costs O(1) a pass and drains at O(1) an item when memory alone binds. The
  admission walk also no longer restarts from the head after each decision: a pass that
  DEFERs, DENYs or admits k items behind s that do not fit costs O(s + k) to find them,
  not O(k*s). Admission order is unchanged (`tests/test_admission_order.c`); the new
  `tests/test_saturation_perf.c` gates both shapes, and `tests/test_admission_memo.c`
  drives every change on the list into a blocked engine and re-proves the memo by the
  walk after every step.
- **perf(engine): a submit does not wake a saturated dispatcher.** Every submit
  signalled the dispatcher, which with every slot taken - or nothing fitting - woke, ran
  a pass and admitted nothing, once per submit. Such a submit now leaves it asleep:
  whatever ends the saturation (a completion, a slot let go, a release, a setting) wakes
  it itself. MANUAL mode and `gptps_next_wake_ms` are unchanged.
- **perf(engine): a removal waiting for its type to drain no longer walks the queues.**
  `gptps_unregister_task` in DRAIN (or a THREADED CANCEL waiting for in-flight work)
  re-counted the type's live items by walking intake, delayed, ready, done and running
  under the engine lock, after every dispatcher pass of any type, for as long as the
  drain lasted. It now reads the per-type counts (ABI 2.9), O(1).
- **docs:** the Readme's cost of a deep queue is given shape by shape (admitting the
  head O(1), saturated O(1), skip-to-fit O(s), a non-stable scheduler O(n log n) a pass,
  submit and cancel O(log n)) instead of "O(1) in queue depth, never throughput", which
  was false where memory binds; `gptps_durable_queue.h` no longer says the observer's
  lookup walks every record since the last compaction (it goes through an index of the
  open records) and says what compaction does bound: replay, and the queue's memory.
- **A THREADED shutdown no longer waits out its grace for parked work that cannot run in
  it.** An item in `delayed` due at or after the grace's end is ended at once
  (`DEAD_LETTERED` / `DROPPED`, `GPTPS_E_SHUTDOWN`, `GPTPS_EV_FLAG_SHUTDOWN`), the way the
  grace's end would have ended it, instead of holding `gptps_shutdown` for the full
  `limits.shutdown_grace_ms`. One due within the grace still gets its chance to run.

- **`gptps_xport` sends a `gptps_submit_ext`.** The wire options grew to carry a start
  time and a tag; a caller passing a plain `gptps_submit_options` has those flags
  cleared. Both ends of a link must run this build.
- **An item is 16 bytes larger** (336 bytes on LP64: the tag, and the state snooze,
  external completion and preemption keep), so bounded-mode sizes grew a little;
  `docs/BOUNDED.md` has the new figures (its previous ones were already stale).
- **`tools/gptps_conformance` tests every ABI rung up to 2.12.** Its ladder now has
  rungs at 2.1, 2.8, 2.10 and 2.12.
- **`GPTPS_PENDING_CAP` can be set at build time** (`-DGPTPS_PENDING_CAP=n`, n >= 1; the
  default stays 256). It sizes the event buffer `gptps_step` and the dispatcher keep on
  their stack, about 54 KiB by default (216 bytes an entry on a 64-bit target), which
  on a small target is the host's own stack. A lower cap changes no outcome and no
  order - a full buffer makes the pass run again -
  but also lowers how many completions one pass accounts and how many items one shutdown
  pass ends (docs/HAL.md, Porting). `freestanding/build.sh` now builds with a cap of 8,
  and `reconcile_cap1` / `step_cap1` (POSIX) run those tests against a core built with a
  cap of 1.

- **CI runs once per commit on a pull request.** `push` now triggers only on `main` and on
  tags, so a branch runs as its pull request instead of twice (push + pull_request). A branch
  with no PR runs from the Actions tab (`workflow_dispatch`). A newer push to a PR cancels
  the run it makes obsolete; `main`, tags (and so the release gate), the weekly run and
  manual runs are never cancelled.
- **`gptps_retry` finds a pending decision in O(1) expected.** The decisions waiting for
  their item's retry were a list scanned from the newest (up to 4096 entries) on every
  `FAILED`, every admission of every item while any was pending, and every terminal
  event. They are now a hash table by handle (open addressing, at most half full,
  backward-shift deletion, so no tombstones) with the age order threaded beside it for
  "forget the oldest". Same bound, same eviction order, same counters.
  `tests/test_retry_perf.c` gates the shape: lookups and replacements with 4096 pending
  cost what they cost with 256 (a list shows ~16x).

- **`gptps_orch`: a terminal event costs O(1 + k), not O(every gate held).** The
  observer walked every gate and every dependency of each on every terminal event in
  the engine, including the ones no gate named: O(G x d) on the emit path. A reverse
  index (awaited handle or gate id -> its waiting gates) makes it one expected-O(1)
  lookup plus the k gates touched; gates whose submit was refused transiently are
  retried from an explicit READY list, in creation order, as before. Gates are freed
  one by one instead of compacting an array, and `gptps_orch_pending()` /
  `gptps_orch_stalled()` are O(1) counters. The remembered-handle set now also keeps
  how each handle ended (a trigger rule needs it), and stays bounded as before
  (`done_cap`, `gptps_orch_prune`): the smaller "high-water mark plus in-flight handles"
  form would forget exactly that. `tests/test_orch_perf.c` (n gates, 2n events: the
  old walk measured ~8.9x per doubling, now ~2.4x).
- **`gptps_stats` rows and slots grew** for the histograms' pool pointer and the pending
  list: a task row is about 336 bytes (was 312), a handle-table slot 64 (was 56); the
  default object is about 0.35 MiB (was 0.25), the 33 histogram tables included.
  `gptps_stats_counters` and so `gptps_stats_row` are larger (2208 / 2352 bytes on
  64-bit): `gptps_stats_snapshot` still accepts the 1.12 `row_size`, and fills it only
  that far.
- **`gptps_tui`'s percentile histogram uses the shared bucket code**
  (`addons/addon_hist.h`, the same layout with no sub-buckets): identical buckets and
  sizes (`tests/test_tui_budget.c` unchanged). `tools/amalgamate.sh` inlines any
  `addons/addon_*.h` an add-on includes, so each shipped add-on is still one `.c` and
  one `.h`.
- **perf(addons): a full `gptps_sched_fair` tenant table costs O(1) per item, and
  `max_tenants` is the cap exactly.** The table had exactly `max_tenants` rounded up to a
  power of two slots and filled them all, so once full, each item of a tenant past the cap
  scanned the whole table, inside the scheduler hook with the engine lock held:
  Theta(T) per item, T up to 2^20. It now has at least twice `max_tenants` slots and is
  never more than half full, so a lookup or a miss is an expected O(1) probes
  (`tests/test_sched_tenant_perf.c`: 1024x the tenants, about 2x the time, from cache
  misses). The cap is counted, so it is `max_tenants` exactly: 100 used to take 128
  tenants before overflowing. A power of two, such as the default 64, behaves as before.
  The table costs about 48 bytes per tenant (was 24).
- **perf(addons): `gptps_balance` frees a cancelled item at once and gives memory back.**
  A cancel in the router marked the item and left it in the heap, payload and all, until
  a dispatch popped it; dispatch stops while every shard is full, and as soon as no live
  item is queued, so cancelled work could hold its payload copies until the next live
  submit found room, or until close. The heap is now indexed and a cancel removes the
  item in O(log n) and frees it. The heap and both hash tables shrink by half below a
  quarter (an eighth for the tables) full, so memory follows the backlog, not its peak.
  A submit checks its type on shard 0 with one `gptps_task_lookup`, one engine lock
  where `gptps_task_exists` plus `gptps_task_flags` took two.
  `tests/test_balance_unit.c` checks the heap after every removal.
- **perf(addons): `gptps_await` wakes only the thread an event answers.** Every terminal
  event walked one list of all blocked waiters and broadcast one shared condvar, so W
  threads each awaiting its own item woke each other about W^2/2 times. Each waiter now
  has its own condvar, on its stack, found through a bucket of its handle, and only it is
  signalled; `gptps_await_quiesce` callers have their own too and are looked at only when
  the count reaches the lowest target. Still no allocation per wait.
  `tests/test_await_unit.c` counts the needless wake-ups: 0 for 32 waiters (was ~440).

- **`gptps_durable_queue` frees closed records at once.** A record that closes
  (finished, dropped, refused, retracted, drained) now frees its name and payload at
  once instead of keeping them until the next compaction, and the closed records'
  headers are squeezed out of the in-memory table, in place and in seq order, once they
  are more than half of it (amortized O(1) per record). Memory used to grow with every
  byte submitted since the last compaction; now names and payloads follow the open and
  quarantined records, at open too. The squeeze runs on the engine's threads and does
  not reallocate, so the table of headers (about 130 bytes each) keeps its peak
  capacity until the next compaction, which gives the rest back (to within 4x of
  what is open). The journal itself still grows until a compaction.
- **`gptps_durable_queue`'s event path allocates nothing and makes one write per
  marker.** A record is no longer built in a `malloc`'d copy: small ones (every 'S', 'F',
  'D' and 'Q' marker) are built on the stack, larger ones are written in parts with a
  running checksum - the bytes in the file are the same, and a large 'P' no longer costs
  a transient copy of its payload. And the queue tracks where the journal ends instead of
  an `fseek` + `ftell` before every write, so a marker is one `write` rather than two or
  three system calls. The journal format is unchanged; crash and torn-write handling are
  too (`test_durable_crash`, `test_durable_offset`). New test: `durable_mem`.

- **perf(addons): `gptps_xport` matches a reply in O(1) when it comes in order, and wakes
  only its own waiter.** Pending requests are appended at the tail and matched from the
  oldest, so handler mode (always in order) and engine mode in the usual case find the
  record at the head instead of walking every request in flight. A blocking submit waits
  on a condvar of its own: a reply used to broadcast to every blocked submitter on the
  link, each of which woke, re-checked and slept again.

- **Dashboard (`gptps_tui`): two quadratic paths made linear.** Re-submit all (`r`) in the
  dead-letter view now compacts the held array in one pass; it removed each accepted item
  with a memmove of the tail, about 1.6 GB of moves at the 4096-item cap. A host source's
  TASKS rows now find their `gptps_tui_add_task` label and hotkey through a hash of the
  name instead of comparing it with every entry, which cost rows x entries strcmps per frame
  while holding the lock the event path takes. `gptps_tui_add_task`'s duplicate check uses
  the same index. The index is chained through the entry array itself and lives in padding,
  so it costs no memory on 64-bit targets and the footprint formula is unchanged. Order,
  counts and messages are unchanged. `tests/test_tui_perf.c` gates 6 and 7 assert the shape;
  `tests/test_tui_unit.c` checks 52 and 53 the behaviour.

### Fixed

- **A constraint's `retry_after_ms` is counted from the ask, not from the start of the
  pass.** A DEFERred item was parked until the pass's `now` plus the delay, but `now`
  was read before the admission walk and each hook is given a fresh `now_ms`; in a pass
  that deferred many items, or ran slowly (a sanitizer, a loaded host), the later ones
  came back up to the pass's length before the time their hook named. A hook that names
  the exact time its answer changes was then asked too early and had to DEFER again:
  `gptps_ratelimit` with `GPTPS_RATELIMIT_BOOK` answered 64 DEFERs for 40 waiters on a
  TSan run, where booking promises one each. The item now waits from the `now_ms` its
  hooks saw, which `gptps.h` states. `tests/test_constraint.c` makes the slow pass
  deterministic; `tests/test_ratelimit.c` checks that every DEFER under booking is a
  booking.
- **A stop that lands as a body returns `GPTPS_PENDING` is no longer lost** (ABI 2.12,
  not yet released). `execute()` read the cancel flag with the engine lock released and
  then took the lock to park the attempt in `pending`; a `gptps_cancel`,
  `gptps_cancel_task_items(GPTPS_CANCEL_RUNNING)` or `gptps_cancel_ex(GPTPS_CANCEL_REQUEUE)`
  made in between returned `GPTPS_OK`, but the item was parked anyway and waited for a
  completion that might never come; a THREADED `GPTPS_REMOVE_CANCEL` in the same window
  waited for it for ever. The flag is now read again under the lock before the park: a
  stop ends the attempt `FAILED` / `GPTPS_E_CANCELLED`, a preempt sets it aside.
  `tests/test_pend_stop.c` makes the window deterministic with a hook on the lock.
- **A THREADED shutdown with no grace ends parked starts and snoozes at once** (ABI
  2.12, not yet released). With `limits.shutdown_grace_ms = 0` nothing ended work parked
  in the delayed queue, so a `GPTPS_SUBMIT_NOT_BEFORE` a day out, or a body that snoozed
  for `UINT64_MAX`, held `gptps_shutdown` until it fell due - for ever, in the second
  case - while a MANUAL shutdown ended the same items at once. They now end at once
  (`DEAD_LETTERED` / `DROPPED`, `GPTPS_E_SHUTDOWN`) in both modes. A retry's backoff, which
  its policy bounds, is still waited out. `tests/test_not_before.c` case 9.
- **`attempts_run` counts a snoozed attempt once when it is preempted before it starts**
  (ABI 2.12, not yet released). Giving back an admitted item reset the continuation mark
  an earlier snooze had left, so its next run counted the same attempt again, and its
  dead letter said `attempts_run` 2 for one attempt. `tests/test_preempt.c` case 7.

- **`gptps_ratelimit` no longer gives back a token the refill already returned**
  (unreleased add-on). A token held for an item that ended without starting went back
  to its bucket even when the bucket had filled up since; the refill, capped at the
  burst, had already paid it back, so returning it let one start more than the limit
  (1/s, burst 1: two starts 500 ms apart). An admission the cap clips now marks the
  bucket as a booking does, and a token taken before the mark is forfeited and counted
  in `forfeited`. `tests/test_ratelimit_unit.c` case 3.
- **`gptps_keyed`: waiting strand items no longer use up `max_keys`** (unreleased
  add-on). A plain admission checked the whole key table against `max_keys`, though
  keys with a strand line are budgeted on top of it (by `max_strand`). With `max_keys`
  strand keys in line, every plain item on a new key was deferred as overflow, with
  nothing of its own in flight, until the strands drained. The cap now counts only the
  keys without a line. `tests/test_keyed.c` case 5.
- **The conformance harness filled every host-table slot.** Its full table left
  `task_flags`, `event_measure`, `settings_provisional` and `settings_hold` NULL, so a
  plug-in calling one of them under the harness would crash instead of being tested.
- **The live dashboard draws on the terminal's alternate screen.** `gptps_tui_run` enters
  it with the first frame and leaves it at quit, so the shell's screen and scrollback come
  back as they were. Before, the frames went to the main screen and into the scrollback.
  The mouse wheel scrolled the terminal instead of the dashboard. A window resize in
  VTE-based terminals such as GNOME Terminal rewrapped and shifted the frame. The last
  frame also stayed in the shell after quit.
- **A killed dashboard gives the terminal back.** While `gptps_tui_run` runs, SIGINT, SIGTERM,
  SIGHUP and SIGQUIT (on Windows: Ctrl-C, Ctrl-Break, closing the console) first restore the
  terminal: the main screen, the cursor and the input mode. The signal then goes where it
  went before: the host's own handler, or the default, which ends the process as it always
  did. A signal the host ignores stays ignored. The loop also stops, so a host whose handler
  does not exit gets `gptps_tui_run` back. Before, Ctrl-C left the shell with no echo and
  no cursor.
- **Ctrl-Z suspends the dashboard cleanly.** SIGTSTP (when the host left it at its default)
  gives the terminal back, then stops the process. `fg` takes the terminal again and
  repaints the whole frame. Before, the shell came back raw, without echo or a cursor, and
  drawn over the dashboard. Suspending stops every thread, so in-process tasks pause while
  their deadlines keep running.
- **RECENT fills a tall terminal.** The RECENT log was 8 lines however tall the window, and the
  rest of the screen stayed blank. A journal left at its default size now grows once it's full,
  to fill the rows the frame leaves blank (problems to half of that). It keeps its records,
  stays within `tui.budget_kb` and never shrinks. Only the live loop grows it:
  `gptps_tui_render` and `gptps_tui_snapshot` never resize. A size you set yourself (config,
  `gptps_tui_set_recent`, `tui.recent`, `tui.activity`) is kept as given.
- **The dashboard spans a wide terminal.** A frame is now fitted to up to 1000 columns
  (1.15.1: 200). On a wider terminal the title bar and the rule under it stopped short of
  the right edge. Memory is unchanged: the rule still caches its first 200 columns and
  draws the rest past them.
- **`examples/dashboard.c`: "flaky" now fails about half of its attempts.** It decided on
  the millisecond's parity. Its items start in the same millisecond and a retry follows at
  once, so every attempt in a run passed or every one failed. Each attempt now flips its
  own coin.
- **`gptps_retry` keeps no decision for a cancelled attempt.** A `FAILED` /
  `GPTPS_E_CANCELLED` ends the handle, so no retry and no later terminal event follows
  it; a matching rule stored a decision there that only eviction ever removed, filling
  the 4096-entry table during a cancel storm. It now forgets the handle instead.
- **`gptps_sched_fair` charges every item to its tenant, even out of memory.** When its
  item table could not grow, an item was scored without charging its tenant, on the
  promise that "a later pass tags it properly". The scheduler is installed
  `GPTPS_SCHED_STABLE`, so the core scores an item once and no later pass comes: every
  such item ran free, all on one start tag, and its tenant jumped the others. The tenant
  is now always charged, and the table takes items up to three quarters full before it
  stops remembering them (which only lets virtual time lag).
  `tests/test_sched_fair_unit.c` injects the allocation failure.
- **Three complexity gates no longer measure the CI runner's cache.**
  `tests/test_delayed_perf.c` (parking), `tests/test_orch_perf.c` and
  `tests/test_settings_perf.c` compared a run at n with one at 2n, and on CI read 3.1-3.5
  where the bar was 3.0, every time, while the code under them does exactly linear work
  (callgrind: the instructions run at 2n are 2.00x those at n, in every phase). Doubling
  n doubled the memory each run reaches as well: 64,000 parked items are some 29 MB and
  fit a runner's 32 MB last-level cache, 128,000 do not, and the same held for 256,000
  gates and for the settings index on Windows - so a doubling paid for main memory where
  the smaller run had not, a constant factor that read like a worse curve (simulated
  cache misses grew 2.3-4x a doubling). Each gate now runs the same n twice: in one
  queue, orchestrator or registry, and dealt round-robin over 16 of them. Both runs hold
  the same items in the same memory, so a cache costs them alike; linear code reads
  ~1.0, the walks each gate exists for read 7-16, and the bar stays at 3.0. The engine
  and add-ons are unchanged.
- **`gptps_unregister_task` no longer hangs in the callback of a pending attempt ending
  on a host thread.** The attempt that `gptps_complete`, `gptps_cancel` or
  `gptps_cancel_ex` ends stays in flight until its event callback returns, so in
  THREADED mode a removal of its type from inside that callback waited for itself: the
  call never returned, and a later `gptps_shutdown` could not finish. It now returns
  `GPTPS_E_BUSY` whenever it would have to wait, as it does on the engine's own threads,
  and leaves the type untouched. An idle type, or a `GPTPS_REMOVE_CANCEL` of work that
  is only queued, is still removed there; other callbacks on a host thread, and other
  threads, wait as before (`tests/test_unregister_reentry.c`).
- **A `GPTPS_REMOVE_CANCEL` wakes a tickless MANUAL host.** Removing a type whose
  pending attempt held memory or a named resource freed that budget, but
  `gptps_next_wake_ms` went on answering `GPTPS_WAKE_NONE`, so a host following the
  documented loop slept with runnable work queued. The removal now makes it 0, as a
  cancel or a completion does (`tests/test_next_wake.c`).
- **`gptps_ratelimit` keeps its limit when items are held back after getting a token.**
  A token taken at admission stayed good while another constraint deferred the item, or,
  with `GPTPS_RATELIMIT_BOOK`, while every slot was busy past the booked time. The
  bucket refilled meanwhile, and all of it was spent at once: at 10 a second with a
  burst of 1, a one-second outage was followed by 11 starts within 100 ms. An item asked
  again now gives its token back and takes one for that moment, a booked item asked late
  waits for the next token or goes to the end of the line (the new
  `gptps_ratelimit_stats.late` counts them), and a start that comes later than its
  admission counts from when it happened. An item held back while others of its key wait
  steps aside, so it does not starve them. Two ways a token could be given back for more
  than it was worth, after another refund and after a change of the rule's period, are
  fixed too.
- **`gptps_keyed` no longer holds a key's slot through a `gptps_retry` delay.** An item
  waiting out a retry delay kept its key's count for the whole delay, in either install
  order, so with a limit of 1 a single failing job stopped every other job of its key
  while nothing ran. The first ask after a failed attempt no longer admits or counts the
  item: it comes back 1 ms later, or when every other constraint's wait is over, and is
  counted then.
- **The rate-limit recipe in `docs/CAPABILITIES.md` works as written.** It had offered
  `tasks.<name>.ratelimit.rate` straight after `gptps_ratelimit_install`, but that
  setting exists only once `gptps_ratelimit_set` has been called for the type, so a
  limit in an operator's file did nothing. The recipe now says so, and shows how to
  leave a type's limit to the file (`gptps_ratelimit_set(rl, name, 0, 0, 0)`).
- **`gptps_timer`: a cron schedule no longer goes silent when the wall clock is set
  back.** Its next release was kept as computed from the old time, so a clock corrected
  by three hours silenced an every-minute job for three hours, and one that booted years
  ahead silenced it for years. After a step back the next release is now the first match
  after the new wall time. A release that has run is not repeated when the clock is
  behind it by no more than the schedule's own period and no more than 3 hours;
  `gptps_timer.h` states the rule.
- **Add-ons: a timed wait no longer runs on the wall clock.** `addon_compat.h` built its
  deadlines on `CLOCK_REALTIME`, so setting the clock back an hour put the `gptps_timer`
  and `gptps_watchdog` threads to sleep for an hour: interval schedules stopped and a
  hung run was not cancelled. The wait is now on `CLOCK_MONOTONIC`, and relative on
  macOS, as on Windows. `gptps_await`, `gptps_dedup`, `gptps_xport` and
  `gptps_durable_queue` use the same wait.
- **`gptps_timer`: wall-clock steps under a second add up.** Each was compared only with
  the look before it, so a time daemon correcting a clock by 900 ms at a time made a
  daily cron job late by the sum, and `GPTPS_TIMER_MISFIRE_SKIP` could then skip it.
  Cron schedules are re-mapped once the clock has moved by more than a second in all.
- **`gptps_timer`: `GPTPS_TIMER_MISFIRE_SKIP` runs the latest missed cron release
  however many were missed.** Past 1024 missed releases the 1024th was taken for the
  latest, so an every-minute job with a 60 s grace did not run after an 18-hour suspend,
  though it did after 16 hours. The `missed` count still stops at 1024.
- **`gptps_dedup`: a key submitted again as its item ends is no longer lost.** The
  engine calls the host's event callback before the add-on's observer, so a resubmit
  from there was answered with the item that had just ended, and the new work never ran.
  An item that was dropped, dead-lettered or cancelled before it ran is now recognised
  by asking the engine. A `FINISHED`, and the `FAILED` of an item cancelled while it
  ran, is delivered while the engine still holds the item: for those, pass the event on
  first with the new `gptps_dedup_on_event`. A coalesced call on a key in flight now
  costs one `gptps_item_state`.
- **`gptps_ledger`: a service in its restart backoff is live.** The `FINISHED` of one
  run of an always-up service closed its row, so `gptps_ledger_cancel_where` skipped the
  service and its real cancel was never recorded. Between runs the row is now `WAITING`,
  and it ends `CANCELLED` when the service is stopped. A `GPTPS_TASK_RETIRE_ON_OK`
  service still ends `FINISHED`.
- **`gptps_durable_queue`: a crash suspect that snoozes gives up its turn.** Suspects
  are recovered one at a time, and one that polled by snoozing kept the turn for ever,
  so the others stayed in the journal. The next one now goes as soon as the attempt
  ends. If the process dies while that record runs again beside the suspect on trial,
  both stay suspects and neither is quarantined on that evidence. The journal format is
  unchanged.
- **`gptps_balance`: snoozed and pending items no longer fill a shard.** They counted
  against `shard_depth` until they ended, so an idle shard got no work while the router
  had a backlog. They now give their place up while they sleep or wait for
  `gptps_complete`; short snoozes cannot pile the backlog up in a shard, and an item
  that a shard refuses with `GPTPS_E_FULL` while it holds such items goes back to the
  router's queue instead of being dead-lettered.
- **`gptps_adapt` leaves in-process tasks alone with `measure.inproc_cpu` on.** Their
  thread CPU time made them look like process jobs, so a body returning `GPTPS_E_NOMEM`
  counted as a memory cap hit and `auto_apply` raised its declaration until no submit
  fitted.

## [1.15.1] - 2026-12-03

The dashboard fits the terminal: every frame of every pane, at any size and with any
text. This is a patch release: no API, setting or default changes, and the core is
unchanged (ABI 2.11).

### Fixed

- **Every frame fits the terminal.** This covers `gptps_tui_render`, `gptps_tui_snapshot`
  and the live loop, on every pane. A final pass now runs on each frame.
  - It cuts each line to the terminal's columns. The cut lands on a character boundary and
    never inside an escape sequence. It is marked with "…" ("~" without unicode), and a
    colour active at the cut is reset.
  - It keeps the frame within the terminal's rows. It cuts body lines, shows a dim "… N
    more lines (a taller terminal shows them)" marker, and keeps the key legend.
  - A line wider than the terminal no longer wraps, and a tall frame no longer scrolls or
    flickers. In 1.15.0, 779 of 960 measured frames across all panes and sizes did not fit.
- **Display width counts real columns.** It is now a table-driven wcwidth (Markus Kuhn's
  ranges, updated for emoji). East Asian wide and fullwidth characters and emoji count 2
  columns; combining marks, ZWJ and variation selectors count 0. Task names, labels,
  titles and stderr tails in those scripts no longer overflow or break table alignment.
- **Below 20x5 a frame says "terminal too small (needs 20x5)".** A frame is never drawn
  wider than the terminal; 1.15.0 drew at least 24 columns.
- **RECENT keeps failures in view.** It shows every record the PROBLEMS and ACTIVITY
  journals hold that the terminal has room for; it used to show at most the larger
  journal's size. When room is short, at least min(problems held, half the room) lines
  are problems, newest first. Successes no longer push retained failures out of view.
- **Pane titles fit on every pane.** A long title is cut, with a marker, before the pane's
  name. The dashboard's title bar is now measured in columns; it used to count bytes and
  could cut inside a character.
- **Text wraps to the width.** The dead-letter view's explanation and every pane's key
  legend wrap to the width (the dead-letter lines were 84 and 86 columns at 80). Setting
  details wrap too.
- **The help overlay fits the terminal and scrolls** with k / j (the arrows), showing "lines
  a-b of n" in its title. Any other key still returns. It used to print 36 rows whatever
  the terminal's height.
- **Narrow terminals.** On the dashboard, the gauge and totals rows break onto more rows.
  The TASKS table drops columns in a documented order: peak MB, avg ms, label 16 to 12,
  ok%, drop, ok, dead, label to 8, key, fail. The tasks pane narrows its name column, then
  drops exec, then pri; the settings key column narrows.
- **Short terminals.** The dashboard sheds in a documented order, so a frame never exceeds
  the rows:
  1. RECENT lines past 3.
  2. TASKS rows past 3.
  3. RECENT down to 1 line.
  4. The remaining TASKS rows.
  5. RECENT.
  6. TASKS (a line says what is hidden).
  7. The blank lines.
  8. The kpi line.
  9. The rule under the title.

  The settings and detail panes drop their details block before the list goes below 3 rows.
- **Workaround for a GCC 16 miscompile of the dashboard.** gcc 16.2 (MSYS2, x86_64
  UCRT) miscompiled specialised copies of the fit helpers.
  - At -O3 the "N more lines" marker shrank to "…": a clone used the constant 1 in place
    of the terminal's width.
  - At -O3 -fno-inline more frames broke, including the "too small" frame and the key
    legend.
  - The cause is IPA known-bits propagation: `-fno-ipa-bit-cp` alone fixes every case. `gptps_tui.c` now turns it off for its own code on GCC 16 and later,
    using `push_options` / `pop_options`, so a file that includes it keeps its own
    options.
  - Other compilers and GCC versions are unaffected.

### Tests

- **`tests/test_tui_fit.c` (new)** checks 9,840 frames: every pane on a grid of 1–260
  columns by 1–80 rows, with colour and unicode on and off. The data is heavy: wide, emoji,
  combining-mark and long names; held dead letters; a long status; the delete prompt.
  - Each frame is measured against an independent reference wcwidth: widths, rows, whole
    escape sequences, valid UTF-8, the legend present, and "too small" below the minimum.
  - It also checks the RECENT rule on a tall and a short terminal, and that `frame_diff`
    output stays on screen.
  - It includes unit cases for the fit pass, a 20,000-case fuzz, and layout checks:
    wrapping, titles, help scrolling, and the TASKS column order.
  - It fails without the final pass (2,902 checks), without wide-character widths (2,992),
    and without the "too small" frame (4,740).
- **`tests/test_tui_unit.c`:** two tests are updated, each with a comment saying why.
  `test_journals` now expects every held record on a tall terminal and problems kept on a
  short one; it had pinned the RECENT bug. `test_frame_grows` builds its big frame from many
  long settings, because the 40,000-character title it used is now fitted.
- **`durable_crash`** prints one progress line per round: the seconds so far and the
  slowest child. Its ctest limit is now 300 s (was 120). A sanitized run takes 60–80 s,
  and once on CI one ran past 120 s without a word. Each child already stops at 20 s on
  SIGALRM, so a hang is still reported as a failure; the limit only has to outlast a slow
  runner.

## [1.15.0] - 2026-12-03

Statistics history on disk, as a new opt-in add-on. GPTPS kept every statistic in memory
only, so they were gone when the process exited. `gptps_statslog` appends periodic
`gptps_stats` snapshots to files, starting a new file on a schedule and deleting old
ones, and the engine pays nothing for it. The core is unchanged (ABI 2.11).

### Added

- **`gptps_statslog`, statistics history on disk** (new add-on: `addons/gptps_statslog.{c,h}`,
  CMake `gptps::statslog`, pkg-config `gptps-statslog`, amalgamation pair; requires `stats`).
  Each `gptps_statslog_write()` takes one `gptps_stats_snapshot` and appends it as one JSON
  line (format v1). The line holds:
  - `ts` (UTC, to the millisecond), `unix_ms`, `uptime_ms` and a line counter;
  - the totals, and the stats object's health;
  - every task type's row, by name, and `tasks_missing`;
  - the add-on's own failure counts.
- **It does nothing until opened.** It observes no event, runs no thread and keeps no global
  state: all its work happens inside calls the host makes, so the engine pays nothing.
- **Rotation by a free duration.** Accepted forms are `30s`, `15m`, `6h`, `1d`, `36h`, `1w`,
  `month`, `3month` and the like. Periods line up on the clock, counted from Monday
  1970-01-05 00:00: `6h` starts files at 00, 06, 12 and 18, `1w` on Mondays, and `month` on
  the 1st. They follow UTC by default, or local time with `GPTPS_STATSLOG_LOCALTIME`.
  Rotation can also be by size (`rotate_bytes`).
- **File names are `<prefix>-YYYYMMDDTHHMMSSZ[.n].jsonl`,** with UTC stamps. A restart within
  a period appends to that period's file.
- **Retention by age and by count.** `keep` deletes a file whose period ended more than that
  long ago, judged by the stamps in the names. `keep_files` keeps the newest N. Retention
  deletes only names in `dir` that parse exactly as this prefix's, never the current file,
  and never anything that is not a regular file.
- **Invalid values are refused** with a message naming the value and the accepted forms,
  both at open and through the settings. Nothing is clamped. Every failure is counted
  (`gptps_statslog_health`) and WARNed at most once a minute per condition.
- **Settings.** `statslog.rotate`, `.rotate_bytes`, `.keep`, `.keep_files` and `.localtime`
  are live. `statslog.dir` and `.prefix` are fixed while the log is open. All are
  documented in `docs/CONFIG.md`.
- **`examples/stats_log.c`:** daily files kept 30 days, run as a ctest.

### Fixed

- **pkg-config for add-ons built on another add-on.** `gptps-balance.pc` now requires
  `gptps-pool`, and `gptps-statslog.pc` requires `gptps-stats`, so
  `pkg-config --libs --static` alone links them in the right order.

### Tests

- **`statslog`** covers:
  - the duration grammar: every accepted and refused form, at open and through the settings;
  - each line, checked against its snapshot;
  - rotation at exact boundaries for s, m, h, d, w, `36h`, `90m` and months (Jan 31, leap
    Feb 29, Dec to Jan), and by size;
  - a restart within a period;
  - retention by age, by count and both, with decoy files that must survive;
  - local time across both DST changes;
  - failures (a missing directory, a squatted next file, a short write, the clock), each
    counted and WARNed once a minute;
  - more task rows than the first buffer holds;
  - concurrent writers, health reads and settings changes (TSan).

  It runs on POSIX, Windows, i386 and the simulation HAL.

## [1.14.0] - 2026-11-23

The morning re-drive of a night window, from the pilot's report on Fikoko/GPTPS#12: a
shutdown now hands the host every dead letter it leaves, and a dead letter says how
many of its attempts actually ran (core ABI 2.11). The pilot's own harnesses join the
test suite. Every released name, value, field offset, setting, choice and range keeps
its place.

### Added

- **`gptps_shutdown_ex(e, &gptps_shutdown_options)`** (ABI 2.11). Its `dead_letter`
  callback is called once for every dead letter the engine still retains, oldest first:
  the ones never drained, and the ones this shutdown made itself for work it ended
  (status `GPTPS_E_SHUTDOWN`).
  - It runs after all work has ended and had its terminal event, before any add-on is
    torn down and before the engine is freed, on the calling thread.
  - Each dead letter is the one `gptps_dead_letter_drain` would give: payload, task
    name, submit options, stderr tail, measurements. Copy what you keep.
  - Inside the callback a submit is refused with `GPTPS_E_SHUTDOWN` (keep the dead
    letter for the next engine), and a shutdown with `GPTPS_E_BUSY`.
  - `gptps_shutdown(e)` is `gptps_shutdown_ex(e, NULL)`. A `struct_size` smaller than
    the 2.11 struct is `GPTPS_E_INVAL` and frees nothing.
- **`gptps_dead_letter.attempts_run`** (ABI 2.11): the attempts that ran, counted the
  same way as `attempts`. A REQUEUE cycle or a service restart starts both again.
  `attempts - attempts_run` is the attempts scheduled and refused before they ran: a
  constraint's `E_DENIED` such as `gptps_retry`'s NEVER rule, or a missed deadline.

### Changed

- **MANUAL: work still waiting at shutdown ends by its policy.** A MANUAL host that
  stops stepping and shuts down with work still queued, waiting to retry, between
  REQUEUE cycles or DEFERred - or admitted by its last `gptps_step` for the next one
  to run, which a host that steps and then shuts down always has - now sees each item
  end as `GPTPS_EV_DEAD_LETTERED` (or
  `GPTPS_EV_DROPPED` under `on_failure = drop`), with status `GPTPS_E_SHUTDOWN` and
  `GPTPS_EV_FLAG_SHUTDOWN`. That is what a THREADED engine already did when its grace
  ran out, and what the header already described.
  - Until 1.14 such work ended `GPTPS_EV_FAILED` / `GPTPS_E_CANCELLED` and was freed,
    beyond the reach of any drain.
  - Still one terminal event per item.
  - **Behaviour change** for an observer that keys on that old event.
  - The durable queue keeps such work pending as before, because the shutdown flag
    decides.
  - Running work cancelled by the grace and stopped services end as before.

### Tests

- **The pilot's night-window harnesses are regression tests** (`tests/pilot/`, adapted
  from nightops00dev's harnesses under MIT, with thanks; see `tests/pilot/README.md`):
  - `pilot_pass1`: deadline-first start order, and `shed_late` refusing late work.
  - `pilot_pass2`: `gptps_retry` exit-code rules, the stderr tail on each dead letter,
    and `attempts_run`.
  - `pilot_pass3` (Windows): the Ctrl+Break rollback within `stop_grace_ms`, and a
    morning re-drive.
  - `pilot_pass4` (new): a night ended by `gptps_shutdown_ex`, then a morning re-drive
    of every dead letter it handed over.
  - While adapting them we fixed a few harness bugs: a `strstr` on the stderr tail,
    which is not NUL-terminated; a dead-letter check that could not fail; waits with
    no bound; and results printed but never checked.
- `test_shutdown_dl` covers the hand-over, including the item a MANUAL step admitted
  for the next step, and `attempts_run` on both the worker and the MANUAL path.
- Under ASan and TSan, the pilot's PROGRAM jobs declare no memory cost. A declared
  cost becomes `RLIMIT_AS` in the forked child before `exec`, while the sanitizer's
  runtime is still running there. A sanitizer allocation at that moment fails, and the
  child exits 66 ("ThreadSanitizer: out of memory") instead of running the job. This
  happened once on CI's TSan leg, and a stand-alone program reproduces it. Production
  builds are not instrumented, so they are unaffected.

## [1.13.1] - 2026-11-23

Documentation and one test: no library code, ABI or behaviour change. From the pilot's
night-window report.

### Fixed

- **`gptps_dead_letter.attempts` says what it counts.** It is the attempt the item had
  reached, and a retry counts from when it is scheduled. So a retry refused before it ran
  is counted too: a constraint's `E_DENIED` (for example `gptps_retry`'s NEVER rule) or a
  missed deadline. An item refused before its first run reports 1. The attempts that ran
  are the FAILED events its handle got. Under `on_failure = requeue` the count restarts at
  1 each cycle. The header said "attempts made before giving up", which read as attempts
  that ran.
- **Drain before `gptps_shutdown`.** Once `gptps_shutdown` returns `GPTPS_OK`, the engine
  is freed, together with every dead letter it still retains, so a later
  `gptps_dead_letter_drain` is a use after free that the API cannot detect. This is now
  stated at `gptps_shutdown`, at `gptps_dead_letter_drain` and in the Readme. The header
  also claimed that the dead letters made by shutdown's own grace could be drained. They
  cannot: they are freed with the engine, and an observer sees only their `DEAD_LETTERED`
  events, without payloads.

### Tests

- **`tui_perf`'s tail gate is reliable on MSVC.** It compared a FAILED with a 64 KiB
  newline-free tail against one with no tail (at most 3x). In MSVC's unoptimised Debug CI
  build that measured 3.4x twice, because it weighed the fixed 512-byte scan against the
  bare event. It now compares the 64 KiB tail with a 512-byte one (`TUI_WHY_SCAN`, the
  window the scan reads), at most 2x. That measures what the gate is for, whether the scan
  grows with the tail, in any build: about 1.0x in Release, 1.06x at -O0, and a failure for
  a scan of the whole tail.
- **`tui_unit`'s PANE degrade check is reliable on loaded runners.** It simulated a 30 ms
  pane pass with a real busy-wait and then checked the pane interval, the pass time x 100,
  to the millisecond. A macOS runner measured the pass at 70 ms or more and failed the
  check. The test now sets the pass time exactly, through a new compile-time test hook
  `TUI_PANE_US` (the identity by default, as `TUI_FRAME_US` is), and it passes with a
  70 ms real pass.

## [1.13.0] - 2026-11-22

Closes the gaps 1.12.0 left. The dashboard's degrade mode now acts on every pressure
condition a step can relieve, and says why for the two it cannot. It also gains an exact
memory budget (`tui.budget_kb`) and on-view arming (`tui.arm = on_view`). `gptps_stats`
gets an opt-in that removes the undercount trap for a burst before the first read. A
settings file's outcome no longer depends on the order of its keys (core ABI 2.10). The
amalgamation is strict C99 under mingw too, held in CI. Every released enum value, struct
field offset, setting key, choice, range and default keeps its place. The one exception is
the convenience macro `GPTPS_TUI_P_SHEDDABLE`, which grows; it is listed below.

### Changed

- **Settings files: the order of a file's keys no longer decides the outcome** (core,
  ABI 2.10). Some write accessors check one setting against another, for example
  `tui.kpi` against `tui.budget_kb`. When such an accessor refuses a value at open, at
  `gptps_settings_reload`, or while settings are defined together, the value is tried again
  after the file's other keys. These retries run in passes for as long as one more key
  applies. Only a value still refused at the end is reported, once, with the same message,
  error count and result as before.
  - Type, range and choice refusals are not retried, and neither is `GPTPS_E_NOMEM`.
  - A file whose keys all apply costs one pass; the worst case is O(n^2) accessor calls.
  - Checks that conflict get the greedy result.
  - A refusal that was put off is logged after the file's other keys, not in line order
    (`gptps.h`, *THE FILE'S ORDER*).
  - 1.12 applied a reload in file order, so a reload that raised both the tier and the
    budget was refused if `kpi` came first.
- **gptps_tui degrade acts on every condition a step can relieve.**
  - Now acting:
    - UNTRACKED is relieved by -latency, which frees the handle table.
    - NOMEM and the new BUDGET are relieved by every tier step.
    - TRUNCATED is relieved by -activity and -tasks, which mean fewer rows. It acts only
      for a dashboard frame cut after its header.
    - PANE is relieved by the new gentler step `GPTPS_TUI_SHED_PANE` (0x10, "-pane"), which
      doubles the tasks, settings and detail panes' engine-read interval up to 60 s.
  - Report-only: PROBLEMS_LOST (PROBLEMS is the floor and is never shed) and FOLDED
    (folding is already the cheap fallback). They are collected in the new
    `GPTPS_TUI_P_REPORT_ONLY` (0x009), and their PRESSURE text says why.
  - Each step is now the first one, in the fixed order (pane, activity, percentiles,
    latency, tasks), that would change what runs and relieves a condition present in the
    window. The PROBLEMS floor and the sticky semantics are unchanged. A tier step takes
    the ladder steps it implies.
  - -latency now runs at `normal` while the ACTIVITY journal runs (1.12 went to `tasks`).
  - The DEGRADE order's step numbers in the docs moved, because PANE comes first; the bit
    values did not.
  - `GPTPS_TUI_P_SHEDDABLE` grows from 0x142 to 0x3f6. It is a macro, so code built
    against the 1.12 header keeps the old mask.
  - `gptps_tui_health` appends `pane_shed_ms` and `shed_pressure_all`.
- **gptps_tui_run with no terminal** counts every call, as before (the new `run_noops`),
  but its WARN now comes at most once a minute; it fired on every call.

### Added

- **`gptps_settings_provisional(e, key)`** returns 1 only while a write accessor runs for a
  file's value that will be tried again. The accessor can then refuse without counting or
  logging, and only the last try reports. A live set made from a watcher meanwhile is not
  provisional. (ABI 2.10)
- **`gptps_settings_hold(e, hold)`**: while a thread holds, the config file's values for
  the settings it defines wait (`gptps_register_setting`, `gptps_define_global`,
  `gptps_define_task_setting`), and letting go applies them together.
  - Only this hold's values are applied.
  - A task registered or a resource defined while holding takes its values at once.
  - Holds nest; another thread gets `GPTPS_E_BUSY`.
  - The dashboard defines its settings under a hold, so a file's `tui` keys apply
    together, in any order. (ABI 2.10)
- **Host table:** `settings_provisional` and `settings_hold` are appended to
  `gptps_api_routines`. Check `struct_size` first. (ABI 2.10)
- **`tui.budget_kb`** (`cfg.budget_kb`, `gptps_tui_set_budget_kb`; 0, the default, means
  no budget): an opt-in memory budget for the dashboard.
  - The footprint is an exact formula of the dashboard's sizes, documented under MEMORY in
    `gptps_tui.h`. `tests/test_tui_budget.c` holds it to the allocator, byte for byte, at
    every tier. At the defaults it is 110 KiB (111704 bytes) on x86-64 Linux.
  - Any change that would take the requested footprint past the budget is refused with
    `GPTPS_E_INVAL` and changes nothing. One WARN names the figure needed: "tui.kpi=full
    needs 110 KiB (111704 bytes: ...), over tui.budget_kb 64 (65536 bytes): refused,
    nothing changed".
  - The refusal covers install (which then returns NULL), `set_kpi`, `set_recent`,
    `set_latency_window`, `add_task`/`add_task_ex`, the `m` key, the `tui.kpi` /
    `tui.recent` / `tui.activity` / `tui.latency_window` writes, and a budget set below the
    footprint.
  - A settings file that raises or lowers the footprint together with `tui.budget_kb`
    applies whole, in either key order. One whose footprint cannot fit its own budget is
    refused once: one WARN, one count, one ERROR, `GPTPS_E_CONFIG`.
  - The buffers a frame is made in stop growing at the budget, counted (one per pane pass),
    WARNed at most once a minute and shown on the frame. Those buffers are the view, a
    pane's cache, the frame buffers of `run` and `snapshot`, and `run`'s output buffer.
  - The new pressure condition `GPTPS_TUI_P_BUDGET` (0x200) is raised by such a stop, and
    degrade sheds for it as for NOMEM.
  - Budgets are checked against the request, so `u` always fits.
  - Dead letters held by the dead-letter view are outside the budget, because refusing
    them would lose them.
  - Health adds `budget_bytes`, `footprint_bytes`, `footprint_request_bytes`,
    `runtime_bytes`, `budget_refusals`, `budget_stops` and `budget_need_bytes`.
- **`tui.arm = always | on_view`** (`cfg.arm`, `gptps_tui_set_arm`; the default, `always`,
  is 1.12's behaviour) and **`tui.disarm_ms`** (`cfg.disarm_ms`, `gptps_tui_set_disarm_ms`;
  60000, range 100..86400000).
  - With `on_view`, the layers above GAUGE run only from a view until `disarm_ms` pass
    without one. Those layers are the PROBLEMS journal, the TASKS rows, the ACTIVITY
    journal, the handle table and the percentiles. A view is a frame from `render`,
    `snapshot` or `run`, or a key.
  - Totals and gauges always run.
  - `gptps_tui_health` decides the disarm; there is no timer and no thread. A running
    `gptps_tui_run` counts as a view.
  - Arming and disarming go through the storage protocol: built with the lock released,
    swapped under it, freed after. Nothing is allocated under the lock or on the event
    path, and tests check this.
  - An arm that runs out of memory is counted every time, WARNed at most once a minute and
    shown on the frame.
  - A degrade shed survives a disarm and an arm, and a shed makes room for buffers stopped
    at the budget.
  - `on_view` from a settings file, or set before any view, starts the dashboard disarmed.
  - The frame shows "recording since first view (Ns ago)" while the record is younger than
    the session.
  - Health adds `arm`, `armed`, `disarm_ms`, `record_ms`, `views`, `view_age_ms`, `arms`,
    `disarms`, `arm_failures` and `run_noops`.
- **An install hint:** an install that runs `full` with `tui.arm = always` and no terminal
  logs one WARN naming what it costs and the settings that lower it. `gptps_tui_run` with
  `cfg.interactive = 0` now says so (one WARN a dashboard) instead of returning silently.
- **`GPTPS_STATS_GROW_ON_EVENT`** (`gptps_stats_config.flags` 0x2, opt-in): when the
  handle table is full, the observer grows it, doubling up to `cfg.handles_max`, so that a
  burst before the first read is tracked exactly.
  - It grows with its lock released: unlock, allocate, relock, re-check, swap, and free the
    old table after unlocking.
  - This trades the zero-allocation event path for exact counts. The default stays off, and
    a 1.12 library refuses the flag.
  - A failed allocation is counted (`nomem`) and WARNed. The handle stays untracked, as
    before, and no tracked entry is lost.
- **gptps_stats names the exact size needed.** The untracked WARN and health give the
  figure: "a burst of N live handles past a table of C: gptps_stats_reserve(s, P) ... or
  GPTPS_STATS_GROW_ON_EVENT". Health appends `handles_peak`, `handles_needed` and
  `grows_on_event`.

### Fixed

- **Portability:** every amalgamated file (`tools/amalgamate.sh --addons all`) now builds
  with mingw-w64 `-std=c99 -pedantic -Wall -Wextra -Werror`. Two of the 14 failed in 1.12.
  - The Windows `gptps_dl_sym` copies `GetProcAddress`'s FARPROC instead of casting a
    function pointer to an object pointer.
  - `gptps_xport.c` is no longer an empty translation unit on Windows, and neither are the
    platform-gated backends on the other platform.
  - The POSIX `gptps_dl_error` copies with a bounded `memcpy`.
  - No behaviour change.
- **Build:** no `-Wformat-truncation=2` warnings (gcc -O2 and -O3) are left in the files
  1.13 touched, also when amalgamated; 1.12 had 21 in `gptps_tui.c` alone. Output is
  unchanged for every in-range value.

### CI

- The amalgamation job (gcc and clang) and the windows job (mingw) compile every
  amalgamated file, and every `src/*.c` and `addons/*.c`, on its own with
  `-std=c99 -pedantic -Werror`. Clang's leg ignores the C11 extension warning that
  glibc 2.43+'s `_Generic` string macros cause; gcc's leg still catches C11 code of our
  own.
- `hal_conformance` checks the `gptps_dl_error` contract.
- New tests: `tui_budget`, `tui_arm` and `settings_order` (with the `addon_order`
  plug-in), 120 in all. `settings_order` joins the s390x leg's dlopen exclusions.

## [1.12.0] - 2026-11-22

O(1) task counts in the core (ABI 2.9), a hardened `gptps_stats`, pressure reporting with
an opt-in sticky degrade mode for the dashboard, a way to feed the dashboard from a host's
own `gptps_stats`, and perf gates that confirm before they fail. Lock stripes for the
dashboard were measured against a gate stated in advance and are not shipped. Every
released name, value, field offset, setting, choice and range keeps its place.

### Changed

- **Core: `gptps_task_get_info`'s queued / running / dead counts are now O(1).** The
  engine keeps per-type counts as items move between its queues. Before this, each call
  walked every item the engine held, under the engine lock: at 64 types and 100k queued
  that was about 1 ms a call (116 ms for a dashboard frame reading 64 rows), holding up the
  dispatcher and every submitter. Now 0.09 us. The values are unchanged.
- **gptps_stats is bounded and allocates nothing on the event path.** Task rows, the name
  index, the handle table and the measurement tables are made at install;
  `gptps_stats_install_ex(e, &gptps_stats_config)` sizes them (`max_tasks` 256, `handles`
  1024, `handles_max` 1<<20, `measure_tables` 8, about 0.25 MiB). Out-of-range values are
  refused, never clamped. A full handle table refuses a new handle and counts it once; it
  never evicts a live entry. The table grows only outside the event path
  (`gptps_stats_reserve`, or a read that finds it over half full): allocated unlocked,
  swapped under the lock, the old one freed after. **Behaviour change:** a host that
  submits more than `cfg.handles` items before its first read must size the table
  (`install_ex` or `gptps_stats_reserve`); until it does, the pending gauge and wait
  samples undercount, counted in `health.handles_untracked` and WARNed. 1.11 grew the table
  on the event path, without bound.
- **gptps_stats task lookup is hashed** (FNV-1a, one probe and one compare, whatever the
  number of types; before, a compare against every row on every handle's first event and
  every SAMPLE). Past `max_tasks`, types count in one `(other)` row, always enumerated
  last; a folded type is `GPTPS_E_NOTFOUND` by its own name.
- **gptps_stats markers are bounded.** Handles whose QUEUED never came (work submitted
  before install, a service's later runs) keep at most 64 markers; the oldest are dropped
  and counted (1.11 measured 14.7 MB at 100k handles). The last 256 dropped or untracked
  handles are remembered so their late QUEUED / RETRIED moves no gauge
  (`health.late_absorbed`).
- **gptps_stats getters honour `struct_size`**: they copy min(caller size, current size).
  A size below the 1.7 layout that the caller never set still gets the 1.7 fields, for
  compatibility. `gptps_stats_merge` does the same for its destination.
- **Dashboard:** the idle check behind the gauges' `>=` mark is one `gptps_engine_counts`
  call instead of a `gptps_task_get_info` per task type.
- **Tests:** `test_admission_perf`, `test_durable_perf` and `test_sched_perf` confirm
  before failing, like `test_cancel_perf` and `test_tui_perf`: when the best of three is
  over the bar, up to six more pairs are measured, because a stall does not repeat. A
  reading already twice the bar fails at once. The bars are unchanged, and an injected O(n)
  regression still fails each one. `test_sched_perf`'s 30 s budget now also covers
  submission and repeat drains.

### Added

- **Core: `gptps_engine_counts(e, &gptps_engine_totals)`** - engine-wide queued /
  delayed / running / dead totals in O(1). `struct_size`-fronted; its floor is frozen at
  the 2.9 layout. ABI minor 8 -> 9.
- **gptps_stats:** `gptps_stats_set_enabled` / `gptps_stats_enabled` and
  `GPTPS_STATS_START_DISABLED`. Off, the observer returns before its lock. Switching on
  again drops the handle table and zeroes the gauges, which then cover only work queued
  after the resume (`health.gauges_since_ms`). Both transitions WARN.
- **gptps_stats:** `gptps_stats_snapshot` - the totals, the health and every task row under
  one lock acquisition, into a caller-sized array; returns the count needed and
  `GPTPS_E_FULL` when the array is short.
- **gptps_stats:** `gptps_stats_health` / `gptps_stats_health_info` - untracked handles,
  markers dropped, late events absorbed, growths, types folded, measurement tables refused,
  failed allocations (`nomem`) and memory held. Every loss WARNs at most once a minute per
  condition, on the `gptps_now_ms` clock.
- **Dashboard pressure reporting** (`tui.adapt`, `cfg.adapt`; default `report`). Once per
  rate window, when a frame is made or `gptps_tui_health` is read, the dashboard checks its
  own losses and estimated cost from counters it already keeps - nothing is added to the
  event path. Each condition shows a `PRESSURE:` line naming the setting to change (for
  example `ACTIVITY lost 41k unseen: tui.activity=0`), logs at most one WARN a minute and
  sets `gptps_tui_health.pressure` (`GPTPS_TUI_P_*`). The conditions: problems lost
  unseen, activity lost unseen at 1000/s or more, items untracked, types folded, frames
  truncated, allocations failed, frames over 1/10 of `refresh_ms`, pane reads past
  `pane_refresh_ms`, and estimated observer cost over `tui.cost_budget_pct` (new; default
  5% of one core). The cost is an **estimate** - event rate x a measured per-tier unit cost
  (3-38 ns), contention not included; at the default budget, `full` reaches it near 1.3M
  events/s.
- **Opt-in sticky degrade** (`tui.adapt = degrade`). When activity loss, slow frames or
  cost lasts 3 windows in a row, one step is shed, with a WARN, in this order: ACTIVITY
  journal, percentiles, the latency (handle) table, the TASKS rows. It never goes below
  `problems`: totals, gauges and the PROBLEMS journal are never shed. The other conditions
  are reported, not acted on. Nothing comes back by itself: only an operator clears it -
  the new `u` key, `gptps_tui_set_kpi`, a `tui.kpi` write, `gptps_tui_set_adapt` or a
  `tui.adapt` write restore the request; `m` also clears it but steps one tier up from what
  runs. `tui.kpi` and `tui.activity` keep reading back the request, so `w` saves the
  request, not the degraded state. A `DEGRADED: -activity ... - 'u' restores full` line and
  `gptps_tui_health` (`kpi`, `kpi_requested`, `shed`, `degrade_steps`, ...) show what runs.
  It acts only when a frame is made or health is read; with no viewer, nothing acts. This
  is the one opt-in exception to "report, never act".
- **Dashboard: `gptps_tui_source` / `gptps_tui_set_source`** let a host that already
  aggregates (for example with `gptps_stats`) feed the dashboard its totals, gauges and
  per-task rows through one read-only snapshot callback; the dashboard's own collection
  can then run at `tui.kpi = off`. The source is read once per frame, before the copy-out,
  with the dashboard's lock released - never on the event path. A failed read is counted
  (`gptps_tui_health.source_errors`, `source_status`), that frame shows the dashboard's own
  counts with a line saying so, and a WARN is logged at most once a minute. The interface
  has no reset or close: the dashboard never resets or closes what the host owns.
- New tui API: `gptps_tui_set_adapt`, `gptps_tui_set_cost_budget`, `gptps_tui_adapt`,
  `GPTPS_TUI_P_*`, `GPTPS_TUI_SHED_*`; `gptps_tui_config` gains `adapt` and
  `cost_budget_pct` (appended; a 1.11 `struct_size` does not read them);
  `gptps_tui_health_info` gains the adapt and source fields at the end.
- **`examples/dashboard_stats.c`** - the `gptps_stats` adapter, built on
  `gptps_stats_snapshot`, run headless as the `example_dashboard_stats` test. There is no
  link dependency between the tui and stats add-ons.
- **`tools/bench_tui_stripes.c`** (`--target gptps_bench_tui_stripes`, POSIX, not built by
  default) reproduces the stripes measurement below.
- Tests: `test_counts` compares the kept counts with a full queue walk (compiled in with
  `GPTPS_COUNTS_CHECK`) after every one of 1e5+ random operations and every event, across
  MANUAL, THREADED, bounded, service and OOP/PROGRAM runs, a type retired while it still
  owns dead letters, and the simulation HAL seeds. `test_counts_perf` ratio-gates
  `get_info` at 64 types x 100k queued against 1 type. `test_stats_unit` and
  `test_tui_source` are new; `test_tui_unit` covers report and degrade.

### Not shipped

- **Dashboard lock stripes.** The gate, stated before measuring, was >= 1.5x items/s at 8
  threads through a real engine at `normal` or `full`. Measured: a median of 1.03-1.06x.
  With the dashboard installed directly, its whole end-to-end cost at every tier is within
  run-to-run noise (+-15-20% at 8 threads), because the engine's own lock serializes first,
  so stripes have nothing to win back. The dashboard keeps its single lock, and
  `gptps_tui_config` gains no stripes field. The numbers are in docs/MEASUREMENTS.md
  ("Dashboard lock stripes").

## [1.11.0] - 2026-11-21

The dashboard (`addons/gptps_tui`) as a ladder of cost tiers, with idle that costs
nothing. The core is unchanged: the ABI stays 2.8. The add-on gains API (new enum values,
appended config fields, new functions); every released name, value and field keeps its
place, `cfg.struct_size` 0 still means the 1.10 layout, and a 1.10 caller's config is
read as before.

### Added

- **KPI tiers** (`gptps_tui_kpi`, `tui.kpi`, the `m` key). Each tier is the one below it
  plus exactly one layer, in the order of what that layer costs per event: `off`,
  `minimal` (totals; alias `count`), `gauge` (pending / in-flight, bar, peak),
  `problems` (the failures journal), `tasks` (per-type rows), `normal` (the activity
  journal; alias `activity`), `latency` (handle table: avg / max ms, exact gauges),
  `full` (p50/p95/p99). The released values 0..4 are kept; `GAUGE` = 5, `PROBLEMS` = 6,
  `TASKS` = 7, `ACTIVITY` = 8 (= NORMAL's tier), `LATENCY` = 9 are appended. A layer's
  memory exists only at its tier and up: it is allocated with the lock released and
  freed when you drop below it. `m` steps through every tier and wraps; it never enters
  `off`. The cost and memory of each tier are in `gptps_tui.h` and `addons/README.md`.
- **Two journals instead of one recent ring**: PROBLEMS (FAILED, RETRIED,
  DEAD_LETTERED, DROPPED, each with its why) and ACTIVITY (QUEUED, STARTED, FINISHED, 24
  B a record). RECENT merges them by time; lifecycle noise can no longer push failures
  out. Every record that leaves a journal before a frame shows it is counted ("N not
  shown", the `lost:` line, `gptps_tui_health`), with one WARN for lost problems.
  `gptps_tui_set_recent(t, problems, activity)`, `tui.recent`, `tui.activity` (0 = off
  and freed); `cfg.recent_lines`, `cfg.activity_lines` (0 = default, -1 = off).
- **Exact pending / in-flight** from the `latency` tier up, from a hash table of handles
  (O(1) an event; past `latency_window` a new item is not tracked, counted, and no
  tracked item is evicted). Below it the gauges are marked `~` (from the counters);
  `minimal` shows one sum, `pending+in-flight ~N`. A new table, or one that refused a
  handle, shows `>=` until the engine is idle with nothing live in the table.
- **max ms** beside avg ms from the `latency` tier up (when the terminal is 88+ columns
  wide); percentiles at `full` move to 109+ columns when it shows.
- An `(other)` TASKS row for the types past `cfg.max_tasks` (new: 0 => 64, up to 4096),
  counted and WARNed once, instead of dropping them.
- `gptps_tui_health(t, gptps_tui_health_info *)`: losses, bytes per part, frames
  painted / skipped, bytes written, wakes, pane reads, the tier and how exact the gauges
  are (`gptps_tui_gauges`). `struct_size` is honoured.
- `gptps_tui_wake(t)`, async-signal-safe, for a host's own SIGWINCH handler; the add-on
  installs no signal handler.
- The header clock as a setting: `gptps_tui_set_clock`, `tui.clock`, `cfg.clock` (`off`,
  `minutes` - the default, `seconds`).
- Config fields appended after `unicode` (with a never-read `reserved` pad that fills the
  1.10 struct's 64-bit tail padding): `max_tasks`, `recent_lines`, `activity_lines`,
  `clock`, `rate_window_s`, `pane_refresh_ms`. 0 means the default; out of range makes
  install return NULL with an ERROR.
- `R` in the tasks, settings and detail panes reads the engine again now.
- Tests: `tests/test_tui_order.c` (the handle table against every order one handle's
  events can arrive in, beside `gptps_stats`) and `tests/test_tui_perf.c` (label `perf`:
  per-event cost against the window, the task types and a stderr tail, and the tasks
  pane's share of the engine's lock, as ratios). The live loop's idle is tested on a
  POSIX pseudo-terminal and on a Windows pseudo console (ConPTY).

### Changed

- **Idle costs nothing.** The live loop blocks until the earliest deadline of what it
  shows (the rate limit after a change, a toast's expiry, the clock's next visible tick,
  done/s and peak settling), and with none, for good: PAUSED and an idle ON_DEMAND make
  no wake, no frame and no write (1.10 woke every `refresh_ms` in every mode).
  CONTINUOUS still looks every `refresh_ms` - one size check, no render, no write when
  nothing changed - and so follows a resize without a SIGWINCH handler. An idle
  ON_DEMAND or PAUSED loop notices a resize at its next frame, or at once when the host
  calls `gptps_tui_wake`. In PAUSED a toast stays until the next key (it is frozen).
- **Only what changed is written**: one write a frame, the changed lines only, a full
  repaint on a resize, a pane switch or when more than half the lines changed; an
  identical frame is 0 bytes.
- **The engine-reading panes** (tasks, settings, detail) read the engine once a pass
  into a cache: on open, after a change made from them, on `R`, and every
  `cfg.pane_refresh_ms` (2 s), stretched to 100x a slow pass's cost, so they hold the
  engine's lock at most ~1% of the time. They end with an age line (`core counts: ...`).
  A value changed elsewhere shows at the next pass. (1.10's tasks pane read every row on
  every frame: 116 ms a frame at 64 types and 100k queued.)
- Render copies the state out under the lock and formats it with the lock released.
- The header: uptime as `up <1m` / `up 42m` / `up 3h07m` by default (it was seconds on
  every frame); done/s over `cfg.rate_window_s` (10 s) instead of since install, `-`
  before there is a sample and `n/a` at `off`; peak over the last one to two windows; a
  title that starts with `GPTPS` is not prefixed with a second one.
- `show_tasks < 0` and `show_recent < 0` also stop collecting what they hide.
- `cfg.max_recent`'s cap rose from 64 to 4096 (past it: clamped, with a WARN).
- The frame buffer of run and snapshot grows from 16 KiB to 256 KiB; past that the frame
  is cut with a visible, counted marker.
- The TASKS table and the tasks pane fit the terminal's height, with `+N more`; narrow
  terminals cut the gauge and totals lines to the width instead of wrapping.
- The latency window is a hash table: 64 KiB by default (the 1.10 ring was 24 KiB),
  64 MiB at its 1<<20 cap.
- A part running without memory is named on a line of its own (`no memory for: ...`).

### Fixed

- Per-event cost no longer grows with the latency window (it was O(window) per
  FINISHED), the number of task types (O(types)) or a stderr tail's length (O(tail));
  the event path allocates nothing at any tier.
- In-flight was undercounted when an item was cancelled while queued (exact now from
  the `latency` tier up), and gauges read as exact while they undercounted after an
  always-up service's restarts, a resize or tier raise while work waited, or a late
  install.
- A Windows console resize repaints: the loop sets `ENABLE_WINDOW_INPUT` while it runs
  (restored after), so `WINDOW_BUFFER_SIZE_EVENT` arrives; it was never requested.
- The live loop waits with `poll()`, so a host with more than `FD_SETSIZE` descriptors
  open no longer corrupts its stack; the wake pipe is close-on-exec atomically where
  the OS has `pipe2`.
- The terminal size is read from the output stream, not `STDOUT_FILENO`.
- If stdin closes, the loop warns once and stops reading keys instead of spinning.
- Keys typed after `q` in the same burst are no longer applied.
- `gptps_tui_health` and the dead-letter pane's array growth no longer race.
- The settings and detail panes no longer walk the settings registry two or three times
  a frame; an edit started from the cached list checks its key, so it lands on the
  setting chosen even when the registry moved.

## [1.10.1] - 2026-11-20

A dashboard (`addons/gptps_tui`) correctness patch. No API or ABI change: the ABI stays
2.8, and `gptps_tui.h` changes only in its comments. Behaviour a host may notice:
`gptps_tui_add_task` now refuses a name longer than `GPTPS_TASK_NAME_MAX`
(`GPTPS_E_INVAL`), where it used to accept one that could never match; and
`gptps_tui_install` now installs without a buffer it has no memory for, with a WARN,
where it used to return NULL.

### Fixed

- A task name of 64 to 127 bytes no longer creates a new TASKS row on every event
  (one such task used up all 64 rows and pushed every other type out). Rows and
  RECENT records keep the whole name; labels cut to fit end on a whole UTF-8
  character.
- The key legend no longer writes past its item array when 64 tasks have printable
  hotkeys (ASan-confirmed), and the global keys are no longer cut off by a fixed
  2 KiB buffer.
- No unchecked allocation is left. Without memory for the recent-events log or the
  latency ring the dashboard runs without that buffer and says so (WARN, and
  `latency off: no memory` on the frame); `gptps_tui_set_kpi` and
  `gptps_tui_set_latency_window` return `GPTPS_E_NOMEM`.
- Latency: every terminal event now releases its entry - DEAD_LETTERED, DROPPED and
  a cancelled FAILED, as well as FINISHED - instead of holding it until overwritten,
  which shrank the effective window. Only FINISHED gives a sample, so `avg ms`
  covers finished items; a failed attempt that is retried keeps its entry.
- Latency: in-flight depth at or past `tui.latency_window` no longer collapses
  `avg ms` to zero samples (measured before: window 1024 at depth 1024 gave none,
  and the ring filled with tombstones that turned on a full scan per QUEUED). A new
  entry takes a free slot rather than evicting a long-running item, a tombstone
  never overwrites a live entry, and the items still tracked keep giving samples.
  What is lost is counted under the TASKS table and logged once per window size,
  naming the depth and `tui.latency_window`.
- Counters are 64-bit; the 32-bit ones wrapped after about 12 h at 100k events/s.
  Table columns keep their width (123k, 1.2M, ...).
- Clamps and drops now log a WARN: `max_recent` over 64, an out-of-range `kpi` or
  `mode`, `latency_window` over 1<<20 (at install and at runtime), the first task
  type that gets no TASKS row (and "+N types not shown" under the table), and a
  `tui.*` setting that cannot be registered. An observer the engine refuses at
  install is logged at ERROR.
- A frame that does not fit the 16 KiB buffer ends on a whole line, outside any
  escape sequence, with the colour reset and a visible `[frame truncated]` line;
  it used to be cut silently, possibly inside a character or an escape sequence.
- The status line and toast fade after 3 s on every pane and in every mode; in
  ON_DEMAND the loop repaints once when a toast expires.
- `gptps_tui_install` honours `cfg->struct_size`: it reads what the caller's struct
  covers and takes the rest as 0 (0 still means the whole struct); a struct too
  short to reach `title` is refused with an ERROR.
- Docs: the install NULL cases (including an observer refused on a bounded engine
  after the first submit); latency entries are 24 bytes (24 KiB by default, 24 MiB
  at the cap - the comment said 16 KB / 16 MB); the add-ons README snippet sets
  `color` / `interactive` to -1 so it really starts a live dashboard; the Readme
  sample frame shows the `peak MB` column.

Known and left for 1.11 (the tier redesign): an always-up service's terminal cancel
can leave one latency tombstone that only the ring's next pass clears, and in-flight
still undercounts when an item is cancelled while queued.

## [1.10.0] - 2026-11-17

### Upgrading from 1.9

No API changed incompatibly. The ABI is 2.8, additive over 2.7: `gptps_dead_letter`
appends `measures` / `n_measures`; `gptps_setting_info` appends `key_copy` /
`desc_copy` and `gptps_task_info` appends `name_copy` (copies taken under the engine's
lock, safe while another thread unregisters a task); the host table
(`gptps_api_routines`) appends `task_flags` and `event_measure`;
`GPTPS_TASK_DIE_WITH_HOST` (0x4) is a new task flag and `start.error`
(`GPTPS_M_START_ERROR`) a new measurement name; `gptps_xport_reply` appends
`stderr_tail` / `stderr_tail_len` (an older-sized struct is still accepted).
`gptps_settings_get_info` now accepts any `struct_size` from the 1.0 layout up.

HAL ports add two functions: `gptps_hal_open_private` (`return fopen(path, "wb");`
is enough where files have no owners, `return NULL;` where there is no filesystem)
and `gptps_dl_error` (returning 0 is a complete implementation). A port that also
replaces the process executor now has a documented path: `-DGPTPS_EXEC_SOURCE`, and
`-DGPTPS_EXTERNAL_HAL` / `-DGPTPS_EXTERNAL_EXEC` for the amalgamation (docs/HAL.md).

Behaviour a host may notice:

- A `PROGRAM` job that never starts - its `work_dir` cannot be entered, the program
  is not found - now reports `start.error` with the OS error instead of an exit code
  (POSIX used to show it as `exit.code` 127), and logs one WARN per task type with the
  OS's reason. The status is still `GPTPS_E_TASK`.
- Windows: a relative `argv[0]` with a separator is now found under `work_dir`, as on
  POSIX, and a bare name is looked up in the `PATH` that `env` sets, if it sets one.
  Give an absolute path if you relied on the host's directory.
- Windows: the I/O caps are now enforced where the system can (Windows 10 1607 /
  Server 2016 and later), as one read+write figure per volume - the smaller cap; a type
  whose two caps differ logs one WARN saying so.
- POSIX: a `PROGRAM` that closes or redirects its stdout (`exec >>job.log 2>&1`, a
  daemon-style program) is no longer SIGKILLed 2 s after stdout EOF and reported as
  `GPTPS_E_TIMEOUT`. It runs until it exits, its deadline passes or it is stopped, and
  reports `exit.code` like any other program.
- POSIX: programs start with no signal blocked and none ignored, whatever the host's
  thread had - so a host that blocks SIGTERM for a `sigwait` thread no longer turns
  every `stop_grace_ms` into a silent SIGKILL.
- `GPTPS_SUBMIT_TIMEOUT_MS` now applies to `OOP` and `PROGRAM` jobs (it was dropped,
  silently), and MANUAL mode honours deadlines: `gptps_is_cancelled()` turns true
  once the deadline passes, and a body that returns late ends `GPTPS_E_TIMEOUT`.
- POSIX `PROGRAM` with `GPTPS_TASK_DIE_WITH_HOST`: each such job has one more child
  process of the host while it runs, a small watcher outside the job (GPTPS reaps it).
  A host with a `SIGCHLD` handler or process accounting will see it.
- Settings: `tasks.<name>.stop_grace_ms` and `tasks.<name>.stderr_tail_bytes` are now
  live settings and config-file keys, so a config file can set them.

### Added

- `gptps_retry`, a new add-on: retry rules by exit code, per task type or for every
  type. `GPTPS_RETRY_NEVER` dead-letters an item at once (`GPTPS_E_DENIED`) instead of
  spending its retries on a failure that cannot succeed; a wait holds the retry back
  (a licence server, say); `0` opts one task out of an all-tasks rule. A rule of its
  own for programs that never started (`gptps_retry_on_start_error`). Built on the
  observer and constraint seams, with no core change; past its bound of 4096 pending
  decisions it drops the oldest, counts it (`gptps_retry_forgotten`) and says so once.
- Windows graceful stop: `stop_grace_ms` sends Ctrl+Break to the job's own process
  group, with a host console or without one. A service host needs no setup: the job
  gets a hidden console of its own, and GPTPS attaches to it only for the moment of
  sending, under a lock, restoring the host's standard handles.
- The grace period covers the whole job: GPTPS waits until every process of the
  job's process group (Linux, macOS) or job object (Windows) has exited, so a launcher
  that dies at once does not cost its workers their clean-up. The job's stdout and
  stderr are read throughout, so cleaning up never blocks on a full pipe; its stdin
  is closed.
- `GPTPS_TASK_DIE_WITH_HOST`: a job is killed when its host process dies - crash or
  not - so a restarted host cannot run beside yesterday's job. A `PROGRAM` job is
  killed whole - its process group, a launcher's workers too, and its cgroup in
  cgroup mode - on every POSIX system, by a watcher process the job's leader reports
  to before anything runs (the host never writes to it, so a lost watcher cannot
  SIGPIPE the host; one lost while the job runs is said in one WARN per type). An
  `OOP` job uses `PR_SET_PDEATHSIG` on Linux and `PROC_PDEATHSIG_CTL` on FreeBSD,
  WARN elsewhere. Windows: always, through the kill-on-close job object - unless the
  program could not be put in one, which a WARN then says. Tested with a host that
  really crashes on Linux (`PROGRAM`, launcher, `OOP`) and Windows; FreeBSD shares
  the code but has no CI runner.
- `start.error` measurement and a WARN with the OS's reason for programs that never
  started; a dead letter carries the last attempt's measurements (`exit.code`,
  `start.error`, ...).
- Windows I/O caps through job-object I/O rate control (CI on Windows Server: 16 MiB
  took 31 ms uncapped and 4 015 ms capped at 4 MiB/s).
- The stderr tail crosses `gptps_xport` links, and the dashboard's recent list says
  why each job failed - exit code, signal or start error, and the last line of its
  stderr, with control bytes removed so a job's escape codes never reach the terminal.
- Tests: `test_program_stop` (graceful stop on timeout, cancel and shutdown; the
  whole job; noisy clean-ups; Windows with and without a console; dead-letter
  measurements; a host crashed on purpose), `test_io_cap_win`, `test_retry_forget`,
  and new cases in `test_program_launch`, `test_retry_addon`, `test_xport_measure` and
  `test_tui`.

### Fixed

- Windows: the environment block a program gets is now sorted, as Windows requires,
  and variable names compare ordinally ignoring case, as Windows compares them.
- Windows: one argument that is not valid UTF-8 no longer drags the rest of the
  command line into the ANSI code page; each argument is converted on its own.
- `gptps_xport_submit_ex` refused, and `gptps_xport_result_free` wrote past, a reply
  struct smaller than the current one; both now honour the caller's `struct_size`.

Found by a review of the whole project before 1.10.0, each with a test that fails
without its fix:

- Engine:
  - The starvation guard no longer stops all admission, silently, when the budget a
    waiting top item needs is held by running `GPTPS_TASK_SERVICE` instances, which
    never drain. It does not reserve for an item that cannot fit beside them (one WARN
    per task type says so). Every item a backfill passes is now charged a skip, not
    just the head of the queue, and the guard reserves for the highest-ranked skipped
    item that draining can make fit.
  - A dead letter's `stderr_tail` always belongs to the attempt that failed last; an
    attempt that wrote nothing leaves no tail, never an earlier attempt's.
  - A cancel issued before a job's deadline is `GPTPS_E_CANCELLED` even when its
    graceful stop ends after the deadline (it was reported `GPTPS_E_TIMEOUT`, then a
    second `FAILED`). The engine records which raised the stop first.
  - `GPTPS_TASK_DIE_WITH_HOST` was the same bit as `GPTPS_TASK_RETIRE_ON_OK` (0x2) in
    the unreleased ABI 2.8; it is 0x4. `test_abi` now checks that every flag family
    is disjoint and every appended block starts past the old struct's end.
  - `gptps_clone_task` keeps CPU/I/O caps, `stop_grace_ms` and `stderr_tail_bytes`
    set live on a type registered with an older, smaller `gptps_task_def`.
  - Each task setting key is applied by its own table row, so a key cannot be
    validated and accepted without taking effect.
  - An add-on that fails to load logs an ERROR with the reason: the OS's own message
    (dlerror, or the Windows error text and number) or the check that refused it.
  - Docs: the `gptps_cancel` / `gptps_shutdown` bound counts `stop_grace_ms`; the I/O
    cap help text (CONFIG.md, the dashboard, the example TOML) says Windows enforces
    them as one per-volume limit.
- POSIX executor and HAL:
  - Job cgroups are cleaned up: a stopped job is killed whole through its cgroup
    (`cgroup.kill`, or each listed process before Linux 5.14) before the cgroup is
    removed; one still held by a process a finished job left running is no longer
    leaked silently (one WARN; removed once empty).
  - `stop_grace_ms` is measured by the clock, so its bound holds on a busy host.
  - Auto-tune sizes to the cgroup the process is really in (`/proc/self/cgroup` and
    `mountinfo`, the tightest limit up the tree, v1 and v2): a systemd `MemoryMax=`
    or a container on a v1 host was sized from host RAM.
  - Settings save is durable: the new file and its directory are fsynced around the
    rename (F_FULLFSYNC on macOS).
- Windows executor and HAL:
  - Concurrent `PROGRAM` jobs no longer inherit each other's pipe ends: each child
    gets only its own three handles (`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`). A job could
    end 5-10 s late, or never see stdin EOF, while a sibling lived.
  - The console probe, the launch and the read of the host's stderr take the same
    lock as Ctrl+Break's `AttachConsole`: a job started while a service host stopped
    another could inherit that job's console, or its stderr.
  - If a stdin/stdout/stderr helper thread cannot start, the attempt fails
    `GPTPS_E_NOMEM` before the program runs (it could be reported a success).
  - The CPU cap and the CPU count cover every processor group: above 64 logical
    processors the cap was about 2x too loose and auto-sizing saw half the CPUs.
  - An unquoted argument ending in a backslash (`/out=D:\Reports\`) reaches the
    program unchanged; its trailing backslashes were doubled.
  - Paths are UTF-8 everywhere: the config file, settings save and reload, the save's
    temporary file, add-on paths (`LoadLibraryW`); a string that is not valid UTF-8 is
    still read in the ANSI code page. The save flushes the new file and renames with
    `MOVEFILE_WRITE_THROUGH`, so a power loss cannot leave an empty config.
- `PROGRAM` jobs: stdout past the 16 MiB result cap logs one WARN per task type
  naming the cap, only when the cap ended the attempt. On Windows a job with
  `stop_grace_ms` gets its Ctrl+Break and grace first.
- Config files may start with a UTF-8 byte order mark (PowerShell 5, older Notepad);
  the parser used to fail with "line 1: expected key = value". A save keeps the mark.
- Security: `gptps_settings_save` creates its temporary file private from the start
  (`O_EXCL`, mode 0600 whatever the umask; `CREATE_NEW` with no sharing on Windows).
  Under a group-writable umask another user could read the settings while they were
  written, or write into the file before it became the config, which can name
  add-ons to load. The config keeps its own owner and mode.
- Add-ons:
  - durable_queue: journal offsets are 64-bit on Windows too; past 2 GiB a failed
    fsync could truncate records that had already been acknowledged.
  - xport: `gptps_xport_open_ex` returns NULL with an ERROR when a worker's setup
    fails (it returned dead links); replies go out through an observer, so a
    `child_init` that sets the event callback no longer hangs every submit.
  - orch: a gate's task, payload and dependencies are freed once it is submitted;
    new `gptps_orch_discard_stalled`.
  - adapt: attempts that never started are not memory samples (they could shrink a
    declaration to about 1 MiB).
  - pool: `gptps_pool_close` is bounded by one shutdown grace, not one per shard, and
    refuses safely from a shard callback; new `gptps_pool_closing`. balance: no
    backlog is handed to a closing pool; it is DROPPED with `GPTPS_E_SHUTDOWN`.
  - sched: tenants past `max_tenants` share an overflow share (one WARN,
    `gptps_sched_fair_overflow`) instead of slot 0's; `gptps_sched_fair_weight`
    returns `GPTPS_E_FULL`; new `gptps_sched_task_tenant`.
  - tui (security): everything the dashboard shows but did not write - stderr,
    setting keys, values, defaults, descriptions, enum choices, task names, labels,
    the status line - is shown as printable, valid UTF-8 only. A fake UTF-8 lead byte
    could carry an ESC through, and setting values were printed raw.
  - tui: panes read the new copies in `gptps_setting_info` / `gptps_task_info`, so a
    task unregistered on another thread cannot free text the dashboard is drawing; an
    edit commits to the key it started on. The editors take whole UTF-8 characters
    (Windows: `ReadConsoleInputW`, so typing `à` no longer swallows the next key).
    The dead-letter view lists each letter's task, status and reason, and keeps the
    ones whose re-submit is refused, with the reason. Lines fit the terminal; `run`
    needs stdin on a terminal and never busy-spins.
  - wasm_exec: new `gptps_wasm_install_ex` passes the ctx, so in-process modules can
    be cancelled.
- Build, CI and release: `release.yml` runs the whole of `ci.yml` at the tag and
  publishes only when every job passed, Windows (mingw-w64, MSVC) and macOS
  included. MSVC compiles with `/utf-8`. The documented porting path builds:
  `-DGPTPS_EXEC_SOURCE`, no thread library or `-ldl` demanded of a port
  (`-DGPTPS_PORT_LIBS`), CI builds it with the freestanding stubs.
- Tests: on Windows, a program that ignores Ctrl+Break is ended when its grace runs
  out, with and without a host console; `GPTPS_TASK_DIE_WITH_HOST` is tested end to
  end for `OOP` jobs on Linux and with a really crashing host on Windows.
- Docs: the Readme says ABI 2.8 and introduces `gptps_retry`; ARCHITECTURE.md and
  the add-on README list every add-on; the xport and remote protocol descriptions
  are corrected.
- The header now says what the POSIX environment read cannot protect against: a
  host thread changing its own environment at the moment a job is started.

## [1.9.0] - 2026-11-16

### Upgrading from 1.8

No API changed incompatibly. The ABI is 2.7, additive over 2.6: `gptps_task_def`
appends `work_dir`, `env`, `stop_grace_ms` and `stderr_tail_bytes`; `gptps_event` and
`gptps_dead_letter` append `stderr_tail` and `stderr_tail_len`; and `GPTPS_M_EXIT_CODE` / `GPTPS_M_EXIT_SIGNAL` are new
measurement names with a new unit, `GPTPS_UNIT_CODE`. A consumer that checks a
measurement's unit against a fixed list should allow 5. On Windows, PROGRAM jobs are
now started with `CreateProcessW`: argv strings are read as UTF-8, and a string that
is not valid UTF-8 is read in the ANSI code page as before, so an ANSI argv keeps
working.

### Added

- `gptps_task_def.work_dir` and `env` for `GPTPS_EXEC_PROGRAM`, on POSIX and Windows:
  the directory a program starts in, and variables laid over the host's environment
  (`"NAME=value"` replaces or adds, a bare `"NAME"` removes). Both are copied at
  registration and kept by `gptps_clone_task`; an `env` entry with an empty name is
  refused with `GPTPS_E_INVAL`. A `work_dir` that cannot be entered fails the attempt
  as a program that cannot be started does.
- `exit.code` and `exit.signal` measurements on a PROGRAM job's FINISHED / FAILED: the
  exit status, or the POSIX signal that ended it, whenever the program ended on its
  own. Reported, not acted on: any non-zero exit is still `GPTPS_E_TASK`.
- `gptps_task_def.stderr_tail_bytes` (PROGRAM, POSIX and Windows): capture the
  program's stderr and hand back its last bytes (up to 64 KiB) on the attempt's FAILED
  event and on its dead letter, so each failure carries its own evidence instead of
  forty jobs' output interleaved on the host's stderr. All of it is read, so a chatty
  program never blocks. 0, the default, leaves stderr as the host's.
- `gptps_task_def.stop_grace_ms` (PROGRAM, POSIX): a job GPTPS has to stop (timeout,
  cancel, removal, shutdown) gets SIGTERM, up to this long to exit, then SIGKILL to
  its process group. Same status, still bounded. 0, the default, is the old instant
  SIGKILL. On Windows the job is still stopped at once, and the first attempt of the
  type logs a WARN saying so.
- docs/SECURITY.md: what happens to running jobs when the host dies, and a
  `child_setup` example with `PR_SET_PDEATHSIG` for Linux (with the `getppid()` check
  and the per-thread caveat).
- `test_program_launch`: working directory, environment, UTF-8 arguments, exit
  reporting, stderr tails and the grace period, run on Linux, macOS and Windows.

### Fixed

- Windows: PROGRAM jobs could not be given a working directory or environment, and
  a non-ASCII argv (a Turkish path, say) was mangled on any system whose ANSI code
  page could not represent it, because jobs were started with `CreateProcessA`.
- The header told hosts to call `setenv` from `child_setup`, which runs between
  `fork` and `exec` and must be async-signal-safe; `setenv` is not, and can deadlock
  the child of a threaded host. The docs now point to `work_dir` and `env`.
- `test_durable` no longer expects the journaling pump to have finished another
  submit while a thousand no-op tasks drain; it waits (up to 10 s) for one.

## [1.8.0] - 2026-11-14

### Upgrading from 1.7

No API changed incompatibly. The ABI is 2.6, additive over 1.7.0's 2.5:
`gptps_task_def` appends `cpu_max_millicpus`, `io_max_read_bps` and `io_max_write_bps`;
`gptps_submit_options` appends `deadline_in_ms` (with the `GPTPS_SUBMIT_DEADLINE` flag);
`gptps_sched_input` appends `deadline_ms`, `gptps_constraint_input` appends
`deadline_ms` and `now_ms`, and `gptps_dead_letter` appends `options`; `GPTPS_M_CPU_THROTTLED_MS` is a new measurement name. Two
add-ons are new: `gptps_sched` and `gptps_adapt`; `gptps_durable_queue` adds
`gptps_dq_submit_ex` and `gptps_dq_submit_batch_ex`; `gptps_pool`, `gptps_orch`, `gptps_balance`
and `gptps_xport` add options-taking submits, and `gptps_balance_config` appends `flags`. Two changes can need a change in a host:

- **Every task type has three more settings**: `tasks.<name>.cpu_max_millicpus`,
  `.io_max_read_bps` and `.io_max_write_bps`. A host that counts a task's settings, or
  defined per-task settings of its own under those leaves (refused now with
  `GPTPS_E_DUP`), sees the difference.
- **A cap that cannot be enforced logs once.** A task that asks for a CPU or I/O cap
  where nothing can hold it gets one `GPTPS_LOG_WARN` per cap through the log sink.

### Added — CPU and I/O caps for process jobs

- `def.cpu_max_millicpus` holds an `OOP` or `PROGRAM` job to a CPU rate (1000 = one CPU;
  throttled, never killed), `def.io_max_read_bps` / `def.io_max_write_bps` to a
  block-device bandwidth on each device. Read at submit, like `default_cost`, and live
  as per-task settings. Enforced as `cpu.max` / `io.max` on the job's own cgroup in
  cgroup mode, and the CPU cap through the job object's hard CPU-rate limit on Windows.
  A job's cgroup is now made for any of the three caps, not only a memory cap: a parent
  that delegates `cpu` but not `memory` still holds a CPU cap, and the memory cap falls
  back to `RLIMIT_AS` as before.
- **Never silent, never fatal.** Where a cap cannot be held (no cgroup, a controller not
  delegated, macOS, Windows' I/O) the job runs and the log sink is told once per cap per
  task type. Where the CPU cap is held by a cgroup, `FINISHED` / `FAILED` carries
  `cpu.throttled_ms` - how long the cap held the job back.
- Ignored for in-process tasks, as `child_setup` is.

### Added — a due time, for deadline-aware ordering

- `GPTPS_SUBMIT_DEADLINE` + `deadline_in_ms` give an item a due time, which the core
  turns into `deadline_ms` on the scheduler and constraint inputs (on the clock of
  `enqueue_ms` and `gptps_now_ms`). It belongs to the item, so a retry keeps it. The
  core acts on none of it: nothing is reordered, cancelled or dropped for being late
  unless a scheduler or a constraint says so. Before this a deadline had to be smuggled
  in the payload.

### Added — `gptps_sched`: EDF, aging, weighted fair share, shed-late

- Three orderings for the scheduler seam - earliest deadline first, priority with
  aging (stable scores, nothing starves), and start-time fair queuing between tenants
  with weights and no banking for idle tenants - and a shed-late constraint that
  dead-letters work past its due time plus a grace. The orderings take the seam only if
  it is free (`GPTPS_E_BUSY` otherwise), as add-ons must.

### Added — `gptps_adapt`: memory declarations from evidence

- On the observer seam: per task type, the largest measured `mem.peak` (in one method)
  and the cap hits become a suggested `mem_bytes` - peak plus headroom after enough
  samples, or growth from a declaration that was hit, at once. `gptps_adapt_apply`
  writes it to the task's setting; `auto_apply` does so as it changes. The core still
  never acts on a measurement.

### Added — submit options in the durable queue

- `gptps_dq_submit_ex` and `gptps_dq_submit_batch_ex` journal the submit options with
  each record, so work recovered after a restart keeps its priority, failure policy,
  timeout and due time. Before this a journaled item could carry none of them, so
  durable work dropped out of deadline ordering altogether. The due time is journaled on
  the wall clock and turned back into time remaining at recovery; one that passed while
  the host was down comes back due now. The options travel as a new marker record type
  written in the same fsync as the work: a journal without them recovers as before, and
  an older build skips them and recovers the work without its options.

### Added — submit options through pool, orch, balance and xport

- Work routed through the composition add-ons can now carry `gptps_submit_options`, so
  a due time reaches whichever engine runs it: `gptps_pool_submit_ex` /
  `gptps_pool_submit_keyed_ex`, `gptps_orch_after_ex`, `gptps_balance_submit_opts` and
  `gptps_xport_submit_opts` / `gptps_xport_submit_async_opts`. Where work waits inside
  the add-on before an engine gets it - a gate in `orch`, the router queue in
  `balance` - the due time counts from the add-on's call and the engine is told what
  is left of it. `GPTPS_BALANCE_BY_DEADLINE` (a new `flags` field appended to
  `gptps_balance_config`) orders the router's own queue by due time. xport's request
  frame grows by the options; both ends are the same binary, as before.
- `gptps_balance_open` accepts a config struct from before `flags` was appended: it
  used to require `struct_size >= sizeof`, which would have refused every caller
  compiled against an older header.

### Added — dead letters keep their submit options

- `gptps_dead_letter.options` holds the per-submit options an item was given -
  exactly the `GPTPS_SUBMIT_*` its submit applied, with what it ran under, and its due
  time as what is left at the drain - ready to pass to `gptps_submit_ex`. A
  dead-letter drain used to hand back only the task and payload, so a re-drive lost
  the item's priority, policy, timeout and due time.
- The dashboard's dead-letter re-run uses them (except a due time that has passed:
  the operator asked for the work to run). `gptps_tui_add_task_ex` binds a hotkey that
  submits with options, the due time counting from each press.

### Fixed — admission with a scheduler installed was super-linear

- With any scheduler hook installed, the engine rescored and re-sorted every waiting
  item on every admission pass, under its lock, and found an item's place in the queue
  by walking it whenever many items had different scores - which a deadline-first
  ordering always produces. Draining a backlog cost O(n^2): measured with EDF, 20 000
  items took 1.4-6 s and 40 000 took 15-22 s. Two changes make it linear:
  - **`GPTPS_SCHED_STABLE`**, a new `gptps_set_scheduler_ex` flag: a hook whose score
    for an item never changes while it waits is asked once - when the item enters the
    queue, and for what is already queued when it is installed - never per pass. EDF,
    aging and fair share in `gptps_sched` all set it.
  - **The queue is indexed by a balanced search tree** threaded through its items,
    replacing a 32-entry cache of equal-score runs: an insert or removal is O(log n)
    for any mix of scores, and a bounded engine still allocates nothing for it.

  Now EDF drains 160 000 items in about a third of a second. `sched_perf`, a complexity
  gate like `admission_perf`, keeps all three orderings linear.
- Installing, replacing or releasing a scheduler now re-keys the work already waiting.
  Before, a released hook's scores stayed on the queued items until they ran.

### Added — tests for what had none

- The I/O cap: `cgroup` now checks, from inside a capped job, that its own cgroup holds
  the `io.max` limits it was given. Nothing tested the I/O cap before.
- `gptps_adapt` with external-program jobs (`adapt_program`), so on Windows too, and its
  "never mix methods" and cap-hit branches.
- Fair share at depth (300 items, strict round robin), with more tenants than its table
  holds, and every `gptps_sched` ordering on a threaded engine (for ThreadSanitizer).

### Added — a Windows CPU-cap test

- `cpu_cap_win` runs the same CPU-bound program uncapped and capped at 100 millicpus,
  and checks that the job object actually throttled it.

### Changed

- `gptps_define_task_setting` refuses every built-in per-task leaf from the same table
  the engine registers them from, rather than a hand-kept copy of it.

## [1.7.0] - 2026-10-07

### Upgrading from 1.6

No API changed incompatibly. The ABI is 2.5, additive over 1.6.0's 2.4: `gptps_event`
appends `reserved`, `measures` and `n_measures`; `gptps_measure`,
`gptps_event_measure` and the `GPTPS_EV_SAMPLE` kind are new, and so are
`gptps_stats_measure_*`, `gptps_stats_open` and `gptps_xport_submit_ex`,
`gptps_xport_submit_async_ex` and `gptps_xport_result_free` in the add-ons. Three
changes can need a change in a host:

- **An observer must ignore an event kind it does not know.** `GPTPS_EV_SAMPLE` is
  new, and an engine emits it only once the host sets `measure.sample_ms`, so a host
  that never turns sampling on never sees it. One that does must first check that its
  observers - and the add-ons it loads - do not treat every kind they do not name as
  an ending or a failure.
- **`[measure]` is one of the engine's own tables in a config file.** A key under it
  that the engine does not have fails `gptps_open`, as one under `[limits]` does. A
  host that kept settings of its own under `measure.` moves them to a table of its own.
- **A process job holds one more pipe while it runs.** Each `GPTPS_EXEC_OOP` and
  `GPTPS_EXEC_PROGRAM` attempt on POSIX opens two more descriptors, close-on-exec, for
  its child's report (see "Changed"). They count against the process's descriptor
  limit; an attempt that cannot have them fails with `GPTPS_E_IO`, as when its other
  pipes cannot be made.

### Added — measurements: what a process job actually used

- **Every attempt of an `OOP` or `PROGRAM` job reports what it used.** Admission counts
  what a task declares, and until now a host had to measure its jobs itself to know
  whether the declaration was right. The executors collect each job's process when it
  ends, so the operating system hands GPTPS - and only GPTPS - its peak memory, CPU time
  and I/O. Each attempt's `FINISHED` or `FAILED` now carries them in
  `gptps_event.measures`, next to the declaration in `mem_bytes`, as `gptps_measure`
  entries: a name (`mem.peak`, `cpu.user_ms`, `cpu.sys_ms`, `io.read_bytes`,
  `io.write_bytes`, `mem.cap_hit`), a value in the name's fixed unit, a kind that says
  how values combine, and the method that measured it. `gptps_event_measure(ev, name)`
  finds one and checks `struct_size` for you. An ERP night window can print "MRP:
  declared 24 GB, peaked at 19.3 GB" and tighten its declarations from evidence.
- **The method travels with every value, because one name measures differently by
  platform.** In cgroup mode the job's own cgroup (`memory.peak`, `cpu.stat`,
  `memory.events`: the whole job, resident memory), read only once the job's process
  has said it joined it; without a cgroup, `wait4()`'s rusage on Linux, macOS and the
  BSDs (the largest single process's resident peak and CPU; block I/O on Linux, where
  task I/O accounting exists, ahead of the cgroup's `io.stat`, which misses writes
  still in the page cache); on Windows the job object (the whole process tree,
  **committed** memory, all I/O), or the program's process handle without one.
  `mem.cap_hit` comes only from cgroups: `RLIMIT_AS` records nothing, and Windows'
  memory-limit notifications are not guaranteed to arrive. What a platform cannot
  measure is absent, never estimated, and a Windows job figure of 0 where its program's
  own is above 0, or a committed peak of 0, is not reported as one.
- **A copy of the host is never reported as the job.** A PROGRAM job starts as a fork
  of the host, and Linux carries that copy's resident high-water mark across exec into
  `ru_maxrss`. Just before exec the process reads the most that mark can be (`VmHWM`
  and the exact `smaps_rollup` size) and reports it to the executor, which reports a
  program's `mem.peak` only above it: a program smaller than its host has none outside
  cgroup mode, which measures every program exactly. An OOP job's process is a fork
  of the host for its whole life, so its resident figures carry their own methods,
  `rusage.host_fork.resident` and `procfs`/`libproc.host_fork.resident`. A program is
  sampled only once it has exec'd. On the BSDs, where whether exec starts the count
  afresh is not checked, a program's `mem.peak` is not reported.
- **Sampling, opt-in.** `measure.sample_ms` (config `[measure] sample_ms`, default 0 =
  off) makes a running process job emit `GPTPS_EV_SAMPLE` events with its current
  memory (`mem.current`), between its `STARTED` and its end, on the thread running it.
- **Aggregation and transport.** `gptps_stats` folds measurements per task type and for
  the engine into rows keyed by name and method (`gptps_stats_measure_get`, `_count`,
  `_at`, `_merge`), in fixed memory, counting what it cannot fold in the counters' new
  `measures_dropped`; `gptps_stats_measure_fold` and `gptps_stats_open` aggregate
  measurements that arrive any other way. `gptps_xport` replies carry the measurements
  of an item's last attempt back from the worker process (`gptps_xport_submit_ex`,
  `gptps_xport_submit_async_ex`, `gptps_xport_result_free`). `gptps_balance` forwards
  them with each event, and the dashboard shows each task's measured peak.
- **The rules are written down:** [`docs/MEASUREMENTS.md`](docs/MEASUREMENTS.md) is the
  design record - report and never act, measured or absent, the method on every value,
  fixed units, nothing allocated, an open vocabulary add-ons extend under their own
  namespace, and anything that costs opt-in - with the vocabulary, the methods by
  platform, and how to add a measurement without touching the event, the stats add-on
  or the transports.
- **The edge-AI demo** reports each job's measured peak next to its declaration: in the
  synthetic night every job peaked about 17 MB under what it declared, and the runaway
  at 98 of its 100 MB, where its cap stopped it. Its smoke test's jobs now take 128 MB,
  well above what the host itself holds even under a sanitizer, so their peaks are
  the programs' own.
- **`[measure]` is one of the engine's own tables in a config file:** a key it does
  not have (`[measure] sampl_ms`), or a table name a letter off (`[measures]`), fails
  `gptps_open` with a suggestion, as in `[limits]`.

### Changed

- **The POSIX executors reap with `wait4()`** where the system has it (Linux, macOS, the
  BSDs), for the child's resource usage; `waitpid()` elsewhere. `test_exec_faults` now
  wraps `wait4`, and checks in each of its runs that an attempt is measured (its CPU
  time) exactly when the executor collected its child itself.
- **Each forked child reports how it started, on a pipe of its own.** Both POSIX
  executors open one more close-on-exec pipe per job, above fd 2, on which the child
  says whether it joined its cgroup and, for a program, its high-water mark just
  before exec. A failure to create it fails the attempt with `GPTPS_E_IO`, like the
  executors' other pipes; a child that cannot write to it exits, as when its result
  cannot be written. The files the executors read to measure are opened close-on-exec.
- **An observer that does not know an event kind must ignore it.** `GPTPS_EV_SAMPLE` is
  emitted only when the host turns sampling on, so no existing observer sees it unless
  asked; the edge-AI demo and the dashboard, which treated or logged any other kind,
  now ignore it.

### Added — an edge-AI demo: admission against a board's shared memory

- **`examples/edge_ai/`: several AI jobs on one board's memory.** On a Jetson the CPU and
  the GPU share one pool of DRAM. A detector, a segmenter, a small LLM and a few
  classifiers started together can need more of it than the board has, and the kernel's
  OOM killer then ends one of them. `edge_admission`, a host on the public API only, reads
  a jobs file - a name, a declared peak, a share of a resource named `gpu`, a timeout,
  retries and a command on each line - and registers each job as a PROGRAM task, its
  peak as `default_cost.mem_bytes`. GPTPS starts a job only when its peak fits
  `limits.max_memory_bytes` (`--budget-mb`, what the board can spare) and its share fits
  the `gpu` budget (`--gpu-slots`), and queues the rest. A failure is retried, then
  dead-lettered, and a job that outgrows its declaration is capped, alone. The report
  gives each job's start and end, its attempts and how it ended, and the declared memory
  in flight against the budget. `--naive` starts every job at once without GPTPS, and
  reports which jobs were killed, by what signal, and how many the kernel OOM-killed.
- **It runs anywhere.** `fake_infer` stands in for a model: it takes and touches N MB,
  holds it, and can fail its first attempt or keep allocating. `jobs.txt` is a night of
  eight such jobs that declare 2.5 times a 768 MB budget, one flaky and one a runaway.
  `run_demo.sh` builds the demo and runs both modes in a container with 1 GB of memory
  and no swap, so the naive run's OOM kills land in the container. Without Docker it
  offers GPTPS mode on the host, and runs naive mode there only with `--unsafe-host`. In
  the run the README shows, GPTPS mode finished seven of the eight jobs, the flaky one on
  its retry, and dead-lettered the runaway, with at most 660 MB declared in flight; naive
  mode finished four, and the OOM killer took three.
- **What it does not fix, said in its README:** a single model too big for the board,
  which GPTPS refuses at submit with `GPTPS_E_BUDGET` but cannot make fit, and GPU memory
  too fragmented for CUDA to find a contiguous block while tegrastats shows RAM free. The
  README also says that without `GPTPS_CGROUP_PARENT` the cap is `RLIMIT_AS`, which
  CUDA's start-up reservation of address space does not fit, so real CUDA jobs need the
  cgroup mode, and how to set that up. `jobs.jetson.txt` is a template for real jobs,
  with `mem_mb` left to be measured with tegrastats. Nothing was run on a Jetson.
- **The `example_edge_ai` test** (Linux) runs a tiny night in about 0.2 s, with neither
  Docker nor cgroups, and checks that the normal jobs finish, the flaky one after a retry,
  the runaway as a dead letter stopped by its cap, a job too big for the budget refused,
  and the declared memory in flight within the budget. `fake_infer` is built without
  sanitizers, since their start-up reservation of address space cannot fit under
  `RLIMIT_AS`. The test forks, so the s390x leg leaves it out and the `hal_sim` job runs it
  paced, with the other tests about child processes (`docs/HAL.md`).

### Documentation

- **What 0 means, key by key.** In `gptps_config` and its `limits`, 0 always means not
  set: the config file's value, or the default. In the file and in a live
  `gptps_settings_set`, 0 is a value, and what it means depends on the key: auto for
  the worker count and the memory budget, no limit for the intake depth, the dead
  letters and a task's timeout, wait forever for the shutdown grace, strict priority
  order for the scheduler's reservation, the classic engine for `bounded.max_items` -
  and none at all for a resource's budget, which refuses work that costs any of it
  rather than pause it. `docs/CONFIG.md` now opens with a table of every key whose 0 is
  special, built from the settings registry's own descriptions, so the
  `config_reference` test fails if the table and the code disagree. Eight
  descriptions now say what their 0 means, where they did not: a task's `max_retries`,
  `retry_backoff_seconds` and `mem_bytes`, its cost of a named resource, a resource's
  budget, bounded mode's `max_payload_bytes` and `max_result_bytes` (only an empty one
  fits), and the file's `max_memory_gb`. The dashboard and
  `gptps_settings_get_info` show the same text. `gptps.h` states the rule at
  `gptps_limits`, and the Readme points to the table.

## [1.6.0] - 2026-10-04

### Upgrading from 1.5

No API changed incompatibly. The ABI is 2.4, additive over 1.5.0's 2.3:
`gptps_config` gains the bounded-mode fields (`max_items`, `max_payload_bytes`,
`max_result_bytes`) and `max_dead_letters` and `shutdown_grace_ms`, with
`GPTPS_LIMIT_NONE`; `gptps_config_check` and `gptps_settings_set_ex` are new. Ten
changes can need a change in a host. The first three are about the config file, the
last four about the `durable_queue` add-on:

- **A config file with a mistake in it fails `gptps_open`.** 1.5 used what it
  understood and dropped the rest without a word: a misspelt key, a line it could not
  read, a value of the wrong type. Each is now an error. The open returns
  `GPTPS_E_CONFIG`, and the log names the file, the line and the key. Open each file
  you deploy once with this release before you ship it. The file is held to TOML's
  rules where 1.5 bent them: a quoted number, `"4"`, is a string and no longer passes
  for a number; a backslash in a string must be written `\\`; a control character in
  a string must be escaped; a file whose lines end in CR alone is refused, where 1.5
  read it as one line.
- **An add-on in `addons` that does not load fails the open.** 1.5 logged it and opened
  without the add-on.
- **`gptps_settings_save` edits the file instead of rewriting it.** It writes the values
  set live and leaves every other line as it was. Saving to a new path copies the
  loaded file with those changes, and with the engine's own value in place of any it
  refused. A host that saved to dump every setting gets only the changed ones;
  `gptps_settings_count` and `gptps_settings_get_info` still enumerate them all.
- **Some out-of-process tasks end with a different status.** Each was a bug, fixed
  below, but a host sees the change:
  - A PROGRAM task whose stdin cannot be written, for a reason other than the program
    closing it, fails with `GPTPS_E_IO`, on POSIX and Windows. 1.5 closed stdin and
    reported what the program made of the part it had, often `GPTPS_OK`.
  - On Windows, a PROGRAM task whose stdout cannot be read to its end fails with
    `GPTPS_E_IO`. 1.5 reported the part it had read, often as `GPTPS_OK`.
  - An OOP task whose child cannot write its whole result fails, with
    `GPTPS_E_TASK` or `GPTPS_E_IO`, where 1.5 could report a `FINISHED` carrying the
    wrong bytes.
  - A PROGRAM result of exactly 16 MiB is returned, where 1.5 failed the task with
    `GPTPS_E_IO`. A byte more still fails.
  - In a host that closed its standard descriptors, as a daemon does, an OOP task that
    prints now returns its result, where 1.5 failed it with `GPTPS_E_IO`. Such a host
    needs two free descriptors above fd 2 for each OOP task it starts: without them
    the attempt fails with `GPTPS_E_IO`, where 1.5 ran a task that printed nothing.

- **A task type is there for other threads once its registration returns.**
  `gptps_register_task`, and `gptps_clone_task`, which calls it, take the name at once:
  another registration of it gets `GPTPS_E_DUP`. Until the call returns, the type's
  settings are still being added, and every call from another thread that names the
  type treats it as absent: a submit, a pause, a change of its priority or costs, a
  clone from it and its unregister return `GPTPS_E_NOTFOUND`; `gptps_task_exists`
  returns 0; `gptps_task_count` and `gptps_task_get_info` leave it out. In 1.5 they
  all found it from the start, and an item could run before its settings existed. A
  host that registers on one thread and uses the type from another should do so once
  the registration has returned. On the registering thread - in an add-on's watcher
  that hears the type's file values - the type is there, but removing it returns
  `GPTPS_E_BUSY`.
- **Out of memory is `GPTPS_E_NOMEM`, from the call that ran out.** 1.5 went on without
  what it could not allocate, or reported something else. A host that reads
  `GPTPS_E_CONFIG` as "fix the file", or takes `GPTPS_OK` from a setup call as final,
  should make a call refused with `GPTPS_E_NOMEM` again:
  - `gptps_open` and `gptps_open_ex` fail where 1.5 opened an engine without one of its
    own settings, or without the config path that save and reload default to.
  - `gptps_register_task`, `gptps_define_resource` and `gptps_define_task_setting`
    return `GPTPS_E_NOMEM` and have changed nothing, where 1.5 returned `GPTPS_OK`
    without some of the settings they make. For an enum whose choices could not be
    copied, `gptps_define_task_setting` and `gptps_define_global` return it where 1.5
    returned `GPTPS_E_CONFIG`.
  - `gptps_settings_save` returns it, and writes nothing, when memory runs out reading
    the file it edits - or, for a new path, the loaded config file it copies.
  - `GPTPS_E_CONFIG` and `GPTPS_E_IO` from `gptps_open`, `gptps_open_ex`,
    `gptps_settings_reload` and `gptps_settings_save` no longer cover memory running
    out. It is `GPTPS_E_NOMEM` even when the file has mistakes of its own, which the
    call made again reports; nothing is logged about the file until then.
  - `gptps_dead_letter_drain` can return fewer than `gptps_dead_letter_count` said: it
    stops at a dead letter whose task name it cannot copy and leaves the rest
    retained for the next drain, where 1.5 handed it to the callback named `"?"`.

- **`gptps_dq_open` returns NULL where 1.5 lost records.** It does so for a journal it
  cannot read - one that exists but will not open for reading, or a read that fails -
  and for a journal cut short by damage when no copy of it can be made. 1.5 opened,
  and the compaction an open runs rewrote the journal without every record it had not
  read. The journal is now left as it was: retry once the cause is gone. A failed
  open now unregisters the observer it registered, so, like
  `gptps_register_observer`, call it before the engine runs work.
- **A failed durable call can break the queue.** A submit, batch or retraction that
  returns `GPTPS_E_IO` now returns only once its write is durably cut back out of the
  journal, so that it cannot come back. If even that fails, the queue writes nothing
  more: every durable call returns `GPTPS_E_IO`, and an error goes to the log sink,
  until `gptps_dq_compact` returns `GPTPS_OK`. A host whose retries on `GPTPS_E_IO`
  keep failing should try a compaction. 1.5 went on writing.
- **`gptps_dq_compact` returns `GPTPS_E_IO` when it cannot sync the journal's
  directory** after putting the new journal in place, and so does the drain's
  `*out_compact`. Until a sync of the directory succeeds, durable calls wait for one,
  and fail with `GPTPS_E_IO` if it fails. 1.5 ignored the failure. A directory that
  cannot be synced at all - one the process may write but not read, or on a file
  system with no fsync for a directory - is not a failure: there the queue carries on
  as 1.5 did.
- **`gptps_dq_open` treats two more kinds of record as damage, and `GPTPS_E_FULL` from
  a durable submit has a second meaning.** A record that verifies but that no writer
  makes - a submitted record numbered at or below one before it, or any record
  numbered past 2^63-1 - is skipped, the journal copied aside and a warning logged, as
  for other damage; 1.5 applied it, and lost other records' verdicts (see "Fixed").
  A journal holding a record or marker numbered exactly 2^63-1 leaves the queue no
  number to give: `gptps_dq_submit` and `gptps_dq_submit_batch` return `GPTPS_E_FULL`
  and write nothing, for as long as that queue is open, and the open logs a warning.
  1.5 numbered on past it. From these calls `GPTPS_E_FULL` otherwise means what it
  means from `gptps_submit` - a bounded engine with every item in use, or the intake
  full - which a retry can get past. The new one lasts, so a host that retries on
  `GPTPS_E_FULL` should bound its retries. Only a damaged journal gets there; an open
  after that record has closed and been compacted away clears it.

### Added — bounded mode: no allocation once work starts (ABI 2.4)

- **`gptps_config.max_items`, `max_payload_bytes` and `max_result_bytes`.** With
  `max_items` set, the first submit that names a registered task allocates the
  engine's whole working set, and the work path neither allocates nor frees after it:
  - items come from a fixed pool, each with its own payload slot and named-resource
    snapshot slot;
  - the handle index is made at its final size and never rebuilt;
  - each executing thread owns one result buffer;
  - the callback-thread records are made in advance.

  Every operation's cost is then bounded by the configured maxima. A full engine
  answers `GPTPS_E_FULL`. A payload or a `gptps_result_set` past its maximum is
  `GPTPS_E_INVAL`. Setup that would allocate is `GPTPS_E_BUSY` after the seal, and
  process-based task kinds are refused, since starting a process allocates by nature.
  A submit that names no registered task seals nothing, so a typo in the first one
  does not end setup. For a static arena, the seal took 339 bytes per item at 256
  items (64-byte payloads, 32-byte results, two named resources). Measured against
  the classic mode, with both limited to 4,096 items: latency is the same, one
  producer is 5-10% faster, and four producers are 5-10% slower, because the pool has
  its own lock. `max_items` is a `uint64_t` so that it grows `gptps_config` on every
  ABI: a caller built against an older header never appears to have set it.
  `docs/BOUNDED.md` has the rules, sizing and speed.
- **`tests/test_bounded.c` holds it to that.** A counting allocator drives a sealed
  engine through the work path, in MANUAL and THREADED mode: payloads, results,
  retries, backoff, a deadline, dead letters and their drain, eviction, named
  resources, a constraint that defers, cancels, settings writes, and a full pool and
  its reuse. It fails on any allocation or free after the seal. Removing any one of
  the pool, the result buffer, the snapshot slot, the callback records, the fixed
  index, the drain's skip of name copies, or a setup refusal makes it fail.
  - Writing it found two bugs before they shipped. The dead-letter drain copied every
    item's name. Those copies are needed only so a callback can unregister the task
    type, which a sealed engine refuses, so the drain no longer makes them there.
    And a pooled item went back to the pool without its name copy, which leaked.
  - As an experiment, the whole suite was run with every engine made bounded. Of 74
    tests, 50 passed, and each of the 24 that failed stopped at a documented refusal.

### Added — the dead-letter cap and the shutdown grace at open (ABI 2.4)

- **`gptps_config.max_dead_letters`, `gptps_config.shutdown_grace_ms` and
  `GPTPS_LIMIT_NONE`.** A host that configured through `gptps_open_ex` could not set
  either limit at open. Neither was in `gptps_limits`, where 0 means "not set", while
  for these two 0 already means something - keep every dead letter, wait forever -
  and the defaults are 1024 and 30000 ms. Only a config file or a live
  `gptps_settings_set` reached them. In the report, 5,000 failures overnight left
  1,024 dead letters, and the other 3,976 were evicted, counted only in
  `stats.dead_letters_evicted`; the new test measures the same.
  - The two `uint32_t` fields are appended to `gptps_config`, after the bounded-mode
    ones. 0 means not set: the default, or the config file's value.
    `GPTPS_LIMIT_NONE` (`0xFFFFFFFFu`) means no limit, and becomes the 0 the settings
    and the file use for it. Any other value is the limit. So the struct cannot ask
    for a limit of exactly 4,294,967,295, which no host could reach: that many dead
    letters would need over 890 GB on x86-64, at 208 bytes an item before its payload,
    and that grace is 49.7 days. The setting and the file still take the number.
  - An explicit value wins over the config file, as `cfg.limits` does, and the file's
    value is still checked. A live set or a reload changes either one as before.
  - They are read only when `struct_size` covers them, so a caller built against an
    older header has neither. Two `uint32_t` grow `gptps_config` by 8 bytes on every
    ABI checked (from 72 to 80 bytes on x86-64, from 48 to 56 on i386), and
    `tests/test_abi.c` asserts that each field appended to it starts at or past the
    size of the struct before it.
  - `gptps_limits` could not take them. `gptps_config` embeds it by value with fields
    after it, so a field appended to it would move `mode` on i386 Linux, and on 64-bit
    and the other 32-bit ABIs land in its 4 bytes of tail padding, where
    `limits.struct_size` cannot tell an older caller's leftover bytes from a value. A
    note in `gptps_limits` now says where the two limits are, and why.
  - A bounded engine with no cap keeps every dead letter until the pool is full, and
    `gptps_submit` then returns `GPTPS_E_FULL` until a drain frees them.
    `docs/BOUNDED.md` says so.

  Reported by @nightops00dev in #15.
- **`tests/test_open_limits.c`** checks the defaults, explicit values,
  `GPTPS_LIMIT_NONE`, an older caller whose struct ends at `max_result_bytes` with
  garbage after it, the struct against the file both ways, a live set and a reload
  afterwards, and a bounded engine. It runs the report's night: 5,000 failures keep
  1,024 dead letters and evict 3,976 by default, and keep all 5,000, oldest first, with
  `GPTPS_LIMIT_NONE`. With an explicit 30 ms grace, shutdown cancels a running body;
  with `GPTPS_LIMIT_NONE`, it waits for the body to finish. Each of ten deliberately
  broken builds fails it: one reads the struct without its size check, one stores
  `GPTPS_LIMIT_NONE` as itself, one lets the file win, and so on.

### Added — a conformance test for the HAL, and a HAL that takes every freedom it allows

- **`tests/test_hal_conformance.c` holds a HAL to its contract.** It has 37 checks:
  - the clock never decreases, on any thread, and runs at the rate of real time,
    measured against `time()`;
  - mutual exclusion;
  - waits lose no wakeup, and a broadcast wakes every waiter;
  - timed waits neither oversleep nor spin, for every timeout the core can pass;
  - acquire/release message passing;
  - the fork generation and thread ids;
  - dynamic loading and the atomic replace.

  CTest runs it against the HAL of every build, and a port built with
  `-DGPTPS_HAL_SOURCE` runs the same file. CI's freestanding job runs it against the
  stub in a MANUAL-only profile, where `--freestanding` declares what the stub lacks
  and each skipped check says what stops working without it. Ten deliberately broken
  POSIX HALs each fail it at the check named for what was broken: a clock in ticks
  instead of milliseconds, a broadcast that wakes one waiter, a wait that spins, a
  mutex that does nothing, and six more. A HAL whose acquire/release are plain
  accesses passes on x86, as it must, and fails under ThreadSanitizer, which CI runs
  it under.
- **`tests/hal_chaos.c`: the suite on the weakest HAL the contract allows.** It takes
  every freedom the contract leaves a port, often:
  - waits that return without a signal;
  - timed waits that return early, or a clock step late;
  - signals that wake every waiter;
  - a clock that moves in 16 ms steps;
  - locks that yield first, and threads that start late.

  The suite passes on it, except the three `*_perf` timing gates: they time a
  curve on the HAL's own clock, which this HAL coarsens and perturbs on purpose, and
  one failed that way on a loaded run. CI's new `hal_chaos` job leaves them out and
  runs everything else with a new seed each time. With the conformance test, that
  checks both sides of the contract: a HAL keeps it, and the core needs nothing more.
- **`docs/HAL.md`** gives the contract clause by clause, with why the core needs each
  clause and the check that holds a HAL to it. It also lists what the test cannot
  show: memory ordering on x86, wall-clock steps, a failed thread start.

### Added — a simulation HAL: a schedule is a seed, and a failure replays

- **`tests/hal_sim.c` makes the interleaving of threads a function of a seed.** Every
  engine thread is a real OS thread, but only one runs at a time. At each HAL call, and
  at each pthread, sleep and `clock_gettime` call of the add-ons and tests, a PRNG
  seeded from `GPTPS_SIM_SEED` picks the thread that runs next. Time is virtual: when
  every thread waits, the clock jumps to the earliest deadline, so a 30 s shutdown
  grace costs nothing and a timeout fires at the same point of the schedule every run.
  A deadlock, or a HAL contract broken on the spot, is reported with each thread's
  state and last call instead of hanging. At exit it prints the seed and a hash of
  every decision it made, and the same seed and CPU count print the same hash. A
  forked child runs on real time, so from a run's first fork on the clock keeps to
  real time too, and the exit line says such a run may not replay. It passes the
  conformance test except the check that the clock keeps to real time; with
  `GPTPS_SIM_PACE=1`, which paces a run from the start, it passes that one too.
  `docs/HAL.md` says how to replay a seed and search many, and which tests cannot run
  on it, and why.
- **CI's new `hal_sim` job** builds the suite on it and runs it on three seeds a run,
  from the run number, with the CPU count pinned to 4. The conformance test and the
  tests about child processes run in a second step, paced from the start. The first
  step leaves out the `*_perf` gates and the two benchmarks, which time a clock that
  is virtual here: on a seed that switches threads at every point, `gptps_bench_pool`
  took 71 to 87 s, against its 60 s timeout. It runs `stress_api` for one 1.5 s round,
  with its seed pinned to the simulation's: until a round forks, its 1.5 s are
  virtual, and the default six rounds ran past the test's 120 s timeout on such a
  seed.
- **`orch` failed now and then: the test raced its own worker.**
  `check_unsatisfiable_gate` submits a dependency, then makes a gate on it with
  `gptps_orch_after`. If a worker ran the dependency in between, `gptps_orch_after`
  took its documented fast path: with every dependency already terminal, it submitted
  the gated task, `no_such_task`, at once and returned the engine's
  `GPTPS_E_NOTFOUND`. The engine was right, but the test counted that as a failed
  check without saying which, so all it showed was an occasional
  `1 orch check(s) FAILED`. On a loaded machine that was 12 of 200 runs under
  ThreadSanitizer and 2 of 300 of a RelWithDebInfo build, and every run with a 50 ms
  pause put between the two calls. The simulation HAL lost the race on 4 of seeds
  1-100 where it was found, and on 1 of them (seed 53) with this release's engine.
  The dependency now waits until the gate exists, and the test passed 300 runs, 50
  under ThreadSanitizer, every run with the pause, and seeds 1-200.

### Added — a config file can describe a whole deployment, and says what is wrong with it

- **`[resources]`, `[tasks.<name>.resources]` and `[bounded]` in the file.** Named
  resources and their budgets, what one run of each task costs of them, and bounded
  mode's maxima could be set only from code; a deployment can now carry them in its
  file. Each budget and each cost is also a setting (`resources.<name>`,
  `tasks.<name>.resources.<name>`), so the settings API, the dashboard and save see
  them too.
- **`gptps_config_check(e)` (ABI 2.4).** A key that only a later definition can claim
  waits for it: a `[tasks.<name>]` table until that task registers, a plug-in's or the
  host's setting until it is defined, and each is checked and applied then. Called
  once setup is done, `gptps_config_check` logs every key nothing has used, with a
  suggestion for a near miss (`no task named resise is registered (did you mean
  resize?)`), and returns `GPTPS_E_CONFIG` if there is one. Without the call, the first
  submit logs the same keys once, as warnings.
- **`gptps_settings_set_ex` (ABI 2.4)** is `gptps_settings_set` that says why it refuses
  a value (`70000 must be a whole number between 0 and 65536`), for a UI to show.
- **`docs/CONFIG.md` lists every key**, with its type, range, default, and whether a
  change applies at once or at the next start. `tools/gptps_config_reference.c`
  generates it from the settings registry, by registering a task named `<task>` and a
  resource named `<name>`, so the keys they create come out with their placeholders in
  them. The `config_reference` test fails while the page and the code disagree.
- **The dashboard's settings editor explains itself.** Under the list it shows what
  the selected setting does, what it takes, its default, and whether a change applies
  at once or at the next start. A value it refuses comes with the reason, a byte count
  comes with its size in KiB, MiB or GiB, the key column fits the longest key, and the
  list scrolls to keep the selection on screen. `w` reports where it saved, or why it
  did not.

### Added — the code that reads files is fuzzed, and the suite replays what fuzzing kept

- **Four harnesses in `tests/fuzz/`**, each a libFuzzer entry point. `fuzz_toml`: the
  config parser and every accessor, held to what the loader and the save assume - a
  key is set once, entries come in file order a line each, a value reads back as its
  kind. `fuzz_config`: a config file's whole life - open, the keys later definitions
  claim, `gptps_config_check`, reload, a save in place and to a new path; a file the
  engine opened must save and still parse, one that does not parse must never be
  touched, and what a save writes to a new path must reload without a refusal.
  `fuzz_save`: the in-place save's promise - a file that parses still parses after a
  save, keeps every value nobody changed and every line that held none, is the same
  after a second save, and opens again to the same value for every setting.
  `fuzz_journal`: the durable queue reading a journal as it is and with its checksums
  made right, then running what it recovered - the journal a compaction wrote reads
  back clean to the same counts, and every verdict closes its record.
- **`tests/fuzz/driver.c`, a coverage-guided fuzzer for GCC**, which has no libFuzzer:
  edge coverage from `-fsanitize-coverage=trace-pc`, the operands of comparisons from
  `trace-cmp` and ASan's string hooks, a dictionary, splices and line mutations, and
  libFuzzer's command line. `-DGPTPS_FUZZ=ON` builds the four targets under ASan and
  UBSan; with Clang, `-DGPTPS_FUZZ_ENGINE=libfuzzer` builds them against libFuzzer
  (only compiled here: this machine has no libFuzzer runtime). CI's `asan` job builds
  them with the driver and runs each from the corpus, for a fixed seed and number of
  inputs.
- **The `fuzz_corpus_*` tests replay `tests/fuzz/corpus/`** through the harnesses in
  the test suite, on every platform, so a bug fuzzing found stays fixed. It holds 240
  inputs, 61,895 bytes: a set, chosen smallest input first, that reaches every edge
  that earlier runs and a four-minute run of each fuzzer here reached (1,093,325
  inputs for `fuzz_toml`, 62,515 for `fuzz_config`, 147,492 for `fuzz_save`, 131,862
  for `fuzz_journal`, and 41,541 more for `fuzz_config` in three minutes, none
  failing); and `regress-*` reproducers of the bugs under "Fixed - found by fuzzing
  the code that reads files". Each replay takes under a second here. The three that read config files need only the core, so a build
  without the `durable_queue` add-on still runs them.

### Added — a randomized stress of the public API

- **`tests/test_stress_api.c` searches where two features meet on two threads.** Eight
  threads draw operations at random, from one logged seed, out of what the threading
  contract lets run at once: submit and cancel; settings get, set, reload, save and
  check, against a config file other threads keep rewriting; pause, clone, unregister
  and register again, in-process and PROGRAM; re-budgeting; the dead-letter drain; an
  add-on load that fails. The callbacks re-enter as the contract invites. Rounds vary
  THREADED and MANUAL, classic and bounded. It checks that every handle gets exactly
  one terminal event; that cancelling closes every open one and leaves nothing queued,
  running or reserved; that no setting outlives its task and no live task lacks one;
  that a saved file reopens; that a drain calls back once for each dead letter it
  takes; that shutdown keeps its grace; and the sanitizers. A hang fails it too: a
  watchdog names what each thread was doing, before CTest's timeout. Each round prints
  its seed: `--seed S --rounds 1` runs it again, and `--replay` runs its operations on
  one thread, in order. The seed comes from the clock unless `GPTPS_STRESS_SEED` or
  `--seed` pins it. By default it runs six rounds of 1.5 s; `GPTPS_STRESS_MS` makes it
  a soak. It found the four defects below, and reviewing their fixes found more of the
  same kind, fixed with them.

### Changed — an item's cancel flag lives in the item

- **A submit no longer allocates in the HAL, so every per-item allocation goes through
  `gptps_set_allocator`.** Each item's cancel flag was a separate block that the HAL
  allocated with libc `malloc` on POSIX and Windows. That bypassed the allocator hook,
  so a host with a static arena still touched the libc heap on every submit. The flag
  is now a word inside the item, read and written through the HAL's acquire/release
  pair. The core no longer calls the HAL's four `gptps_flag_*` functions: a new port
  can leave them out, and an existing one still builds. The conformance test checks
  the acquire/release pair on the cancel path instead.
- **The handle index leaves no tombstones.** A deletion closes its gap by moving later
  entries of the probe run back, so the index never has to be rebuilt just to clear
  deleted slots. `tests/test_hidx.c` drives it against a reference model, on small
  tables where probe runs wrap past the end; dropping the shift, an off-by-one in it,
  or mishandling the wrap each fails it.

### Changed — the config file is checked as it is read, and save edits it in place

- **One check for every value, from a file or live.** The parser is strict: a line it
  cannot read fails the open with its file and line, and so does a NUL byte. Every
  value then goes through the check `gptps_settings_set` makes, after one that it is
  the kind of value its key takes. A key is judged by its dotted name, however the file
  spells it, so `"limits.max_memroy_bytes" = 1` is the same typo as the one in a
  `[limits]` table. A key the engine's own tables (`[limits]`, `[scheduler]`,
  `[bounded]`, `[stats]`) do not have is an error with a suggestion, and so is a table
  name a letter or two from one of the engine's, when the key under it is that
  table's: `[limit] max_concurrent_tasks` is a typo, a host's `[status] code` is its
  own table and waits for its definition. A value a plug-in refuses as it loads, inside
  the open, fails the open too. One attempt
  reports every problem, not the first one only: every line that does not parse, or,
  once the file parses, every value and key that is wrong:

  ```
  config gptps.toml:2: limits.max_concurrent_tasks: 70000 must be a whole number between 0 and 65536
  config gptps.toml:9: tasks.resize.on_failure: retry must be one of: dead_letter, requeue, drop
  config gptps.toml:3: limits.max_memroy_bytes: [limits] has no such key (did you mean limits.max_memory_bytes?)
  config gptps.toml:6: schedular.reserve_after_skips: there is no [schedular] table (did you mean [scheduler]?)
  config gptps.toml: 4 errors - the engine was not opened
  ```

  `gptps_settings_reload` makes the same checks: a file that does not parse changes
  nothing; otherwise every valid value is applied, each problem is logged, and the
  result is `GPTPS_E_CONFIG` if there was one.
- **`gptps_settings_save` updates the file in place.** It used to regenerate it, which
  dropped every comment, so saving from the dashboard destroyed a hand-written file's
  notes. Save now rewrites only the values set live, each on its own line, keeping that
  line's comment, and adds a changed setting the file lacks next to its siblings. Every
  other line stays as written, so a `0 = auto` stays auto, instead of becoming this
  machine's core count or memory. A file that does not parse is not overwritten: save
  logs why and returns `GPTPS_E_CONFIG`. Saving to a new path writes a copy of the
  loaded file - its add-ons, `[task_defaults]` and comments - with the live changes
  made in it. The `stats.dead_letters_evicted` counter is never written. A host's
  settings watchers hear only `gptps_settings_set`, as before, so one that saves on a
  change never saves over a file being reloaded. On POSIX the file keeps its
  permission bits across a save; it used to take the process umask's, so a config
  kept to its owner came back readable by others, and one read-only to its group could
  come back writable by it. A save while a reload is applying its file returns
  `GPTPS_E_BUSY`, rather than write a live value over the file being read.
- **The core settings' descriptions say what each one does and what 0 means.** The
  dashboard and `docs/CONFIG.md` show them.
- **`gptps_hwinfo.has_gpu` is documented as outside the HAL contract.** The core never
  read it. A GPU, like any device a task holds, is a named resource the host or the
  config file defines.

### Fixed — config values that went in unchecked

Each measured against 1.5.0's code, which this part of the engine had not changed
since.

- **Per-task values from the file were cast without a check.** `max_retries = -1`
  became 4294967295 retries, `timeout_seconds = -1` a timeout of 136 years, and
  `priority = 99999999999` became 1215752191. `on_failure = "retry"` was ignored, and
  the task kept its compiled-in policy. Each now fails the open.
- **A live set past a per-task value's width was truncated.** Setting
  `tasks.<name>.timeout_seconds` to 4294967296 was accepted and stored 0, which means
  no timeout. The per-task keys now declare their ranges, and the set is refused.
- **The parser accepted lines it could not read.** A file with an unclosed `[limits`
  opened; so did `max_concurrent_tasks = = 4`. A `[limits]` value out of range made
  the open fail with no message at all. Both now fail with the file and the line.
- **Quoted keys and table names matched nothing.** The parser kept the quotes as part
  of the name, so the Readme's `"gpuq.units" = 2` example set no setting, and
  `[tasks."resize v2"]`, which is how TOML names a task with a space in it, matched no
  task. Quoted parts of keys and table names are now read as TOML reads them, and a
  dotted key means the same whether the dots are in the table name or the key.
- **A number setting took values no file could hold.** A setting with a range of 0 to
  1 accepted `nan`, because every comparison with NaN is false, and any number setting
  accepted a hex float such as `0x1p-1`, or `inf` where it had no range. Such a value
  then went into a saved file, which no longer opened. A number is now what a config
  file writes: a sign, digits, a fraction and an exponent.
- **A backslash in a string vanished.** `"C:\plugins"` read as `C:plugins`, a path that
  does not exist, without a word. The parser now reads TOML's escapes, `\uXXXX`
  included, and refuses any other.
- **A plug-in could not be configured from the file.** `docs/PLUGINS.md` says one can
  be, but a plug-in's own keys in the file were never applied at open, and a reload
  applied them without telling the plug-in, which learns its values through a
  settings watcher. So `[gpuq] total_units = 4` left the GPU quota plug-in's budget
  unlimited. Now an add-on's keys take the file's values when its setup returns, and
  a watcher an add-on registers hears a config file's values - at open, at a reload,
  and as a task takes its per-task value - while a host's watcher still hears only
  live sets. An add-on whose setup fails has its watchers switched off and the
  settings it registered with `register_setting` or `define_global` removed: their
  accessors and targets are its own, and in 1.5 they stayed, so a later set or
  reload could run its code after the setup that should have readied it had failed.
  (A per-task setting it defined stays; the engine owns its cells.)
  `tests/test_plugin_tier.c` configures the quota from nothing but a file and checks
  that it bites.
- **Under a locale with a decimal comma, numbers were misread.** A host that set
  `LC_NUMERIC` from the environment - as GUI toolkits do - read `max_memory_gb = 4.5`
  as 4 GiB without a word. Numbers are now read and written as the C locale has them,
  whatever the host's locale.
- **An unsigned value past 2^63 could not be written in the file.** A budget or a
  byte count of up to 2^64 - 1 is a valid setting, but the parser refused it as too
  large a number, and the open failed with no message. It now reads.
- **The dashboard printed `(null)` as its title** in the settings, tasks and
  dead-letter panes when `gptps_tui_config.title` was left unset.

### Fixed — the POSIX HAL's timed wait

Both found while writing the conformance test.

- **On a 32-bit `time_t`, a long task timeout made the dispatcher spin.** The
  dispatcher sleeps until the next deadline, and the POSIX HAL added the wait to the
  clock without a clamp. A deadline far enough away overflows a 32-bit `time_t`:
  about 68 years on Linux, which a `timeout_seconds` of `UINT32_MAX` written to mean
  "none" is. `pthread_cond_timedwait` then returned at once, every time. Before the
  fix, the test's wait returned 25,255 times in 200 ms on CI's i386 runner. Waits are
  now clamped to a day, and the core works out its wait again on every wakeup. A
  64-bit `time_t` was not affected.
- **On macOS, timed waits followed the wall clock.** macOS has no
  `pthread_condattr_setclock`, so the dispatcher's sleep ended at an absolute time on
  `CLOCK_REALTIME`. Setting the clock back stretched the sleep by as much as the clock
  moved, so a deadline or a backoff due in a second could fire hours late. The wait is
  now relative (`pthread_cond_timedwait_relative_np`), measured on a clock nothing
  moves.

### Fixed — the out-of-process executors

- **An OOP task failed in a daemonised host if it printed.** A host that has closed
  its stdin and stdout, as a daemon does, gets those numbers back from `pipe()`, so the
  OOP executor's result pipe was fds 0 and 1, and the child's end of it was the task's
  own stdout. Whatever the task printed went down the pipe ahead of its result, the
  parent read that text as the result's header, and the task failed with
  `GPTPS_E_IO`. With fds 1 and 2 free, a task that wrote to stderr failed the same
  way. Both ends of the pipe now move above fd 2, as the PROGRAM executor's child
  already moved its own; if no descriptor is free there, the attempt fails with
  `GPTPS_E_IO`. `tests/test_oop.c` runs both shapes, and `tests/test_exec_faults.c`
  fails the move.
- **A PROGRAM result of exactly 16 MiB failed with `GPTPS_E_IO`,** on POSIX and on
  Windows. 16 MiB is the cap, and the OOP executor accepts a result of that size, but
  the PROGRAM executors refused as soon as their buffer was full, before they knew
  whether more was coming. They now read one byte more: the end of the output there
  is a result of exactly the cap, and a byte is one too many.
  `tests/test_program_helper.c` runs results of 16 MiB less a byte, exactly 16 MiB and
  a byte over, which CI does on Linux, macOS and Windows.
- **On Windows, a PROGRAM task could finish on part of its output.** The executor took
  any error reading the program's stdout for the end of it, so a program that exited 0
  was reported as a success with what had been read. Only the end of the output
  (`ERROR_BROKEN_PIPE`) means that now. Any other error stops the program and fails
  the attempt with `GPTPS_E_IO`, as it does on POSIX. CI compiles the change, but no
  test makes a Windows pipe read fail.

`tests/test_exec_faults.c` runs OOP and PROGRAM tasks through the POSIX executors and
fails, one at a time, each call they make to fork, pipe, pipe2, dup2, poll, read,
write, close, waitpid, kill, setrlimit and execvp, and to fcntl to move a descriptor
above fd 2, then checks what each task reports. It leaves the cgroup path off. It
found two ways a failed write ended as a `FINISHED` with the wrong result:

- **An OOP task could finish with the wrong bytes.** The child sends its result as a
  status, a length and a payload, in three writes, and it went on after one failed.
  Linux's pipe write fails with `ENOMEM` when it cannot get a page for the buffer, and
  nothing makes the next write fail too. The test injects that sequence; it has not
  been seen on a real system. With the length lost, the parent read the payload's
  first 8 bytes as the length, and a payload that starts with a small number parsed as
  a whole record: a `FINISHED` carrying 3 of its 11 bytes, in the test. The child now
  stops at the first write that fails, so the parent sees a torn record and fails the
  attempt.
- **A PROGRAM task could finish on part of its payload.** The executor took any error
  writing the program's stdin to mean the program had closed it: it closed stdin and
  let the program run on what it had, so a program that exits 0 on short input -
  `cat`, in the test - was reported as a success with its output for part of the
  payload, from none of it to 94208 of its 98304 bytes. Only the program closing its
  stdin means that now: `EPIPE` on POSIX, `ERROR_NO_DATA` or `ERROR_BROKEN_PIPE` on
  Windows. Any other error fails the attempt with `GPTPS_E_IO`, and the program is
  killed before it sees the end of its input, as an error reading its stdout is
  handled on both. The Windows change is compiled by CI but not run, since the test
  is Linux-only.

### Fixed — defects the stress test found

- **Two saves at once failed, and could put a cut-off file in place.** Every save to a
  path writes `<path>.tmp` and renames it over the file. A second save that started
  between the first's write and its rename truncated that temporary file and wrote into
  it, so the first renamed a half-written file into place, and the second's rename
  found nothing to move: `GPTPS_E_IO`. `tests/test_config_strict.c` has two threads
  save one 33 KB file 300 times each while a third reads it whole. Before the fix, in
  ten runs of a RelWithDebInfo build, 69 to 233 of the 600 saves failed, and the
  reader found the file cut off 48 to 1,770 times and empty or missing 891 to 61,649
  times; in ten runs of a Debug build, 151 to 256 saves failed. The counts follow
  scheduling and load. Saves of one engine now take turns, from reading the file to
  renaming its replacement into place.
- **A failed add-on load could remove what the host registered while it ran, or
  everything.** The unwind of a failed setup took everything ahead of each list's head,
  as the head was when the setup began, for the setup's own: task types, observers and
  constraints. A type, an observer or an admission constraint a host thread registered
  while the setup ran was removed with it, without a word. If that old head was
  removed meanwhile, the unwind never met it again and removed every type, observer or
  constraint in the engine; or, its memory reused by a newer one, it stopped at once
  and left the failed add-on's in place. It also put back the scheduler it had found,
  over one the host set meanwhile. Each now records the load that registered it, and
  the unwind removes exactly those; it puts the scheduler back only if the failed
  setup was the last to set it. `tests/test_config_strict.c`, with `addon_waiter`
  given a cue to fail, and an observer, a constraint and a scheduler of its own.
- **An item could run before its type's settings existed, and an unregister could free
  a type still being registered.** `gptps_register_task` made a type known, then added
  its settings. An item another thread submitted in between read its own per-task
  setting as `GPTPS_E_NOTFOUND`. An unregister in between - a `gptps_clone_task` and a
  `gptps_unregister_task` of one name, both live calls, are enough - freed the type
  while the registration was still writing into it. ASan reported that use-after-free
  in each of 10 runs of the new test without the fix. So could an add-on's watcher
  that removed the type as it heard the type's file values, on the registering
  thread. Until its registration returns, a type is now not there for other threads
  (see "Upgrading from 1.5"), and its own thread cannot remove it; its name is taken
  from the start. `tests/test_taskmgmt.c` parks a registration in that window and
  checks each call, and races a clone against an unregister for a second;
  `tests/test_config_strict.c` has `addon_submit`'s watcher try the removal.
- **A service whose timeout had been set live could not be cloned.** A service's items
  run with no timeout whatever `tasks.<name>.timeout_seconds` says, but the value is
  kept in the type's definition. `gptps_clone_task` copied it, and registration refuses
  a service with a timeout: `GPTPS_E_INVAL`. The copy now takes the policy a service
  runs with. `tests/test_service.c`.

### Fixed — `durable_queue`: I/O errors that lost acknowledged work, or brought back failed work

`tests/test_durable_crash.c` kills a process at each I/O call the queue makes during a
workload, one call per run: before the call, after it, in the middle of a write, or
with a power cut that takes everything not yet fsync'd. Or it makes that call fail -
or that call and the next fsync - and lets the workload go on. Then it recovers the
journal and checks it against `gptps_durable_queue.h`. A sweep is about 11,800 runs:
in 200 sweeps here, on a shared 4-CPU machine, each took 28 to 60 s (19 to 29 s of
CPU). Linux only. No crash broke a promise. Failed calls broke five, all present in
1.5.0:

- **A submit that returned `GPTPS_E_IO` could come back after a power cut.** When an
  fsync failed, the group commit cut the journal back to the last good fsync and failed
  every write still waiting, but never made the cut durable. The bytes it cut could
  already be on disk: an fsync settles only the writes made before it began, yet may
  catch one made while it runs, and the kernel's own writeback can catch one at any
  time. A write whose own flush failed was cut back the same way. The test meets this
  only when one submitter writes while another's fsync runs, which none of 10 runs here
  did. With its fsync model slowed by 3 ms, so that more is written while an fsync
  runs, 1.5.0's queue brought such a submit back in 7 of 1,100 targeted runs. Now a
  failure is reported only once the cut is durable, and a queue that cannot make it
  durable stops writing (see "Upgrading from 1.5"). The same slowed runs bring none
  back.
- **A read error while opening the journal deleted records.** `gptps_dq_open` took a
  journal it could not open for reading (EIO, EACCES, ENFILE) for one that did not
  exist yet. It took a failed read for the end of the file, or for damage. The
  compaction that follows then rewrote the journal without every record it had not
  read. One failed `fopen` lost all eight open records of the test's journal; a
  failed `fread` lost the records from that point on. The open now returns NULL and
  leaves the journal as it was, as the header says it does on an I/O error.
- **A journal cut short by damage was compacted though no copy of it could be made.**
  The header says the records after a cut are "reported and kept in the copy, but not
  loaded". When the copy failed (a full disk, a failed fsync), the compaction went
  ahead, and those records were gone. The open now returns NULL and leaves the journal
  as it was. Other damage is compacted as before when no copy can be made: the copy
  would hold only bytes already lost.
- **A compaction ignored a short write of the journal's header.** It renamed a journal
  with a broken header into place, and from then on every `gptps_dq_open` returned
  NULL, with every record out of reach until someone repaired the file by hand. The
  compaction now fails with `GPTPS_E_IO` and keeps the old journal.
- **A compaction ignored a failed fsync of the journal's directory.** Until that
  fsync succeeds, a power cut can undo the rename. That takes everything written to the
  new journal since: submits acknowledged as durable were lost, and records retracted
  since came back. The compaction now returns `GPTPS_E_IO`. Until a later sync of the
  directory succeeds, the group commit syncs it again before it acknowledges anything.
  `gptps_dq_open` does not fail on it: once its compaction has replaced the journal,
  it returns the queue, with a warning.

Three more, found in review of the same code, each in 1.5.0 as well:

- **An earlier copy that the process could not read was overwritten.** A copy goes to
  the first of `.corrupt` to `.corrupt.9` that does not exist, but any name that would
  not open for reading counted as free: a mode-0200 copy, or another user's, was
  truncated and replaced. On 1.5.0's queue, a 31-byte earlier copy became the new
  63-byte one. A name is now free only when the file system says nothing is there.
- **With all ten names taken, no copy was made.** Together with the fix for cut
  journals above, that would have kept such a queue from opening for good. The oldest
  copy, by modification time, is now replaced; and a copy identical to the journal is
  not made again, so retrying an open that failed does not use up the names.
- **An open that failed could leave an empty journal behind.** When the compaction of
  a new queue could not rename its file into place, it reopened the journal to put back
  an append handle the open never had, which created it.

Each fix was taken out in turn. Without any one but the first, the test failed on its
first run here. Without the first, it passed 10 plain runs, and failed 3 of 3 with
`GPTPS_CRASH_SYNC_DELAY_US=3000`, which slows its fsync model by 3 ms; with it, it
passed 4 of 4 that way.
The test also runs the workload with every fsync of the directory failing with
EINVAL, and checks a directory the process may write but not read (mode 0300).

### Fixed — found by fuzzing the code that reads files

- **`durable_queue`: a record numbered 2^64-1 crashed a submit, or kept its record
  from closing.** Replay set the next record number one past the highest it read,
  which wrapped to 0. The next `gptps_dq_submit` took 0 and appended it after the
  higher numbers, though the binary search that finds a record by its number needs
  them rising. With two or more records in the table - a 60-byte journal of records 1
  and 2^64-1 is enough - the submit could not find the record it had just added, and
  wrote through NULL: the first start that submitted anything crashed, and the record
  it had written stood out of order (see the next entry). A stray marker at that
  number, which no record had, did the same. With one record, at 2^64-1, a submit
  before its verdict made the search miss that record instead: its verdict closed
  nothing, and it ran again at the next start. A record numbered past 2^63-1, which
  no writer reaches, is now damage: skipped, preserved and reported like any other.
  A record or marker at exactly 2^63-1 leaves no number to give, so a submit returns
  `GPTPS_E_FULL` (see "Upgrading from 1.5"). `tests/test_durable.c`, case I.
- **`durable_queue`: a record numbered at or below the one before it lost other
  records' verdicts.** Replay applied every record that verified, whatever its number;
  only a resync after damage held a 'P' to the rising order every writer appends in,
  and the binary search relies on. One out of order - a stale block a file system
  exposes after a crash, or the record the crash above left - hid records from the
  search, before it as well as after it. Their verdicts closed nothing: finished work
  ran again at the next start, and a dead-lettered record was not quarantined, and
  ran and failed again there. In `P1 P7 P2` the search lost record 2, or, once a
  submit had added record 8, record 7. Such a record is now damage too.
  `tests/test_durable.c`, case I.
- **The config parser compared keys cut to 511 bytes.** Its "set twice" check built
  the dotted key in a 512-byte buffer and looked that up among the keys read so far,
  which it kept whole. So the same key of 512 bytes or more set twice was taken, both
  copies kept; and a key that began with an earlier key of exactly 511 bytes was
  refused as that key set twice. The key is now compared whole.
  `tests/test_config_strict.c`.
- **A key past 383 bytes was applied to the setting its first 383 bytes name.** The
  engine copied each key of the file into a 384-byte buffer to apply it, cutting a
  longer one; `app.<379 bytes>zzzz = "far"` set the host's setting
  `app.<379 bytes>`. No setting the engine makes has a longer key. Such a key is now
  refused, before anything reads the file's keys: `gptps_open` fails on it, a reload
  reports it and leaves the setting alone, and a save to a new path leaves it out. A
  host setting with a longer key can be set live, not from a file.
  `tests/test_config_strict.c` tries both sides of the edge, at open and at a reload.
- **The parser's message about a long key lost its end.** A key of some 560 bytes or
  more filled the 600-byte line the message is built in, so "is set twice (first on
  line 3)", or whatever else was wrong, was cut off. The parser and the long-key check
  now name such a key by its first and last 78 bytes with `...` between.
  `tests/test_toml.c`, `tests/test_config_strict.c`.
- **A save to a new path could write values the engine had refused.** A reload
  applies what it can of its file and installs the file, refused values too. A save to
  a new path copies that file, and so copied them, to be refused again wherever the
  new file was read; `gptps_open` fails on one in the engine's own tables. When that
  file no longer parsed, the save wrote the values it set, refused or not - a quoted
  `"5"` for a number went in as `5` - and converted its `max_memory_gb` to bytes
  without the check the open and the reload make: `max_memory_gb = 1e20` is past any
  64-bit count, a conversion C leaves undefined, which wrote `max_memory_bytes = 0`,
  "auto", on x86-64. The new file now gets the setting's current value in place of a
  refused one, and leaves out a refused key no setting has. A save in place still
  keeps what the file's author wrote. `tests/test_config_strict.c`.
- **A reload during a save could still copy a refused value.** The save named the
  loaded file, released the engine lock, and then asked of each value it copied
  whether the engine refused it - of whatever file was loaded by then. A reload of
  another file in between had that file answer, and a refused value went into the
  copy as it was. A loop of saves against a thread reloading two files met it twice in
  about 47,000; the stress test met it with its config file briefly missing. A reload
  now returns `GPTPS_E_BUSY` while a save runs, as a save already did while a reload
  ran. `tests/test_save_window.c` runs a reload in that window with the linker's
  `--wrap` (Linux): without the fix, 20 of 20 copies kept the refused value.

### Fixed — out of memory, found by failing each allocation in turn

`tests/test_oom.c` installs an allocator that fails the Nth allocation of a scenario,
for every N - the work path, a config file, the settings API, a bounded engine's seal,
the durable queue add-on - and holds the engine to what `gptps_set_allocator`
promises: `GPTPS_E_NOMEM` from the call that got the failure, the same call made again
returning what it would have, no leak, and what the scenario observes the same as with
no failure. A THREADED engine, with one allocation in 50 failing at random, must not
crash, leak, hang or lose an event. A last scenario has two threads: one defines a
resource or a per-task setting, or registers a task, and stops at each of its
allocations in turn, failing it or not; the other registers or defines meanwhile, and
where the first registers, its own allocations fail in turn too. Against the code
before these fixes nothing crashed, leaked or hung, in a plain build and under ASan,
but these calls did not keep the promise:

- **A failed add-on load could leave the add-on running.** `gptps_load_addon` made its
  own bookkeeping after the add-on's `setup()` had succeeded. When that allocation
  failed it returned `GPTPS_E_NOMEM`, but the tasks, observers, constraints, settings
  and scheduler the add-on had registered stayed live, and loading it again failed
  with `GPTPS_E_DUP` on its own task. The bookkeeping is now made before `setup()`.
- **Setup calls returned `GPTPS_OK` without the settings they make.** `gptps_open`
  left out any of the engine's own settings it could not register,
  `gptps_register_task` any of a task's `tasks.<name>.*` settings,
  `gptps_define_task_setting` the setting on some tasks, and `gptps_define_resource`
  the budget's setting or a task's cost. Each missing one refused every live set and
  took no value from the config file: a `[tasks.<name>.resources]` cost went
  unapplied, so that budget went unenforced, and a file setting one of the engine's
  own keys failed with "has no such key". Each call now makes everything first - every
  setting, a resource's name and room for its slot - and then publishes it all in one
  critical section, after its last allocation. Refused for memory, it has published
  nothing, so no other thread saw any of it - a registration holds its name while it
  runs, as before - and it can be made again. A task
  registered while a definition runs gets the setting from one or the other. Of two
  definitions of one leaf at once, the first to publish defines it and the other
  returns `GPTPS_E_DUP`; of two of one resource, the second re-budgets it.
- **Out of memory reading a config file was reported as a mistake in it.** `gptps_open`,
  `gptps_open_ex` and `gptps_settings_reload` returned `GPTPS_E_CONFIG` - "the file
  does not parse" - and so did an open or a reload whose add-on, `[resources]` entry
  or a value's write accessor ran out. `gptps_settings_save` returned `GPTPS_E_CONFIG`
  or `GPTPS_E_IO` for the file in place, and saving to a new path wrote the file
  without the copy of the loaded config it promises and returned `GPTPS_OK`. All of
  them now return `GPTPS_E_NOMEM` (see "Upgrading from 1.5"). An open that could not
  copy its config path now fails too, rather than open without it: save and reload
  with no path refused with `GPTPS_E_INVAL`.
- **A config file that cannot be read is not said to be one that does not parse.**
  `gptps_open`, `gptps_open_ex` and `gptps_settings_reload` logged why the file could
  not be opened or read - `cannot open the file (Permission denied)` - and then "the
  file does not parse". They now log "the file cannot be read - the engine was not
  opened", or "- nothing was reloaded". The result is still `GPTPS_E_CONFIG`.
  `tests/test_config_strict.c` checks both lines, in that order.
- **A dead letter could reach the drain's callback named `"?"`.** The drain copies each
  dead letter's task name before it runs a callback, which may unregister the type,
  and `gptps_unregister_task` copies its type's names before it frees it. A copy that
  could not be made left the name `"?"`. The drain now stops at that dead letter,
  leaving it and those after it retained, in order, for the next drain; it makes no
  copies without a callback. An unregister keeps the type's record, out of the
  registry, until shutdown, so its dead letter still names it.
- **An enum setting whose choices could not be copied was `GPTPS_E_CONFIG`** from
  `gptps_define_global` and `gptps_define_task_setting`, as if none had been given.
  It is `GPTPS_E_NOMEM`.
- **`gptps_step` could return 0 with work admitted.** An admission that cannot
  allocate its named-resource snapshot leaves the item for the next pass. When that
  was the step's first pass, its second admitted the item and the step returned with
  it waiting and `*out_ran` 0, so the drain loop the header shows stopped, and a
  `gptps_shutdown` after it cancelled the work. A step that has run nothing now runs
  what its second pass admits.

Three places still absorb a failure, by design, and the test accepts them: the drain
above; `gptps_step`, which leaves an admission it cannot allocate for its next pass;
and the record that lets the engine refuse a `gptps_shutdown` from inside one of its
own callbacks, which is made as it is needed, so a callback without memory for it runs
without that check.

### Documentation

- **`examples/item_ledger.c`: what a threaded host must add.** In THREADED mode an
  item can finish, and its event reach the observer, before `gptps_submit` returns its
  handle. The example's lookup by handle then finds no row, drops the event as a late
  one, and the row stays open. The example's note told threaded hosts only to put a lock
  around the ledger. It now says to hold that lock from before `gptps_submit` until the
  row has its handle, and to take it in the observer only after the kind check, since
  `QUEUED` is delivered inside `gptps_submit` on the thread holding it. In a threaded
  run of the example's pattern, with a no-op task and 16 workers, the old advice left
  6-10 rows in 100,000 open; the new one left none.

## [1.5.0] - 2026-10-02

### Upgrading from 1.4

No API changed incompatibly, and the ABI is still 2.3. Three changes can need a change
in a host:

- **`gptps_dq_recover` can return fewer records than are pending.** A record that was
  running at two deaths of the process is a suspect, and suspects are recovered one at
  a time: the count includes at most one, and the others are handed to the engine as
  each turn ends. Code that expects every pending record enqueued when the call
  returns, or compares its count with `gptps_dq_pending`, must not.
  `gptps_dq_set_resubmit_cb` reports each record as it goes.
- **`gptps_dq_open` returns NULL if it runs out of memory loading the journal,** where
  1.4 compacted away whatever it had not loaded.
- **A queued item costs 48-80 more bytes at 64-bit:** 16 in the item, and 32-64 in the
  engine's new index by handle, which briefly holds its old and new tables while it
  grows. A host whose allocator is a fixed pool sized for 1.4 needs that headroom; a
  submit that cannot grow the index fails with `GPTPS_E_NOMEM`, as one that cannot
  allocate its item does.

Four more change what a host sees:

- **A record that was running at three deaths of the process is quarantined at open,**
  with a warning, instead of crash-looping the host. Like a dead-lettered record, it
  stays in the journal until `gptps_dq_drain_quarantine` hands it over.
- **Damage in a journal no longer ends the load.** A damaged record that is not a torn
  tail is skipped and the valid records after it are kept; the journal is first copied
  to `<journal>.corrupt`, and a warning goes to the log sink - stderr, unless
  `gptps_set_log_sink` redirects it.
- **On macOS, each durable submit is slower.** The fsync is now `F_FULLFSYNC`, which
  flushes the drive's own cache, where a plain fsync leaves the data for a power cut to
  take. To journal many items, `gptps_dq_submit_batch` pays one fsync for all of them.
- **The journal grows by a 24-byte marker for each attempt,** and another for each
  attempt that fails; a compaction drops them, keeping at most two for a record still
  pending. A journal written by 1.5 still opens in 1.4.0, which skips the markers and
  loses only the crash counts.

The sections below give the details.

### Added — `durable_queue`: batches, the handle a recovered record runs under, and fsync on macOS that reaches the disk

- **`gptps_dq_submit_batch`** journals n items with one fsync, then enqueues each.
  One at a time, durable work costs an fsync per item: 3,000 items took 2.8 s from one
  thread. As one batch they took 3 ms, and 32 ms in batches of 100. A batch is
  journaled whole or not at all, and each item's status says whether the engine took
  it.
- **`gptps_dq_set_resubmit_cb`** reports every record the queue hands back to the
  engine - each one `gptps_dq_recover` re-submits, and a suspect on its later turn -
  with its new handle. Events carry no payload and `gptps_dq_recover` returns a count,
  so a host keeping a ledger of journaled work (an invoice id in the payload, say) had
  no way to tell which handle a recovered record ran under after a restart.
- **On macOS, the queue's fsync now reaches the disk.** `fsync()` there leaves the data
  in the drive's own cache, where a power cut can still take it; the queue now uses
  `F_FULLFSYNC`, and plain `fsync` where a file system refuses it. It is slower, which
  is the price of what "durable" promises.

### Fixed — cancelling from a deep queue walked it

- **`gptps_cancel` is O(1) in queue depth.** It found its item by walking every queue,
  and a cancel from intake wiped the cache that keeps an ordered insert O(1), so the
  next submit walked the whole queue too. Cancelling 40,000 queued items newest-first
  took 3.7-4.5 s, and cancelling and resubmitting at that depth 4.5-5.5 s - each cancel
  holding the engine lock for its walk, stalling the dispatcher and every submitter.
  Now the engine keeps an index by handle and its queues are doubly linked: the same
  runs take 3 ms and 6 ms. `gptps_dq_cancel`, `gptps_orch`, `gptps_balance` and a host
  cancelling what is left at the end of a window all go through it.
  `tests/test_cancel_perf.c` gates the shape of the curve, from intake and from
  backoff, and `tests/test_cancel.c` now cancels after every way an item can end.
  The index and the second link cost 48-80 bytes per queued item at 64-bit. The index
  shrinks again as the queues drain, so a burst does not keep its memory until
  `gptps_shutdown`; `tests/test_alloc.c` counts the bytes.

### Fixed — `durable_queue`: a stalled engine, a damaged journal, a quadratic drain, and crash loops

- **Journaling work no longer stalls the engine.** `gptps_dq_submit` held the queue's
  lock across its fsync, a millisecond or more of disk, and the queue's observer needs
  that lock for the events of every task, journaled or not, on the engine's own worker
  and dispatcher threads. While one thread journaled work back-to-back, the engine all
  but stopped: plain tasks fell from ~420,000/s to 2-13/s, and of 344 queued 20 ms jobs
  only 24-30 finished during a 3,000-item submit loop that took 2.8 s. A host enqueuing
  a batch through the queue froze everything else until it was done. Now the fsync
  holds no lock the engine needs, and the same loop lets all 344 finish. Submits made at
  the same time share one fsync (group commit): 8 threads journal ~4,250 items/s where
  they managed ~1,070, which is what one thread still gets. `gptps_dq_cancel` waits for
  its fsync the same way. Nothing changes in what is durable when: a submit still
  returns only once its record is on disk, and one whose fsync fails returns
  `GPTPS_E_IO` and is not enqueued.
- **One damaged record no longer destroys every record after it.** Replay stopped at
  the first record that did not verify, as if it were the torn tail a crash leaves,
  and the compaction `gptps_dq_open` runs next rewrote the journal without everything
  after that point: fsync'd, acknowledged work, deleted without a word. One flipped
  bit in record 2 of 5 left 1 pending record of 5. Now damage that is not at the end
  of the file is skipped and every valid record after it kept; the original journal
  is first copied to `<journal>.corrupt`, and a warning goes to the log sink. A record
  torn at the end of the file is still dropped silently. A record whose header claims
  more bytes than the file holds looks exactly like a torn write, so anything after it
  is reported and preserved but not loaded. Running out of memory while loading now
  fails the open and leaves the journal alone; it used to compact away whatever had
  not been loaded.
- **Draining a recovered backlog is linear in its size** (it was quadratic). Each
  event searched the whole record table for its handle: 40,000 recovered records took
  0.54 s to drain where the engine alone took 0.004 s, and each doubling took about
  four times longer. An index by handle makes each event constant-time: the same
  backlog now drains in 0.07 s, including the new attempt markers below.
  `tests/test_durable_perf.c` gates the shape of the curve.
- **A task that kills its own process no longer crash-loops the host.** Quarantine
  waited for a `DEAD_LETTERED`, which a process killed by its own task never sends, so
  the record was recovered, and killed the process, on every restart. The journal now
  notes when each attempt starts and ends; a record that was running at three deaths of
  the process is quarantined at open, with a warning. At two it becomes a suspect, and
  suspects are recovered one at a time: recovery replays records in the same order
  every time, so the records running beside a crashing task are there at each of its
  deaths too, and counting alone would quarantine them with it. Any attempt that ends,
  however it ends, clears the count, so a clean shutdown counts as no death at all.
  `gptps_dq_recover` therefore returns at most one suspect in its count; the others
  follow as each turn ends. The new markers are record types an older reader skips:
  a journal written now still opens in 1.4.0, which loses only the crash counts.

### Documentation

- **`durable_queue`: compact when the engine is quiet.** A compaction holds the queue
  while it rewrites the journal and fsyncs it, and the engine's threads wait at their
  next event until it is done. `gptps_dq_compact`'s header now says so.
- **`examples/item_ledger.c`: the ledger a host keeps while it re-drives dead letters.**
  One row per business id, found by the item's current handle, since events carry no
  payload. The observer and the dead-letter drain close a row through the same function:
  whichever arrives first closes it, and the other only confirms. The two can come in
  either order, because the drain can hand over an item before its `DEAD_LETTERED` is
  delivered. A re-drive re-submits the business id unchanged after the outage that
  failed it has cleared, moves the row to the new handle, and is bounded per row. So an
  item with bad input is re-driven once, fails again, and the next drain leaves it dead.
  A late event for the superseded handle finds no row and changes nothing. The example
  runs in MANUAL mode, is registered as a test, and fails if any of that breaks. Written
  for the questions in #12; contributed by @nightops00dev in #14.

## [1.4.0] - 2026-09-30

### Upgrading from 1.3

Three changes can need a change in your code:

- **`gptps_open_ex` reads `cfg->config_path` at open,** its `addons` included. A path
  that does not exist yet, or does not parse, now fails the open with
  `GPTPS_E_CONFIG`. If you set it only as a save path, create the file first, or leave
  it NULL and pass the path to `gptps_settings_save` and `_reload` yourself.
- **A task body that returns `GPTPS_E_CANCELLED` is no longer retried.** To ask for a
  retry, return `GPTPS_E_TASK` or your own failure code.
- **A HAL supplied through `GPTPS_HAL_SOURCE` must implement
  `gptps_hal_load_acquire_u32` and `gptps_hal_store_release_u32`,** or the link fails.
  Plain accesses suffice single-threaded, as in `freestanding/hal_stub.c`. The bundled
  POSIX and Windows HALs have them.

Three more change what a running host sees:

- **Past `limits.shutdown_grace_ms`, work still queued is never started.** It ends
  `DEAD_LETTERED`, or `DROPPED` under `on_failure = drop`, with `GPTPS_E_SHUTDOWN` and
  `GPTPS_EV_FLAG_SHUTDOWN`, as work in backoff already did. 1.3.0 still started it
  after the deadline, only to cancel it, so the grace did not bound shutdown.
- **A live write of `limits.max_concurrent_tasks` no longer changes the running
  engine.** It was documented restart-only, and now it is: the value takes effect at
  the next open. To throttle a running engine, re-budget a named resource.
- **`gptps_shutdown` and `gptps_step` return `GPTPS_E_BUSY` from a callback on the
  host's own thread,** such as the dead-letter drain callback or a settings watcher.
  The header always said they refuse callbacks; that held only on the engine's own
  threads.

The sections below give the details.

### Added — the event says who ended an item (ABI 2.3)

- **`gptps_event.flags`, with `GPTPS_EV_FLAG_SHUTDOWN` and
  `GPTPS_EV_FLAG_SELF_CANCELLED`.** Two statuses could not say who ended an item.
  `GPTPS_E_SHUTDOWN` sits on the `DEAD_LETTERED` / `DROPPED` teardown imposes (the grace
  expiring on work still queued or in backoff, the drain refusing a requeue item another
  cycle), but a task body may return it too. `GPTPS_E_CANCELLED` sits on every cancel,
  whether a `gptps_cancel`, a removal or a shutdown stopped the item or its body
  returned it (see Changed, below). The flags say which: `GPTPS_EV_FLAG_SHUTDOWN` on
  teardown's dispositions, `GPTPS_EV_FLAG_SELF_CANCELLED` on a `FAILED` whose
  `GPTPS_E_CANCELLED` the body returned itself. Statuses are unchanged. The field is
  appended; read it only when `struct_size` covers it, since an engine older than 2.3
  hands you a shorter struct (`docs/PLUGINS.md` shows the guard). `gptps_balance` sets
  `GPTPS_EV_FLAG_SHUTDOWN` on its own teardown dispositions too.
  `durable_queue` now decides by the flags. The one case 1.3.0 quarantined by design —
  a requeue item whose body had returned `GPTPS_E_SHUTDOWN` to end a cycle, then
  dead-lettered by teardown — stays pending and is recovered like every other kind of
  work teardown abandons. The per-record inference from the attempt's own `FAILED`
  that the flag replaces is gone.

### Changed — a task body that returns `GPTPS_E_CANCELLED` ends its item

- **It is final: no retry, no dead letter, no requeue.** Its attempt's `FAILED` carries
  `GPTPS_E_CANCELLED`, which observers reconciling handles count as terminal, yet the
  engine retried it. The retries reopened a handle observers had closed: more
  `STARTED`s after the terminal event, `gptps_stats` ending with `pending` 1, and a
  `gptps_await` that had already returned. Now the item ends as a cancel would, and an
  always-up service whose body returns it ends too; the `FAILED` carries
  `GPTPS_EV_FLAG_SELF_CANCELLED`.
  `durable_queue` closes such a record, since the body ended its own work. Kept
  pending, it would re-run on every restart; a cancel from outside still leaves the
  record pending. **A body that returned `GPTPS_E_CANCELLED` to ask for a retry must
  return `GPTPS_E_TASK` (or its own failure code) instead.** `tests/test_reconcile.c`
  pins it: with two retries and no backoff, three attempts and a dead letter before,
  one attempt now. `tests/test_retry_order.c`'s case for that return now expects no
  `RETRIED`, and `tests/test_durable.c` checks the record closes and is never re-run.

### Fixed — shutdown past its grace, callbacks on the host's thread, and four more defects

Found while answering #12, and in review of the fixes; every one has a test that fails
without its fix.

- **A constraint that kept deferring an item hung `gptps_shutdown` forever.** The header
  promises such an item is ended by its policy once `limits.shutdown_grace_ms` expires,
  and the grace did end what it found in the backoff queue. But a dispatcher pass first
  moves every parked item that has fallen due back to intake, and only then applies the
  grace. Once the deadline had passed, the item's own re-check was the only wake left,
  so the item was due at every pass: never in the backoff queue when the grace looked,
  and deferred again by admission. Whether a shutdown hung depended on where a re-check
  fell against the deadline; with a short re-check interval it hung on every run, since
  at least 1.2.0. `tests/test_hang.c` case 8.
- **Past the grace, queued work was still admitted.** The grace cancelled what was
  running, and admission carried on. Each item still queued was started after the
  deadline, only to be cancelled on the next pass. An in-process body that never polls
  `gptps_is_cancelled()` instead ran to completion, one queued item after another, so
  the bound on shutdown was not a bound: four 800ms bodies behind one worker took 3.2s
  with a 200ms grace. Now work still queued when the grace expires is ended by its
  policy like work in backoff, which also closes the hang above: `DEAD_LETTERED`, or
  `DROPPED` under `on_failure = drop`, with `GPTPS_E_SHUTDOWN` and
  `GPTPS_EV_FLAG_SHUTDOWN`. It used to end as `FAILED` / `GPTPS_E_CANCELLED` after being
  started. Nothing more is admitted after that, however long the queue, and a scheduler
  hook is not run over what is left. `durable_queue` keeps both kinds of record pending,
  so recovery is unchanged. `tests/test_hang.c` cases 9 and 9b.
- **`gptps_shutdown` and `gptps_step` from a callback on the host's own thread were not
  refused.** The header says both return `GPTPS_E_BUSY` from a callback. That held on
  the engine's own threads and inside `gptps_step`, but some callbacks run on the
  host's thread: the `QUEUED` that `gptps_submit` emits, the `FAILED` that
  `gptps_cancel`, `gptps_unregister_task` and `gptps_shutdown` emit for what they
  cancel, the dead-letter drain callback, a settings watcher, a setting's write
  accessor during `gptps_settings_set` or `gptps_settings_reload`, an add-on's `setup`,
  `teardown` and `disable`, and an event an add-on emits. A `gptps_shutdown` from one
  of them freed the engine under the call still using it. From `gptps_shutdown`'s own
  events, it ran teardown inside teardown. They are refused now. The header's
  THREADING section lists which callbacks count, and now says what was always assumed:
  a callback must return normally, not longjmp or throw out. The engine keeps a record
  per such thread, found by a hash under the engine lock that all but
  `gptps_settings_set` and `gptps_settings_reload` already hold, and left with no lock.
  Measured at one to eight producers against the engine before these fixes,
  `gptps_submit` stays within about 4% of its old throughput with a counting observer
  and without one — the measurement's own run-to-run noise. A thread that escapes a
  callback anyway is refused `gptps_shutdown` and `gptps_step` from then on, rather
  than leaving the engine a dangling pointer. The records are bounded: past 1024
  threads inside such callbacks at once, or with no memory for one, a callback runs
  unguarded. New HAL entry points: `gptps_hal_load_acquire_u32` and
  `gptps_hal_store_release_u32`, which a HAL supplied through `GPTPS_HAL_SOURCE` must
  now implement (plain accesses suffice single-threaded, as in
  `freestanding/hal_stub.c`). `tests/test_hang.c` case 10, `tests/test_addon.c` and,
  built with a cap of 4, `tests/test_cb_cap.c`.
- **`gptps_set_task_resource_cost` took effect only at the next unrelated wake.** It
  now wakes the dispatcher, so queued items of the type are judged by the new cost at
  once. Before, an item held back only by its cost stayed queued after the cost was
  lowered, on an otherwise idle engine forever. `tests/test_budget_shrink.c`.
- **A service that crashed just before `gptps_shutdown` ended `DEAD_LETTERED`.** A run
  that has returned waits for the dispatcher's next pass. `gptps_shutdown` stopped
  services that were running, ready, queued or in restart backoff, but not one in that
  window. A crash caught there was judged like any failure while stopping, as a requeue
  the drain will not restart, and ended `DEAD_LETTERED` / `GPTPS_E_SHUTDOWN` instead of
  with the `FAILED` / `GPTPS_E_CANCELLED` the header promises a service's shutdown.
  `tests/test_service.c`.
- **`limits.max_concurrent_tasks` is restart-only, as it was documented.** The pool is
  sized once, at open, but a live `gptps_settings_set` still reached the limit admission
  reads. A lower value throttled the running engine. A higher one admitted more items
  than the pool has threads: they waited in the ready queue holding their memory and
  named-resource budget, and went ahead of anything submitted after them. A live write
  is now kept only for `gptps_settings_get` and `gptps_settings_save`, so a saved file
  carries it to the next open. To throttle a running engine, re-budget a named
  resource. `tests/test_settings.c`.
- **Equal scheduler-hook scores came out newest-first.** A new item enters the queue at
  its priority and was placed by it against items the hook had already scored. A hook
  returning scores below the default priority 0, such as `-deadline`, put every newcomer
  ahead of the equal-score items already waiting. The stable re-sort then kept it there,
  although the header says ties resolve FIFO. It happened whenever items waited across
  passes with a slot free, and dated from 1.1.0's ordered intake. Ties now break
  explicitly on the order items entered the queue.
  `tests/test_admission_order.c` gains the case its earlier hook case could not hit,
  since that one queued everything before the first pass.

### Changed — `gptps_open_ex` reads the config file it is given

- **`cfg->config_path` is read at open, exactly as `gptps_open(path)` reads it.** The
  header calls it the "optional TOML path", but `gptps_open_ex` kept it only as the
  default path for `gptps_settings_save` and `_reload`: none of the file's `[limits]`,
  `[scheduler]`, `[tasks.*]` or `addons` applied at open, yet a later
  `gptps_settings_reload` applied part of the same file. Now it all applies, and an
  explicit value in `cfg->limits` still wins over the file's, as the header says. **A
  host that set `config_path` only as a save path now has the file applied at open —
  its `addons = [...]` included, so the file is the same trust boundary `gptps_open`'s
  is (`docs/SECURITY.md`) — and a path that does not exist yet, or does not parse, now
  fails the open with `GPTPS_E_CONFIG`, where it used to open and wait for the first
  save.** Create the file first, or leave `config_path` NULL and pass the path to
  `gptps_settings_save` and `_reload` yourself. `gptps_pool` and `gptps_xport` open
  every shard or worker with `gptps_open_ex`, so each now reads a `config_path` it is
  given. A later `gptps_settings_reload` applies the file as `gptps_settings_set`
  would, so a key it sets overrides a `cfg->limits` value that won at open.
  `gptps_open(path)` is now `gptps_open_ex` with that path. `tests/test_toml.c`.

### Fixed — four smaller defects

- **In a live setting, as in a config file, 0 now means auto.** Reloading a file whose
  `[limits]` say `max_concurrent_tasks = 0`, as the shipped `gptps.example.toml` does,
  failed with `GPTPS_E_CONFIG`: the live setting refused 0. And a reloaded or set
  `max_memory_bytes = 0` became a budget of zero bytes, which dead-letters every queued
  item that declares memory. The pool size now keeps 0 (auto at the next open); the
  memory budget resolves it to ~0.75 of detected RAM, as at open. `tests/test_toml.c`.
- **`GPTPS_SUBMIT_TIMEOUT_MS` did nothing in MANUAL mode.** `gptps_step` computed an
  attempt's deadline from the task type's `timeout_seconds` only, while the threaded
  worker honoured the per-submit `timeout_ms`, so in MANUAL mode a body got the task
  type's deadline, or none, instead of the one its submit asked for. Both now share
  one rule.
  `tests/test_step.c`.
- **`gptps_orch_after` accepted a dependency handle of 0, and held that gate forever.**
  No submit returns 0, but a held gate's `*out` does, which makes it easy to pass on by
  mistake; `gptps_orch_pending` then never reached 0, although its doc said it always
  converges. It is refused with `GPTPS_E_INVAL` now, and the doc names the other ways
  a gate can wait forever (a handle this engine never issued, or one that finished
  before the gate and is no longer remembered). The function's doc also listed a plain
  failed attempt as terminal, which it is not. `tests/test_orch.c`.
- **The dashboard ignored `DROPPED`.** A dropped item (`on_failure = drop`) was in no
  count, missing from `ok%`, and logged as `?`. `gptps_tui` now counts it (`dropped N`,
  a `drop` column), counts it as a failure in `ok%`, and names it in the log.
  `tests/test_tui.c`.

### Fixed — `durable_queue`: recovering under backpressure

- **`gptps_dq_recover` may be called again, and the header says how.** It said "safe to
  call once after open". With `limits.max_intake_depth` set, a call re-submits what
  fits, and the engine refuses the rest with `GPTPS_E_FULL`. Those records stay
  pending, and a later call in the same run offers them again — the supported way to
  recover a backlog larger than the intake. A record whose type is not registered is
  refused every time, so the header also says when to stop: when a call re-submits
  nothing although the engine has drained. `tests/test_durable.c` recovers three
  records through an intake of two. Raised by @kuntakinte7270 in #10.

### Fixed — tests

- **`test_admission_perf` is steadier on shared machines and coarse clocks.** It now
  grows the drain until its first run takes at least 100ms — past 160000 items by
  repeating it, up to 32 times — then takes the best of three runs per size. Before, it
  stopped at 50ms or at 160000 items, whichever came first: about 30ms on a fast
  machine. A single timing on a shared machine could push a linear ratio past its
  bound: it failed once on the macOS runner for the 1.3.0 release commit (3.21 against
  3.0), and under parallel sanitizer builds. Under a ~16ms clock tick, as on Windows, a
  30ms interval is about two ticks, where quantization alone moves a linear ratio a long
  way toward the bound. A quadratic admission path is slow in every run, so the minimum
  still shows it.

### Documentation

- **The auto pool size is one worker per online logical CPU, not per core.** That is
  twice as many with SMT; `gptps.example.toml`, `gptps.h`, the Readme,
  `docs/SECURITY.md` and `docs/ARCHITECTURE.md` now say so. `docs/ARCHITECTURE.md`'s
  admission rule now includes named resources, the dashboard's docs its dropped count,
  and `gptps_tui.h` no longer gives a reason for closing after shutdown that stopped
  being true when observers became unregistrable.
- **Safety artifacts.** `docs/SAFETY.md` and a Readme section describe the planned GPTPS
  Safety Artifacts Package. Each package will hold the GPTPS-level evidence a product
  team typically needs when certifying a product built on one specific GPTPS release.
  It comes under a separate
  commercial license that never restricts GPTPS itself. GPTPS stays MIT, and no
  release is certified today.
- **The Readme's `earliest_deadline_first` was oldest-first.** It scored by
  `enqueue_ms`. The example now takes the deadline from the payload, and says what the
  hook can see: no deadline of its own.
- **Re-budgeting a named resource is live-safe, and the header now says so.** It called
  every `gptps_define_*` setup-time. Re-budgeting an existing resource has woken the
  dispatcher since 1.2.0, and `tests/test_budget_shrink.c` covers a cut under queued
  work. The header now names that exception. It also says what a cut does: it cancels
  nothing, and it dead-letters queued items that can no longer fit once an admission
  scan reaches them, so a budget of 0 is not a pause. `gptps_set_task_resource_cost`,
  which `gpu_quota`'s plug-in already calls at runtime from a settings watcher, is
  declared live-safe too.
- **`examples/success_gate.c`: a success-only dependency lives in the host.**
  `gptps_orch_after` releases its gate on any terminal outcome, a dead letter or a drop
  included, so it cannot express "run this only if that succeeded". The example shows
  the host-side rule, in MANUAL mode with the core API only. The host opens its gate on
  the prerequisite's own `FINISHED` and submits the dependent from its loop, outside the
  callback. It runs both branches and exits non-zero if the gate misbehaves. When the
  prerequisite succeeds on its retry, the dependent runs once. When it exhausts its
  retry, the dependent is never submitted, and independent work still completes. It is
  registered as a test, and `addons/README.md` points to it from orch's definition of
  terminal. Contributed by @kuntakinte7270 in #11.
- **`gptps.example.toml`'s `[tasks.report]` no longer requeues forever.** It paired a
  300 s timeout with `on_failure = "requeue"`, which is unbounded: once the retries run
  out, the item starts a new cycle at attempt 1 and never dead-letters, and its handle
  stays open until a cancel or shutdown closes it. Copied as is, the sample killed any
  report that ran past 5 minutes and then retried it all night. It now uses a 900 s
  timeout and the default `dead_letter` policy, so a report that keeps failing lands on
  the dead-letter list after its 3 retries, and a comment says why `requeue` is not a
  safe default. Fixed by @nightops00dev in #13.

## [1.3.0] - 2026-09-28

### Fixed — a retry could start before its `RETRIED` was delivered

- **A bounded retry's `RETRIED` now reaches every callback and observer before the
  retry can be admitted, even with `retry_backoff_seconds = 0`.** The dispatcher parked
  a retry in `delayed` in step 1 of its pass, and step 2 of the same pass promoted
  whatever was due — so a zero-backoff retry went straight back to `intake`, was
  admitted, and a worker could report its next attempt's `STARTED`, even its
  `FINISHED`, while the `RETRIED` announcing it was still waiting to be emitted after
  the pass. Counted through `gptps_stats` as it was before its late-`RETRIED` fix
  (under "Fixed — add-ons" below): with near-empty bodies almost every run of 20,000
  once-failing tasks hit it; with real work stats alone saw none, but a 20 µs observer
  registered ahead of it brought it back at 3–4 per 5,000 retries (200 µs bodies, 16
  workers). A retry
  now joins `delayed` only after that pass's promotion scan, and both pumps finish
  emitting before they run another pass, so it cannot be admitted until its `RETRIED`
  is out; one already due makes the next pass run at once, so `gptps_step` admits it
  in the same step it always did, and a MANUAL host whose callbacks do not submit or
  cancel in reaction to `RETRIED` sees the same event order as before.
  Only the retry waits, not the pass: every other slot the pass freed is refilled as
  before. So that lower-priority work cannot take the place the retry would have had,
  admission keeps back a slot and the retry's declared memory for each due retry from
  work it outranks; work at or above its priority goes first, as it was queued ahead
  of it anyway. MANUAL mode admits nothing the retry outranks until the next pass, so
  a priority-10 retry with three priority-0 tasks behind it still runs ahead of every
  one it can: `hi#1 hi#2 lo lo lo` on one slot, `hi#1 lo hi#2 lo lo` on two. Named
  resource budgets are not held. Measured (Release,
  medians of 7 interleaved runs, 8 slots, an observer that sleeps 5 ms on `RETRIED`):
  2,000 5 ms tasks, a quarter of them failing once, take 3,092 ms (3,117 ms before;
  holding the whole pass, as this change first did, took 4,105 ms, +32%); arriving
  one every 2 ms, the tasks that never fail start after a median 1.8 ms (1.7 ms
  before, 53 ms holding the pass). With no observer, 200,000 no-op tasks that all
  fail once on 4 slots take 599 ms against 582 ms, inside that row's −3% to +9%
  run-to-run spread. `tests/test_retry_order.c` holds the first callback on `RETRIED`
  until the next attempt has started (or finished) — against the old engine both
  THREADED scenarios fail on every run — and checks THREADED admission while it is
  delivered: equal- or higher-priority work runs, lower-priority work cannot take the
  retry's slot or its memory but can use room beside it. It also pins both orders,
  and runs 300 retries through the 256-event buffer in one step. Fixed by @kuntakinte7270 in #10, who also showed what the
  inversion cost `gptps_stats`.

- **A cancel can overtake a `RETRIED` — now also at zero backoff — and `gptps.h` names
  that inversion in place of the one above.** The retry waits in `delayed` while its
  `RETRIED` is delivered, and a `gptps_cancel` — or a `REMOVE_CANCEL` with nothing else
  of the type in flight — ends a parked handle at once, on the calling thread, ahead of
  the `RETRIED` for every observer still to see it. From a callback reacting to that
  `RETRIED` it happens every time, MANUAL mode included, and the EVENT ORDER block now
  says so. Because the retry is parked rather than admitted while its `RETRIED` is
  delivered, a callback that re-enters the engine at that moment sees four things
  change, in both modes: work it submits at or above the retry's priority now runs
  before the retry, which is not queued yet; a `gptps_cancel` of the retried handle at
  zero backoff now emits `FAILED`/`GPTPS_E_CANCELLED` at once, ahead of the `RETRIED`,
  where it used to follow it; a THREADED `REMOVE_CANCEL` of its own type now completes
  at zero backoff — there is nothing admitted to wait for — where it returned
  `GPTPS_E_BUSY`; and a MANUAL `REMOVE_CANCEL` no longer emits a second
  `FAILED`/`GPTPS_E_CANCELLED` for a handle whose body returned `GPTPS_E_CANCELLED`
  itself — the parked retry is freed without one, as it already was with a backoff.
  That last shape is still not clean: the `RETRIED` announcing attempt 2 follows the
  body's own terminal event and nothing closes it, so `gptps_stats` ends such a handle
  with `pending` at 1 at any backoff; the engine retrying an attempt whose body
  reported itself cancelled is the open question behind it. `tests/test_retry_order.c`
  counts terminal events itself for the MANUAL removal — a body that failed and one
  that returned `GPTPS_E_CANCELLED`, with and without backoff — and for the THREADED
  one.

### Fixed — routing a service through a balancer was a use-after-free

- **`gptps_balance` now refuses a `GPTPS_TASK_SERVICE` at submit (`GPTPS_E_INVAL`).**
  A service handle emits one terminal event per run, and the router took the first of
  them for the item finishing: it dropped the shard mapping, decremented that shard's
  load and freed the item while the instance was still on the shard and about to
  restart. The visible half was a permanent phantom free slot — measured, shard loads
  `[0,0]` with the instance still running. The dangerous half is that losing the item
  also loses the only handle `gptps_balance_close` had on it, so close freed the
  balancer while the instance was still running with the module's observer registered:
  ASan reports a heap-use-after-free in `observe()`, read on a worker thread. There is
  no bookkeeping fix for a lifetime the module was never told about, so it is refused
  at the boundary. `tests/test_balance.c` pins it — without the refusal that test does
  not merely fail, it crashes. Start services on the shards directly; a balancer is
  for work items. The check asks `gptps_task_flags` (below). As first written (never
  released) it walked `gptps_task_get_info` and compared against the returned `name`,
  which is borrowed only until the registry next changes, so an unregister on another
  thread could free it mid-compare; `tests/test_balance.c` reproduces that under ASan
  in every run of the old code.

- **ABI 2.2: `gptps_task_info` gained `flags`, and `gptps_task_flags` reads them by
  name.** Nothing could introspect whether a registered type was a
  `GPTPS_TASK_SERVICE` — a caller could see its executor, policy
  and counters but not the one property that decides whether its handle ends once or
  once per run, which is exactly what `gptps_balance` needed. Additive, and the loader
  compares ABI MAJOR only, so no add-on is refused. `gptps_task_get_info` now validates
  against a frozen 1.0.0 floor instead of `sizeof`, and writes the new field only when
  the caller's `struct_size` covers it — without that, appending would have started
  returning `GPTPS_E_INVAL` to every already-compiled caller, which is the trap
  `src/gptps_internal.h` exists to prevent. Verified: a caller passing the pre-2.2
  `struct_size` still gets `GPTPS_OK`. `gptps_task_flags(e, name, &flags)` answers the
  same question by name, copying the flags under the engine lock: safe while another
  thread unregisters a type, which matching a name by walking `gptps_task_get_info` is
  not, and without the scan of every item the engine holds that each call in that walk
  pays to fill its counters.

### Fixed — a handle that closed in silence, and the guarantee that oversold itself

- **A `GPTPS_ON_FAILURE_REQUEUE` item reached shutdown without a terminal event.** The
  drain refuses it a new cycle — an always-failing requeue would hang shutdown forever —
  and dead-letters it instead, but it never emitted the `DEAD_LETTERED` that says so. It
  was one shape that could reach shutdown and close in silence (the parked-item entry
  below closes the others): `gptps_await` on such a handle never returned, and every
  add-on that reconciles terminal events leaked a slot per item. Measured before: 8 of 8
  handles ended with zero terminal events after `gptps_shutdown` returned; after: 8 of 8
  close with `DEAD_LETTERED`. `tests/test_reconcile.c` now pins it — the file the Readme
  cites as proof of the invariant previously had no case for this path, and the new one
  fails without the fix. The event carries `GPTPS_E_SHUTDOWN`, as the grace expiry's do,
  and so does the retained dead letter `gptps_dead_letter_drain` returns, where 1.2.x
  kept the attempt's status, which its `FAILED` still reports. What ends the item is
  teardown refusing another cycle, and an observer that keeps work for the next run
  (see `durable_queue` below) has to be able to tell that from the task failing.

- **An item parked between attempts could be cancelled, removed or torn down without a
  terminal event.** The one path that ends queued or parked work without running it —
  `REMOVE_CANCEL`, the stop of a service at shutdown, and a MANUAL host's teardown —
  freed an item in silence whenever its `started` flag was set, reading it as
  "`execute()` already reported this handle closed". But `started` records that an
  attempt ran, not how it ended, and an item waiting in backoff still carries it from
  the attempt before. So a bounded retry, a `REQUEUE` item or a restarting service
  parked there vanished with only a per-attempt `FAILED` (or, for a service, one run's
  `FINISHED`) to its name, and `gptps_await` on it never returned; the same happened to
  an attempt that had merely failed and was awaiting its retry decision when a MANUAL
  removal took it. That path now asks the real question — did this attempt run *and* end
  in a terminal event: a `FAILED` stamped `GPTPS_E_CANCELLED`, or a `FINISHED` for
  anything but an always-up service, whose instance `gptps.h` says is closed by the
  `FAILED`/`GPTPS_E_CANCELLED` its stop produces — and emits `FAILED`/`GPTPS_E_CANCELLED`
  otherwise. So a `REQUEUE` item taken by `REMOVE_CANCEL` or a MANUAL teardown now
  closes with that event; a THREADED shutdown still dead-letters it. `CONTRIBUTING.md`'s
  rule now spells out both halves, and eight new cases in `tests/test_reconcile.c` cover
  each path: six ended with a terminal event missing before the fix, and two pin that
  an attempt already cancelled, or already finished, is not reported twice.

- **A stop that landed as an attempt ended closed the handle in silence.** A
  `gptps_cancel` or `GPTPS_REMOVE_CANCEL` can reach an item whose attempt has already
  reported its own outcome - after an in-process body returned, or an external child
  exited, but before the dispatcher has accounted for the item. That outcome was a
  per-attempt `FAILED` for a failing one-shot, or one run's `FINISHED` for an always-up
  service, and neither is terminal. The accounting then freed the item with no
  terminal event - for the failed attempt it read `started` alone as "closed", and for
  the service's run it did not check at all - so there was no retry, no dead letter,
  and nothing for `gptps_await` or any observer that reconciles. A service shut down
  while a finished run waited in `done` went the same way. The entry above fixed the
  same test in the path that ends work without running it; the three places in this
  one now use it too, so such a handle ends with `FAILED` / `GPTPS_E_CANCELLED` after
  the attempt's own events. The window is narrow but ordinary: a cancel from the
  attempt's own `FAILED` callback hits it every time, and a stress harness cancelling
  through `gptps_dq_cancel` hit it in every run that cancelled failing work.
  `include/gptps.h`'s `gptps_cancel` now says what a late cancel does.
  Four new cases in `tests/test_reconcile.c` — a cancel from the attempt's own `FAILED`
  callback (MANUAL with and without a retry left, and THREADED), a `REMOVE_CANCEL` while
  that `FAILED` is being delivered, and a service cancelled from its first run's
  `FINISHED` — all ended with no terminal event before, and each of the three places
  fails its own case when reverted.

- **"Every submitted handle reaches exactly one terminal event" was stated
  unconditionally in eleven places, and is false for two opt-in shapes.** A REQUEUE item
  stays open for as long as its body keeps failing — that is the policy working as
  designed, and shutdown now closes it. A `GPTPS_TASK_SERVICE` handle is a supervised
  *lifetime*, not a completion: under the default always-up policy every clean exit emits
  a `FINISHED` before the restart, so one handle up for 1.5 seconds emitted 15 of them.
  `GPTPS_TASK_RETIRE_ON_OK` is the one service shape that emits exactly one. `Readme.md`,
  `CONTRIBUTING.md`, `include/gptps.h`'s SERVICE block, `tests/test_reconcile.c`,
  `src/engine.c` and the `orch` / `await` / `stats` / `balance` add-on docs now state the
  real contract and name both exceptions. Two of those sites were wrong in the opposite
  direction — `gptps_orch.h` and `addons/README.md` claimed a service NEVER terminates,
  when it terminates too often, which is the more dangerous error for a dependency gate.
  `gptps_balance` turns out to enforce the guarantee itself rather than inherit it (it
  drops its handle mapping on the first terminal event), which also means it stops
  counting a service against its shard's load while the instance is still up.

### Fixed — the observer contract, and what it cost two add-ons

- **`include/gptps.h` never said event order is not guaranteed.** `QUEUED` is emitted by
  the submitting thread after the engine lock is dropped, and the dispatcher was signalled
  while it was still held, so a task that runs in under a microsecond reports `STARTED` —
  or `FINISHED` — before its own `QUEUED` callback. Measured on `gptps_demo` through a
  terminal: 73 inversions per 1,000 items; pinned to one CPU, whole runs invert. A second
  inversion was found and documented too: with `retry_backoff_seconds = 0` the next
  attempt's `STARTED` could precede the `RETRIED` that announced it, on the dispatcher's
  own thread — fixed since, by "a retry could start before its `RETRIED` was delivered"
  above. The EVENTS block now states the `QUEUED` inversion and the one that remains on
  the retry side (a cancel that overtakes a `RETRIED`), says what *is* ordered, and
  points at `gptps_stats` as the worked example. The `QUEUED` emit order itself is
  deliberately unchanged —
  moving the dispatcher signal only halves the window (73 → 52 per 1,000, measured), and
  the one reorder that closes it is the under-lock emit that was removed for stalling all
  admission behind a slow observer.

- **`gptps_tui` and `gptps_stats` both dropped the queue-wait sample on that inversion.**
  A terminal event that outran its `QUEUED` found nothing to resolve against, so its
  latency was silently discarded — and never neutrally: those are by construction the
  items that waited *least*, so the reported average was pulled **up**. Both add-ons now
  recover the sample with a tombstone the late `QUEUED` clears. Measured on a 5,000-item
  instant burst at `latency_window` 65536: 10–13% of samples lost before, 0% after;
  `gptps_stats` now reports `wait_samples == started` exactly. `tests/test_stats.c` had
  the loss written into it as a tolerated range and now asserts the exact count, because a
  range cannot fail when the fix regresses.

### Fixed — an unregister that waited for itself

- **`gptps_unregister_task` called from a task body or an event callback no longer
  hangs the engine.** In THREADED mode a removal marks the type and then waits for its
  live work to drain. That drain needs the engine's own threads: every completion is
  accounted by a dispatcher pass, and every admitted item runs on a worker. Called from
  the dispatcher — a `RETRIED`, `DEAD_LETTERED` or `DROPPED` callback, the natural place
  for a circuit breaker — it waited for a pass it was itself holding up whenever any
  item of the type was still live: queued, waiting out a retry backoff, ready, running
  or awaiting accounting. That includes the commonest shape of all, a `RETRIED` callback
  draining its own type with nothing else in flight, because the item just retried is
  live. Called from a worker — a task body, or the `STARTED` / `FINISHED` / `FAILED`
  callback it emits — it waited for the very item that worker was running whenever
  that item was of the type being removed. Neither returned, and the engine stopped
  with them; the header only ever named `gptps_shutdown` and `gptps_step` as calls to
  keep out of callbacks. A removal that would have to wait now returns `GPTPS_E_BUSY`
  when called from one of the engine's own threads, before anything is changed — the
  refusal `gptps_shutdown` already gives, and the one MANUAL mode already gave for a
  running instance. A removal with nothing to wait for (an idle type, or a CANCEL of
  work that is only queued) still completes there.
  **This refuses some calls that used to succeed.** A task body that removed a
  *different* type whose work ran on other workers used to wait and return
  `GPTPS_OK`; it now gets `GPTPS_E_BUSY` and the type stays registered. The rule is that
  an engine thread never waits on the engine — two workers each removing the other's
  type would wait on each other, and nothing could tell that call from the safe one.
  Make such removals from a thread of your own, and check the result: a caller that
  ignores it now keeps the type. `tests/test_unregister_reentry.c` puts the type's work
  in each place a drain waits on, from the dispatcher and from a worker; before the fix
  it did not fail, it hung, and each of six mutants of the new check makes it fail or
  hang again.

### Fixed — settings

- **An engine-owned setting could accept a value and store a different one.** Every
  engine-owned value — a `gptps_define_global` or `gptps_define_task_setting` knob, of any
  type — lives in one fixed `GPTPS_SETTINGS_VALUE_MAX` cell, but only STRING values were
  length-checked. An INT, UINT, DOUBLE or ENUM value too long for the cell parsed,
  validated, and was then cut short on store: 255 zeros followed by `1` was accepted and
  kept without its last digit. And a config reload copied STRING/ENUM text into a
  256-byte buffer *before* validating it, so an over-long string passed as its 255-byte
  prefix, and an invalid enum became a valid choice whenever that prefix happened to
  match one. Over-long input is now rejected with `GPTPS_E_CONFIG` before it is stored
  (per key: a reload still applies its other keys), a rejected update leaves the current
  value in place, and reload validates the parser's original text.
  `tests/test_settings_length.c` covers INT, UINT, DOUBLE and ENUM defaults and updates,
  and STRING and ENUM reloads, at the 255/256-byte boundary; 48 of its assertions fail
  against the code before the fix. Found and fixed by @kuntakinte7270 in #7.
- **The string getters' buffer contract is written down.** `gptps_task_setting_str` and
  `gptps_settings_get` return `GPTPS_OK` whether or not the value fit the caller's buffer.
  One of `GPTPS_SETTINGS_VALUE_MAX` bytes can never truncate, and the header now says so;
  before, neither getter mentioned the cap, buffers or truncation. A smaller buffer still
  truncates and still returns `GPTPS_OK` — documented, not changed. Reported by
  @kuntakinte7270, who added the boundary tests that hold both getters to it in #6.
- **Unregistering a task type took a sibling's settings.** Removal deleted every setting
  under `tasks.<name>.`, and a type named `<name>.<more>` keeps its keys under the same
  prefix, so unregistering `resize` left a live `resize.big` with none of its per-task
  settings. A key's shape cannot settle it either: a namespaced add-on leaf such as
  `gpuq.units` also adds a dot. Each per-task setting now records the type that owns it,
  and removal is by owner; a key a host registered under the prefix is still removed
  with its type, unless it lies under a live sibling's own prefix. Every release since
  1.0.0 had the bug. `tests/test_taskmgmt.c` removes `x` next to a live `x.y` and checks
  that the sibling's built-in, defined and host-registered settings survive; before the
  fix all were gone. A `gptps_define_task_setting` that had already taken its list of
  types when the removal began could still add a setting to the departing type after
  its settings were torn down, bound to memory the removal then freed; the owned
  settings are now swept once more after in-flight defines finish.

### Fixed — add-ons

- **`gptps_balance`: submit and cancel read an item another thread could free.** Once
  the router's lock is released, a queued item is reachable from its heap: a shard
  worker finishing earlier work pops it, submits it, and frees it when it ends — or at
  once, if it was cancelled. `gptps_balance_submit_ex` still read the item after
  unlocking, for the caller's handle and the `QUEUED` event, and `gptps_balance_cancel`
  read a still-queued item for its `FAILED` / `GPTPS_E_CANCELLED` event. Both were
  heap-use-after-frees on the hot path, needing nothing more than concurrent submits or
  cancels against work that completes; both shipped in 1.2.0 and 1.2.1. They now take
  what they need under the lock. When the late `QUEUED` arrives is unchanged — as in
  1.2.x, and as the engine's own off-lock `QUEUED` may, it can follow the item's
  `STARTED` or even its `FINISHED` — but it now carries the real handle and name.
  An out-of-memory path in dispatch could also deadlock: it cancelled an item it had
  failed to track while holding the router's lock, and the cancel's own event re-entered
  that lock; it now cancels after unlocking. `tests/test_balance.c`
  submits and cancels top-priority items while the shard keeps dispatching; under ASan
  the old cancel path failed in most runs and the old submit path in some.

- **`gptps_xport`: a blocking submit could return `GPTPS_E_IO` for a retired worker
  while `gptps_xport_live()` still counted it.** The reader published the failure —
  `done` set, waiters woken — and only then took the worker out of the rotation, so a
  submitter woken in that gap could return and read the old count; a concurrent submit
  that found the link `dead` got the same stale answer. `fail_all()` now retires the
  worker inside the `pmu` critical section that publishes the failure. That nests
  `cursor_lock` under `pmu` for the first time, which is safe because nothing is ever
  acquired while `cursor_lock` is held. The `gptps_xport_live(xd) == 3` check in
  `tests/test_xport.c` caught it intermittently under load: 0.4-1.9% of runs with the
  test pinned to two CPUs, every run with a sleep forced into the gap, and none of
  either with the fix. Found and fixed by @kuntakinte7270 in #9.

- **`gptps_xport`: an async submit whose frame write failed as its worker died could be
  freed twice.** Since engine mode (1.2.0), `submit_async` registered its record, then
  wrote the frame. A worker dying under that write woke two threads at once: the
  submitter, whose `send()` failed, and the reader, which saw EOF and ran `fail_all()` —
  unlinking the record, reporting `GPTPS_E_IO` through the callback and freeing it. When
  the reader got there first, the submitter read the record's `done` flag anyway,
  returned `GPTPS_E_IO`, and `submit_async` freed it again: one failure reported twice,
  and a use-after-free plus a double free in whichever order the two threads ran. A
  Release build aborted on heap corruption; ASan reported the heap-use-after-free in
  `send_request` or in `fail_all`'s callback loop. The frame header was also written
  from the record itself, one more read of memory the reader may already have freed.
  The submitter now copies what it needs before registering and settles ownership by
  id: a record it takes back fails the submit with `GPTPS_E_IO`; one the reader
  claimed is reported by the callback alone, so `submit_async` returns `GPTPS_OK`.
  `gptps_xport.h` now states the contract that was always implied — exactly one
  outcome per call — and that a `GPTPS_E_IO` return means the request never reached a
  worker. `tests/test_xport.c` races the two threads at least 40 times per run; against
  the old code every run failed.

- **`gptps_stats`: a `RETRIED` that arrived late left the gauges stuck.** The RETRIED arm
  set a handle back to `PENDING` whatever state it was in. But `RETRIED` comes from the
  dispatcher, and the attempt it announces could start, finish, fail — or be cancelled —
  before it arrived: a zero-backoff retry re-admitted in the same pass (the engine no
  longer does that; see the `RETRIED` entry above), or a `gptps_cancel` landing while
  the `RETRIED` was still being delivered, which still happens. The late event
  then reopened a running handle as pending (`pending` and `in_flight` both stuck at 1,
  its run sample lost), or, after the handle's terminal event, a fresh slot that never
  closed. Measured on the old code: 20,000 near-empty tasks that each fail once left
  `pending` anywhere up to several hundred after shutdown, on 8 workers, in almost every
  run. Each slot now tracks the attempts it has seen run and the attempts a `RETRIED` has
  announced: a `RETRIED` for an attempt that already started or ended moves nothing, and a
  handle that ends before the `RETRIED` owed to it waits for it as a tombstone — the
  shape the late `QUEUED` already had. The wait sample such an attempt carried off is
  taken from the late `RETRIED`, a `QUEUED` that outlives a whole attempt no longer
  loses attempt 1's, and an event that arrives in order but stamped earlier than the
  one before it (two threads' clocks) gives a wait of 0 instead of none.
  `addons/README.md` called stats order-independent; now it is. `tests/test_stats_order.c`
  feeds the observer every order 15 handle lifecycles can arrive in — 372 in all, 273 of
  which broke the old code — and `tests/test_stats.c` reproduces the cancel case on a
  real engine: the old code ended with `pending == 1`.

- **`gptps_xport`: a blocking submit from a reply callback waited for itself.** A reply
  callback runs on its link's reader thread, and only that thread completes the link's
  requests. `gptps_xport.h` said the callback "may call `gptps_xport_submit_async` (or
  `_submit`)", but a blocking `_submit` that round-robins onto the callback's own link —
  every time, with one worker — waited for a reply only the waiting thread could
  deliver, and never returned; `gptps_xport_close` then hung joining it. Two links whose
  callbacks submit to each other could wait on each other the same way. From one of that
  transport's live readers the blocking submit now returns `GPTPS_E_BUSY` before sending
  anything. **This refuses some calls that used to succeed:** on a pool of more than one
  worker, a blocking submit from a callback that landed on another live link used to
  return its reply. An `io == GPTPS_E_IO` callback is exempt — its link is already dead,
  so nothing can be waiting on it, and a synchronous retry from there still works.
  `submit_async` is allowed from a callback, and the header now says what it costs: it
  writes the request on the reader thread, so a request larger than the socket buffer
  can block while that link's worker is itself blocked sending a reply only this thread
  would read. `tests/test_xport.c` makes both calls from a callback on a one-worker pool,
  and retries synchronously from an E_IO callback; before the fix it hung.

### Fixed — `durable_queue`: what a cancel or a shutdown leaves in the journal

- **`gptps_dq_cancel()` retracts a durable submit; `gptps_cancel` still does not.**
  `gptps_cancel` on a handle from `gptps_dq_submit` stopped that execution and left its
  journal record pending, so the next process's `gptps_dq_recover` ran the work anyway,
  and `gptps_durable_queue.h` never mentioned cancellation. That behaviour is kept, and
  now documented: the engine reports an operator's cancel with the same `FAILED` /
  `GPTPS_E_CANCELLED` as the running and unstepped work a teardown cancels, so an
  observer that closed the record on it would also discard that work.
  `gptps_dq_cancel(dq, handle)` is the explicit form. It fsyncs a done marker for the
  record before telling the engine, so the retraction survives a crash, then cancels the
  execution. It returns `GPTPS_OK` once the record is retracted, including for work an
  earlier `gptps_cancel` already stopped; `GPTPS_E_SHUTDOWN` when the engine is tearing
  down, which retracts the record but cannot stop the execution; `GPTPS_E_IO`, leaving
  the record open and the execution untouched, if the marker cannot be made durable; and
  `GPTPS_E_NOTFOUND` when the queue holds no open record for the handle. Raised by
  @kuntakinte7270 in #10, with a MANUAL-mode reproduction under Windows GCC and MSVC.

- **Work that shutdown gave up on was quarantined, or lost.** When the grace expires the
  engine ends everything still waiting in backoff — a retry, an item between requeue
  cycles, one a constraint deferred — by its policy, with status `GPTPS_E_SHUTDOWN`:
  `DEAD_LETTERED`, or `DROPPED` under `on_failure = drop`. The queue's observer took the
  first for poison and quarantined it, which `gptps_dq_recover` skips, and the second
  for done, so the work was gone. Both now stay pending, like the running work the grace
  cancels, and the next run recovers them. So does a requeue item the drain refuses,
  whose new `DEAD_LETTERED` (above) carries the same status. The engine does not reserve
  that status, though: a body can return it too, forwarding a remote worker's shutdown
  for instance. Under `dead_letter` or `drop` that is the task's own verdict, and kept
  pending it would re-run on every restart; the observer tells it apart by the attempt's
  own `FAILED`, which precedes the terminal event and carries the body's status. That
  test cannot see a policy, so a requeue item that teardown dead-letters is quarantined
  if the latest attempt to return `GPTPS_E_SHUTDOWN` ended a cycle rather than being
  retried: retained, not lost. `gptps_shutdown`'s contract in `include/gptps.h` now
  states the engine's side of this, including that the status is not reserved.

- The header also claimed `on_failure = drop` failures are unobservable and stay in the
  journal. That was true through 0.2.0, whose engine emitted no event for a drop, but
  `GPTPS_EV_DROPPED` and the observer's handling of it both landed before 1.0.0, so the
  claim was wrong in every 1.x release. It now also says that a `GPTPS_TASK_SERVICE`
  without `GPTPS_TASK_RETIRE_ON_OK` whose `run()` returns `GPTPS_OK` is not a fit: the
  `FINISHED` of its first clean exit closes the record while the service keeps
  restarting. `tests/test_durable.c` covers:
  - both kinds of cancel, a retraction surviving a reopen, the `GPTPS_E_IO` path (POSIX)
    and a `gptps_dq_cancel` made during teardown;
  - both policies at grace expiry, and a requeue refused by the drain: kept pending when
    its body failed with `GPTPS_E_TASK`, quarantined when it returned
    `GPTPS_E_SHUTDOWN`;
  - a body that returns `GPTPS_E_SHUTDOWN`, on a live engine and with its retry parked
    at teardown;
  - a MANUAL engine shut down without ever being stepped.

  Against the old observer the grace cases fail on both policies, and so does the
  requeue case whose body fails with `GPTPS_E_TASK`; against the old engine that
  requeue case fails too.

- **`gptps_dq_submit` could return `GPTPS_E_NOMEM` for work it had already made
  durable.** The in-memory record table grew after the `'P'` record was fsync'd, so when
  that allocation failed the caller was told the work was not submitted while the
  journal held it, and - unless a compaction ran first - the next run's
  `gptps_dq_recover` ran it anyway. The table now
  grows first, so a failed allocation writes nothing. `tests/test_durable_oom.c`
  compiles the add-on with `realloc` redirected to fail once; before the fix the
  refused submit was recovered and ran in the next run.

### Added — a tier that costs nothing

- **`GPTPS_TUI_KPI_OFF`.** `MINIMAL` was documented as "~no per-event work", but it still
  takes one global mutex per event, on every worker, the dispatcher and every submitting
  thread. `OFF` returns before that lock and frees both rings, so an event costs one
  predictable branch — for leaving the dashboard installed after you have stopped looking
  at it, with the handle, settings and per-task labels all still valid. Counters do not
  advance while off. The KPI enum is renumbered to keep it a monotonic scale (`OFF` = 1);
  every in-tree reference is symbolic, and `tui.kpi` takes `"off"` as a fourth choice. The
  `m` hotkey cycles `MINIMAL`→`NORMAL`→`FULL` and never *into* `OFF`.

- **`gptps_tui_set_latency_window()` / `tui.latency_window`.** The latency ring was
  install-time only. It is the lever for the distortion the tombstone fix does *not* cure:
  an entry lives from `QUEUED` to `FINISHED`, so a burst deeper than the window overwrites
  live entries before they resolve, with the same upward skew — measured at +44% on a
  workload backing up past the default 1024. Sizing that is the caller's call, so it is
  now a runtime knob rather than a number fixed at install.

## [1.2.1] - 2026-09-24

A release-metadata correction. No API, ABI or behaviour change to the core; ABI stays 2.1.

### Fixed — release metadata

- **Release versions could drift between build metadata and the public API.** CMake,
  numeric/string macros, release tags and changelog sections are now checked together.
  v1.2.0 shipped a tree whose numeric macros still read 1.0.0 while `project(VERSION)` and
  `GPTPS_VERSION_STRING` read 1.1.0, because the configure guard compared only the string -
  so anything reading `GPTPS_VERSION_MAJOR/MINOR/PATCH` got a two-release-old answer from a
  current library. Configure now compares all three; `tests/test_version.c` compares them
  again from the compiled side, including `gptps_version()`, which CMake cannot see; the
  amalgamation job runs that same test against the GENERATED header, since the drop-in is
  the form most people consume and CMake never runs for it; and the release workflow refuses
  a tag that disagrees with CMake, either macro set, or this file. Found and fixed by
  @kuntakinte7270 in #3.

### Fixed — add-ons

- **`gptps_tui` showed 0% for a task whose every item had succeeded.** The TASKS table
  computed `ok%` as `finished * 100u / terminal` in 32-bit arithmetic, so a task crossing
  42,949,673 finished items - about twelve hours at a thousand a second - wrapped past 2^32
  and flipped the column from 100 to 0, then stayed wrong for the life of the process. The
  multiply is now 64-bit and the quotient clamped to 0..100, which also makes the width
  invariant the `%3u` and the `%5s` column both assume true by construction instead of by
  hope: GCC 16's `-Wformat-truncation` was right to refuse it, and refusing it broke
  `-Werror` builds on that compiler. `addons/gptps_tui.c`.

## [1.2.0] - 2026-09-15

### Added — scaling by composition, made real

- **`gptps_balance`.** A late-binding router above `gptps_pool`: work waits in one
  priority queue here and each shard is handed only what it can run plus a bounded
  `shard_depth`; a terminal event on any shard (observer seam) dispatches the next
  item to the least-loaded shard. Join-shortest-queue, work-stealing in effect,
  adaptive to any task size. Events are forwarded with balance handles and every
  handle reaches exactly one terminal event. Measured (`examples/bench_balance.c`,
  4 shards, heavy tail): 27–31% shorter makespan for 200–1,000-item batches; no
  difference on a 20,000-item stream, where round-robin is already balanced. It is a
  batch-and-burst tool, not a throughput tool. No core change. `tests/test_balance.c`.

- **`gptps_xport` engine mode.** Every worker process now runs its own GPTPS engine:
  `gptps_xport_open_ex` takes an `engine_cfg`, a task table and an optional `child_init`
  hook, and the worker's pool, budgets, retries, timeouts, dead-letter and seams all
  apply per worker process. The reply carries the item's terminal status. The link is
  multiplexed (request ids, a reader thread per link, `max_in_flight` per worker with
  `GPTPS_E_FULL` backpressure), `gptps_xport_submit_async` delivers replies on a
  callback, `gptps_xport_in_flight` reports outstanding requests, and `gptps_xport_close`
  is a graceful drain. `gptps_xport_open(n, handler, ud)` and every existing signature
  are unchanged; `tests/test_xport.c` passes untouched. `tests/test_xport_engine.c`
  covers concurrency over one link, in-worker retries, timeout → dead-letter, unknown
  task, backpressure, `child_init`, link death and graceful close.
- **`gptps_stats`.** The observer-seam aggregation the non-goals table promised:
  totals, live gauges (pending, in flight) and latency (queue wait, run time) per engine
  and per task type, order-independent across the core's threads, `gptps_stats_merge`
  for folding `gptps_pool` shards. No wire format. `tests/test_stats.c`.

### Fixed — liveness

- **Runtime budget shrink stranded queued work and hung `gptps_shutdown`.** The
  never-fits check (`GPTPS_E_BUDGET`) ran only at submit. Lowering
  `limits.max_memory_bytes` or re-budgeting a named resource below the declared cost
  of an already-queued item left it in intake with no terminal event; the
  reserve-for-`top` starvation guard then admitted nothing behind it, and the
  dispatcher, which exits only on an empty intake, held `gptps_shutdown` past the
  grace bound (`tests/test_hang.c`'s guarantee, broken from a settings write). The
  admission scan now dead-letters a never-fits item in place with `E_BUDGET`, and
  `gptps_define_resource` wakes the dispatcher on a re-budget. `tests/test_budget_shrink.c`.

## [1.1.0] - 2026-08-26

A correctness and hardening release. No breaking change: ABI stays 2.1, append-only,
and every public signature is unchanged. Everything below was found by auditing the
1.0.0 tree against its own documented guarantees, and each fix ships with the
reproduction that demonstrated it.

### Fixed — memory safety

- **Use-after-free: `gptps_unregister_task(GPTPS_REMOVE_CANCEL)` in MANUAL mode.**
  The MANUAL branch detached only `intake` and `delayed` on the premise that "nothing
  is in-flight between `gptps_step` calls". That premise was false: `gptps_step`'s
  second pass ADMITS work at the end of the step, so `ready` (and `done`) routinely
  still held items of the type being removed — items that keep both `it->reg` and
  `it->def`, which is interior to the same allocation. The registry slot was freed
  under them and the next `gptps_step` read it. THREADED was never affected because it
  blocks on `reg_live_refs`, which counts those queues. Now the MANUAL path detaches
  `ready`/`done` too (releasing the admission budget they hold, which was also being
  leaked), and refuses with `GPTPS_E_BUSY` when called re-entrantly from a task body —
  the same answer a re-entrant `gptps_shutdown` already gives.
- **Use-after-free: `gptps_dead_letter_drain()`.** The drain detaches the whole list
  and then walks it with the lock released, which the header explicitly invites a
  callback to re-enter the engine from. `detach_dead_letter` — the function that gives
  a retained item an owned name copy before its task type dies — only scans
  `e->dead_letter`, which the drain had just emptied, so unregistering that type from
  the callback freed the `gptps_reg` that `item_name()` was about to read. Every item
  is now self-owned under the lock, with **both** `it->reg` and `it->def` severed.
- **`gptps_shutdown` on an engine inherited across `fork()`.** It took `e->m` — which
  may be held by a thread that did not survive — and then joined dispatcher and worker
  `pthread_t`s that do not exist in the child. Observed: `SIGSEGV` in
  `__pthread_clockjoin_ex`.

### Fixed — the fork contract, now actually kept

`include/gptps.h` and `docs/SECURITY.md` both said an engine created before a `fork()`
returns `GPTPS_E_SHUTDOWN` from **every** entry point. Five of thirty-four
lock-taking entry points checked, and two of those checked only *after* taking the
lock — which is the hang, not the guard. All of them now check before locking, via a
single greppable `GPTPS_REFUSE_AFTER_FORK`. The `gptps_settings_*` forwarders check
too: the settings registry carries its own mutex, equally inherited.
[`tests/test_fork.c`](tests/test_fork.c) forks a live threaded engine and asserts the
refusal across mutating, read-only, settings and teardown entry points.

### Fixed — liveness: `limits.shutdown_grace_ms` is now a bound

- **The grace-cancel was not terminal, so the cancelled attempt was RETRIED.** Every
  other cancel site pairs `it->cancelled = 1` with the flag; this one raised only the
  flag, so the done-drain took the ordinary retry branch and re-admitted the item with
  a freshly cleared flag. With `max_retries = 3` a 200 ms grace made shutdown take
  **3.90 s and run the task body 4 times** — 4× *longer* than having no grace at all,
  and it discarded a result the body had already produced. Now **0.90 s, body runs
  once** (the residual is the body's own sleep; nothing can preempt an in-process
  function).
- **The grace ignored the backoff queue entirely.** The dispatcher refuses to exit
  while `delayed` is non-empty, and only promotes an item once its backoff elapses, so
  a task with `retry_backoff_seconds = 8` held teardown regardless of the grace.
  Measured **23.70 s with a 0.2 s grace**; now **0.20 s**. Past the deadline the queue
  is terminated by policy, and every item gets the terminal event it still owed.
- **`gptps_cancel` on a queued item did not wake the drain waiter.** Cancelling the
  last live item of a type left a blocked `gptps_unregister_task(DRAIN)` asleep until
  some unrelated event happened to wake the dispatcher — indefinitely on an idle
  engine. It now broadcasts `cv_drain` and signals `cv_disp` (the cancelled item may
  also have been the reserved `top` holding back skip-to-fit backfill).

### Fixed — the exactly-one-terminal-event invariant

The observer seam's whole reconciliation contract, and every add-on built on it,
depends on every submitted handle reaching exactly one terminal event. Four holes:

- **A constraint hook returning `GPTPS_DENY` could exceed the 256-entry event buffer.**
  `DENY` does not raise `e->running`, so the admission loop can deny an entire intake
  queue in one pass — and intake is unbounded by default. Measured: **600 submitted,
  600 `QUEUED`, 256 terminal** — 344 handles silently lost. The buffer's own comment
  claimed truncation was "observability only" and bounded by `max_concurrent_tasks`;
  both were wrong. A full buffer now defers the remaining work to the next pass
  instead of dropping the event, and both pumps re-run immediately while more is owed.
  Now **600/600**.
- **`item->started` was never reset per attempt**, so the done-drain's `!it->started`
  test read the *previous* attempt's state and a retried item cancelled while sitting
  in `ready` was freed with no event at all. Cleared at the single choke point every
  re-admission passes through.
- **Service instances queued or in restart backoff at `gptps_shutdown` were freed
  outright.** Measured: `queued=1 terminal=0`. They are now detached and reported.
- **Work left in the queues when the pumps stopped got no event.** It is now reported
  — and reported *before* the add-on teardown loop, because that loop calls
  `gptps_dl_close()` and an observer registered by an add-on lives in the `.so` being
  unmapped.

### Changed — admission is now O(1) in queue depth, not O(n²) overall

`engine_pass` scanned the whole intake queue **twice per admitted item** — once for the
best-scoring item that fits, once to unlink it. `limits.max_intake_depth` defaults to
0 (unbounded, deliberately), so a producer that outran the dispatcher grew the queue to
O(n) and made draining n items O(n²). It was invisible to the whole suite because it
only appears once the queue is deep:

| queued items | before | after |
|---|---|---|
| 20,000 | 0.183 s (110k/s) | 0.071 s (282k/s) |
| 40,000 | 1.231 s (32k/s) | 0.105 s (381k/s) |
| 80,000 | 8.619 s (9.3k/s) | 0.221 s (362k/s) |
| 160,000 | 36.708 s (4.4k/s) | 0.379 s (422k/s) |

Intake is now held in **admission order** (`sched_score` descending, ties oldest-first)
rather than submission order, so `top` is the head and the first item that fits is by
construction the one the old scan chose. Ordering an insert would just relocate the
quadratic, so an index of each equal-score run's tail keeps it O(1) — real workloads
use a handful of distinct priorities. The index is strictly advisory; the invariant is
that no cached tail may dangle.

**No policy changed.** Priority order, FIFO within a priority, skip-to-fit backfill and
the starvation reserve behave exactly as before —
[`tests/test_admission_order.c`](tests/test_admission_order.c) pins the exact admission
sequence, including with a scheduler hook installed, and it was written against 1.0.0
first so it could prove the order did not move.

### Fixed — executors

- **The OOP child pinned every other executor's pipe descriptors.** `O_CLOEXEC` only
  fires at `exec()`, and the OOP child never execs — it runs the task function
  in-process — so it inherited and held open a concurrent PROGRAM executor's stdin
  write end for the whole OOP task. `cat` never saw EOF and that task ran to its
  deadline, returning `GPTPS_E_TIMEOUT` with an empty result. Each executor now
  publishes the ends it owns and the child closes only those (a blanket
  close-everything is not available: `docs/SECURITY.md` promises a forked child may
  keep using host-opened descriptors).
- **A failed `waitpid()` was reported as "child exited 0".** A host that runs
  `signal(SIGCHLD, SIG_IGN)` or a wait-any reaper auto-reaps our children, so `waitpid`
  fails with `ECHILD`, `wstatus` keeps its initialiser, and `WIFEXITED(0)` is true with
  status 0 — a **failing program returned `GPTPS_OK`**. An unknowable exit status is
  now `GPTPS_E_TASK`, which keeps retries and dead-lettering working.
- **The PROGRAM child's `dup2` + blind close corrupted stdio when fd 0 or 1 was free.**
  A host that daemonised (closing stdin — a standard step) leaves fd 0 free, so
  `pipe()` hands back `inp[0] == 0`; `dup2(inp[0], 0)` is then a no-op and the
  following `close()` shuts fd 0 outright, so the program execs with no stdin and the
  payload is silently dropped. Every pipe end is now hoisted above fd 2 first.
- **Windows: unbounded `WaitForSingleObject(INFINITE)` on the helper threads.** An
  anonymous pipe reports EOF only when the *last* write handle closes, so a grandchild
  that inherited stdout kept the reader blocked long after the direct child exited —
  wedging the worker and the `gptps_shutdown` that joins it. The job is now torn down
  on every path before the joins, with a grace period and `CancelSynchronousIo` as a
  last resort when no job object is available.
- **Windows: the 16 MiB stdout cap stopped reading without killing the child**, so the
  task could only end at its deadline and reported `GPTPS_E_TIMEOUT` instead of the
  real cause. POSIX already killed at the cap; the two backends now agree.

### Fixed — configuration and settings

- **`[limits]` values from a config file were cast, not checked.**
  `max_concurrent_tasks = -1` became 4294967295 and the engine tried to start that many
  OS threads (observed: spawns until `RLIMIT_NPROC`, then hangs); `max_memory_bytes = -1`
  silently turned the operator's memory limit into no limit. A sign test alone is not
  enough — a positive value wider than the destination truncates — so each key is now
  range-checked against its field and a violation is `GPTPS_E_CONFIG`.
- **A settings value that `strtoll`/`strtoull` had saturated was accepted as valid**,
  silently applying a limit nobody asked for. `gptps_task_setting_int` likewise
  reported `LONG_MAX` as a successful parse — and `long` is 32-bit on Windows and on
  the i386 CI leg, so an ordinary value like `3000000000` clamped there while working
  on 64-bit Linux. The same gap existed in the engine's independent copy of that
  grammar (which validates a `gptps_define_global` default) and in the TOML scanner
  (so `max_memory_bytes = 99999999999999999999999` in a *file* installed `LLONG_MAX`
  — a limit that reads as no limit). All now report the range error.
- **A value that fit `unsigned long long` but not its `uint32_t` target was accepted
  and then truncated by the write callback.** `limits.max_intake_depth = 4294967296`
  validated fine and became **0**, i.e. the bound the operator had just set silently
  became *unbounded*. The four `uint32_t`-backed core settings now declare their real
  ceiling, so the value is refused instead.
- **A `NULL` from `dupn()` mid-parse published a TOML row with a `NULL` section/key**,
  which the very next `find()` `strcmp`'d — a crash on the following lookup. The TOML
  array grower also did `p = realloc(p, ...)`, leaking the old block and every string
  in it and publishing `(array = NULL, count = n)`. An incomplete parse is now a failed
  parse rather than a partially-populated table.
- **`gptps_toml_parse_file` trusted `fseek`/`ftell` unchecked**, so passing a directory
  as the config path requested an ~8 EiB allocation. The size check alone fixes that
  only on glibc, where `ftell` on a directory reports `LLONG_MAX`; on macOS/BSD it
  returns a plausible size, the allocation succeeds, and only the *read* fails with
  `EISDIR` — so the parse quietly produced an empty table and the engine started on
  compiled-in defaults having been handed a path it could not read. A `ferror()` check
  after the read is what makes the rejection portable (a short read is still fine — it
  is the truncate-and-rewrite case the buffer terminator exists for).
- **`strip_comment()` ignored backslash escapes**, truncating any string value
  containing an escaped quote before a `#` on every save→reload round trip.

### Fixed — add-ons

- **`durable_queue`: `gptps_dq_recover()` re-submitted quarantined records**, so a
  poison payload re-ran on every restart, forever. It also accepted payloads the
  replayer would always reject (destroying that record *and* every record appended
  after it), left `dq->fp == NULL` after a failed rewrite (the next submit
  dereferenced it), trusted `ftell()` on an append stream (a failed first append
  truncated the journal on Windows), and replayed in O(n²) while holding every
  completed payload in RAM.
- **`xport`: a half-read reply frame was abandoned without tearing down the link**,
  desynchronising the worker channel so the *next* submit returned a bogus `GPTPS_OK`
  carrying the wrong reply. A link that breaks mid-frame is now dead permanently.
  `submit` also never validated its own arguments against `GPTPS_XPORT_MAX_MSG`.
- **`remote`: the status codec had no wire code for `E_TASK`/`E_DUP`/`E_ABI`/
  `E_CONFIG`/`E_BUSY`**, so a remote task's ordinary application failure arrived as
  `GPTPS_E_IO` — "the link died". `encode_request` also bounded `task` and `item`
  separately against `UINT32_MAX` but not their sum.
- **`orch`: installing it made every completed task cost O(tasks completed so far)** —
  a linear scan of a set that grows for the process lifetime, paid on every terminal
  event even with zero gates. Now an open-addressed set at load factor ½. A gate whose
  submission is rejected is also no longer dropped silently; it is retried a **bounded**
  number of times and then abandoned, so `gptps_orch_pending()` still converges to 0
  (it is a documented drain predicate, and an unbounded retry would re-copy the gate's
  payload on every terminal event in the engine).
- **`tui`: the in-flight gauge underflowed to 4294967295** on a queued-item cancel and
  permanently poisoned `peak`. `gptps_tui_install` also leaked the latency ring when
  observer registration failed.
- **`gpu_quota` plug-in kept the engine in a file-static**, so loading it into a second
  engine misapplied every quota write and use-after-freed a shut-down engine.

### Fixed — other engine defects

- A failed add-on `setup()` left task types registered: the unwind was capped at 16
  names, so an add-on that registered 20 before failing kept 4 live and submittable
  while the host was told the load failed. Measured 4 → 0. The cap is gone.
- A task name longer than 312 bytes registered fine but could **never** be
  unregistered, and lost five of its six per-task settings to silent key truncation.
  `GPTPS_TASK_NAME_MAX` (127) is now documented and enforced at registration.
- Re-registering a task name while an unregister was blocked draining left the new
  task with **no settings at all**. The predecessor's settings are now torn down when
  its name becomes re-registrable, not after the drain.
- A failed per-item resource snapshot silently skipped the named-resource accounting
  *and* admitted the item anyway, un-enforcing the budget under memory pressure. It
  now fails closed.
- `e->config_path` was leaked on every `gptps_open_ex` failure path.
- **The allocator seam forwarded `ptr == NULL` to a host's `realloc_fn`.** The header
  explicitly exempts `free_fn` from ever seeing `NULL`, so a host writing a pool
  allocator reasonably infers the same of `realloc_fn` — and the core uses
  realloc-as-malloc for every growable buffer, so the *first* growth always passed
  `NULL`. A pool `realloc_fn` that trusted the docs dereferenced `NULL - HDR` and
  crashed inside the host's own code. `gptps_realloc` now routes a `NULL` to
  `malloc_fn`, `gptps.h` states the guarantee instead of leaving it implicit, and
  `tests/test_alloc.c` asserts it (its counting hooks now refuse `NULL` rather than
  handling it, and the test drives `gptps_define_resource` so the realloc-from-nothing
  path is actually exercised).

### Added

- [`tests/test_admission_order.c`](tests/test_admission_order.c) — the admission-order
  contract, plus the three ways the new queue index could dangle (cache overflow, a
  cancelled run tail, a bulk unregister). Mutation-tested: removing a cache
  invalidation makes it a hard ASan use-after-free.
- [`tests/test_admission_perf.c`](tests/test_admission_perf.c) — a complexity **gate**,
  not a benchmark. It asserts on the shape of the curve (doubling n must roughly double
  the time), so it means the same thing on a laptop and a loaded runner. It fails the
  1.0.0 engine (ratio 4.34) and passes this one (1.96).
- [`tests/test_fork.c`](tests/test_fork.c) — the fork refusal, across entry points.
- A regression test for an unsatisfiable `orch` gate.
- `CONTRIBUTING.md` and `.editorconfig`. There is deliberately **no** `.clang-format`:
  the code is hand-aligned, and every configuration tried rewrote 57–67% of the tree.
- **Regression tests for the rest of this release.** Every fix above was verified with
  a reproduction while it was being made; these promote them into the suite so they
  cannot come back. Each one was **mutation-tested** — the fix was reverted and the
  test watched to go red — because a test that cannot fail reads as coverage without
  being any: the MANUAL-mode unregister use-after-free, the add-on unwind cap (with a
  new `tests/addon_unwind.c` fixture that registers 20 types and then fails; 4 survived
  on the pre-fix build), the task-name bound, both shutdown-grace holes, the
  terminal-event buffer overflow, a service queued at shutdown, all three executor
  fixes, and the six config/TOML/settings fixes.

### Added — add-on API (all additive; no existing signature changed)

The 1.1.0 fixes left five gaps that could not be closed without new public functions.

- `gptps_orch_install_ex(e, done_cap)` and `gptps_orch_prune(o)` — **bounded retention**.
  The orchestrator remembers completed handles so a gate created *after* a dependency
  finished still resolves, and that set grew for the process lifetime. It can be
  dropped wholesale at any time, which is not obvious: no *unreleased* gate reads it (a
  dependency present at gate creation is resolved immediately, and one that terminates
  later is resolved in the same call that records it). The only cost is that a gate
  created afterwards naming an already-finished handle waits forever — the same outcome
  this header already documents for a gate created too late.
- `gptps_orch_stalled(o)`, `gptps_orch_stalled_at(o, i, buf, cap, &last)` and
  `gptps_orch_retry(o)` — **a stalled gate is now visible**. A gate the orchestrator
  gives up submitting stops being pending, and its task never ran and emitted no event;
  without these that is indistinguishable from success. `stalled_at` copies the task
  name (never hands out an interior pointer) and reports the status the engine refused
  it with. `retry` re-submits them all immediately rather than waiting for a terminal
  event that an idle engine may never produce.
- `gptps_xport_live(xp)` — and the rotation now **skips retired workers**. A worker whose
  link breaks mid-frame is retired permanently (a stream protocol cannot be
  resynchronised), but the round-robin kept handing it every Nth submit: measured, one
  dead worker in four turned **10 of 40** submits into `GPTPS_E_IO` while three healthy
  workers sat idle. Now 0. The liveness bit is mirrored under the cursor lock rather
  than read off the worker's own `dead` field, which is written under a different mutex
  — the data race that made this a deferral rather than a fix.
- `gptps_dq_drain_quarantine_ex(dq, cb, ud, &compact_status)` — the plain drain returns
  how many records the callback saw, which is true whether or not the journal was
  compacted afterwards, so a compaction failure had no channel. It matters: uncompacted
  records are replayed to the callback again after a restart. Fine for an idempotent
  callback, not for one that bills or emails.

### Fixed — Windows (compile-verified only; no Windows runtime here)

- The reader thread's join is now bounded by **closing the pipe handle before joining**
  rather than after. An anonymous pipe signals EOF only when the last write handle
  closes, so a grandchild that inherited the child's stdout kept the reader parked in
  `ReadFile` with nothing left to end it — and the `INFINITE` join then wedged the
  worker and the `gptps_shutdown` that joins it. `CancelSynchronousIo` is kept as a
  first attempt (it is the documented mechanism) but is unreliable on anonymous pipes,
  so the close is what the bound actually rests on. The writer keeps ownership of its
  own handle — it closes it to give the child EOF — so it is unblocked by the job
  teardown plus the grace, and that residual is documented rather than papered over.
  Verified by compiling `src/exec_win.c` clean under `-Wall -Wextra -Werror` against a
  Win32 shim at `_WIN32_WINNT` 0x0501, 0x0600 and 0x0601; CI compiles it for real on
  MSVC and mingw. Nothing here executes it.

### Changed — build, packaging and CI

- `bin/gptps_conformance` was built only when `GPTPS_BUILD_TESTS=ON`, so a packager's
  default build installed **no conformance harness at all** while `docs/PACKAGING.md`
  listed it in the install tree and `docs/PLUGINS.md` told plug-in authors to run it.
  It now has its own option (`GPTPS_BUILD_CONFORMANCE`, default ON) outside the test
  block.
- `gptps.pc` listed `-lpthread`/`-ldl` in `Libs.private` only, but `libgptps` is
  unconditionally STATIC — so a plain `pkg-config --libs gptps` under-linked and failed
  on `pthread_create`. CI only ever tested `--static`.
- The release version lives in `project(VERSION)` **and** `GPTPS_VERSION_STRING`;
  nothing asserted they agree. Drift is now a configure-time error.
- `-DGPTPS_HAL_SOURCE=<file>` was documented as a supported downstream knob and never
  read — setting it silently built the stock HAL. It works now.
- The s390x CI leg excluded tests by substring, and `demo` also matched
  `conformance_demo` — the only **positive** control in the conformance set. The three
  that remained are all `WILL_FAIL`, which passes on any non-zero exit, so the leg
  would have gone green with a harness that could not `dlopen` anything at all. The
  exclusion list is now anchored and explicit.
- `ci.yml` declared no `permissions:` block (inheriting repository defaults, which can
  be read/write); it is now `contents: read`. Third-party actions are pinned to commit
  SHAs rather than mutable tags — `action-gh-release` is the one step that runs
  third-party code with a `contents: write` token.

### Changed — documentation

Every claim that contradicted the code:

- The README's "Liveness guarantees" listed the intake queue among things that "cannot
  grow without bound" — while `docs/SECURITY.md` correctly said it is unbounded by
  default. The README now states the exception and why, and notes that admission is
  O(1) in depth either way.
- `docs/SECURITY.md` cited `gptps_xport` as proof a forked child may open its own
  engine; xport's children never open an engine.
- The README documented a task cost of `mem` / `gpu` / duration; `gptps_cost` has
  carried only `mem_bytes` since ABI 2.0.
- `docs/ARCHITECTURE.md` said seven add-ons ship (nine do) and that CI runs nine jobs
  (eleven, and the two omitted were `werror` and `package`).
- `docs/PLUGINS.md` said the conformance harness ships in the GitHub release; the
  release publishes amalgamation sources only.

### Removed

- `CLAUDE.md` and `.claude/` — a repo-level mandate that any AI assistant install a
  specific third-party tool, enforced by a `PreToolUse` hook that ran on a
  contributor's machine. Nothing in the build, the tests or the library referenced it.


### Added — `addons/gptps_remote`: the cross-host WIRE PROTOCOL (codec; transport pending)
- `addons/gptps_xport` says the local socketpair "is the only thing standing between
  this and cross-MACHINE execution: swap it for a TCP socket and the same protocol
  reaches another host." That is true of the *shape* and false of the *details*. This
  module makes the details honest.
- **The codec ships and is reviewable before any socket exists, deliberately.** A wire
  format is a second forever-contract standing beside ABI 2.0: once one peer anywhere
  speaks version 1, every future version must interoperate with it — and unlike a C ABI
  there is no compiler to catch a violation, no `struct_size` to check, and no way to
  recall a deployed peer.
- What a network commits to that a socketpair does not, each now handled:
  **byte order** (`xport` writes raw native-endian integers — free on one machine,
  silent corruption between a little-endian client and a big-endian server; everything
  here is explicitly big-endian, byte by byte, never a `memcpy` of an integer and never
  a cast of the buffer to a struct pointer, which would also be an alignment fault on
  strict targets); **`gptps_status` becoming wire-visible** (the enum fixes only
  `GPTPS_OK = 0`, so the wire carries its own stable codes and an unknown one from a
  newer peer degrades to `GPTPS_E_IO` rather than being reinterpreted); **a request id**
  so a transport can multiplex later (`xport` holds a lock across the whole round trip,
  capping a link at one in-flight request — fine at socketpair latency, a hard ceiling
  of a few thousand/sec over a network); and **a length cap that is a defence**
  (`xport`'s 256 MiB is reasonable against your own forked child and is one-packet
  memory exhaustion from an unauthenticated peer — 1 MiB here, per-link configurable,
  checked before the caller is told how many bytes to read).
- The tests assert the **actual bytes**, not a round trip — a round trip passes just as
  happily on a native-endian codec, which is the bug being avoided. Plus every
  rejection path: bad magic, unknown version, unknown kind, over-cap length, truncated
  frames, and a `task_len` that overruns the payload.
- Security, stated in the header rather than implied: the `task` field of a request is a
  dispatch key chosen by the peer, so on a listening socket it is remote code
  *selection* by whoever can connect. No authentication, no encryption, by design — run
  it inside a trusted boundary.

### Added — a plug-in author has documentation, a template, and a way to prove their work
- **`tools/gptps_conformance`** — run it against your own `.so` before you ship it.
  Installed to `bin/`, shipped in releases, no third-party dependencies.
- The check that matters is the **degradation ladder**. The engine always hands a
  plug-in its *full* host table, so the engine structurally cannot discover that a
  plug-in reads past the table size it was given — yet that is the single most likely
  way a plug-in breaks in the field: built against a newer GPTPS, dropped into an older
  host, calls a routine that host's table does not contain, jumps through whatever lies
  past the end. The harness links `libgptps`, so it can *synthesise* the table as each
  released core actually had it and run your `setup()` against every rung. Slots past
  the rung hold **poison stubs, not NULL** — a harness that proves your bug by crashing
  cannot say which routine, cannot continue, and makes the CI leg look broken rather
  than informative. You get the routine's name and the exact guard to add.
- **`tests/addon_greedy.c`** exists so the harness has something it must reject: a
  plug-in calling a v1.4 routine while declaring a v1.0 floor — which works fine against
  a current core and breaks only in an older host. Wired as `WILL_FAIL`, so if the
  harness ever goes soft it turns red instead of green. A conformance harness that
  cannot fail certifies nothing.
- **`templates/plugin/`** — a complete, standalone, copyable plug-in. Nothing in this
  tree builds it; the `package` CI job builds it *out of tree* against a staged install,
  which is the only real proof the install tree works for someone who did not clone.
- **`docs/PLUGINS.md`** — the missing author guide: which tier you want and why a module
  is not the lesser thing, the `struct_size` guard, why you must never call a core
  symbol directly, namespaces, threading and re-entrancy per seam, seam ownership,
  building on three platforms, proving it, shipping it, and the security posture.
- **`docs/PACKAGING.md`** — the consumer side: four acquisition paths, the install tree,
  every build option, and why add-on libraries are static on purpose.

### Added — add-ons are now OBTAINABLE
- Until now an add-on was compiled as an extra *source* into whichever test binary
  referenced it. There was no library target, nothing for `install()` to ship, nothing
  in `find_package`/pkg-config, nothing in the amalgamation, and nothing in any
  release. The only documented way to get one was to clone the repo and vendor the raw
  `.c` at whatever commit you happened to have. **An add-on you cannot obtain is not a
  module, it is a sample.**
- Each add-on is now its own installable library — `gptps::pool`, `gptps::await`, … —
  with an installed header under `include/gptps/`, an exported CMake target and a
  generated `.pc`. Three supported ways to take a **subset**:
  `find_package(gptps COMPONENTS durable_queue pool)`, `pkg-config gptps-durable_queue
  gptps-pool`, or `amalgamate.sh --addons durable_queue,pool`. Asking for an add-on an
  install does not have now says so in a sentence instead of failing three files later.
- **The amalgamation emits one self-contained `.c`/`.h` pair per add-on, never appended
  to `gptps.c`.** `gptps.c` stays byte-identical whatever selection you ask for — its
  SHA256 is the thing a Dockerfile pins, and one release must not have N hashes for one
  filename. Add-ons are not merged with each other either: each has file-`static`
  helpers that could collide in a shared translation unit.
- Releases now attach every add-on as an individual asset (so a Dockerfile can `curl`
  exactly one) plus a tarball, and the MIT-notice check covers every generated file
  rather than only the core two.
- The four unprefixed add-on filenames (`durable_queue`, `gpu_quota`, `wasm_exec`,
  `tui`) gained the `gptps_` prefix the other three already had. Their C symbols were
  always namespaced; only the filenames had drifted. Done now because these have never
  been installed or released, so the cost is exactly zero today and permanent tomorrow.
- The suite links the real add-on libraries instead of compiling their sources in, so a
  broken target fails the existing tests rather than surviving until a stranger tries
  to link it. The downstream guarantee is unchanged: an `add_subdirectory`/`FetchContent`
  consumer still gets zero CTest targets and zero add-on builds; opting in is two lines.

### Fixed — three packaging defects nothing in-tree could have caught
- **`gptps.pc` omitted `-ldl`.** The core calls `dlopen` for the add-on loader, so a
  static `pkg-config --libs gptps` link failed with an undefined reference on
  glibc < 2.34.
- **The `.pc` files were not relocatable.** They baked in the *configure-time* prefix,
  while `cmake --install --prefix` is honoured at *install* time. When those disagree —
  routinely, for distro packagers and DESTDIR staging — every `-I` and `-L` points
  somewhere that does not exist, surfacing as a baffling "gptps.h: No such file". Now
  derived from `${pcfiledir}`, with the depth computed rather than hardcoded, since
  libdir is `lib`, `lib64` or a multiarch triplet depending on the system.
- **A consumer's add-on selection was silently ignored.** `set(GPTPS_ADDONS "pool")`
  before `add_subdirectory` was clobbered by the subdirectory's own
  `set(... CACHE ...)` under CMP0126's OLD behaviour (which supporting CMake 3.13
  inherits): the consumer asked for one add-on and got all eight.
- All three are now covered by a new **`package` CI job** — installs to a staging
  prefix, asserts the install tree, then builds an out-of-tree consumer against it via
  `find_package COMPONENTS`, via pkg-config, and via the amalgamation. Every other job
  builds *inside* the tree, where every header is one `-I` away, so none of them could
  ever fail on any of this.
- `tools/check_addon_coverage.sh` holds the CMake table, the amalgamation table and
  `addons/README.md` to the directory listing. It failed on the tree that introduced it
  — six add-ons were undocumented, three of them (`pool`, `xport`, `orch`) having never
  been in `addons/README.md` at all.

### Added — ABI 2.1: add-on IDENTITY, so an ecosystem can have more than one plug-in
- **Namespaces.** An add-on may declare `ns` (e.g. `"gpuq"`). Declaring one buys a
  guarantee — the loader **claims** the token, and a second add-on wanting it is
  refused with `GPTPS_E_DUP` — and accepts a rule: every task name, setting key,
  per-task leaf and resource name it registers during `setup()` must be `"<ns>."`
  prefixed. Enforced inside `setup()` only and pinned to that thread: this is
  **attribution, not a sandbox**, consistent with `docs/SECURITY.md`, and a violation
  is logged with the required prefix rather than returning a bare error code.
- The surface where this is load-bearing rather than tidy is `gptps_define_resource`:
  a duplicate name is not an error there, it **silently re-budgets**. Two add-ons both
  defining `"gpu"` each believed they owned the budget. A claimed namespace makes that
  collision impossible instead of undetectable.
- **`gptps_addon_disable`, and deliberately no `gptps_unload_addon`.** A successful
  `setup()` can leave a settings entry holding a read/write function pair, and there is
  no `gptps_unregister_setting` — so `dlclose` would leave the settings registry
  pointing into an unmapped library and the next `gptps_settings_save` is a wild jump.
  Disable asks an add-on to stop participating; nothing is unmapped, so nothing can
  become a wild pointer. Same principle the loader already applied when refusing to
  `dlclose` after a failed setup.
- **`gptps_addon_count` / `gptps_addon_get_info`** — what is loaded, its namespace, its
  path, what it claims to be, and whether it is still enabled.
- **`gptps_set_scheduler_ex` + `gptps_scheduler_owner` + `GPTPS_SCHED_REPLACE`.** The
  seam is single-slot by design — an ordering key is a total order, and two `int64`
  scorers on no defined scale cannot be composed without silently producing an ordering
  neither author intended. So two definitions is a conflict the core now *reports*: an
  add-on passes `flags == 0` and fails its `setup()` on `GPTPS_E_BUSY`, instead of
  silently replacing the incumbent as it did before. `gptps_set_scheduler` is unchanged.
  The header names the right answer for a second plug-in: the **constraint** seam, whose
  `GPTPS_DEFER` reorders in time, composes by construction, and is many-per-engine.

### Changed — `GPTPS_SEAM_TRANSPORT` is now `GPTPS_SEAM_COMPOSITION`
- Same enumerator value, and `GPTPS_SEAM_TRANSPORT` remains as a `#define`, so every
  add-on already built is binary-identical and existing source still compiles. It is
  renamed to what it actually is: not an interface (it has no struct, typedef or
  register call) but the **composition pattern**, in which a module moves work out of
  the engine entirely. A transport calls *into* the core rather than being called *by*
  it, so an interface for it would be a vtable with no call site.
- `gptps_addon.seam` is documented as **advisory** — the loader does not inspect it and
  never will, because the field is single-valued while useful add-ons routinely span
  seams. It now has its first real consumer instead: `gptps_addon_get_info` reports it.

### Fixed — the add-on setup-failure path leaked its handle wrapper
- Retaining the **mapping** when `setup()` fails is deliberate (a partial setup can
  leave pointers the unwind cannot reach). Retaining the small handle *wrapper* was
  not — nothing references it once the load has failed. New `gptps_dl_release` frees
  the bookkeeping without unloading the library, which makes the deliberate decision
  exact and the path leak-free under LeakSanitizer. Found by the first test to
  exercise a failing `setup()`; every previous rejection failed earlier, at the magic
  gate, which already unloaded.

### Added — ABI 2.1: a binary plug-in can finally write a working task
- **The host table had no `is_cancelled`.** A `dlopen`'d task body therefore could not
  poll for cancellation, which means it could not honour a timeout, `gptps_cancel`,
  `GPTPS_REMOVE_CANCEL` or `limits.shutdown_grace_ms` — it structurally could not meet
  the liveness guarantees this library makes contractual and `tests/test_hang.c`
  enforces. Nor could a plug-in reach the symbol directly: the default build is a
  static library, so core symbols live in the host executable behind the
  `gptps_`/`gptps__` namespacing that exists precisely to prevent add-on capture.
- **This, not packaging, is why the frozen plug-in ABI shipped with zero real
  consumers** and why all seven bundled add-ons are compiled-in. It went unnoticed
  because the only plug-in in the tree, `tests/addon_demo.c`, returns `GPTPS_OK`
  immediately — the one task shape that never has to ask.
- Appended, each guarded by `struct_size` on the callee side: `is_cancelled`,
  `deadline_ms`, `now_ms`, `result_set_nocopy`, `task_setting_int`, `task_setting_str`
  (the ctx surface); `submit`, `submit_ex` (observers run with the lock released and
  *may* re-enter — an add-on had no way to accept the invitation); `settings_get`,
  `settings_set`, `settings_watch`, `set_task_priority`, `strerror`, `version` (what a
  purely config-driven add-on needs to exist at all).
- The header now also records what is **deliberately absent** and why —
  `open`/`shutdown`/`step`, `set_allocator`/`set_log_sink`, `load_addon`,
  `set_event_cb`, `dead_letter_drain` — so the omissions read as decisions.
- `tests/addon_cancel.c` is the regression guard: a plug-in whose task *loops* and can
  only be stopped through the table. If that routine is ever dropped the test hangs and
  CTest reports it, instead of the suite passing on a lie.
- Compatibility verified in **both** directions: an ABI-2.0-built `.so` still loads into
  the 2.1 core unchanged, and a 2.1-built `.so` meeting a 2.0 core is cleanly refused
  with `GPTPS_E_ABI` rather than calling past the end of a shorter table.
  `MINOR` 0 → 1; **`MAJOR` stays 2** — ABI 2.0 remains the last breaking change.

### Added — `addons/gptps_await`: the blocking wait the non-goals promised
- The "futures / promises" non-goal argued a blocking `wait(handle)` is a small amount
  of code on the observer seam and does not belong in the mechanism. That was true, but
  **nobody had written it** — so the row asked readers to take it on faith, and
  `examples/bench_pool` busy-spun on a shared atomic instead. `gptps_await_wait` now
  blocks on a handle and returns the task's result and status; `gptps_await_quiesce`
  covers "tell me when N things are done".
- Two details that make it correct rather than merely present. **The submit/finish race
  is closed**: in THREADED mode an item can finish before `gptps_submit` returns its
  handle, so the observer is installed up front and unclaimed completions are retained.
  **Retention is bounded** — a fixed-size ring that evicts oldest, rather than the
  process-lifetime growth `addons/gptps_orch` documents in its own header. The limit is
  stated in the header instead of being a surprise.
- No core change. The one guarantee the wait needs — every submitted handle reaches
  exactly one terminal event — is already contractual and already tested
  (`tests/test_reconcile`).

### Fixed — `addons/gptps_orch` released a gate while a dependency was still running
- The orchestrator treated `GPTPS_EV_FAILED` as terminal. It is not: `execute()` emits it
  after every failed ATTEMPT, and only then does the dispatcher choose retry / drop /
  dead-letter. So a dependency with `max_retries >= 1` decremented the gate twice by
  itself, and "run C after A and B" ran C **while B was still running** — because A
  retried. With a single dependency it is just as wrong: A fails once, C runs, A retries
  and succeeds, and C ran before its dependency finished.
- The terminal predicate is now `{FINISHED, DROPPED, DEAD_LETTERED}` plus `FAILED`
  carrying `GPTPS_E_CANCELLED` (a cancel is emitted exactly once — by `execute()` if the
  item ran, by the dispatcher if it never started). This is what `tests/test_reconcile.c`
  already uses to assert exactly-one-terminal-event-per-handle, and what
  `addons/durable_queue.c` already did. Gate advancement is also idempotent now, so a
  repeated terminal event could not double-decrement.
- The header documents the two dependency shapes that never reach a terminal state at
  all — `GPTPS_ON_FAILURE_REQUEUE` and `GPTPS_TASK_SERVICE` — because a gate on one waits
  forever, correctly but surprisingly.

### Changed — `examples/bench_pool` no longer busy-spins on a shared counter
- The completion wait was `while (get(&g_done) < N) { }`: a spin, inside a throughput
  benchmark, on a thread competing for CPU with the workers it was timing, incrementing
  one atomic shared by every shard. It now uses `gptps_await` per shard — no shared cache
  line, and the waiter sleeps. The documented ~15k/s → ~290k/s (≈19×) shape reproduces
  unchanged; the mid-range (4 shards) improves, which is the shared counter no longer
  throttling the harness. Note the CI-quick default of 40k items completes in ~20ms and
  is noise-dominated — pass a larger count for a figure worth quoting.

### Fixed — an exec kind this core does not know is now refused at registration
- `gptps_register_task` never range-checked `def->exec`. A value outside
  `{INPROC, OOP, PROGRAM}` registered cleanly, and `execute()` then treated
  "not INPROC and not OOP" as PROGRAM — so every item of that type ran with `argv`
  NULL, failed, burned its whole retry budget and dead-lettered. A setup mistake was
  diagnosed as a task failure. Both ends are now explicit: registration rejects the
  value with `GPTPS_E_INVAL`, and `execute()`'s final branch is a hard stop rather
  than a fallthrough. That second half is the forward-compatibility guard — if a
  future ABI MINOR ever appends a fourth kind, an older core meeting a newer add-on
  must REFUSE work it cannot run, never silently run it as something else.
  (`test_engine`.)

### Corrected — `GPTPS_SEAM_TRANSPORT` never had a consumer, or an interface
- The 1.12 entry below calls `addons/gptps_xport` "the reference consumer of
  `GPTPS_SEAM_TRANSPORT`", and `addons/gptps_xport.h` said the same. **Both were
  false in code.** `gptps_xport` consumes no seam: it never calls into an engine,
  registers nothing, and does not use the add-on host-table ABI at all. Nor is there
  anything to consume — `GPTPS_SEAM_TRANSPORT` has no struct, no function-pointer
  typedef and no register call anywhere in the library; it is an enumerator and
  nothing else.
- The history above is left as written; this entry is the correction. The distinction
  the docs now draw: **four CALLED seams** (task / constraint / observer / scheduler —
  real because the core invokes them) **and one COMPOSED pattern** (a transport sits on
  the other side of the engine and calls IN, so an interface for it would be a vtable
  with no call site). That the pattern needs nothing from the core is the strongest
  evidence for the project's own thesis, not a gap in it.

## [1.0.0] - 2026-08-06

**First stable release.** The API and the add-on ABI are now under semantic
versioning: structs grow by appending, never by reshaping, and a breaking change
bumps MAJOR. Everything below this heading shipped in it.

### Removed — the last breaking change (ABI 2.0)

Two fields deleted from `gptps_cost`, in the only window the append-only rule
leaves open — the one before 1.0:

- **`gpu_units`** — a domain-specific field in a self-described mechanism-only core,
  and one the core never enforced (its own comment said "via add-on"). ABI 1.10's
  generic named-resource budgets subsume it exactly. `addons/gpu_quota` is now a thin
  wrapper over `gptps_define_resource` / `gptps_set_task_resource_cost` — 159 lines
  to 97, with no counter, no lock and no bookkeeping of its own, and it doubles as
  the worked example for the named-resource API. Declare units with the new
  `gptps_gpu_quota_set_task_units()`.
  *Note its lifetime changed:* the quota is now a view onto the engine's ledger, so
  every accessor except `_close()` requires a live engine.
- **`est_duration_ms`** — declared a "scheduling hint" and read by no code anywhere.
  Duration-aware ordering belongs in the scheduler seam (`gptps_set_scheduler`).

### Added — a written NON-GOALS list

"Mechanism-only" is not a constraint unless it can reject something. The README now
states what the core will not grow into (distributed scheduling, queue persistence, a
metrics format, futures in the engine, DAG semantics, a logging framework, more
executor kinds, convenience wrappers) and where each belongs instead — plus the
tie-break when nothing else decides it: *does a user with a name want this?*

### Added — `docs/SECURITY.md`, and an honest trust boundary

Three places told readers to route "**untrusted**" work to `GPTPS_EXEC_OOP`. What
that actually does is fork a full copy of the host address space — every secret it
holds — with descriptors and environment inherited. That is **resource** isolation
and a guaranteed kill, not **privilege** isolation, and "untrusted" is the word that
gets someone hurt. Reworded to "unbounded or crash-prone", with `SECURITY.md` naming
the boundary, pointing at `child_setup` as the seam that fixes it, and listing the
DoS bounds and the explicit non-guarantees.

### Added — `GPTPS_BUILD_TESTS` / `GPTPS_BUILD_EXAMPLES`

Default ON at top level, OFF when GPTPS is `add_subdirectory`'d or FetchContent'd. A
consumer previously inherited all 43 CTest tests and had to build every test and
example binary to get `libgptps.a`. The two generic target names `demo` and
`bench_pool` are now `gptps_demo` and `gptps_bench_pool`, which would otherwise
collide in any parent project.

### Fixed — teardown always terminates

Four separate ways `gptps_shutdown` could stop returning. All are reachable from the
`memset`-zeroed `gptps_task_def` the quick start teaches, and because GPTPS is an
in-process library, a hung shutdown hangs the **host's** exit path — the supervisor
SIGKILLs the process and any external children survive as orphans.

- **The shutdown drain is now bounded.** In-flight work gets `limits.shutdown_grace_ms`
  (default 30000, live-settable, `0` = the old wait-forever) to finish, after which
  every running item's cancel flag is raised; the enforced executors then hard-kill
  their child within ~200ms. Previously `stop_services` raised the flag *only* for
  service items, so a `GPTPS_EXEC_PROGRAM` task with the default `timeout_seconds == 0`
  whose child never exited hung teardown forever.
- **`gptps_shutdown` and `gptps_step` are no longer re-entrant.** Called from a task
  body or an event callback they now return `GPTPS_E_BUSY` instead of joining the very
  thread making the call (a deadlock in THREADED mode) or freeing the engine that
  `gptps_step` is standing on (a use-after-free in MANUAL mode). The header explicitly
  promised callbacks may re-enter the engine; these two are now documented exceptions.
- **The external-program executor no longer blocks forever in `waitpid`.** Its pump
  breaks on *stdout EOF*, which says the child closed its output — not that it exited.
  A child that closes stdout and keeps running pinned the worker with no deadline to
  rescue it. Reaping is now bounded (`WNOHANG` + a grace period, then `SIGKILL`).
- **A zero-backoff service no longer spins a core.** The `REQUEUE` / service-restart
  paths reset `attempt`, so unlike a bounded retry nothing stops them; with
  `retry_backoff_seconds` at its zero default an immediately-failing body was
  re-admitted as fast as the dispatcher could loop. Re-admission is now floored at
  ~100ms. Bounded retries are deliberately unchanged.

### Fixed — unbounded growth

- **The dead-letter list is capped** at `limits.max_dead_letters` (default 1024,
  live-settable, `0` = unbounded), evicting oldest-first. It is the only queue a host
  is not required to drain and `DEAD_LETTER` is the default `on_failure`, so an
  undrained one grew forever, each entry pinning its original payload — an unbounded
  queue inside an engine whose entire contract is bounded admission. The truncation is
  never silent: `stats.dead_letters_evicted` counts what was dropped.
- **The OOP executor caps the result it will buffer** at 16 MiB, matching the sibling
  PROGRAM executor. The parent previously allocated whatever length the child declared,
  and on a 32-bit host `(size_t)len64` truncated — allocating a short buffer and then
  reading the rest of the record as if it were the next one.

### Fixed — a failed add-on load left dangling pointers

`gptps_load_addon` called `dlclose` when `setup()` failed, without unwinding anything
that partial setup had already registered — so an observer or constraint function
pointer into the now-unmapped library stayed on a list the engine walks on the next
event. `GPTPS_E_DUP` (a name collision) and `GPTPS_E_NOMEM` are exactly the statuses a
host logs and continues past, which turned a soft, recoverable failure into memory
corruption. A failed `setup()` is now unwound (observers, constraints, tasks, the
scheduler hook restored to their pre-`setup` state) and the mapping is deliberately
**not** unloaded, since a partial setup can leave pointers the unwind cannot reach.
Relatedly, config-file `addons = [...]` auto-load failures are now reported through the
log sink instead of being discarded.

### Fixed — the terminal-event contract observers depend on

Observers are the only completion channel in this design (the core never aggregates),
so an item that vanishes with no terminal event makes every add-on built on that seam
quietly wrong — `gpu_quota` releases its reservation only when it sees one, so a
silently-freed item leaked its GPU budget permanently.

- `gptps_unregister_task(…, GPTPS_REMOVE_CANCEL)` destroyed its queued backlog with **no
  event at all**. Every cancelled item now emits `GPTPS_EV_FAILED` / `GPTPS_E_CANCELLED`.
- An item cancelled while *running* is not double-reported: it already got its terminal
  event from the executor.
- **`gptps_cancel` no longer reports `GPTPS_E_TIMEOUT`.** A cancelled in-flight task now
  ends with `GPTPS_E_CANCELLED`, so an operator's cancel is distinguishable from a
  deadline breach. A real deadline still reports `GPTPS_E_TIMEOUT`. The same distinction
  is now made by all three executors (in-process, POSIX OOP/PROGRAM, Win32 PROGRAM),
  which additionally report a pump I/O failure as `GPTPS_E_IO` rather than a timeout.

### Fixed — fork and allocator safety

- **The OOP child no longer calls the allocator.** `gptps_run_capture` duplicated the
  task's result with `gptps_malloc` inside the forked child; if the host installed a
  lock-guarded allocator via `gptps_set_allocator`, that lock could have been held by a
  thread that did not survive the fork. It now hands out the buffer directly (the child
  `_exit`s straight after writing, so nothing leaks).
- **A host `fork()` is detected.** An engine created *before* a fork now returns
  `GPTPS_E_SHUTDOWN` from every entry point in the child rather than deadlocking on a
  mutex a vanished thread may hold. An engine opened fresh in the child is unaffected —
  the fork-a-worker-process pattern (`gptps_xport`) keeps working. New HAL entry points:
  `gptps_hal_thread_id`, `gptps_hal_fork_guard_install`, `gptps_hal_fork_generation`.

### Fixed — durable_queue survived one full disk and then bricked

A short write left a **partial record in the middle of the journal**, and replay stops
at the first record it cannot verify — so every valid record after it was silently
discarded. stdio also latches its error flag, so the queue refused every subsequent
write for the life of the process even after space was freed. Failed appends now roll
the journal back to its previous length and clear the error.

### Changed — CI can now actually fail

- The **ThreadSanitizer job** hand-listed ten test binaries and six `.c` files, so every
  test and add-on added after it was written was silently not covered — including
  `test_stress`, written specifically for TSan, and all seven add-ons. It now builds
  with CMake and runs the whole suite (excluding only `bench_pool`, for runtime).
- The **s390x big-endian job** used an include-list that skipped `abi` — the
  struct-layout gate, which is precisely what a big-endian job is for — while its own
  comment claimed serialization was covered. Both selectors are now EXCLUDE lists, so a
  new test is covered by default: 24 tests there now, up from 17.
- The **freestanding job's** `ldd | grep pthread` assertion was vacuous: glibc ≥ 2.34
  merges libpthread and libdl into `libc.so.6`, so it passed even for a program calling
  `pthread_create`. It now asserts on undefined symbols (`nm -u`), which is real evidence.
- Added a **weekly scheduled run**, so a dormant repo's green badge stays a statement
  about today.
- Two data races fixed in test/example code that the hand-rolled TSan job never
  compiled: `examples/task_control.c` published a result across threads with a plain
  store, and it is a file people copy.

### Added — regression tests for all of the above

- `tests/test_hang.c` — re-entrant shutdown/step, a no-timeout external child that never
  exits (both the never-writes and the closes-stdout-then-lives-on shapes), zero-backoff
  service restart, and the dead-letter cap. The failure mode of every check is a hang or
  unbounded growth, so the CTest `TIMEOUT` is part of the assertion. Verified to **hang**
  against the pre-fix tree.
- `tests/test_reconcile.c` — every submitted handle reaches exactly one terminal event
  across `REMOVE_CANCEL`, the `DROP` policy, and cancel-while-running, plus the
  cancel-vs-timeout distinction. Verified to **fail 4 checks** against the pre-fix tree.
- `tests/prog_helper.c` gained an `eofhang` mode (write, close stdout, keep running).
- `tests/test_settings.c` no longer pins an absolute setting count — it asserts the
  documented keys plus the per-task delta, so a new core knob is not a false regression.

### Added — the licence travels with the code

Every file under `src/`, `include/`, `addons/`, `freestanding/`, `examples/` and
`tests/` now carries an `SPDX-License-Identifier: MIT` header, and
`tools/amalgamate.sh` emits the full MIT text into **both** generated files. The
single-file drop-in is the distributed form for anyone who vendors GPTPS, and `LICENSE`
requires its notice "in all copies or substantial portions of the Software" — so the
artifact the architecture exists to enable was shipping without it. A CI step now
asserts the notice is present.

### Changed — append-safe ABI guards for all input structs
- The remaining caller-supplied input structs — `gptps_config`, `gptps_submit_options`,
  `gptps_allocator`, `gptps_addon` — now validate `struct_size` against a **frozen
  minimum** (the end of the last current field) instead of the live `sizeof`. Freezing
  the floor means appending a field to any of them later will not reject a caller
  compiled against today's header — finishing the append-only ABI discipline the header
  promises (previously only `gptps_task_def` was append-safe). No behavior change for a
  normal caller (which passes `struct_size == sizeof`); `test_abi` checks the floor is
  accepted and one byte below it rejected.

### Changed — shorter submit critical section (contention relief)
- `gptps_submit` / `gptps_submit_ex` now copy the payload, allocate the work item, and
  create its cancel flag **before** taking the engine lock, instead of inside it. None
  of that needs engine state, so moving it off-lock shortens the critical section every
  producer contends on — a measurable win for large payloads and many concurrent
  submitters (and for each `gptps_pool` shard). Strictly a default improvement: no API
  change, no behavior change, and no second concurrency model — the engine keeps its one
  simple, correct lock. (A rejected submit now does a wasted copy, but reject is the rare
  path.) New `test_stress`: 8 producer threads × 400 submits with checksummed payloads,
  all delivered intact; TSan- and ASan-clean.

### Added — optional platform-optimized HAL (scale knob)
- **`-DGPTPS_HAL_FAST=ON`** builds the POSIX HAL with **adaptive (spin-then-block)
  mutexes** on glibc — a latency knob for the engine's short, contended critical
  sections under high submit/dispatch load. Same lock semantics (no correctness
  change); it stays **OFF by default**, so the portable pthread HAL is the untouched
  default. The whole HAL is a module boundary, so scaling here needs no core change —
  and a downstream can swap the HAL source wholesale for its own platform-optimized
  one. CI builds and tests the fast variant (`hal_fast` job).

### Added — ABI 1.12: pluggable scheduler seam
- **`gptps_set_scheduler(e, fn, ud)`** makes the admission ORDERING a swappable
  policy without touching the core. The dispatcher's *mechanism* stays fixed and
  general — admit the best-ordered pending item that fits the live budget, skip a
  too-large item to backfill smaller work (no head-of-line blocking), reserve for a
  repeatedly-skipped top item so it can't starve. What "best-ordered" *means* was
  hard-wired to scheduling priority; now a hook returns an `int64` score per item
  (`gptps_sched_input`: task, cost, priority, attempt, enqueue time, payload) and the
  dispatcher admits the highest score that fits — so deadline-first, per-tenant
  fair-share, cost-aware, or aging disciplines are composable, not core forks. Default
  (no hook) is unchanged priority/FIFO ordering, with zero added overhead. Also on the
  host-table ABI (`GPTPS_SEAM_SCHEDULER`) so add-ons can install one. (`test_sched_seam`.)

### Added — scale-OUT by composition: the worker-process transport add-on
- **`addons/gptps_xport`** forks N persistent worker **processes** and ships each submit
  to one over IPC (a socketpair), marshalling the result back — so work runs in a
  SEPARATE address space (crash-isolated, independently capped), the reference consumer
  of `GPTPS_SEAM_TRANSPORT`. The local socketpair is the only thing between this and
  cross-MACHINE execution: swap it for a TCP socket and the same length-prefixed protocol
  reaches another host. Engine-agnostic (you supply a handler; inside it you may drive a
  gptps engine or anything), round-robin routed, thread-safe, **no core change**. POSIX
  only (fork), like `EXEC_OOP`. Two adversarial reviews (fork/fd lifecycle + protocol/
  concurrency) found it correct; the fixes from them (SO_NOSIGPIPE on the worker socket
  for macOS, a message-length cap) are included. (`test_xport`: proves out-of-process
  execution via the worker pid, fan-out across workers, error/empty round-trips.)

### Added — scale-up by composition: the shard/router add-on
- **`addons/gptps_pool`** runs N independent engine shards (each its own lock +
  dispatcher + worker pool) and routes each submit to one of them, scaling past the
  single-node single-writer ceiling **without any core change** — the proof that the
  engine scales the modular way. `gptps_pool_submit` spreads load round-robin;
  `gptps_pool_submit_keyed` pins a key to a fixed shard (per-tenant affinity / per-key
  order); a returned `gptps_pool_handle` tags the shard so `gptps_pool_cancel` routes
  back. Built entirely on the public API. (`test_pool`: even spread, affinity,
  handle-routed cancel, cross-shard dead-letter aggregation.) `examples/bench_pool`
  is a reproducible proof: on a 32-core box, aggregate tiny-task throughput rose from
  ~15k items/sec at 1 shard to ~290k at 8 (≈19x) — the single-writer ceiling, then
  composition breaking past it.

### Added — ABI 1.11: long-running service tasks
- **`GPTPS_TASK_SERVICE`** (a new `gptps_task_def.flags` bit) marks a task type as a
  supervised, long-running **service** instead of a one-shot job. You start an
  instance with `gptps_submit` (start several for a pool); its `run()` is expected to
  loop until told to stop (polling `gptps_is_cancelled()`), and when it returns for
  any reason other than a stop request it is **automatically restarted** after
  `retry_backoff_seconds` (crash-restart supervision). The engine normalizes the
  failure policy for you (`on_failure = REQUEUE`, `max_retries = 0`, no timeout), at
  registration and again per submit so neither a config file nor a live settings edit
  nor a `submit_ex` override can quietly un-service an instance.
  - The submit **handle stays valid across restarts**, so `gptps_cancel(handle)` stops
    that one instance for good (no restart). `gptps_unregister_task` stops every
    instance of the type — a `DRAIN` is auto-upgraded to `CANCEL`, since a service
    never drains on its own — and **`gptps_shutdown` now stops running services**
    (raising their cooperative cancel flag) so a resident service no longer hangs
    teardown. Non-service in-flight work still drains gracefully.
  - v1 restrictions, rejected at registration with `GPTPS_E_INVAL`: `INPROC` executor
    only, `THREADED` mode only (an infinite loop cannot be run to completion by the
    `MANUAL` `gptps_step` pump), and no `timeout_seconds`.
  - **`GPTPS_TASK_RETIRE_ON_OK`** (a second flag) opts a service out of "always up":
    a clean `GPTPS_OK` return then terminally retires that instance (only a non-OK
    return restarts it) — the `Restart=on-failure` semantic vs. the default
    `Restart=always`.
- **Append-safe ABI struct guards.** Input structs are now validated against a frozen
  minimum size (`GPTPS_TASK_DEF_MIN_SIZE`) and later-appended fields are read only when
  the caller's `struct_size` covers them (`GPTPS_STRUCT_HAS`), instead of rejecting any
  struct smaller than the current `sizeof`. This is what lets `gptps_task_def` grow the
  `flags` field without breaking a caller compiled against an older header — honoring
  the header's append-only ABI promise. `gptps_task_def.flags` is a `uint64_t` (not
  `uint32_t`) specifically so the appended field cannot fall inside a pre-v1.11 struct's
  trailing padding on 32-bit ABIs (ARM32/AAPCS, MIPS32) — which would have made
  `struct_size` detection ambiguous; a compile-time assertion enforces this invariant.

### Fixed
- **Program executor no longer mutates the host's SIGPIPE disposition.** The POSIX
  external-program executor suppressed SIGPIPE for its stdin writes with a process-wide
  `signal(SIGPIPE, SIG_IGN)` — a side effect on the embedding application. It now
  suppresses SIGPIPE without touching global state: per-fd (`F_SETNOSIGPIPE`) on
  macOS/BSD, and per-thread (`pthread_sigmask` block, with a `sigtimedwait` drain of any
  pending signal before restoring the mask) on Linux. `test_program` now asserts the
  host's SIGPIPE disposition is unchanged after a program task.
- **External-program executor deadlock on a large payload (POSIX).** `gptps_program_execute`
  wrote the *entire* payload to the child's stdin before it began reading stdout, so a
  streaming child (one that emits output while still consuming input) deadlocked once both
  pipes filled — reachable with any payload larger than the pipe buffer. The parent now pumps
  stdin and stdout **concurrently** in a single `poll` loop (non-blocking stdin writes
  interleaved with stdout reads). The same bug also meant a large payload to a stdin-ignoring
  child blocked *before* the deadline was ever enforced; the deadline now governs the whole
  exchange.
- **Out-of-process / program tasks are now cancellable.** Both POSIX executors and the Win32
  program executor take the item's cooperative cancel flag and wait in bounded (~200 ms)
  slices, so `gptps_cancel(handle)` and `gptps_unregister_task(..., CANCEL)` hard-kill a
  running child — even one with `timeout_seconds == 0`, which previously waited forever and
  could not be stopped. The child's cgroup-join path (`cg_write_file`) is now allocation-free,
  closing a malloc-between-fork-and-exec hazard under a custom allocator.
- **Named-resource reservation leak on retry/restart.** A task with a `gptps_define_resource`
  cost allocated a per-item reservation snapshot on admission that was only released from the
  budget ledger — not freed — on completion, so a re-admitted item (a retry, or a service's
  REQUEUE restart) leaked the previous snapshot. For a long-running service this was an
  unbounded leak. The snapshot is now freed at release, symmetric with admission.
- **`gptps_cancel` could miss an item briefly sitting in the completion queue.** A cancel
  arriving in the narrow window between a worker posting a finished item and the dispatcher
  reaping it returned `GPTPS_E_NOTFOUND` without cancelling, so a crash-restarting service
  could dodge the cancel and restart. `gptps_cancel` now also scans that queue, honoring the
  "stops the instance for good" guarantee.

### Added — ABI 1.10: generic named-resource budgets
- **`gptps_define_resource(e, name, budget)`** declares an arbitrary named,
  budgeted admission resource (GPUs, I/O bandwidth, license seats, a per-tenant
  quota — anything). **`gptps_set_task_resource_cost(e, task, resource, amount)`**
  declares a task type's per-item cost against it, and **`gptps_resource_usage`**
  introspects budget vs. reserved. The dispatcher admits an item only while every
  resource it costs still fits, reserving on admit and releasing on terminal —
  generalizing admission beyond the dedicated memory budget. An item whose cost
  exceeds a whole budget is rejected at submit with `GPTPS_E_BUDGET`. This makes
  the cost/admission side as generic as the settings registry; "gpu" is now just a
  named resource (the `gpu_units` field and gpu_quota add-on remain for back-compat).
  All three are also on the host-table ABI for add-ons.

### Added — ABI 1.9: modularity & portability gap-closure
- **Per-item constraint context.** The constraint/admission hook now receives a
  `gptps_constraint_input` (task name, cost, **item handle**, and **payload**)
  instead of just `(name, cost)`. This is the keystone that makes per-item
  add-ons — dependencies, dedup/idempotency, per-tenant admission — buildable on
  the seam. The `GPTPS_SEAM_CONSTRAINT`/`GPTPS_SEAM_OBSERVER` seams are now frozen.
- **`gptps_cancel(handle)`** cancels a single submitted item (queued, admitted, or
  in-flight) with a terminal event and a no-op on unknown/already-terminal handles.
- **Backpressure.** `gptps_limits.max_intake_depth` (and the live
  `limits.max_intake_depth` setting) bound the intake queue; `gptps_submit` returns
  the long-reserved `GPTPS_E_FULL` once it is full.
- **`gptps_submit_ex`** applies per-submit overrides (priority / failure policy /
  sub-second deadline) without cloning the task type.
- **`gptps_unregister_constraint` / `gptps_unregister_observer`** (also in the
  host table) close the register-only asymmetry and enable add-on hot-unload.
- **`gptps_set_log_sink`** redirects/silences the core's diagnostics (no-stdio hosts).
- **`gptps_version()` / `GPTPS_VERSION_*`** expose the release version (distinct
  from the ABI version).
- **`gptps_task_def.child_setup`** — an optional fork-time hook for OOP/PROGRAM
  children to harden themselves (chdir, setenv, setrlimit, drop privs, seccomp,
  close fds) before exec.
- **`GPTPS_EV_DROPPED`** — a terminal event when an item is discarded under the
  DROP policy, so observers can reconcile every submitted item.
- **Orchestration add-on** (`addons/gptps_orch.*`): run-after / fan-in task
  dependencies built purely on the public seams (observer + submit), no core changes.
- **Freestanding reference** (`freestanding/`): a stub HAL + demo proving the C99
  core runs in MANUAL mode with no pthread/dl/fork and no libc heap, compiled
  `-ffreestanding` and run in CI.
- **CI:** a 32-bit (i386) + big-endian (s390x under QEMU) job, a freestanding job,
  and TSan coverage extended from 5 to 10 tests.

### Changed
- Container-aware auto-tune: `gptps_hal_detect` clamps CPU/RAM to cgroup v2
  `cpu.max` / `memory.max` and the CPU affinity mask, so sizing fits the container.
- `GPTPS_EV_QUEUED` is emitted with the engine lock released (a slow observer no
  longer stalls admission); it now fires on the submitting thread.

### Fixed
- **`durable_queue`**: propagate fsync/fflush errors as `GPTPS_E_IO` (was a silent
  false-success), fsync the parent directory after the compaction rename, and
  **quarantine** dead-lettered records (retain the poison payload across crashes;
  `gptps_dq_quarantined` / `gptps_dq_drain_quarantine`) instead of dropping it.
- OOP/PROGRAM pipe fds are now close-on-exec, fixing a hang where a concurrent
  PROGRAM child could pin another executor's pipe open.
- Documentation truthfulness: removed the stale "no implementation yet" header
  banner; corrected `event.mem_bytes` (declared cost, not measured RSS, for OOP);
  clarified the embedded example's "no libc heap" claim (core only; see
  `freestanding/` for a true no-libc build).
- Test suite: fixed a timing race in `test_taskmgmt` (deterministic under load).

### Added — runtime task management + generic settings (control plane)
- **Task lifecycle API** turns the registry into a live control surface:
  - `gptps_unregister_task(e, name, flags)` removes a task type at runtime with a
    chosen policy — `GPTPS_REMOVE_REJECT_IF_BUSY` (default; fails `E_BUSY` if work
    is queued/in-flight), `GPTPS_REMOVE_DRAIN` (tombstone, let queued + in-flight
    finish without retries, then free), or `GPTPS_REMOVE_CANCEL` (drop queued,
    cooperatively cancel in-flight, then free). THREADED mode blocks until the
    drain/cancel completes; MANUAL mode (no in-flight work between `gptps_step`s)
    drains by stepping first, or CANCEL drops the backlog. A removed name is free
    to re-register, its `tasks.<name>.*` settings are torn down, and retained
    dead-letter items survive (their name still resolves after the type is gone).
  - `gptps_task_count` / `gptps_task_get_info` / `gptps_task_exists` enumerate the
    registry (name, exec kind, priority, cost, policy, enabled/draining state, and
    live queued/running/dead counts) — the introspection the TUI renders from.
  - `gptps_set_task_enabled` pauses/resumes a type reversibly (rejects new submits
    while keeping its config and stats).
  - `gptps_clone_task` duplicates a type under a new name (shares run/exec/argv,
    copies cost+policy+priority, re-layers `[tasks.<dst>]` config) — the "tweak a
    copy" operation.
- **Generic settings without per-key glue:**
  - `gptps_define_global` registers an engine-stored, typed, validated global knob
    under any dotted key (round-trips through TOML, editable in the settings pane).
  - `gptps_define_task_setting` registers a per-task schema materialized as
    `tasks.<name>.<leaf>` on every task (existing + future), each instance carrying
    its own value; `gptps_task_setting_int` / `gptps_task_setting_str` read this
    task's resolved value from inside an in-process `run()`.
  - Both validate by type with `"min..max"` ranges and `"a|b|c"` enum choices.
- **Host-table ABI** grows by four routines (`unregister_task`, `task_exists`,
  `define_global`, `define_task_setting`) so add-ons share the control plane.
- **Terminal control plane (`tui` add-on):** a **task manager** pane (list with
  live counts; inspect → per-task settings editor; pause/resume; clone; create a
  `GPTPS_EXEC_PROGRAM` task from a typed name + argv; delete with a confirm dialog
  showing the queued/in-flight count, drain or cancel-force) and a **dead-letter**
  pane (bulk re-submit / discard). New dashboard keys `t` (tasks) and `l` (dead
  letter). All still pure render-to-string + headless-testable.
- ABI minor 7 → 8 (additive). New status `GPTPS_E_BUSY`.

### Added — portability: single-threaded / embeddable execution
- **MANUAL execution mode** (`gptps_config.mode = GPTPS_RUN_MANUAL`): the engine
  spawns **no threads** and is driven cooperatively by the caller via the new
  `gptps_step()` pump, which runs runnable tasks to completion on the calling
  thread. Needs only the HAL mutex/clock/flag primitives — never
  `gptps_thread_start`/`cond_wait` — so it ports to single-threaded hosts and
  bare-metal. The threaded dispatcher and the manual pump share one `engine_pass()`
  (admission/retry/dead-letter logic), so scheduling semantics are identical.
  ABI minor 5 → 6 (additive). Threaded engines reject `gptps_step` with `E_INVAL`.
- **Allocator hook** (`gptps_set_allocator`): redirect *all* core allocation
  process-wide to a custom `malloc`/`realloc`/`free` (e.g. a static pool on a host
  with no libc heap), SQLite-style. Defaults to the C library; pass `NULL` to reset.
  Covers the portable core (engine, settings, config, executors); the HAL manages
  its own memory (replace it for exotic RAM). ABI minor 6 → 7 (additive).
- **`examples/embedded.c`**: GPTPS with **no worker threads and no libc heap** —
  MANUAL mode + a static-arena allocator — the bare-metal shape end to end.

### Changed — friendlier terminal dashboard (`tui` add-on)
- **Discoverability:** a `?` **help overlay** documenting every key, and a complete
  inline legend so `s`/`m`/`p`/`j`/`k` are no longer hidden.
- **Action feedback:** a transient toast confirms actions ("submitted Work",
  "paused", "kpi -> full").
- **Adaptive layout:** the dashboard reads the terminal size (`TIOCGWINSZ` /
  `GetConsoleScreenBufferInfo`, fallback 80×24) and scales the gauge, fits the
  recent-log to the window height, and spans the title bar/rule to width.
- **Polish:** a framed title bar, flicker-free redraw (per-line erase instead of a
  full-screen clear), a Unicode block gauge with ASCII fallback, and semantic color
  (ok% green/yellow/red). New `gptps_tui_config.unicode` (-1 auto / 0 ASCII / 1 on).
  All changes preserve the pure render-to-string model and stay headless-testable.

## [0.2.0] - 2026-06-21

A unified, runtime, persistable **settings subsystem** layered over the existing
config — every knob (core, per-task, add-on) is now introspectable, validated,
editable live, savable, and watchable from one API. ABI minor 3 → 5 (additive).

### Added — settings registry
- Typed **registry**: introspection (`gptps_settings_count` /
  `gptps_settings_get_info`), validated string get/set (`gptps_settings_get` /
  `gptps_settings_set`), and `gptps_register_setting` — schema + accessor binding,
  so the live engine/add-on state stays the single source of truth (no drift).
- Dotted keys over core (`limits.*`, `scheduler.*`), per-task (`tasks.<name>.*`),
  and add-on (`tui.*`, `gpu_quota.*`) settings; per-setting `hot` vs restart-only.
- **Validation** the raw TOML path lacked: bad enum / out-of-range / wrong type are
  rejected with `GPTPS_E_CONFIG` instead of being silently ignored.

### Added — persistence
- `gptps_settings_save` / `gptps_settings_reload` round-trip, with a portable
  atomic-replace HAL primitive (`gptps_hal_atomic_replace`: `rename` / `MoveFileEx`).

### Added — extensibility & UI
- `register_setting` host-table routine (append-only) so dlopen'd add-ons register
  their own settings; the `tui` and `gpu_quota` add-ons register theirs.
- A live **Settings pane** in the `tui` dashboard (`s`): browse / edit / save at runtime.
- `gptps_settings_watch` change-watch callback — react to live edits (audit / auto-save).

## [0.1.0] - 2026-06-19

First tagged release: a complete, embeddable C99 general-purpose task processor,
tested under CTest + ASan/UBSan + ThreadSanitizer on Linux, macOS, and Windows.

### Core
- Single-writer dispatcher + worker pool; one mutex guards shared state, atomics
  confined to the HAL.
- Declared-cost-fits-live-budget admission ("self-throttling"): a task starts only
  if it fits the live memory budget and a worker slot.
- Priority scheduling with **skip-to-fit** backfill and bounded **reservation** so a
  too-large task never head-of-line-blocks and never starves
  (`gptps_set_task_priority`, `[scheduler] reserve_after_skips`).
- Failure engine: per-task `timeout` / `max_retries` / `retry_backoff` /
  `on_failure` (dead_letter | drop | requeue); cooperative-cancel deadline watchdog.
- Dead-letter retention + `gptps_dead_letter_drain` / `gptps_dead_letter_count`.
- Lifecycle events + multiple observers; admission constraints (admit/deny/defer).

### Executors
- `GPTPS_EXEC_INPROC` (in-process, cooperative cancel).
- `GPTPS_EXEC_OOP` (POSIX: fork + run, OS-capped, hard-killed).
- `GPTPS_EXEC_PROGRAM` (any binary; payload→stdin, stdout→result) — POSIX
  fork+exec with process-group kill, and Windows `CreateProcess` + Job Object.
- Accurate memory enforcement: cgroup v2 `memory.max` (`GPTPS_E_NOMEM` on OOM) with
  `RLIMIT_AS` fallback on POSIX; Job Object memory limit on Windows.

### Configuration
- TOML-subset config file (`gptps_open(path)`): `[limits]`, `[scheduler]`,
  `[task_defaults]`/`[tasks.<name>]` overrides, and `addons = [...]` auto-load.

### Add-ons (in `addons/`, built on the public API)
- `durable_queue` — crash-durable submission (append-only journal, fsync-before-
  enqueue, replay survivors; at-least-once).
- `gpu_quota` — GPU-unit admission quota (constraint + observer).
- `wasm_exec` — run `.wasm` modules as tasks via a pluggable runtime hook; also
  runnable with no add-on via `GPTPS_EXEC_PROGRAM` + a wasm runtime CLI.

### Platforms & packaging
- Linux + macOS (full) and Windows (Win32 HAL; in-process + external-program
  executors). `GPTPS_EXEC_OOP` is POSIX-only (needs `fork`).
- Stable, versioned host-table ABI for dlopen'd add-ons (currently 1.3).
- Builds three ways: CMake (with `install()` + `find_package(gptps)` + pkg-config),
  the single-file amalgamation (cross-platform), and a plain `cc -std=c99`.
- CI: build/test on Linux + macOS + Windows, single-file amalgamation, ASan/UBSan,
  ThreadSanitizer.

[0.2.0]: https://github.com/Fikoko/GPTPS/releases/tag/v0.2.0
[0.1.0]: https://github.com/Fikoko/GPTPS/releases/tag/v0.1.0
