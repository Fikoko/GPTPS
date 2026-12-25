/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps.h - GPTPS: General Purpose Task Processing System
 *
 * An embeddable, in-process C99 task-processing library ("the SQLite of task
 * processors"): link libgptps, register a task once, submit work, and the
 * engine runs it under per-task resource budgets and a failure policy,
 * auto-tuned to the host hardware. Task logic is supplied directly (in-process
 * C function pointers) or by add-ons loaded via the stable host-table ABI.
 *
 * STATUS: implemented and tested (Linux + macOS full; Windows core). This public
 * header is the one can't-reverse decision; everything else hangs off it - grow
 * it by APPENDING only (see ABI DISCIPLINE below).
 *
 * ============================================================================
 * DATA FLOW (M1)
 * ============================================================================
 *
 *   host program                 engine (single-writer dispatcher)
 *   ------------                 ---------------------------------
 *   gptps_open(cfg) ───────────► [config model + auto-tune + HAL + pool]
 *   gptps_register_task() ─────► [task registry]
 *   gptps_submit(name,bytes) ──► [intake queue] ─┐
 *                                                │  dispatcher (owns ledger):
 *                                                ▼  admit iff declared cost
 *                                          [admission ledger]   fits live budget
 *                                                │              AND constraints
 *                                   fits ────────┼──── no ──► defer(retry_after)
 *                                                ▼
 *                                          [executor]
 *                                          ├─ IN-PROCESS  (fast, advisory)
 *                                          └─ OUT-OF-PROC (OS-capped, enforced)
 *                                                │
 *                                   run() ───────┤   watchdog: deadline → cancel
 *                                                ▼            flag (in-proc) /
 *                                          [failure engine]   hard-kill (oop)
 *                                          retries/backoff →
 *                                          requeue | drop | dead_letter
 *                                                │
 *                                   release budget; emit events
 *
 * ABI DISCIPLINE (read before touching any struct below)
 *   - All handles are OPAQUE; never expose struct layout to add-ons.
 *   - Every caller-extensible struct's FIRST field is `size_t struct_size`,
 *     set by the caller to sizeof(that struct). The core uses it to stay
 *     compatible across versions.
 *   - Structs may ONLY grow by APPENDING fields. Never reorder/remove/retype.
 *   - Bump GPTPS_ABI_VERSION_MINOR on additive change; MAJOR on incompatible.
 */
#ifndef GPTPS_H
#define GPTPS_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- ABI version (semantic; loader refuses MAJOR mismatch) ---------------
 * 2.0 is the FIRST and, by design, the LAST breaking change: it removes two
 * fields from gptps_cost (gpu_units, est_duration_ms - see the struct) in the
 * only window the append-only rule below leaves open, the one before 1.0. From
 * here the rule binds: structs grow by appending, never by reshaping, and MAJOR
 * does not move again without a reason worth breaking every add-on for.
 *
 * 1.x history, for anyone porting: result fields, argv/PROGRAM, constraints and
 * observers, task priority, dead-letter drain, the settings registry and its
 * change-watch, MANUAL mode (gptps_step), the allocator hook, runtime task
 * management, generic global + per-task settings; 1.9 added per-item constraint
 * context, cancel-by-handle, bounded intake, submit_ex overrides, the log sink,
 * child_setup and EV_DROPPED; 1.10 the generic named-resource budgets; 1.11
 * SERVICE tasks; 1.12 the pluggable scheduler seam.
 *
 * 2.x: 2.1 the plug-in tier seams; 2.2 appends `flags` to gptps_task_info and adds
 * gptps_task_flags, so a caller can finally see whether a registered type is a
 * SERVICE; 2.3 appends `flags` to gptps_event (GPTPS_EV_FLAG_*); 2.4 appends to
 * gptps_config the bounded-mode fields, then max_dead_letters and shutdown_grace_ms
 * (with GPTPS_LIMIT_NONE); 2.5 appends `measures` / `n_measures` to gptps_event
 * (gptps_measure, docs/MEASUREMENTS.md) and adds the GPTPS_EV_SAMPLE kind; 2.6
 * appends the process executors' CPU and I/O caps to gptps_task_def
 * (cpu_max_millicpus, io_max_read_bps, io_max_write_bps) with the cpu.throttled_ms
 * measurement, and a due time: GPTPS_SUBMIT_DEADLINE + deadline_in_ms on
 * gptps_submit_options, carried to the seams as deadline_ms on gptps_sched_input and
 * gptps_constraint_input (which also gains now_ms), and the options an item was
 * submitted with on its gptps_dead_letter (`options`), for a re-drive, and the
 * scheduler seam's GPTPS_SCHED_STABLE flag; 2.7 appends `work_dir`, `env`,
 * `stop_grace_ms` and `stderr_tail_bytes` to gptps_task_def for GPTPS_EXEC_PROGRAM,
 * `stderr_tail` / `stderr_tail_len` to gptps_event and gptps_dead_letter, and adds
 * the exit.code / exit.signal measurements and their unit, GPTPS_UNIT_CODE; 2.8 appends
 * `measures` / `n_measures` to gptps_dead_letter, `key_copy` / `desc_copy` to
 * gptps_setting_info and `name_copy` to gptps_task_info, adds GPTPS_TASK_DIE_WITH_HOST
 * and the start.error measurement, and appends `task_flags` and `event_measure` to the
 * host table (gptps_api_routines); 2.9 makes gptps_task_get_info's counters O(1) and
 * adds gptps_engine_counts (gptps_engine_totals); 2.10 adds gptps_settings_provisional
 * and gptps_settings_hold (a settings file's keys apply whatever order it lists them in)
 * and appends `settings_provisional` and `settings_hold` to the host table; 2.11 adds
 * gptps_shutdown_ex (gptps_shutdown_options: the dead letters a shutdown leaves, to the
 * host before the engine is freed) and appends `attempts_run` to gptps_dead_letter;
 * 2.12 adds a start time, GPTPS_SUBMIT_NOT_BEFORE, carried by gptps_submit_ext (the
 * growable successor of gptps_submit_options, which gptps_dead_letter's embedding of it
 * froze), and appends `not_before_in_ms` to gptps_dead_letter; and, also 2.12, a
 * per-item opaque tag, GPTPS_SUBMIT_TAG (gptps_submit_ext.tag), echoed as `tag` on
 * gptps_event, gptps_sched_input, gptps_constraint_input and gptps_dead_letter, the
 * item's due time appended to gptps_event as `deadline_ms`, gptps_ctx_handle and
 * gptps_ctx_tag, and `ctx_handle` / `ctx_tag` appended to the host table; and, also
 * 2.12, the control plane: gptps_set_task_dispatch_paused (a type's queued work held,
 * submits still taken), gptps_cancel_task_items (GPTPS_CANCEL_RUNNING), gptps_item_state
 * (gptps_item_phase, gptps_wait_reason), a per-type intake cap appended to
 * gptps_task_def as `max_queued` (tasks.<name>.max_queued), `dispatch_paused` and
 * `max_queued` appended to gptps_task_info, `paused` to gptps_engine_totals, and
 * `set_task_dispatch_paused` / `cancel_task_items` / `item_state` to the host table;
 * and, also 2.12, snooze, external completion and preemption: the GPTPS_SNOOZE and
 * GPTPS_PENDING statuses, gptps_snooze / gptps_ctx_snoozes, gptps_complete_later /
 * gptps_complete (gptps_completion), gptps_cancel_ex (GPTPS_CANCEL_REQUEUE), the
 * GPTPS_EV_SNOOZED kind with GPTPS_EV_FLAG_PREEMPTED, GPTPS_ITEM_PENDING,
 * GPTPS_WAIT_SNOOZED, `pending` appended to gptps_engine_totals, and `snooze`,
 * `ctx_snoozes`, `complete_later`, `complete` and `cancel_ex` to the host table;
 * and, also 2.12, hooks for embedded and tickless hosts: gptps_next_wake_ms
 * (GPTPS_WAKE_NONE), and the thread hooks worker_start / worker_stop / worker_user
 * appended to gptps_config (GPTPS_WORKER_DISPATCHER), and gptps_progress with the
 * GPTPS_EV_PROGRESS kind (progress.done / progress.total) and `progress` appended to
 * the host table; and the measure.inproc_cpu setting, with which an in-process
 * attempt's FINISHED / FAILED carry cpu.user_ms / cpu.sys_ms from the new OPTIONAL HAL
 * function gptps_hal_thread_cpu; and gptps_task_lookup (exists + flags under one lock)
 * with `task_lookup` appended to the host table. Additive, and the loader compares MAJOR only, so no existing add-on is refused. */
#define GPTPS_ABI_VERSION_MAJOR 2u
#define GPTPS_ABI_VERSION_MINOR 12u
#define GPTPS_ABI_MAGIC         0x47505450u /* "GPTP" */

/* --- release version (distinct from the ABI version above) ----------------
 * GPTPS_VERSION_* track the project RELEASE; GPTPS_ABI_VERSION_* track the binary
 * add-on contract (host-table + structs) and bump only when that changes. They
 * move INDEPENDENTLY. Versioning policy: as of 1.0 this project follows semantic
 * versioning - a breaking change bumps MAJOR, and deprecated API is kept for one
 * MAJOR with a documented replacement. The pre-1.0 licence to break things
 * between minors is spent; ABI 2.0 (see above) was the last use of it. */
#define GPTPS_VERSION_MAJOR 1
#define GPTPS_VERSION_MINOR 17
#define GPTPS_VERSION_PATCH 0
#define GPTPS_VERSION_STRING "1.17.0"

/* --- export / visibility ------------------------------------------------- */
/* Default build is a STATIC library, so GPTPS_API is undecorated. Define
 * GPTPS_BUILD_DLL when building gptps as a DLL, or GPTPS_USE_DLL when linking
 * against one. Add-on .so/.dll always export their init symbol. */
#if defined(_WIN32)
#  if defined(GPTPS_BUILD_DLL)
#    define GPTPS_API __declspec(dllexport)
#  elif defined(GPTPS_USE_DLL)
#    define GPTPS_API __declspec(dllimport)
#  else
#    define GPTPS_API            /* static library: no decoration */
#  endif
#  define GPTPS_ADDON_EXPORT __declspec(dllexport)
#else
#  define GPTPS_API __attribute__((visibility("default")))
#  define GPTPS_ADDON_EXPORT __attribute__((visibility("default")))
#endif

/* --- opaque handles ------------------------------------------------------ */
typedef struct gptps      gptps;      /* engine instance */
typedef struct gptps_ctx  gptps_ctx;  /* per-run context, passed to a task */
typedef uint64_t          gptps_handle; /* identifies one submitted work item */

/* --- status: uniform return convention, no silent failures --------------- */
typedef enum {
    GPTPS_OK = 0,
    GPTPS_E_NOMEM,        /* allocation failed */
    GPTPS_E_INVAL,        /* bad argument / struct_size mismatch */
    GPTPS_E_NOTFOUND,     /* unknown task name */
    GPTPS_E_DUP,          /* task name already registered */
    GPTPS_E_BUDGET,       /* declared cost can never fit max budget (reject at submit) */
    GPTPS_E_FULL,         /* queue full, or every item of a bounded engine in use */
    GPTPS_E_TIMEOUT,      /* task exceeded timeout_seconds */
    GPTPS_E_CANCELLED,    /* task observed cancellation */
    GPTPS_E_ABI,          /* add-on ABI magic/version/size mismatch */
    GPTPS_E_CONFIG,       /* config parse / validation error */
    GPTPS_E_IO,           /* transport / child-process I/O error */
    GPTPS_E_TASK,         /* task returned a non-OK application error */
    GPTPS_E_SHUTDOWN,     /* engine is shutting down */
    GPTPS_E_DENIED,       /* a constraint hook rejected admission */
    GPTPS_E_BUSY,         /* refused rather than wait, e.g. a task removal with work
                           * outstanding (REJECT_IF_BUSY; DRAIN in MANUAL mode; any removal
                           * that would wait, from a task body or a callback on an engine
                           * thread), gptps_shutdown / gptps_step from a task body or any
                           * callback, or an add-on's call that would wait on its own
                           * callback thread (gptps_xport_submit), or a setup call on a
                           * bounded engine after its first submit (docs/BOUNDED.md) */
    /* ABI 2.12: the two statuses below are not errors - a task body RETURNS them to say
     * how its attempt goes on, and no call in this API fails with either. */
    GPTPS_SNOOZE,         /* "run me again later, on the same handle": the attempt is set
                           * aside without being spent (gptps_snooze; GPTPS_EV_SNOOZED) */
    GPTPS_PENDING         /* "my attempt completes later": the body took a completion
                           * token and someone calls gptps_complete with it */
} gptps_status;

GPTPS_API const char *gptps_strerror(gptps_status s);

/* Release version string (== GPTPS_VERSION_STRING the library was built from). */
GPTPS_API const char *gptps_version(void);

/* --- on-failure policy --------------------------------------------------- */
typedef enum {
    GPTPS_ON_FAILURE_DEAD_LETTER = 0, /* DEFAULT (safe): retained in the in-memory dead-letter list */
    GPTPS_ON_FAILURE_REQUEUE,         /* re-enqueue for another retry cycle; bodies MUST be idempotent */
    GPTPS_ON_FAILURE_DROP             /* discard after retries are exhausted */
} gptps_on_failure;

/* --- executor kind (modular seam; enforcement is an executor property) ---- */
typedef enum {
    GPTPS_EXEC_INPROC = 0, /* fast, advisory self-throttling; cooperative cancel only */
    GPTPS_EXEC_OOP,        /* forked child runs the in-process run fn; OS-capped, hard-kill */
    GPTPS_EXEC_PROGRAM     /* fork+exec an external program (argv); payload->stdin, stdout->result */
} gptps_exec_kind;

/* --- declared cost: a FIXED VECTOR so adding dimensions later is additive,
 *     not a behavioral ABI change. Only `mem_bytes` is enforced in M1. ----- */
typedef struct {
    size_t   struct_size;     /* = sizeof(gptps_cost) */
    uint64_t mem_bytes;       /* peak memory the task expects to use */
} gptps_cost;
/* Removed in ABI 2.0: `gpu_units` and `est_duration_ms`.
 *   gpu_units      - a domain-specific field in a mechanism-only core, and one the
 *                    core never enforced (its own comment said "via add-on").
 *                    Superseded exactly by the generic NAMED RESOURCE budgets
 *                    below: gptps_define_resource(e, "gpu", n) +
 *                    gptps_set_task_resource_cost(e, task, "gpu", n). See
 *                    addons/gpu_quota.h, which is now the worked example.
 *   est_duration_ms - declared as a "scheduling hint" and read by nothing, ever.
 *                    A field no code reads is not a hint, it is a promise the
 *                    struct cannot keep; the scheduler seam (gptps_set_scheduler)
 *                    is where duration-aware ordering actually belongs.
 * Both were removed before 1.0 precisely because the append-only rule below makes
 * that impossible afterwards. */

/* --- per-task failure policy (overridable in config with the same keys) --- */
typedef struct {
    size_t           struct_size;          /* = sizeof(gptps_failure_policy) */
    uint32_t         timeout_seconds;      /* 0 = no timeout */
    uint32_t         max_retries;
    uint32_t         retry_backoff_seconds;
    gptps_on_failure on_failure;
} gptps_failure_policy;

/* ============================================================================
 * TASK CONTEXT - the only surface a task body touches at run time.
 * The cancel flag is NEVER a public field; it is read through the accessor so
 * its synchronization (C11 _Atomic / __atomic / HAL barrier) stays internal
 * and the header remains pure C99 / broadly FFI-able.
 * ==========================================================================*/
typedef enum { GPTPS_LOG_DEBUG, GPTPS_LOG_INFO, GPTPS_LOG_WARN, GPTPS_LOG_ERROR } gptps_log_level;

/* True once the item is asked to stop: a cancel, a removal, a shutdown, or its
 * deadline having passed (it compares gptps_deadline_ms() itself, so it fires in
 * MANUAL mode too, where no watchdog runs beside the body). In-process tasks MUST
 * poll this in long loops; a task that never polls cannot be stopped in-proc
 * (route UNBOUNDED or crash-prone work to a GPTPS_EXEC_OOP executor - that buys
 * a hard kill and an OS memory cap, but NOT privilege isolation; see
 * docs/SECURITY.md before running anything you actually distrust). */
GPTPS_API bool        gptps_is_cancelled(const gptps_ctx *ctx);
GPTPS_API uint64_t    gptps_deadline_ms(const gptps_ctx *ctx);  /* monotonic; 0 = none */
GPTPS_API uint64_t    gptps_now_ms(const gptps_ctx *ctx);       /* monotonic */
GPTPS_API const void *gptps_payload(const gptps_ctx *ctx, size_t *out_len); /* input bytes */
/* ABI 2.12: which item this run is - the handle gptps_submit returned for it, the same
 * on every attempt, retry and REQUEUE cycle, and a service's restarts - and the tag its
 * submit gave it (GPTPS_SUBMIT_TAG; 0 when none was given). So a body can name itself
 * to the host's own tables, report progress against the handle, or cancel siblings,
 * without the host having to smuggle either into the payload. Work in a
 * GPTPS_EXEC_OOP body too, in the forked child. 0 for a NULL ctx. */
GPTPS_API gptps_handle gptps_ctx_handle(const gptps_ctx *ctx);
GPTPS_API uint64_t     gptps_ctx_tag(const gptps_ctx *ctx);
GPTPS_API void        gptps_log(gptps_ctx *ctx, gptps_log_level lvl, const char *msg);

/* Result delivery goes through the ctx so ownership is UNIFORM across the
 * in-process and out-of-process paths (the OOP path marshals bytes anyway).
 *   _set        : core copies your bytes (valid only during this call) and frees its copy.
 *                 On a bounded engine the copy goes into a buffer of max_result_bytes,
 *                 and more than that is GPTPS_E_INVAL (the attempt keeps no result).
 *   _set_nocopy : you transfer ownership; the core calls free_cb after delivery (zero-copy
 *                 escape hatch for large results). A NULL free_cb means the buffer is
 *                 BORROWED (caller/static-owned) and the core will NOT free it.
 *                 Exactly one of these per run. */
GPTPS_API gptps_status gptps_result_set(gptps_ctx *ctx, const void *bytes, size_t len);
GPTPS_API gptps_status gptps_result_set_nocopy(gptps_ctx *ctx, void *bytes, size_t len,
                                               void (*free_cb)(void *bytes));

/* ABI 2.12: SNOOZE - run this item again later, on the same handle, without spending an
 * attempt. A body that is waiting for something outside the engine (a lock file, a rate
 * window, an upstream not ready yet) returns gptps_snooze(ctx, ms), which returns
 * GPTPS_SNOOZE. The attempt then ends with GPTPS_EV_SNOOZED (status GPTPS_SNOOZE) in
 * place of a FINISHED or FAILED - not a failure, not terminal: `attempt` does not move,
 * no RETRIED follows, and the retry budget is untouched. The item gives back its
 * concurrency slot, memory and named-resource reservations and waits in the delayed
 * queue (gptps_item_state: GPTPS_ITEM_DELAYED, GPTPS_WAIT_SNOOZED) until `ms` have
 * passed, then queues for admission like any other item - priority, budgets and
 * constraints apply again - and the next run emits a fresh STARTED with the same
 * `attempt`. Each run gets a fresh attempt deadline (timeout_seconds / a per-submit
 * timeout), so a snooze is also how a long poll stays under its timeout. Returning
 * GPTPS_SNOOZE without calling gptps_snooze snoozes for 0 ms: the item may run again in
 * the next pass.
 *   NOT BOUNDED by the engine, deliberately: polling until something is ready is a
 * legitimate unbounded wait, as a REQUEUE cycle is, and the item costs nothing while it
 * waits but its own memory. A body that wants a bound counts with gptps_ctx_snoozes and
 * fails when it has waited long enough. A cancel, a removal or gptps_shutdown ends a
 * snoozed item as they end any item waiting for a time (a FAILED / GPTPS_E_CANCELLED,
 * or the DEAD_LETTERED / DROPPED with GPTPS_E_SHUTDOWN a shutdown gives waiting work),
 * and a body that snoozes while its engine shuts down is ended so too, as a REQUEUE
 * item is: teardown never schedules another run. A THREADED shutdown with no grace
 * (limits.shutdown_grace_ms = 0) ends a snoozed item at once, as MANUAL does, rather
 * than wait for it to fall due; with a grace, one due within it runs. A body that snoozes after it was asked
 * to stop (gptps_is_cancelled) ends as the stop says, not snoozed.
 *   In-process bodies (GPTPS_EXEC_INPROC) only: in a GPTPS_EXEC_OOP child, and for an
 * executor port's gptps_run_capture, gptps_snooze returns GPTPS_E_INVAL, and a process
 * job that reports GPTPS_SNOOZE (or GPTPS_PENDING) fails its attempt with
 * GPTPS_E_INVAL - the child is gone by then, and the snooze is a decision about the
 * item, which the parent owns. A body of a GPTPS_TASK_SERVICE may snooze: its instance
 * restarts after `ms` without the restart counting as a crash. */
GPTPS_API gptps_status gptps_snooze(gptps_ctx *ctx, uint64_t ms);
/* ABI 2.12: how many times this item has snoozed since it was submitted (0 on its
 * first run, and for a NULL ctx). Never reset - not by a retry, a REQUEUE cycle or a
 * restart - so a body can bound its own polling. */
GPTPS_API uint32_t     gptps_ctx_snoozes(const gptps_ctx *ctx);

/* ABI 2.12: PROGRESS - a running body says how far it has got, for a dashboard, a
 * progress bar or a watchdog that tells a slow item from a stuck one. Emits a
 * GPTPS_EV_PROGRESS on the body's own thread, carrying `done` and, unless it is 0
 * (unknown), `total` as the measurements progress.done / progress.total, in whatever
 * unit the body counts in. The engine reads neither: they decide nothing.
 *   RATE-LIMITED, so a body may call it from its inner loop: one event per attempt
 * per GPTPS_PROGRESS_MIN_MS (100 ms, a build-time setting). A call inside that window
 * emits nothing and returns GPTPS_E_BUSY - its values are superseded by the next one
 * that gets through, or by the attempt's end; the first call of every attempt always
 * gets through. GPTPS_OK when emitted (or when nobody observes). The check is the
 * body's own: it takes no lock, so the cost of a refused call is a clock read.
 *   In-process bodies (GPTPS_EXEC_INPROC) only: in a GPTPS_EXEC_OOP child, and for
 * gptps_run_capture, it returns GPTPS_E_INVAL - the child's only channel to the engine
 * is its result, sent once as it exits, so there is no event to give a report to; a
 * PROGRAM has no ctx at all. Such a job that wants to report progress writes it
 * somewhere the host reads (a file, a socket). GPTPS_E_INVAL for a NULL ctx too. Its
 * callbacks run on the calling thread before it returns, as STARTED's do; a body that
 * pends (gptps_complete_later) reports only until it returns. */
GPTPS_API gptps_status gptps_progress(gptps_ctx *ctx, uint64_t done, uint64_t total);

/* ABI 2.12: EXTERNAL COMPLETION - an attempt that a body starts and someone else ends.
 * A body that hands its work to something asynchronous (an RPC, a GPU queue, an I/O
 * completion port, a remote worker) takes a token with gptps_complete_later, gives it
 * to whatever will finish the work, and returns GPTPS_PENDING. Its worker thread is
 * free at once; the attempt stays open - STARTED has been emitted and nothing else -
 * until any thread calls gptps_complete(e, token, status, result, len), which ends it
 * exactly as the body's return would have: a FINISHED carrying `result` for
 * GPTPS_OK, otherwise a FAILED with `status`, and the item's policy (retry, dead
 * letter, ...) follows as for any attempt. The events go out on the completing
 * thread, with the engine lock released, before gptps_complete returns.
 *
 * WHAT A PENDING ATTEMPT HOLDS. Its memory and named-resource reservations, until it
 * completes: the work is still in flight somewhere, and admission must keep counting
 * it, or a type that pends could over-commit the budget it declared. NOT its
 * concurrency slot (limits.max_concurrent_tasks): a slot is a worker thread, and
 * freeing the thread is the point - so the number of attempts in flight at once is
 * bounded by the budgets, not by the slots. Give such a type a named resource
 * (gptps_define_resource) sized to what the downstream can take, and the engine admits
 * no more than that. A pending attempt counts as running in gptps_task_info.running
 * and gptps_engine_totals.running (gptps_engine_totals.pending, appended, says how many
 * of them are pending), and gptps_item_state reports GPTPS_ITEM_PENDING.
 *
 * THE ATTEMPT'S DEADLINE STILL APPLIES. timeout_seconds or a per-submit timeout runs
 * from the attempt's start whether the body is running or pending: past it the
 * attempt ends with a FAILED / GPTPS_E_TIMEOUT (at the dispatcher's next pass, or the
 * next gptps_step in MANUAL mode), and its policy follows. A gptps_cancel ends a
 * pending item at once with FAILED / GPTPS_E_CANCELLED, on the calling thread; a
 * GPTPS_REMOVE_CANCEL removal and gptps_cancel_task_items(GPTPS_CANCEL_RUNNING) end it
 * so too, at the next pass. gptps_shutdown lets pending attempts complete within
 * limits.shutdown_grace_ms, as it lets running ones finish, and past it ends them with
 * FAILED / GPTPS_E_CANCELLED - with no grace (0) it waits for every one of them, so
 * a lost token holds a THREADED shutdown for good, just as a body that never returns
 * does. A MANUAL engine's gptps_shutdown ends them at once. Each way, exactly one
 * terminal event per handle, as always: a pending attempt is an attempt in flight.
 *
 * TOKENS. A token names one attempt of one item: the handle and a generation the item
 * advances each time a token is taken, so a token from an earlier attempt, or one
 * already used, can never complete a later one. gptps_complete returns
 * GPTPS_E_NOTFOUND for a stale token - its attempt already ended (completed, timed
 * out, cancelled, ended by a shutdown or a removal) or never pended - and nothing
 * happens; the first gptps_complete wins any race. It may come before the body has
 * returned GPTPS_PENDING (the work finished at once): the outcome is kept and applied
 * when the body returns. A body that takes a token and then returns anything but
 * GPTPS_PENDING voids it, and its own status stands; one that returns GPTPS_PENDING
 * without a token fails its attempt with GPTPS_E_INVAL. One that was asked to stop
 * meanwhile ends as the stop says. Once it holds a token a body cannot set a result
 * itself (gptps_result_set returns GPTPS_E_INVAL; one set before is dropped): the
 * completion delivers it.
 *
 * LIMITS. In-process bodies only (GPTPS_EXEC_INPROC): a GPTPS_EXEC_OOP child or a
 * PROGRAM is gone when its attempt ends, so there is nothing to leave pending - there,
 * and for gptps_run_capture, gptps_complete_later returns GPTPS_E_INVAL. Not for a
 * GPTPS_TASK_SERVICE either (GPTPS_E_INVAL): its run is the instance. Never call
 * gptps_complete once gptps_shutdown has returned - the engine is freed, as for every
 * call; stop the threads that complete tokens first, or complete or abandon every
 * token before shutting down (an abandoned one's item is ended by the shutdown). In
 * MANUAL mode gptps_complete returns GPTPS_E_SHUTDOWN once gptps_shutdown has begun.
 *
 * gptps_complete_later: GPTPS_OK and *out_token filled; the same token again if the
 * body asks twice in one run. gptps_complete: GPTPS_OK when the attempt was ended (or,
 * for an early completion, recorded); GPTPS_E_NOTFOUND as above; GPTPS_E_INVAL for a
 * NULL engine, a zero token, a `status` of GPTPS_SNOOZE or GPTPS_PENDING, or a result
 * longer than gptps_config.max_result_bytes on a bounded engine (docs/BOUNDED.md);
 * GPTPS_E_NOMEM if an early completion's result could not be copied (the token stays
 * good); GPTPS_E_SHUTDOWN in a forked child, or as above. The result bytes are copied
 * only for an early completion, as gptps_result_set copies; otherwise they are lent
 * to the FINISHED event for its callbacks, and the caller keeps them. */
typedef struct {
    gptps_handle handle;   /* the item */
    uint64_t     gen;      /* which of its attempts; never 0 in a valid token */
} gptps_completion;
GPTPS_API gptps_status gptps_complete_later(gptps_ctx *ctx, gptps_completion *out_token);
GPTPS_API gptps_status gptps_complete(gptps *e, gptps_completion token, gptps_status status,
                                      const void *result, size_t len);

/* ============================================================================
 * TASK DEFINITION (direct in-process registration).
 *   run():  do the work. Read input via gptps_payload(); deliver output via
 *           gptps_result_set[_nocopy](); poll gptps_is_cancelled(). Return
 *           GPTPS_OK on success or GPTPS_E_TASK (or a specific code) on failure.
 *           Returning GPTPS_E_CANCELLED ends the item as a cancel does: one
 *           terminal FAILED carrying it, never a retry or a dead letter.
 *           ABI 2.12: return gptps_snooze(ctx, ms) (GPTPS_SNOOZE) to run again
 *           later without spending the attempt, or GPTPS_PENDING after
 *           gptps_complete_later to have the attempt completed by someone else
 *           (both in-process only; see gptps_snooze and gptps_complete_later).
 *   cost(): OPTIONAL. Fill *out from the payload for dynamic per-item cost.
 *           If NULL, `default_cost` is used (config may override).
 * ==========================================================================*/
typedef gptps_status (*gptps_run_fn)(gptps_ctx *ctx, void *user_data);
typedef gptps_status (*gptps_cost_fn)(const void *payload, size_t len,
                                      gptps_cost *out, void *user_data);

/* --- task flags (gptps_task_def.flags; OR together) ----------------------- */
/* SERVICE: a long-running, supervised instance rather than a one-shot task. Its
 * run() is expected to loop until told to stop (poll gptps_is_cancelled()); when
 * it returns for any reason OTHER than a stop request it is automatically
 * RESTARTED after retry_backoff_seconds (crash-restart supervision) - except a
 * run() that itself returns GPTPS_E_CANCELLED, which ends the instance for good as
 * a stop does (see run() above). The engine
 * normalizes the failure policy for you (on_failure = REQUEUE, max_retries = 0,
 * no timeout). Start an instance with gptps_submit (start several for a pool); the
 * returned handle stays valid across restarts, so gptps_cancel(handle) stops that
 * one instance for good. gptps_unregister_task stops every instance of the type
 * (a DRAIN is auto-upgraded to CANCEL, since a service never drains on its own),
 * and gptps_shutdown stops them all. A service must poll gptps_is_cancelled() to
 * be stoppable - the same cooperative contract as any in-process cancel.
 * WHAT AN OBSERVER SEES. A service handle is a supervised LIFETIME, not a
 * completion, so it does not obey the one-terminal-event-per-handle rule a one-shot
 * does: each run emits its own STARTED and its own terminal event, and under the
 * default always-up policy a clean exit emits FINISHED and then restarts - a service
 * up for one second can emit a dozen. The single terminal event a service emits
 * exactly once is the FAILED carrying GPTPS_E_CANCELLED that gptps_cancel,
 * gptps_unregister_task or gptps_shutdown produces - or the body itself, returning
 * that status; that is the one to wait for if you want "until this service
 * stops". GPTPS_TASK_RETIRE_ON_OK is the exception: it
 * retires on a clean exit, so such a handle emits exactly one terminal event like
 * any other task.
 * v1 restrictions (rejected at registration with GPTPS_E_INVAL): INPROC executor
 * only, THREADED mode only (a service's infinite loop cannot be run to completion
 * by the MANUAL gptps_step pump), and no timeout_seconds. */
#define GPTPS_TASK_SERVICE 0x1u
/* Every GPTPS_TASK_* flag is its own bit of the one flags word (gptps_task_def.flags,
 * gptps_task_info.flags, gptps_task_flags): SERVICE 0x1, RETIRE_ON_OK 0x2,
 * DIE_WITH_HOST 0x4. */
/* ABI 2.8, OOP and PROGRAM: the job dies with the host. If the host process ends -
 * crashes, is killed, exits without gptps_shutdown - the job is killed too, so a
 * restarted host cannot find yesterday's run still going beside today's. Without the
 * flag a POSIX job outlives a dead host, which some hosts want (a job that must finish
 * whatever happens). SIGKILL: nothing may linger. A PROGRAM job is killed whole, on
 * every POSIX system: every process in its process group - a launcher's workers too -
 * and in cgroup mode everything in its cgroup (Linux 5.14+), by a small watcher process
 * GPTPS keeps beside each such job (one more child process of the host while the job
 * runs; a watcher that cannot be had fails the attempt before the program runs, and
 * one lost while the job runs - killed from outside - is said in one WARN per type).
 * A process that leaves the job's process group
 * (setsid) outside cgroup mode is no longer the job. An OOP job, the host's own forked
 * copy, is killed by PR_SET_PDEATHSIG on Linux and PROC_PDEATHSIG_CTL on FreeBSD; on
 * Windows every job, flag or not (the job object is killed on close) - unless the
 * program could not be put in a kill-on-close job object (a host in a job that allows
 * no nested one). Where it cannot be enforced (an OOP job on macOS or other POSIX, that
 * Windows case) the job runs anyway and the first attempt of the type logs a WARN. Ignored for INPROC, which is the host. */
#define GPTPS_TASK_DIE_WITH_HOST 0x4u
/* RETIRE_ON_OK (services only; ignored otherwise): by default a service is
 * "always up" - it restarts on ANY exit that was not an external stop, INCLUDING a
 * clean GPTPS_OK return. Set this to instead RESTART ONLY ON FAILURE: a run() that
 * returns GPTPS_OK (uncancelled) terminally retires that instance (its handle
 * becomes unknown), while a non-OK return other than GPTPS_E_CANCELLED still
 * restarts it. This is the
 * "Restart=on-failure" semantic; the default is "Restart=always". */
#define GPTPS_TASK_RETIRE_ON_OK 0x2u

/* Longest task-type name the engine accepts (excluding the terminator).
 * It is 127 because an event record carries the name inline in a 128-byte field,
 * so anything longer is already lossy on the observer seam. It is ENFORCED rather
 * than merely documented because the internal "tasks.<name>.<leaf>" settings keys
 * and gptps_unregister_task's own prefix buffer are fixed-size: a longer name used
 * to register successfully and then be permanently unremovable, with five of its
 * six per-task settings silently colliding into one truncated key.
 * gptps_register_task returns GPTPS_E_INVAL past this. */
#define GPTPS_TASK_NAME_MAX 127

typedef struct {
    size_t                struct_size;   /* = sizeof(gptps_task_def) */
    const char           *name;          /* unique task-type id (borrowed) */
    gptps_run_fn          run;           /* required, EXCEPT for GPTPS_EXEC_PROGRAM */
    gptps_cost_fn         cost;          /* optional (NULL => use default_cost) */
    void                 *user_data;     /* passed back to run/cost */
    gptps_exec_kind       exec;          /* INPROC | OOP | PROGRAM */
    gptps_cost            default_cost;
    gptps_failure_policy  default_policy;
    /* GPTPS_EXEC_PROGRAM only: NULL-terminated argv. argv[0] is the program; a
     * bare name (e.g. "wasmtime") is resolved via PATH, an absolute/relative path
     * is used as-is. The engine feeds the payload on the program's stdin and reads
     * its result from stdout; exit code 0 => success, non-zero => GPTPS_E_TASK.
     * Ignored for INPROC/OOP. Copied by the engine at registration.
     *
     * HOST REQUIREMENT: do not set SIGCHLD to SIG_IGN, and do not run a wait-any
     * reaper (`waitpid(-1, ...)` in a signal handler or a supervisor thread). Either
     * one auto-reaps this executor's children out from under it, so its waitpid()
     * fails with ECHILD and the exit status is simply gone. GPTPS will not guess:
     * it reports GPTPS_E_TASK for such a task rather than assume success, because
     * assuming success silently turns every FAILING program into a passing one.
     * That means on a SIG_IGN host every PROGRAM task fails, loudly and
     * immediately - which is the intended way to discover this. GPTPS deliberately
     * does not "fix" it by changing the process-wide SIGCHLD disposition; the host
     * owns its signal dispositions (the same reason the POSIX program executor
     * suppresses SIGPIPE per-fd rather than globally). GPTPS_EXEC_OOP is unaffected:
     * it carries its status over its own result pipe. */
    const char *const    *argv;
    /* GPTPS_EXEC_OOP / GPTPS_EXEC_PROGRAM only (v1.9): optional hook run IN THE
     * CHILD after fork - before exec (PROGRAM) or before the run fn (OOP). Harden
     * the child here: setrlimit, drop privileges, install seccomp, close inherited
     * fds. MUST be async-signal-safe (it runs between fork and exec in a process
     * that may have other threads' locks held), so NOT setenv/putenv/malloc/stdio:
     * for a program's working directory and environment use `work_dir` and `env`
     * below (ABI 2.7), which also work on Windows. Receives `user_data`. Ignored for
     * INPROC and on Windows (no fork). On PROGRAM it runs after `work_dir` and `env`
     * are applied. */
    void (*child_setup)(void *user_data);
    /* v1.11: OR of GPTPS_TASK_* flags (0 = a normal one-shot task). GPTPS_TASK_SERVICE
     * marks a supervised long-running instance (see the flag's doc above). Appended
     * field: read only when struct_size covers it, so pre-v1.11 callers stay valid.
     * Deliberately uint64_t (not uint32_t): the struct is 8-byte aligned (its cost
     * fields hold uint64_t), so an 8-byte field cannot fall inside a pre-v1.11
     * struct's <8-byte trailing padding - it always grows sizeof, which keeps the
     * struct_size feature-detection unambiguous even on 32-bit ABIs (ARM32/AAPCS,
     * MIPS32) where a uint32_t here would have hidden in that padding. */
    uint64_t flags;
    /* ABI 2.6 - CPU and I/O CAPS for the process executors (GPTPS_EXEC_OOP,
     * GPTPS_EXEC_PROGRAM). Enforcement, like the memory cap, not admission: what may
     * START is still decided by the declared cost and the named-resource budgets (a
     * CPU budget is gptps_define_resource(e, "cpu", <millicpus>) plus a per-task
     * cost). These bound what a job that has started may USE. 0 = no cap. Live as
     * tasks.<name>.cpu_max_millicpus / .io_max_read_bps / .io_max_write_bps, and
     * read at submit, as default_cost is.
     *
     *   cpu_max_millicpus  CPU RATE: 1000 = one whole CPU, 500 = half of one, 4000 =
     *                      four. A job that wants more is throttled, not killed.
     *   io_max_read_bps    block-device read / write bandwidth in bytes per second,
     *   io_max_write_bps   applied to EACH block device separately.
     *
     * Where each is enforced:
     *   - Linux in cgroup mode (GPTPS_CGROUP_PARENT, see the memory cap): cpu.max and
     *     io.max on the job's own cgroup. The parent must delegate the cpu / io
     *     controller (cgroup.subtree_control "+cpu +io").
     *   - Windows: the CPU cap through the job object's hard CPU-rate limit; the I/O
     *     caps (ABI 2.8) through its I/O rate control, Windows 10 1607 / Server 2016
     *     and later. Windows limits reads and writes TOGETHER, per volume, so the
     *     figure set on every volume is the smaller of the two caps given - neither is
     *     exceeded - and a type whose two caps differ logs one WARN saying so.
     *   - Anywhere else, and wherever a controller is not delegated: NOT enforced.
     * A cap that is not enforced is never silent: the first attempt of a task type
     * that asked for one and did not get it logs a GPTPS_LOG_WARN naming the cap, once
     * per task type and engine. The job runs anyway, as a memory cap that falls back
     * to RLIMIT_AS does - refusing the work would make a portable program fail on the
     * one platform it was not tested on. Where the CPU cap is enforced through a
     * cgroup, the job's FINISHED / FAILED carries GPTPS_M_CPU_THROTTLED_MS: how long
     * it was held back, the evidence that the cap was the reason it was slow.
     *
     * Ignored for GPTPS_EXEC_INPROC, as child_setup is: an in-process task shares the
     * host's threads, and no OS can cap one function in a process. uint64_t, each, so
     * that every one GROWS sizeof (see `flags`). */
    uint64_t cpu_max_millicpus;
    uint64_t io_max_read_bps;
    uint64_t io_max_write_bps;
    /* ABI 2.7 - GPTPS_EXEC_PROGRAM only (ignored for INPROC and OOP); both copied at
     * registration, both NULL by default, and on every platform.
     *
     *   work_dir  the directory the program starts in; NULL or "" = the host's. A
     *             directory that cannot be entered fails the attempt as a program that
     *             cannot be started does: GPTPS_E_TASK with the start.error measurement
     *             (ABI 2.8), and one WARN per task type with the OS's reason.
     *   env       NULL-terminated "NAME=value" strings laid OVER the host's
     *             environment: a name already there is replaced, a new one added. A
     *             bare "NAME" (no '=') removes that variable. Names compare as the OS
     *             does: exactly on POSIX, ordinally ignoring case on Windows, where the
     *             block is handed over sorted, as Windows requires. An entry with an
     *             empty name ("=x", "") is refused at registration.
     *
     * HOW argv[0] IS FOUND - the same on every platform since ABI 2.8:
     *   - an absolute path is used as it is;
     *   - a RELATIVE path with a separator ("bin/tool") is relative to work_dir when
     *     one is set, else to the host's current directory;
     *   - a BARE NAME ("tool") is looked up in the PATH the program will see - the one
     *     `env` sets, if it sets one, else the host's. On Windows, with no PATH in
     *     `env`, CreateProcessW's own order applies, which also looks in the host's
     *     executable directory and current directory first, and ".exe" may be left off.
     *
     * THREADS. Building a program's environment reads the host's (POSIX `environ`). A
     * host thread calling setenv / putenv / unsetenv AT THE SAME MOMENT can make that
     * read crash or see a half-made variable: POSIX gives no lock for it, and neither
     * GPTPS nor any library can take one the host's other code honours. Set the host's
     * environment before starting work, or use `env` instead of changing your own.
     *
     * Strings are UTF-8 (so are argv's, on Windows since 2.7: the program is started
     * with CreateProcessW). A string that is not valid UTF-8 is taken as the ANSI code
     * page, which is what 2.6 and older passed to CreateProcessA, so an ANSI argv keeps
     * working. Pointers, so on a 32-bit ABI the two together still GROW sizeof. */
    const char         *work_dir;
    const char *const  *env;
    /* ABI 2.7 - GPTPS_EXEC_PROGRAM only, both 0 by default.
     *
     *   stop_grace_ms      how GPTPS stops a program it has to stop (timeout, cancel,
     *                      removal, shutdown). 0 = SIGKILL at once, as before. Above 0
     *                      (POSIX): SIGTERM to the program's process group, up to this
     *                      long for it to exit - finish a transaction, close a file -
     *                      then SIGKILL to the group, whatever is left. The attempt's
     *                      status is the same either way (GPTPS_E_TIMEOUT /
     *                      GPTPS_E_CANCELLED), and so is the bound: the stop takes at
     *                      most this much longer. Capped at 300000 (5 min). Output the
     *                      program writes to stdout after the SIGTERM is drained so it
     *                      cannot block, but discarded: it is not the attempt's result.
     *                      The grace is the WHOLE job's: it ends when every process
     *                      of the program's group (POSIX: Linux and macOS; elsewhere
     *                      the program itself) or of its job object (Windows) has
     *                      exited - a launcher that dies at once does not cost its
     *                      workers their clean-up - and its stdout and stderr are read
     *                      throughout, so cleaning up cannot block on a full pipe.
     *                      Windows: Ctrl+Break in place of SIGTERM, to the program's own
     *                      process group, then TerminateJobObject. With a host console
     *                      the program shares it; without one (a service) the program
     *                      gets a hidden console of its own and the host attaches to it
     *                      for the moment of sending (ABI 2.8) - no host setup either
     *                      way. If the signal cannot be sent, the stop is immediate and
     *                      the type's first such attempt logs a WARN.
     *   stderr_tail_bytes  0 = the program's stderr is the host's, as before. Above 0:
     *                      its stderr is captured instead, and the LAST this-many bytes
     *                      are handed back on the attempt's FAILED event and, when the
     *                      item is dead-lettered, on its gptps_dead_letter - the
     *                      failure's own evidence, kept apart from every other job's.
     *                      Earlier output is read and dropped, so a chatty program
     *                      never blocks on it. Capped at 65536. Not on FINISHED: a job
     *                      that succeeded needs no evidence.
     *   Both are also per-task settings (1.10): tasks.<name>.stop_grace_ms and
     *   tasks.<name>.stderr_tail_bytes, live or from [task_defaults] / [tasks.<name>]
     *   in the config file, range-checked against the caps above. An item uses the
     *   values its type had when it was submitted, as it does the CPU and I/O caps. */
    uint32_t            stop_grace_ms;
    uint32_t            stderr_tail_bytes;
    /* ABI 2.12 - a per-type intake cap: at most this many of the type's items may
     * wait at once (gptps_task_info.queued: intake, backoff and a dispatch pause
     * together); a submit past it returns GPTPS_E_FULL, as the engine-wide
     * limits.max_intake_depth does. 0 = no cap of its own. Live as
     * tasks.<name>.max_queued, and from [task_defaults] / [tasks.<name>]. It lets one
     * runaway producer fill its own lane without taking the whole intake bound from
     * every other type. Read only if struct_size covers it; uint64_t so that it GROWS
     * sizeof on every ABI (see `flags`). */
    uint64_t            max_queued;
} gptps_task_def;

/* ============================================================================
 * ALLOCATOR (optional) - redirect ALL core allocation process-wide.
 * Install ONCE before the first gptps_open and do not change it while engines
 * exist (the override is configuration, not runtime state). Pass NULL to reset
 * to the C library. All three function pointers are required. Lets a host with a
 * static pool / no libc heap (embedded, bare-metal) own GPTPS's memory. Covers
 * the portable core; the HAL manages its own memory (replace it for exotic RAM).
 *
 * WHAT GPTPS GUARANTEES YOUR HOOKS (so you can write the narrowest thing that
 * works): realloc_fn is never called with ptr == NULL - a growth from nothing goes
 * to malloc_fn - and free_fn is never called with ptr == NULL. Otherwise these are
 * ordinary malloc/realloc/free semantics; returning NULL surfaces as
 * GPTPS_E_NOMEM rather than crashing. malloc_fn may be called with size 0 and must
 * return a non-NULL, free-able pointer for it.
 * GPTPS_E_NOMEM comes from the call that needed the memory, and that call, made
 * again with memory to spare, returns what it would have. A setup call refused so -
 * gptps_open/_open_ex, gptps_register_task, gptps_define_resource,
 * gptps_define_task_setting, gptps_define_global - has changed nothing, and no other
 * thread could see or use any part of what it made: only the name a registration
 * holds while it runs (THREADING, below). A config file is not reported as wrong when
 * memory ran out reading it (see gptps_settings_reload). Three places absorb a
 * failure instead: gptps_dead_letter_drain, which returns a count, stops short (see
 * there); gptps_step leaves an admission it cannot allocate for its next pass; and
 * the record that lets the engine refuse a gptps_shutdown made from inside one of its
 * own callbacks is made as it is needed, so without memory for it that callback runs
 * without the check.
 * ==========================================================================*/
typedef struct {
    size_t struct_size;                              /* = sizeof(gptps_allocator) */
    void *(*malloc_fn)(size_t size, void *user_data);
    void *(*realloc_fn)(void *ptr, size_t size, void *user_data);
    void  (*free_fn)(void *ptr, void *user_data);
    void  *user_data;                                /* opaque, passed to each call */
} gptps_allocator;

GPTPS_API gptps_status gptps_set_allocator(const gptps_allocator *a); /* NULL => reset to libc */

/* ============================================================================
 * DIAGNOSTIC SINK (optional) - redirect the core's WARN/ERROR diagnostics.
 * By default the core writes them to stderr. A host with no stdio (embedded /
 * bare-metal / freestanding) can install a sink to redirect or silence them
 * (pass a no-op callback to silence; pass NULL to reset to the stderr default).
 * Process-wide, like gptps_set_allocator; set it once before gptps_open.
 * ==========================================================================*/
typedef void (*gptps_log_sink_fn)(gptps_log_level lvl, const char *msg, void *user_data);
GPTPS_API void gptps_set_log_sink(gptps_log_sink_fn fn, void *user_data); /* NULL => stderr default */

/* ============================================================================
 * THREADING & REENTRANCY CONTRACT (read before writing callbacks or bindings)
 *
 * The engine is INTERNALLY SYNCHRONIZED. THREADED mode (default) runs a single
 * dispatcher + a worker pool; MANUAL mode runs entirely on the thread that calls
 * gptps_step().
 *
 *  - Concurrent calls: gptps_submit / gptps_submit_ex / gptps_cancel /
 *    gptps_settings_get / gptps_settings_set / gptps_task_* may be called from
 *    MANY threads at once on the same engine. Registration-style setup
 *    (gptps_register_task, gptps_register/unregister_constraint/observer,
 *    gptps_define_*) is SETUP-time: do it before submitting work or while quiescent.
 *    The one exception is gptps_define_resource on a name already defined: that
 *    re-budgets it, which is safe at any time and takes effect at once.
 *  - The task control plane is live (TASK MANAGEMENT): gptps_clone_task,
 *    gptps_set_task_enabled / _priority / _resource_cost and gptps_unregister_task may
 *    run while other threads submit - and a clone registers its copy through
 *    gptps_register_task as it runs. While a type is being registered it holds its
 *    name: another registration or clone into that name returns GPTPS_E_DUP. But
 *    until the call registering it returns, its settings are still being added, and
 *    for other threads it is not there yet: a submit, a pause, a change of its
 *    priority or costs, a clone from it and its unregister all return
 *    GPTPS_E_NOTFOUND, as before the call; gptps_task_exists returns 0,
 *    gptps_task_flags GPTPS_E_NOTFOUND, and gptps_task_count and gptps_task_get_info
 *    leave it out. So an item of it never runs without its per-task settings. The
 *    thread registering it does see it - an add-on's settings watcher hears the
 *    type's file values there, and may act on them by its name - but cannot remove
 *    it until the registration returns: GPTPS_E_BUSY. What stays out of bounds is
 *    registering a name while its removal runs: the new type's settings collide with
 *    those of the type being removed.
 *  - Which thread a callback fires on (THREADED mode):
 *      QUEUED                  -> the thread that called gptps_submit;
 *      STARTED/FINISHED/FAILED -> a worker thread;
 *      PROGRESS                -> the worker running the body that reported it;
 *      RETRIED/DEAD_LETTERED/DROPPED -> the dispatcher thread;
 *      FAILED/GPTPS_E_CANCELLED for an item that is not running -> the dispatcher,
 *        or, for one still queued or parked between attempts (a retry in
 *        backoff, a REQUEUE, a service restart), the thread that called
 *        gptps_cancel / gptps_unregister_task - and, for a queued or restarting
 *        service instance, gptps_shutdown.
 *    In MANUAL mode every callback fires on the thread that called gptps_step(),
 *    except QUEUED and the terminal events gptps_cancel, gptps_unregister_task and
 *    gptps_shutdown emit, which fire on their caller's thread.
 *    In either mode, the dead-letter drain callback and settings watchers run on
 *    the thread that called gptps_dead_letter_drain / gptps_settings_set, and an
 *    event an add-on emits reaches the event callback on the add-on's thread. An
 *    add-on's settings watcher also hears a config file's values, on the thread
 *    that applies one: the one opening or reloading the engine, loading the
 *    add-on, or registering or defining what takes the value.
 *  - Event callbacks (gptps_event_cb, observers) and the dead-letter drain
 *    callback ALWAYS run with the engine lock RELEASED, so they MAY call back
 *    into the engine (e.g. gptps_submit to retry) without deadlock. Keep them
 *    quick - a slow drain callback holds up the drain.
 *  - Constraint hooks (gptps_constraint_fn) are the EXCEPTION: they run on the
 *    dispatcher thread UNDER the engine lock, so they MUST be fast / non-blocking
 *    and MUST NOT call back into this engine (that would re-enter the lock). So
 *    do scheduler hooks (gptps_sched_fn) and a task type's cost() callback, which
 *    runs on the submitting thread inside gptps_submit.
 *  - In-process task bodies run with the lock released and must poll
 *    gptps_is_cancelled() to be stoppable (timeouts and gptps_cancel are
 *    cooperative for INPROC; OOP/PROGRAM are hard-killed at their deadline).
 *  - Settings write callbacks take their own lock; the fixed lock order is
 *    settings-lock -> engine-lock -> add-on lock. A write callback runs HOLDING
 *    the settings lock, so it must not call the settings API - get, set, save,
 *    reload, define - on its engine: that would re-enter the lock. (Release 1.17:
 *    gptps_settings_get and gptps_register_setting are refused there with
 *    GPTPS_E_BUSY; the others still wait for themselves.)
 *  - gptps_shutdown() and gptps_step() are the exceptions to "callbacks may
 *    re-enter": both return GPTPS_E_BUSY when called from a task body or a
 *    callback, since either would tear down / recurse into the caller's own
 *    thread. "A callback" is any of them, on whichever thread it runs: an event
 *    callback, including the QUEUED that gptps_submit emits on its caller's
 *    thread; the dead-letter drain callback; a settings watcher, and a setting's
 *    write accessor while gptps_settings_set, gptps_settings_reload or a config
 *    file's value runs it; an add-on's setup, teardown and disable. (A read
 *    accessor is not covered: have it read. Nor is a hook that runs under the
 *    engine lock, which must not call into the engine at all - see above.)
 *    gptps_unregister_task() returns GPTPS_E_BUSY too, when called from a task
 *    body, from a callback on one of the engine's own threads, or from the event
 *    callback gptps_complete / gptps_cancel / gptps_cancel_ex makes as it ends a
 *    pending attempt, whenever the removal would have to wait for work of that
 *    type, which may need that thread. Signal your main thread instead.
 *  - Every callback must RETURN normally: no longjmp, C++ exception or thread exit
 *    out of one. The engine marks the thread as inside the callback until it
 *    returns, so a thread that escapes one is refused gptps_shutdown and gptps_step
 *    from then on - and so is a later thread the OS gives the same id. The marks
 *    are bounded: with more than 1024 threads inside such callbacks at once (or
 *    escaped from one), or with no memory for a mark, a callback runs unmarked, and
 *    a gptps_shutdown or gptps_step from it - or a gptps_unregister_task from the
 *    callback of a pending attempt ending on a host thread - is not refused.
 *  - FORK: an engine must not be used in a child of fork(). Its mutex may be held
 *    by a thread that did not survive, so the child would deadlock; every entry
 *    point therefore returns GPTPS_E_SHUTDOWN on an engine created before the
 *    fork. A child that opens its OWN engine after forking is fully supported
 *    (that is how the gptps_xport worker-process add-on works).
 * ==========================================================================*/

/* ============================================================================
 * ENGINE LIFECYCLE
 * ==========================================================================*/
/* In gptps_limits and gptps_config, 0 always means "not set": the config file's value,
 * or the default. In the file and in a live gptps_settings_set, 0 is a value whose
 * meaning depends on the key - auto, no limit, none, wait forever: docs/CONFIG.md,
 * "What 0 means", lists each one. */
typedef struct {
    size_t   struct_size;          /* = sizeof(gptps_limits) */
    uint32_t max_concurrent_tasks; /* 0 => auto (online logical CPUs); 1 => sequential.
                                    * Sizes the worker pool, once, at open: a live write of
                                    * "limits.max_concurrent_tasks" is kept only for
                                    * reads and gptps_settings_save (a saved file carries
                                    * it to a later open) and changes nothing in the
                                    * running engine ("0" = auto at the next open). To
                                    * throttle live, use a named resource
                                    * (gptps_define_resource re-budgets). */
    uint64_t max_memory_bytes;     /* 0 => auto (fraction of detected RAM); live as
                                    * "limits.max_memory_bytes", where "0" is auto too */
    /* v1.9: backpressure. 0 => unbounded intake (default). Otherwise gptps_submit
     * returns GPTPS_E_FULL once this many items are queued (not yet admitted),
     * bounding memory an overproducing client can pin (max_memory_bytes caps only
     * the RUNNING set). Also tunable live via the "limits.max_intake_depth" setting. */
    uint32_t max_intake_depth;
    /* Not here: limits.max_dead_letters and limits.shutdown_grace_ms. For both, 0
     * already means something - keep every dead letter, wait forever - while the
     * default is not 0 (1024, 30000 ms), and in this struct 0 means "not set". Nor
     * can this struct take a field for them: gptps_config embeds it by value, with
     * fields after it. A field appended here would move those fields on i386 Linux,
     * and on 64-bit and the other 32-bit ABIs land in this struct's 4 bytes of tail
     * padding, where struct_size cannot tell an older caller's leftover bytes from a
     * value. They are at the end of gptps_config instead, where 0 means "not set"
     * and GPTPS_LIMIT_NONE means no limit. */
} gptps_limits;

/* Execution model. THREADED (default, 0) spawns a dispatcher + worker pool and
 * runs itself - needs HAL threads/condvars. MANUAL spawns NO threads; the caller
 * drives the engine cooperatively via gptps_step() on its own thread. MANUAL is
 * the portable/embeddable path for single-threaded hosts and bare-metal: it needs
 * only the HAL mutex/clock/flag primitives, never gptps_thread_start/cond_wait. */
typedef enum {
    GPTPS_RUN_THREADED = 0,        /* default: dispatcher + worker pool */
    GPTPS_RUN_MANUAL   = 1         /* no threads; pump via gptps_step() */
} gptps_run_mode;

/* "No limit", in a gptps_config field whose 0 means "not set" (max_dead_letters,
 * shutdown_grace_ms; ABI 2.4). The engine keeps it as the 0 that the setting and the
 * config file use for "no limit", so the setting reads back "0". Being the largest
 * uint32_t, it cannot also mean a limit of 4294967295, and that costs nothing: so
 * many dead letters would need more memory than a 32-bit process can address, and
 * over 890 GB on x86-64, at 208 bytes an item before its payload; a grace of
 * 4294967295 ms is 49.7 days. Either limit can still be set to exactly that, live
 * or in the file. */
#define GPTPS_LIMIT_NONE 0xFFFFFFFFu

typedef struct {
    size_t        struct_size;     /* = sizeof(gptps_config) */
    const char   *config_path;     /* optional TOML path, read at open exactly as
                                    * gptps_open(path) reads it: it must exist and
                                    * parse, or the open fails with GPTPS_E_CONFIG
                                    * (GPTPS_E_NOMEM if memory ran out). Also
                                    * the default path for gptps_settings_save /
                                    * _reload. NULL => limits below + defaults.
                                    * UTF-8, as every string here is - so are a
                                    * save path and the file's `addons` paths; on
                                    * Windows a path that is not valid UTF-8 is
                                    * read in the ANSI code page, as before. The
                                    * file may open with a UTF-8 byte order mark,
                                    * and a save keeps it */
    gptps_limits  limits;          /* explicit values win over auto-tune & file */
    gptps_run_mode mode;           /* v1.6: THREADED (default) or MANUAL (gptps_step) */
    /* ABI 2.4: BOUNDED MODE (docs/BOUNDED.md). 0, the default, keeps the classic
     * engine, which allocates as it goes. Nonzero: at most this many items are alive at
     * once - queued, waiting to retry, running or dead-lettered - and the FIRST SUBMIT
     * that names a registered task allocates everything the work path will ever need
     * (one that names no task seals nothing); after it, nothing on the work
     * path allocates, and the setup calls that would have to (registering tasks,
     * observers, constraints or new named resources, defining settings, loading
     * add-ons) return GPTPS_E_BUSY. In-process tasks only. A uint64_t so it grows
     * sizeof on every ABI: a caller built against an older header never seems to have
     * it (see task_def.flags). */
    uint64_t       max_items;
    uint32_t       max_payload_bytes;  /* bounded: each item's payload slot; longer is GPTPS_E_INVAL */
    uint32_t       max_result_bytes;   /* bounded: each executing thread's result buffer;
                                        * a longer gptps_result_set is GPTPS_E_INVAL */
    /* ABI 2.4: two limits whose 0 already means something, which is why they are not
     * in `limits` (see the note there). Here 0 means "not set": the default, or the
     * config file's value. GPTPS_LIMIT_NONE means no limit. Any other value is the
     * limit. An explicit value wins over the file, as `limits` does; a later
     * gptps_settings_set, or a reload of a file that sets the key, changes it as
     * before. Read only when struct_size covers them, so an older caller has neither;
     * two uint32_t grow sizeof on every ABI, as max_items did. */
    uint32_t       max_dead_letters;   /* "limits.max_dead_letters": dead letters kept;
                                        * past it the oldest is dropped and counted in
                                        * stats.dead_letters_evicted. 0 = 1024.
                                        * GPTPS_LIMIT_NONE = keep every one (a bounded
                                        * engine still holds at most max_items) */
    uint32_t       shutdown_grace_ms;  /* "limits.shutdown_grace_ms": how long
                                        * gptps_shutdown lets running work finish before
                                        * it cancels it. 0 = 30000.
                                        * GPTPS_LIMIT_NONE = wait forever */
    /* ABI 2.12: THREAD HOOKS, for a host that has to set up the threads that run its
     * work - scheduling priority or policy, CPU affinity, a thread name, a thread-local
     * allocator or runtime, an RTOS task's stack watermark - without writing a HAL.
     * worker_start(index, worker_user) runs on each engine thread as it starts, before
     * the thread does anything else; worker_stop(index, worker_user) runs on it as its
     * last act, as the engine shuts down. `index` is 0 .. n-1 for the n workers that
     * run task bodies (limits.max_concurrent_tasks, as resolved at open) and
     * GPTPS_WORKER_DISPATCHER for the dispatcher thread, which runs no bodies but does
     * run constraint and scheduler hooks and the RETRIED / DEAD_LETTERED / DROPPED
     * callbacks. Either may be NULL. THREADED mode only: a MANUAL engine starts no
     * threads, so neither is called - its work runs on the thread the host already
     * set up. Read only when struct_size covers worker_user.
     *   The hooks run with no engine lock held, on threads that start while
     * gptps_open_ex is still running and may run at the same time as each other, so
     * they must be thread-safe and must not call into the engine, which may not have
     * been returned to the host yet - or, for a stop hook, may be half torn down. They
     * must return: a start hook that blocks holds its thread back from all work, and
     * a stop hook that blocks holds gptps_shutdown, which joins the thread. */
    void         (*worker_start)(uint32_t index, void *user);
    void         (*worker_stop)(uint32_t index, void *user);
    void          *worker_user;
} gptps_config;

/* gptps_config.worker_start / worker_stop's `index` for the dispatcher thread (ABI 2.12). */
#define GPTPS_WORKER_DISPATCHER 0xFFFFFFFFu

GPTPS_API gptps_status gptps_open(const char *config_path, gptps **out_engine);
GPTPS_API gptps_status gptps_open_ex(const gptps_config *cfg, gptps **out_engine);

/* Registration paths (BOTH covered by the ABI regression test):
 *   - direct  : gptps_register_task() with in-process function pointers (the
 *               `cc gptps.c yourapp.c` headline path; does not cross the ABI).
 *   - dlopen  : add-ons attach via the host-table ABI (see below).
 * A task type comes with its settings - tasks.<name>.* for the built-in knobs, each
 * gptps_define_task_setting leaf and each named resource's cost - all of them, or, on
 * GPTPS_E_NOMEM, no type and no setting. */
GPTPS_API gptps_status gptps_register_task(gptps *e, const gptps_task_def *def);

/* Set a task type's scheduling priority (higher runs first; default 0, may be
 * negative). The dispatcher admits the highest-priority pending task that fits
 * the live budget, skipping a too-large task to backfill smaller work behind it
 * (no head-of-line blocking) while a bounded reservation keeps the skipped task
 * from starving. Applies to tasks submitted AFTER this call; also settable per
 * task in the config file ([task_defaults] / [tasks.<name>] `priority`). */
GPTPS_API gptps_status gptps_set_task_priority(gptps *e, const char *task_name, int priority);

/* ============================================================================
 * NAMED RESOURCE BUDGETS (generic admission limits)
 *
 * Declare arbitrary named resources with a total budget (GPUs, I/O bandwidth,
 * license seats, a per-tenant quota - anything). A task type declares how much of
 * each resource one of its items costs; the dispatcher then admits an item only
 * when EVERY resource it costs still fits its budget, reserving on admit and
 * releasing when the item reaches a terminal state. This generalizes admission
 * beyond the dedicated memory budget (limits.max_memory_bytes), which stays its
 * own dimension (it is wired to OS enforcement + auto-tune). Costs are per task
 * TYPE; an item that costs more of a resource than its whole budget is rejected
 * at submit with GPTPS_E_BUDGET. Setup-time calls (define before submitting work) -
 * except a RE-budget: gptps_define_resource on an existing name may be called at
 * any time, and is the live throttle. A raise admits waiting work at once. A cut
 * cancels nothing: running items keep what they reserved until they end. An item
 * still queued that can no longer ever fit is dead-lettered with GPTPS_E_BUDGET
 * when an admission scan reaches it - on a pass with a slot free, once nothing
 * ahead of it in the queue fits - and a new submit of it is refused at once, so a
 * budget of 0 is not a pause. gptps_set_task_resource_cost may likewise be called
 * at any time: queued items of the type are judged by the new cost from the next
 * admission on, and a cost above the budget dead-letters them as a cut does.
 * ==========================================================================*/

/* Declare (or, if it already exists, re-budget - live-safe) a named resource. A new one
 * comes with its settings - resources.<name>, and tasks.<task>.resources.<name> for
 * each task - all of them, or, on GPTPS_E_NOMEM, no resource and no setting. One
 * defined by another thread while this call runs is re-budgeted, as if defined first. */
GPTPS_API gptps_status gptps_define_resource(gptps *e, const char *name, uint64_t budget);

/* Set a task type's per-item cost against a named resource (0 = no cost). The
 * resource must already be defined; GPTPS_E_NOTFOUND for an unknown task/resource. */
GPTPS_API gptps_status gptps_set_task_resource_cost(gptps *e, const char *task_name,
                                                    const char *resource, uint64_t amount);

/* Introspect a resource: *out_reserved (currently in flight) and *out_budget
 * (either may be NULL). GPTPS_E_NOTFOUND if the name is not defined. */
GPTPS_API gptps_status gptps_resource_usage(gptps *e, const char *name,
                                            uint64_t *out_reserved, uint64_t *out_budget);

/* ============================================================================
 * TASK MANAGEMENT (enumerate / enable / clone / unregister)
 *
 * The registry is itself introspectable and mutable at runtime, so an operator
 * (or a control-plane / TUI) can manage the whole task lifecycle live - not just
 * submit against compiled-in types. Behavior (the run fn / executor) still arrives
 * via code or an add-on; these calls own the *configuration and lifecycle* of the
 * types that exist.
 * ==========================================================================*/

/* A task type's removal policy (passed as the `flags` argument; the low bits are
 * the mode). The conservative default (0) never drops or blocks on work. */
#define GPTPS_REMOVE_MODE_MASK     0x3u
#define GPTPS_REMOVE_REJECT_IF_BUSY 0x0u /* DEFAULT: fail GPTPS_E_BUSY if any work is queued/in-flight */
#define GPTPS_REMOVE_DRAIN          0x1u /* tombstone (reject new submits), let queued+in-flight finish (no retries), then free */
#define GPTPS_REMOVE_CANCEL         0x2u /* drop queued work, cooperatively cancel in-flight, then free */

/* Snapshot of one registered task type (introspection; struct_size first). */
typedef struct {
    size_t               struct_size;   /* = sizeof(gptps_task_info) */
    const char          *name;          /* borrowed; stable until the registry is next mutated */
    gptps_exec_kind      exec;
    int32_t              priority;
    gptps_cost           default_cost;
    gptps_failure_policy default_policy;
    int                  enabled;        /* 0 => submits rejected (paused); 1 => accepting work */
    int                  removed;        /* 1 => tombstoned and draining toward removal */
    uint32_t             queued;         /* items waiting (intake + backoff) for this type */
    uint32_t             running;        /* items admitted / in-flight for this type */
    uint32_t             dead;           /* dead-lettered items retained for this type */
    /* ABI 2.2: OR of GPTPS_TASK_* flags, as registered (0 = an ordinary one-shot).
     * Read only if your struct_size covers it - this getter validates against a
     * FROZEN floor, not sizeof, so a caller built against an older header keeps
     * working and simply does not receive this field. It exists because a caller
     * could see a type's exec, policy and counters but not whether it was a
     * SERVICE, and the difference decides whether a handle ends once or once per
     * run; gptps_balance refuses a service for exactly that reason. */
    uint64_t             flags;
    /* ABI 2.8: a COPY of `name`, taken under the engine's lock, so it stays valid after
     * the call even if another thread unregisters the type meanwhile (which frees
     * `name`). Filled only if your struct_size covers it. A reader that keeps the
     * record, or runs while types come and go - a dashboard - uses this. */
    char                 name_copy[GPTPS_TASK_NAME_MAX + 1];
    /* ABI 2.12: 1 while gptps_set_task_dispatch_paused holds the type's queued work
     * back (its submits are still accepted unless `enabled` is 0 as well), and its
     * intake cap (gptps_task_def.max_queued; 0 = none). Filled only if your
     * struct_size covers them. */
    int                  dispatch_paused;
    uint64_t             max_queued;
} gptps_task_info;

/* Number of registered task types (includes types that are draining toward removal,
 * not one another thread is still registering - see THREADING). */
GPTPS_API size_t       gptps_task_count(gptps *e);
/* Fill *out for the task at `index` (0-based; order stable until the registry is
 * mutated). GPTPS_E_NOTFOUND past the end. */
GPTPS_API gptps_status gptps_task_get_info(gptps *e, size_t index, gptps_task_info *out);
/* Since ABI 2.9 the queued / running / dead counters above cost O(1): the engine
 * keeps them per type as items move between its queues, where each call used to walk
 * every item it held under the engine lock (about 1 ms a call at 64 types and 100k
 * queued, so over 100 ms for a dashboard reading all 64 rows). The values are the
 * same as the walk's, by construction. */

/* ABI 2.9: the engine-wide totals, in O(1), under the engine lock (struct_size
 * first). The struct is not called gptps_engine_counts because a C typedef and a
 * function cannot share a name. Per type, gptps_task_get_info has the same split. */
typedef struct {
    size_t   struct_size;   /* = sizeof(gptps_engine_totals) */
    uint64_t queued;        /* items waiting: intake + backoff (the sum of every
                             * gptps_task_info.queued) */
    uint64_t delayed;       /* of `queued`, those waiting for a time: a retry backoff, a
                             * restart, a constraint's DEFER, a GPTPS_SUBMIT_NOT_BEFORE start */
    uint64_t running;       /* admitted / in flight, or run and awaiting accounting
                             * (the sum of every gptps_task_info.running) */
    uint64_t dead;          /* dead letters retained (= gptps_dead_letter_count), those
                             * of types unregistered since included - which no
                             * gptps_task_info row counts any more */
    /* ABI 2.12: of `queued`, those held back by gptps_set_task_dispatch_paused.
     * Written only if your struct_size covers it. */
    uint64_t paused;
    /* ABI 2.12: of `running`, attempts whose body returned GPTPS_PENDING and that wait
     * for gptps_complete (they hold their memory and resources, not a slot). Written
     * only if your struct_size covers it. */
    uint64_t pending;
} gptps_engine_totals;
/* Fill *out. Fields appended later are written only if your struct_size covers them;
 * nothing past your struct_size is touched. GPTPS_E_INVAL for a NULL argument or a
 * struct_size below the 2.9 layout (which ends at `dead`); GPTPS_E_SHUTDOWN in a
 * forked child (see FORK). */
GPTPS_API gptps_status gptps_engine_counts(gptps *e, gptps_engine_totals *out);
/* 1 if a task of this name is registered AND accepting submits (enabled, not draining,
 * not still being registered by another thread). */
GPTPS_API int          gptps_task_exists(gptps *e, const char *task_name);
/* ABI 2.2: the GPTPS_TASK_* flags of the registered type `task_name`, as registered
 * (0 = an ordinary one-shot). Matched by name and copied under the engine lock, so -
 * unlike walking gptps_task_get_info, whose `name` is borrowed until the registry
 * next changes - it is safe while other threads register or unregister types, and
 * it scans no queue, where gptps_task_get_info before ABI 2.9 walked every item the
 * engine holds to fill its counters. A paused type still answers. GPTPS_E_NOTFOUND if no
 * such type is registered (a type draining toward removal included, and one another
 * thread is still registering), GPTPS_E_INVAL for a NULL argument. */
GPTPS_API gptps_status gptps_task_flags(gptps *e, const char *task_name, uint64_t *out_flags);
/* ABI 2.12: gptps_task_exists and gptps_task_flags in one call - one registry lookup
 * under one engine lock, where the two took it twice. GPTPS_OK exactly when
 * gptps_task_exists would answer 1 (registered, enabled, not draining, not still being
 * registered), with the type's GPTPS_TASK_* flags in *out_flags (NULL: not wanted);
 * otherwise GPTPS_E_NOTFOUND, as gptps_submit would answer, and *out_flags untouched.
 * GPTPS_E_INVAL for a NULL engine or name, GPTPS_E_SHUTDOWN in a forked child. For a
 * router that must refuse unknown, paused and service types at its own submit
 * (addons/gptps_balance). */
GPTPS_API gptps_status gptps_task_lookup(gptps *e, const char *task_name, uint64_t *out_flags);

/* Pause / resume a task type without removing it: a disabled type keeps its config
 * and stats but rejects new gptps_submit (GPTPS_E_NOTFOUND), reversibly. */
GPTPS_API gptps_status gptps_set_task_enabled(gptps *e, const char *task_name, int enabled);

/* ABI 2.12: pause / resume a task type's DISPATCH, the other half of a pause. Where
 * gptps_set_task_enabled(0) refuses new submits and lets what is queued run, this
 * keeps accepting submits (unless the type is also disabled) and admits none of the
 * type's queued work until resumed: an operator draining a downstream, or a
 * maintenance window, keeps the backlog and stops only its start.
 *
 *   - What is already admitted - running, or in MANUAL mode admitted for the next
 *     gptps_step - runs to its end; nothing is pulled back.
 *   - Held items are out of the admission queue, so they block no other type: they
 *     are not walked, not skipped (so not charged by the starvation guard) and not
 *     reserved for. Holding a type's backlog costs one walk of the queue, at the
 *     pause; resuming puts each item back in O(log n), in the place it held before
 *     (its submission order among its score is kept), and wakes the dispatcher, so
 *     it is admitted at once if it fits.
 *   - A held item is still queued: it counts in gptps_task_info.queued (and in
 *     gptps_engine_totals.queued / .paused), against limits.max_intake_depth and the
 *     type's max_queued, and gptps_cancel, gptps_cancel_task_items, a GPTPS_REMOVE_CANCEL
 *     and shutdown end it as they end queued work. Work of the type waiting for a time
 *     (backoff, a constraint's DEFER, a GPTPS_SUBMIT_NOT_BEFORE start) keeps waiting,
 *     and is held when it falls due.
 *   - Shutdown does not wait for held work: it ends at once, DEAD_LETTERED (or
 *     DROPPED under on_failure = drop) with GPTPS_E_SHUTDOWN and
 *     GPTPS_EV_FLAG_SHUTDOWN, as work that could not start within the grace does, and
 *     gptps_shutdown_ex hands it back. A GPTPS_REMOVE_DRAIN of a paused type resumes
 *     it first (a drain that waits for held work would never end); REJECT_IF_BUSY counts
 *     held work as busy, and in MANUAL mode so does DRAIN.
 *
 * gptps_task_info.dispatch_paused reports it. Idempotent. GPTPS_E_NOTFOUND for an
 * unknown type (or one draining toward removal, or still being registered by another
 * thread), GPTPS_E_INVAL for a NULL argument, GPTPS_E_SHUTDOWN during teardown. */
GPTPS_API gptps_status gptps_set_task_dispatch_paused(gptps *e, const char *task_name, int paused);

/* Duplicate an existing task type under a new name (same run/exec/argv/user_data).
 * Cost + failure policy are copied from `src` and then re-layered from any open
 * config file's [task_defaults]/[tasks.<dst>]; the scheduling priority is carried
 * over from `src` as-is. The most common "tweak a copy" operation - e.g. clone
 * "resize" to "resize_hi" then raise its quality. GPTPS_E_NOTFOUND if `src` is
 * unknown, GPTPS_E_DUP if `dst` already exists or is being registered. */
GPTPS_API gptps_status gptps_clone_task(gptps *e, const char *src_name, const char *dst_name);

/* Remove a task type. `flags` selects the policy (GPTPS_REMOVE_* above). On a
 * successful return the type is gone: its name is free to re-register and its
 * tasks.<name>.* settings are torn down - the engine's per-task knobs and defined
 * leaves, and any key a host registered under that prefix - but not those of a live
 * type named "<name>.<more>", which share the prefix. Dead-lettered items for the
 * type are retained (they carry the name as data) and remain drainable.
 * GPTPS_E_NOTFOUND if unknown; GPTPS_E_INVAL for a NULL name, or one longer than
 * GPTPS_TASK_NAME_MAX (never registrable); GPTPS_E_BUSY if work is outstanding under
 * REJECT_IF_BUSY, or from a task body or callback as described below - the type is
 * then left untouched.
 *
 * Called from one of the engine's own threads - a task body, or an event callback
 * on a worker or the dispatcher - a removal that would have to wait returns
 * GPTPS_E_BUSY instead of waiting: the work it would wait for may need that very
 * thread (the dispatcher accounts every completion; a worker's own item may be of
 * this type), so it would never return. That holds even where the wait could have
 * ended - a task body removing a different type whose work runs on other workers -
 * because two such waits can wait on each other. A removal with nothing to wait for
 * - an idle type, or a CANCEL of work that is only queued - still completes there.
 * The same goes for a thread of yours inside the event callback that gptps_complete,
 * gptps_cancel or gptps_cancel_ex makes as it ends a pending attempt (ABI 2.12): that
 * attempt is in flight until the callback returns. From any other callback on a thread
 * of yours - the QUEUED of a gptps_submit, say - a removal waits as usual.
 * To remove a busy type from a callback, signal a thread of your own to do it.
 *
 * THREADED mode blocks until the drain/cancel completes. DRAIN waits for queued +
 * in-flight work to finish, so it can block indefinitely if that work cannot make
 * progress (e.g. the budget stays saturated or a constraint keeps deferring it) -
 * use CANCEL to force removal in that case. In MANUAL mode there is no in-flight
 * work between gptps_step calls, so DRAIN/REJECT_IF_BUSY refuse with GPTPS_E_BUSY
 * when work is still queued (drain it by stepping first); CANCEL drops the queued
 * backlog and removes immediately - except from inside gptps_step while an instance
 * of the type is running, which is refused with GPTPS_E_BUSY. NOTE: a CANCEL/DRAIN
 * of an in-flight in-process task that never polls gptps_is_cancelled() blocks until
 * it returns (same cooperative limit as timeouts). A type another thread is still
 * registering is not found (GPTPS_E_NOTFOUND), and one this thread is registering -
 * from an add-on's watcher, say - is GPTPS_E_BUSY: remove it once that call has
 * returned. Do not register/re-register the same name concurrently with its removal. */
GPTPS_API gptps_status gptps_unregister_task(gptps *e, const char *task_name, unsigned flags);

/* Load a dynamic add-on (shared library) via the host-table ABI below. The
 * add-on must export gptps_addon_init; the core validates magic/version/size
 * before use and tears the add-on down at gptps_shutdown. */
GPTPS_API gptps_status gptps_load_addon(gptps *e, const char *path);

/* AN ADD-ON'S CODE STAYS MAPPED FOR THE ENGINE'S LIFETIME. That is a GUARANTEE,
 * not a limitation - it is what makes every function pointer the engine holds valid
 * without reference counting, a quiescence barrier, or a mapping check on the hot
 * path. There is deliberately no gptps_unload_addon and there will not be one.
 *
 * Why not, concretely: a successful setup() can leave a settings entry holding a
 * read/write function pair, and there is no gptps_unregister_setting. dlclose would
 * leave the settings registry pointing into an unmapped library, so the next
 * gptps_settings_save - from a TUI, an operator, anything - is a wild jump. That is
 * the same reasoning the loader already applies when it refuses to dlclose after a
 * FAILED setup: never create a pointer nothing can reach.
 *
 * What you can do instead is make an add-on STOP PARTICIPATING. `disable` asks it to
 * unregister its own constraints / observers / tasks and release the scheduler seam
 * if it holds it. Nothing is unmapped, so nothing can become a wild pointer.
 * Settings it registered keep pointing at still-mapped code and keep working; that
 * is the trade, and it is a good one.
 *
 * Match by namespace token first, then by add-on name. SETUP-TIME, like
 * gptps_unregister_constraint/observer: the constraint list and event sinks are
 * walked on the hot path, so disable while quiescent. Returns GPTPS_E_NOTFOUND if
 * nothing matches, GPTPS_E_INVAL if the match declares no disable hook, and
 * GPTPS_OK (idempotently) if it is already disabled. teardown() still runs once at
 * gptps_shutdown, disabled or not. */
GPTPS_API gptps_status gptps_addon_disable(gptps *e, const char *ns_or_name);

/* Introspection (gptps_addon_info / count / get_info) is declared with the add-on
 * descriptor itself, further down - it reports a gptps_seam_kind, which is defined
 * in the HOST-TABLE ABI section below. */

/* Enqueue work. Rejects with GPTPS_E_BUDGET at submit time if the task's
 * declared cost can NEVER fit max_memory_bytes (it would otherwise starve).
 * On a bounded engine (gptps_config.max_items): a payload longer than
 * max_payload_bytes is GPTPS_E_INVAL, GPTPS_E_FULL means every item is in use, and
 * the first submit - which allocates the engine's whole working set - can return
 * GPTPS_E_NOMEM, leaving the engine unsealed. */
GPTPS_API gptps_status gptps_submit(gptps *e, const char *task_name,
                                    const void *payload, size_t len,
                                    gptps_handle *out_handle);

/* Per-submit overrides for gptps_submit_ex. struct_size first (additive). Only
 * the fields whose GPTPS_SUBMIT_* bit is set in `flags` are applied; the others
 * fall back to the task type's registered defaults. Lets a one-off submit carry
 * its own scheduling priority, failure policy, or sub-second deadline without
 * cloning the task type. */
#define GPTPS_SUBMIT_PRIORITY    0x1u  /* apply `priority`   */
#define GPTPS_SUBMIT_POLICY      0x2u  /* apply `policy`     (timeout/retries/backoff/on_failure) */
#define GPTPS_SUBMIT_TIMEOUT_MS  0x4u  /* apply `timeout_ms` (a per-attempt deadline in ms, in place of
                                        * policy.timeout_seconds) */
/* ABI 2.6: apply `deadline_in_ms` - when the item is DUE, as an ordering input. Not a
 * timeout: nothing is cancelled, dropped or reordered by the core because of it. The
 * core turns it into an absolute time on the engine's monotonic clock (the clock of
 * gptps_sched_input.enqueue_ms) and hands it to the scheduler and constraint seams as
 * their `deadline_ms`, which is where "earliest deadline first" (a scheduler) and
 * "shed work that is already late" (a constraint) are built - addons/gptps_sched has
 * both. It survives retries (it belongs to the item, not to an attempt). */
#define GPTPS_SUBMIT_DEADLINE    0x8u  /* apply `deadline_in_ms` (ABI 2.6) */
typedef struct {
    size_t               struct_size;  /* = sizeof(gptps_submit_options) */
    unsigned             flags;        /* OR of GPTPS_SUBMIT_* selecting which overrides apply */
    int32_t              priority;     /* this item's scheduling priority (higher runs first) */
    gptps_failure_policy policy;       /* this item's failure policy */
    /* This item's per-attempt deadline in ms, for every exec kind. In-process: the
     * cooperative path, as timeout_seconds (gptps_is_cancelled). OOP / PROGRAM: in
     * THREADED mode the job is stopped at it to the ~200 ms slice - stop_grace_ms
     * included - and the attempt fails GPTPS_E_TIMEOUT; in MANUAL mode, where nothing
     * runs beside the job, the executor holds it to the value rounded UP to whole
     * seconds. Since 1.10; before, a process job ignored it. */
    uint32_t             timeout_ms;
    /* ABI 2.6: ms from this submit until the item is due (GPTPS_SUBMIT_DEADLINE). 0 is
     * "due now". Read only when struct_size covers it, so an older caller has none.
     * uint64_t so that it always GROWS sizeof and never sits in the 2.5 struct's tail
     * padding, where struct_size could not tell an older caller's leftover bytes from
     * a value. */
    uint64_t             deadline_in_ms;
} gptps_submit_options;

/* ABI 2.12: apply gptps_submit_ext.not_before_in_ms - a START time. The item is
 * QUEUED at once (its handle is live, gptps_cancel removes it, and it counts as
 * queued and delayed in gptps_engine_totals), but it waits in the engine's delayed
 * queue and is not admitted - so it holds no slot, memory or resource budget - until
 * that many ms after the submit, on the engine's monotonic clock. It then joins the
 * queue as an item submitted at that moment would, ranked by its priority or the
 * scheduler's score; it is admitted no EARLIER than its start, and later if the
 * engine is busy. Relative, not absolute, so that a caller need not read the engine's
 * clock and a value survives being handed between processes (addons/
 * gptps_durable_queue journals it on the wall clock). 0 is "start now". A retry's
 * backoff is counted from its failure, not from this start; a service's first run
 * waits for it, its restarts do not. It needs gptps_submit_ext: with a struct_size
 * that does not cover not_before_in_ms the flag is ignored, as any flag the caller's
 * struct cannot back is. A submit that sets it is refused GPTPS_E_FULL when
 * limits.max_intake_depth is set and the items waiting - queued or delayed - have
 * reached it, so parked work cannot grow past the bound queued work keeps.
 * At shutdown an item still waiting ends like queued work (GPTPS_EV_DEAD_LETTERED or,
 * under on_failure = drop, GPTPS_EV_DROPPED, status GPTPS_E_SHUTDOWN), and a THREADED
 * shutdown ends one whose start lies past its grace at once instead of waiting the
 * grace out - and, with no grace (limits.shutdown_grace_ms = 0, which waits for work
 * in flight, not for a start), every one at once; gptps_shutdown_ex hands it back with what is left of its wait. */
#define GPTPS_SUBMIT_NOT_BEFORE  0x10u /* apply gptps_submit_ext.not_before_in_ms (ABI 2.12) */

/* ABI 2.12: the per-submit options from 2.12 on. gptps_submit_options cannot grow any
 * more: gptps_dead_letter embeds it BY VALUE with fields after it, so a field appended
 * to it would move those fields under every binary built against an older header. So
 * this struct begins with one and grows instead. Fill it, set
 * base.struct_size = sizeof(gptps_submit_ext), and pass &x.base to gptps_submit_ex -
 * a pointer to a struct's first member is a pointer to the struct, so no cast is
 * needed and the engine, seeing the larger struct_size, reads the rest:
 *
 *     gptps_submit_ext x;
 *     memset(&x, 0, sizeof x);
 *     x.base.struct_size = sizeof x;
 *     x.base.flags = GPTPS_SUBMIT_NOT_BEFORE;
 *     x.not_before_in_ms = 60000;                 (start in a minute)
 *     gptps_submit_ex(e, "job", p, n, &x.base, &h);
 *
 * Grows by appending only, like every caller-extensible struct here - and for that
 * reason it must never be embedded in another public struct. A gptps_submit_options
 * whose struct_size is sizeof(gptps_submit_options) is still valid, and simply sets
 * nothing this struct adds. An add-on that copies a caller's options into a
 * gptps_submit_options of its own keeps only what that holds. */
/* ABI 2.12: apply gptps_submit_ext.tag - an opaque 64-bit value the engine never
 * interprets and keeps with the item for its whole life: every attempt, retry, REQUEUE
 * cycle and service restart. It is echoed back as `tag` on every gptps_event of the
 * item, on gptps_sched_input and gptps_constraint_input, on its gptps_dead_letter (so a
 * gptps_shutdown_ex hand-back or a dead-letter drain can re-submit it with the same
 * tag), and to the body through gptps_ctx_tag. What it means is the host's: a tenant
 * or account id, a trace or correlation id, a dedup key's hash, an index into the
 * host's own table of items - what a host otherwise had to parse back out of payloads,
 * or record under a lock held across gptps_submit to learn the handle first. Not
 * unique and not checked: two items may carry the same tag. Without the flag (or with
 * a struct_size that does not cover `tag`) the item's tag is 0. */
#define GPTPS_SUBMIT_TAG         0x20u /* apply gptps_submit_ext.tag (ABI 2.12) */

typedef struct {
    gptps_submit_options base;         /* base.struct_size = sizeof(gptps_submit_ext) */
    uint64_t             not_before_in_ms;  /* GPTPS_SUBMIT_NOT_BEFORE: ms from this submit
                                        * until it may be admitted */
    uint64_t             tag;          /* GPTPS_SUBMIT_TAG: the item's opaque tag (2.12) */
} gptps_submit_ext;

/* Like gptps_submit, but applies the per-item overrides in `opts` (NULL =>
 * identical to gptps_submit): a gptps_submit_options, or the `base` of a
 * gptps_submit_ext (ABI 2.12) for the options added since. GPTPS_E_INVAL if opts is
 * non-NULL and undersized. */
GPTPS_API gptps_status gptps_submit_ex(gptps *e, const char *task_name,
                                       const void *payload, size_t len,
                                       const gptps_submit_options *opts,
                                       gptps_handle *out_handle);

/* Cancel one submitted work item by its handle. A still-queued item is removed
 * before it runs; an in-flight or admitted item gets the cooperative cancel flag
 * (in-process tasks MUST poll gptps_is_cancelled() to stop; OOP/PROGRAM children
 * are hard-killed within ~200ms even with no deadline set - or, for a PROGRAM type
 * with stop_grace_ms, sent SIGTERM / Ctrl+Break and killed up to that long later,
 * at most 300000 ms). The item ends terminal:
 * exactly one GPTPS_EV_FAILED carrying GPTPS_E_CANCELLED - never a retry or a
 * dead-letter, and never GPTPS_E_TIMEOUT, so an operator's cancel stays
 * distinguishable from a deadline breach. A cancel can also reach an attempt that
 * is over but not yet accounted for - from that attempt's own FAILED or FINISHED
 * callback, say. It returns GPTPS_OK either way. If the attempt's own event did not
 * close the handle, a FAILED / GPTPS_E_CANCELLED follows it; if it did - a FINISHED
 * of a one-shot or of a GPTPS_TASK_RETIRE_ON_OK service, or a FAILED that already
 * carried GPTPS_E_CANCELLED - nothing more is emitted and the handle stays closed.
 * Otherwise returns GPTPS_OK if a matching item was found and cancelled,
 * GPTPS_E_NOTFOUND if the handle is unknown or already accounted for (cancel-after-
 * completion is a harmless no-op), GPTPS_E_SHUTDOWN during teardown. Safe to call
 * from any thread, including from inside an event callback. */
GPTPS_API gptps_status gptps_cancel(gptps *e, gptps_handle h);

/* ABI 2.12: gptps_cancel with flags. flags 0 is gptps_cancel. GPTPS_CANCEL_REQUEUE is
 * PREEMPTION: stop the item's current attempt and put the SAME handle back to wait for
 * admission, with no terminal event - for a policy that must make room now (a
 * high-priority arrival, a budget cut, a node draining) without losing the work or
 * its identity. The attempt is not spent: `attempt` does not move, nothing is retried
 * or dead-lettered, and the item queues again at its own priority, behind the equals
 * already waiting. What happens depends on where the item is:
 *   - running as a process job (GPTPS_EXEC_OOP / GPTPS_EXEC_PROGRAM): the child is
 *     stopped as a cancel stops it (killed within ~200 ms, or a PROGRAM type's
 *     stop_grace_ms stop), and the attempt ends with GPTPS_EV_SNOOZED carrying
 *     GPTPS_EV_FLAG_PREEMPTED in place of its FAILED. A child that had already ended
 *     on its own keeps its own outcome - a FINISHED stays finished.
 *   - running in process: cooperative, as every in-process stop is - the body sees
 *     gptps_is_cancelled() and, when it returns anything but GPTPS_OK, its attempt is
 *     preempted the same way (a GPTPS_OK return stands: the work is done).
 *   - pending (gptps_complete_later): the attempt ends at once, on the calling thread,
 *     with the same GPTPS_EV_SNOOZED; its token goes stale.
 *   - admitted but not started: given back to the queue before it starts; no event.
 *   - waiting (queued, held by a dispatch pause, delayed): nothing to stop - GPTPS_OK
 *     and it stays as it is.
 * The item gives back its slot and reservations and its next run emits a fresh
 * STARTED; a THREADED shutdown ends an item preempted after it began like other work
 * that would have to run again (DEAD_LETTERED / DROPPED, GPTPS_E_SHUTDOWN). A
 * gptps_cancel wins over a preempt it meets - the item then ends FAILED /
 * GPTPS_E_CANCELLED - and so does a deadline that passed first (GPTPS_E_TIMEOUT).
 * Returns GPTPS_OK as above, GPTPS_E_NOTFOUND if the handle is unknown, already
 * accounted for, or its attempt is over or already being stopped, GPTPS_E_INVAL for an
 * unknown flag, GPTPS_E_SHUTDOWN during teardown. Safe from any thread, including an
 * event callback. Nothing here decides WHEN to preempt: that is a policy, and belongs
 * to the host or an add-on (gptps_item_state tells it what is running). */
#define GPTPS_CANCEL_REQUEUE 0x2u   /* gptps_cancel_ex: stop the attempt, keep the handle queued */
GPTPS_API gptps_status gptps_cancel_ex(gptps *e, gptps_handle h, unsigned flags);

/* ABI 2.12: cancel every item of one type that is waiting - queued, held by a dispatch
 * pause, or waiting for a time (backoff, a DEFER, a start time) - and, with
 * GPTPS_CANCEL_RUNNING, every one admitted or in flight too, each exactly as
 * gptps_cancel would: a waiting item ends with GPTPS_EV_FAILED / GPTPS_E_CANCELLED,
 * emitted before this returns, with the engine lock released; an admitted one is
 * asked to stop (cooperatively, for an in-process body) and ends when it does. The
 * type stays registered and keeps accepting submits; pause it first
 * (gptps_set_task_enabled) to stop new ones landing behind the sweep. *out_count, if
 * not NULL, gets how many items were cancelled. One walk of the engine's queues, so
 * O(queued + running) - against n gptps_cancel calls, which would also need the host
 * to know every handle. GPTPS_E_NOTFOUND for an unknown type, GPTPS_E_INVAL for a NULL
 * argument or an unknown flag, GPTPS_E_SHUTDOWN during teardown. Safe from any thread,
 * including an event callback. */
#define GPTPS_CANCEL_RUNNING 0x1u   /* also stop the type's admitted and in-flight items */
GPTPS_API gptps_status gptps_cancel_task_items(gptps *e, const char *task_name, unsigned flags,
                                               size_t *out_count);

/* ABI 2.12: where an item is, and - while it waits - why it has not started.
 * (The enum is not called gptps_item_state because a C typedef and a function cannot
 * share a name.) */
typedef enum {
    GPTPS_ITEM_GONE = 0,     /* unknown handle, or the item has ended (its terminal event
                              * is out or on its way); also a retained dead letter */
    GPTPS_ITEM_QUEUED,       /* waiting to be admitted */
    GPTPS_ITEM_DELAYED,      /* waiting for a time before it may be admitted */
    GPTPS_ITEM_RUNNING,      /* admitted: about to start, running, or run and awaiting
                              * the engine's verdict (gptps_task_info.running counts it) */
    GPTPS_ITEM_PENDING       /* ABI 2.12: its body returned GPTPS_PENDING and the attempt
                              * waits for gptps_complete (running counts it too) */
} gptps_item_phase;

typedef enum {
    GPTPS_WAIT_NONE = 0,     /* nothing named below: next in line (admitted at the next
                              * pass, or the next gptps_step), or not waiting at all */
    GPTPS_WAIT_SLOTS,        /* every limits.max_concurrent_tasks slot is taken */
    GPTPS_WAIT_MEMORY,       /* its declared memory does not fit limits.max_memory_bytes
                              * beside what is admitted */
    GPTPS_WAIT_RESOURCE,     /* a named resource's budget (gptps_define_resource) lacks
                              * room for its cost */
    GPTPS_WAIT_RESERVED,     /* admission is held for a starving item ahead of it (the
                              * starvation guard, scheduler.reserve_after_skips) */
    GPTPS_WAIT_PAUSED,       /* its type's dispatch is paused (gptps_set_task_dispatch_paused) */
    GPTPS_WAIT_DEFERRED,     /* DELAYED: a constraint answered GPTPS_DEFER */
    GPTPS_WAIT_NOT_BEFORE,   /* DELAYED: its GPTPS_SUBMIT_NOT_BEFORE start */
    GPTPS_WAIT_BACKOFF,      /* DELAYED: a retry's backoff, a REQUEUE cycle, a service restart */
    GPTPS_WAIT_SNOOZED       /* DELAYED (ABI 2.12): its body snoozed (gptps_snooze), or it
                              * was preempted (GPTPS_CANCEL_REQUEUE) on its way back */
} gptps_wait_reason;

/* Fill *out_phase and, if not NULL, *out_reason for the item `h` names. O(1): the item
 * is found through the handle index gptps_cancel uses, and a queued item's reason is
 * read off the live budgets and the last admission pass, not searched for - nothing is
 * added to the admission path but one store per pass. For a QUEUED item the reason is
 * the first that holds of SLOTS, MEMORY, RESOURCE, RESERVED, PAUSED (a held item is
 * always PAUSED); NONE means it would be admitted now but for the items ranked ahead of
 * it, or the dispatcher's (or the host's gptps_step) next pass. A DELAYED one's is
 * DEFERRED, NOT_BEFORE, BACKOFF or SNOOZED. A RUNNING, PENDING or GONE one's is NONE.
 * A caller built before PENDING was appended may meet the value; treat it as RUNNING. The answer is a
 * snapshot: by the time it is read the item may have moved on. GPTPS_OK if the item is
 * live; GPTPS_E_NOTFOUND (phase GONE) if not; GPTPS_E_INVAL for a NULL engine or
 * out_phase; GPTPS_E_SHUTDOWN in a forked child. */
GPTPS_API gptps_status gptps_item_state(gptps *e, gptps_handle h, gptps_item_phase *out_phase,
                                        gptps_wait_reason *out_reason);

/* Single-threaded pump - MANUAL mode only (GPTPS_E_INVAL otherwise). Runs the
 * engine on the CALLING thread with no dispatcher/worker threads: one call
 * completes finished work, promotes backoff-ready retries, admits within budget,
 * and runs the admitted tasks to completion inline. *out_ran (may be NULL)
 * receives the number of task attempts executed this call - 0 when idle or only
 * waiting on a retry backoff. Drain with `while (gptps_step(e,&n)==GPTPS_OK && n);`,
 * or call periodically as your host's main loop ticks. Because a task runs to
 * completion on this thread, a wall-clock timeout cannot preempt it; cooperative
 * tasks should poll gptps_is_cancelled(), which turns true once the deadline has
 * passed (or compare gptps_deadline_ms() themselves). Either way the outcome is the
 * THREADED one: a body that returns after its deadline - polling or not - ends the
 * attempt with GPTPS_E_TIMEOUT, never FINISHED, and its policy's retry or dead letter
 * follows. */
GPTPS_API gptps_status gptps_step(gptps *e, size_t *out_ran);

/* ABI 2.12: when the next gptps_step has work to do - for a MANUAL host that sleeps
 * between steps (a tickless RTOS, an event loop with a timer) instead of polling.
 * *out_ms receives how many ms from now:
 *   0                 step now: work was submitted, completed (gptps_complete),
 *                     cancelled or resumed, a budget was raised, a type was removed
 *                     with GPTPS_REMOVE_CANCEL, or something admitted
 *                     is still waiting to run, since the last step;
 *   n                 nothing is due before n ms: the earliest of a start time
 *                     (GPTPS_SUBMIT_NOT_BEFORE), a retry backoff, a constraint DEFER,
 *                     a snooze, a SERVICE restart, a pending attempt's deadline and the
 *                     shutdown grace's end;
 *   GPTPS_WAKE_NONE   nothing is scheduled: the engine is idle, or everything waiting
 *                     waits on something only the host can do (complete a token,
 *                     resume a type).
 * So a tickless loop is
 *   for (;;) { gptps_step(e, NULL); gptps_next_wake_ms(e, &ms);
 *              sleep until ms has passed (forever for GPTPS_WAKE_NONE) or until the
 *              host itself submits, completes, cancels or changes a setting; }
 * and steps exactly when stepping can do something. It is the dispatcher's own sleep,
 * which a THREADED engine takes internally - so there the value is the dispatcher's
 * view and only informational; the host never needs to step. The value is a
 * snapshot, computed from the last pass: anything the host does to the engine
 * afterwards makes it 0, which is why a host that waits for both the time and its own
 * calls needs nothing else. Times are on gptps_now_ms's clock (the HAL's monotonic
 * clock; on the freestanding stub that counts reads, not ms). GPTPS_OK;
 * GPTPS_E_INVAL for a NULL argument (*out_ms, if given, is GPTPS_WAKE_NONE);
 * GPTPS_E_SHUTDOWN in a forked child. Not in the host table, as gptps_step is not:
 * pumping the engine is the host's. */
#define GPTPS_WAKE_NONE UINT64_MAX
GPTPS_API gptps_status gptps_next_wake_ms(gptps *e, uint64_t *out_ms);

/* Drain in-flight + queued work, join the threads, free the engine.
 *
 * BOUNDED: in-flight work gets `limits.shutdown_grace_ms` (default 30000, live-
 * settable, 0 = wait forever; at open, gptps_config.shutdown_grace_ms, where
 * GPTPS_LIMIT_NONE waits forever) to finish on its own, after which every running
 * item's cancel flag is raised - the enforced executors then hard-kill their child
 * within ~200ms, or, for a PROGRAM type with stop_grace_ms, stop it gracefully and
 * kill it at most stop_grace_ms (capped at 300000) later. So gptps_shutdown can take
 * up to shutdown_grace_ms + the largest stop_grace_ms of a running PROGRAM type +
 * ~200ms: size a service manager's stop timeout from that sum. Without that bound
 * a single external child that ignores its (absent) deadline would hang the HOST's
 * exit path forever and be orphaned when the supervisor gave up. An in-process body that never polls
 * gptps_is_cancelled() still cannot be preempted - nothing in-process can be.
 * Once the grace expires nothing more is admitted. Work still waiting then - queued
 * and not yet admitted, or in backoff: a retry, an item between REQUEUE cycles, or
 * one a constraint DEFERred, which may never have run - is ended at once by its
 * policy: GPTPS_EV_DEAD_LETTERED, or GPTPS_EV_DROPPED under on_failure = drop,
 * with status GPTPS_E_SHUTDOWN. So is a REQUEUE item that runs out of retries
 * during the drain, which never schedules another cycle - a GPTPS_EV_DEAD_LETTERED,
 * while the attempt's own status stays on its FAILED. With no grace (0) a THREADED
 * shutdown still ends at once the work waiting for a GPTPS_SUBMIT_NOT_BEFORE start or
 * a snooze (ABI 2.12): those waits are the caller's, unbounded, and not in flight; a
 * retry's backoff is waited out. A MANUAL engine's waiting
 * work ends the same way at gptps_shutdown, whatever the grace (no step runs it
 * then; until 1.14 it ended FAILED / GPTPS_E_CANCELLED and was freed). The dead
 * letters these paths make carry that status too. gptps_shutdown frees them with
 * the engine, like every dead letter still retained - an observer sees only their
 * GPTPS_EV_DEAD_LETTERED (handle, task, status), not their payload;
 * gptps_shutdown_ex (ABI 2.11) hands each one, payload and all, to the host first.
 * Both events carry GPTPS_EV_FLAG_SHUTDOWN (ABI 2.3). The engine does not reserve
 * the status: a task body may return GPTPS_E_SHUTDOWN too, and when that return ends
 * the item its DEAD_LETTERED / DROPPED carries the status but not the flag.
 *
 * NOT RE-ENTRANT: returns GPTPS_E_BUSY if called from a task body or any callback
 * (see THREADING), because it would join the very thread making the call
 * (THREADED), free the engine that gptps_step is standing on (MANUAL), or free it
 * under the call that made the callback - a submit, cancel, removal, drain or
 * settings call, an add-on load, disable or emit, or gptps_shutdown itself. Signal
 * your main thread and shut down from there.
 *
 * ONCE IT RETURNS GPTPS_OK, `e` IS FREED (it is not when it refuses: GPTPS_E_BUSY,
 * GPTPS_E_INVAL, or GPTPS_E_SHUTDOWN in a forked child): every later call with it -
 * gptps_dead_letter_drain included - is a use after free, which the API cannot
 * detect. Drain (or count) the dead letters you want BEFORE calling it; the ones it
 * still holds are freed with it - or use gptps_shutdown_ex, below, which hands them
 * over first (declared after the dead-letter API). gptps_shutdown(e) is
 * gptps_shutdown_ex(e, NULL). */
GPTPS_API gptps_status gptps_shutdown(gptps *e);

/* ============================================================================
 * EVENTS (observer surface; the core never aggregates - that's an add-on)
 *
 * EVENT ORDER IS NOT GUARANTEED ACROSS THREADS. The kinds below are emitted by
 * the threads listed under THREADING & REENTRANCY above - plus whichever
 * thread cancels a handle - and nothing serializes them against each other,
 * so an observer must key on the handle's CURRENT STATE and never on the
 * order events arrive in. Two inversions are real and reproducible today,
 * not theoretical:
 *   - QUEUED is emitted by the SUBMITTING thread AFTER the engine lock is
 *     dropped, and the dispatcher was already signalled while that lock was
 *     still held. A short task can therefore report STARTED - or even
 *     FINISHED - before its own QUEUED callback runs. The off-lock emit is
 *     deliberate: holding the engine lock across an observer let one slow
 *     sink stall all admission and dispatch, a far worse bargain than a late
 *     QUEUED.
 *   - A retry waits, unadmitted, while its RETRIED is delivered. A
 *     gptps_cancel() that lands in that window emits the handle's terminal
 *     FAILED / GPTPS_E_CANCELLED at once, on the calling thread, and so does
 *     a GPTPS_REMOVE_CANCEL unregister in MANUAL mode, or in THREADED mode
 *     when nothing else of that type is in flight. An observer still to see
 *     the RETRIED can therefore see the terminal event first. From another
 *     thread that is a race; a gptps_cancel() from a callback reacting to
 *     that very RETRIED makes it happen every time.
 * The races are RARE - each needs something to land inside an emit window -
 * and that is precisely why they must be designed for rather than discovered
 * in production: an observer that assumes order passes every test you write
 * and then loses your fastest items under load.
 *
 * WHAT IS ORDERED. Within one attempt, STARTED always precedes that attempt's
 * FINISHED or FAILED: the same worker thread emits both, in sequence. A FAILED
 * also precedes the RETRIED / DEAD_LETTERED / DROPPED the dispatcher derives
 * from it, because the worker finishes that emit before it hands the item to
 * the dispatcher's done queue. A bounded retry's RETRIED reaches every callback
 * and observer before that retry can be admitted, even with zero backoff, so the
 * next attempt's STARTED cannot overtake it. (Only a bounded retry emits RETRIED;
 * a REQUEUE cycle and a SERVICE restart re-admit without one.)
 *
 * MANUAL mode is the exception: a host that submits and pumps gptps_step() on
 * ONE thread sees the full per-handle order, since the QUEUED emit completes
 * inside gptps_submit before any step can admit the item - except that cancelling,
 * from inside a callback, a handle that is still queued or waiting to retry emits
 * its FAILED / GPTPS_E_CANCELLED at once, ahead of the triggering event for every
 * observer still to see that event.
 *
 * SAMPLE (ABI 2.5) is emitted only while sampling is on (the measure.sample_ms
 * setting; 0, the default, is off), by the thread running a process job, between
 * that attempt's STARTED and its FINISHED or FAILED - so it is ordered with them.
 * An observer that does not know a kind must ignore it: a later engine may add one.
 *
 * So read QUEUED as "this handle exists", not as "this handle is new", and let
 * an event that arrives first stand until its QUEUED catches up.
 * addons/gptps_stats.c is the worked example - a terminal event that outruns
 * QUEUED, or the RETRIED it is owed, leaves a tombstone the late event then
 * clears, and a STARTED that outruns its QUEUED has its queue-wait sample
 * taken when that QUEUED arrives, as a lower bound. An observer that keeps
 * latency must ACCOUNT for such items rather than quietly drop them: they are
 * by construction the shortest waits, so dropping them pulls the reported
 * average up.
 * ==========================================================================*/
typedef enum {
    GPTPS_EV_QUEUED, GPTPS_EV_STARTED, GPTPS_EV_FINISHED,
    GPTPS_EV_FAILED, GPTPS_EV_RETRIED, GPTPS_EV_DEAD_LETTERED,
    /* v1.9: terminal event after retries are exhausted under the DROP policy
     * (the item is discarded, not retained). Lets an observer reconcile every
     * submitted item - DROP previously emitted no terminal event. */
    GPTPS_EV_DROPPED,
    /* ABI 2.5: a running process job's measurements at one moment (kind
     * GPTPS_MEASURE_CURRENT, e.g. mem.current). Emitted only when the host sets
     * measure.sample_ms; never part of an item's life cycle. */
    GPTPS_EV_SAMPLE,
    /* ABI 2.12: an attempt set aside without being spent - its body snoozed
     * (gptps_snooze; status GPTPS_SNOOZE) or it was preempted (gptps_cancel_ex with
     * GPTPS_CANCEL_REQUEUE; status GPTPS_SNOOZE, GPTPS_EV_FLAG_PREEMPTED). It ends that
     * run's STARTED as a FINISHED or FAILED would, but NOT the handle: the item waits
     * to run again, and its next run emits a fresh STARTED with the same `attempt`. An
     * observer that counts running attempts must count this as one ending. */
    GPTPS_EV_SNOOZED,
    /* ABI 2.12: a running in-process body's own report of how far it has got
     * (gptps_progress): `measures` holds progress.done and, when the body knows it,
     * progress.total. Emitted on the body's thread between its run's STARTED and that
     * run's end, at most one per GPTPS_PROGRESS_MIN_MS (100 ms) per attempt. Like
     * SAMPLE it is never part of an item's life cycle: it moves no state, ends
     * nothing, and an observer that does not want it ignores it. */
    GPTPS_EV_PROGRESS
} gptps_event_kind;

/* ============================================================================
 * MEASUREMENTS (ABI 2.5): what an attempt actually used. docs/MEASUREMENTS.md is
 * the design record; in short:
 *   - Reported on FINISHED / FAILED of an attempt that ran as a separate process
 *     (GPTPS_EXEC_PROGRAM, GPTPS_EXEC_OOP), and on SAMPLE events. An in-process
 *     task shares the host's memory, so its memory and I/O are never measured; its
 *     body's thread CPU time (cpu.user_ms / cpu.sys_ms, methods "rusage.thread",
 *     "mach.thread", "win.thread_times") only when the host sets measure.inproc_cpu
 *     (ABI 2.12), and only where the HAL can tell. (A PROGRESS event
 *     uses the same array for what a body REPORTED - progress.done / .total, method
 *     "task.reported" - which is the body's word, not a measurement.)
 *   - Report, never act: no measurement changes admission, a declaration or a retry.
 *   - Measured, or absent: never estimated, and 0 is a real value.
 *   - Every value carries its method ("cgroup.job.resident", ...), because one name
 *     can mean different things on different platforms; never mix methods.
 *   - One unit per name, everywhere. Names are dotted like settings keys; the core
 *     owns mem., cpu., io. and exit., an add-on uses its own namespace. Ignore a name you
 *     do not know.
 * gptps_measure is the element of an array, so it is FROZEN: it never grows. New
 * information arrives as new names, units, kinds or flag bits.
 * ==========================================================================*/
typedef enum {
    GPTPS_UNIT_BYTES = 1,
    GPTPS_UNIT_MS    = 2,
    GPTPS_UNIT_COUNT = 3,
    GPTPS_UNIT_FLAG  = 4,      /* 0 or 1 */
    GPTPS_UNIT_CODE  = 5       /* ABI 2.7: an identifier (an exit code, a signal number):
                                * compare it, never add or average it */
} gptps_measure_unit;

typedef enum {
    GPTPS_MEASURE_PEAK    = 1, /* the highest value during the attempt: combine by max */
    GPTPS_MEASURE_TOTAL   = 2, /* accumulated over the attempt: combine by sum */
    GPTPS_MEASURE_FLAG    = 3, /* 1 if it happened at least once: combine by or */
    GPTPS_MEASURE_CURRENT = 4  /* the value at one moment (a sample): the latest wins */
} gptps_measure_kind;

typedef struct {
    const char *name;          /* "mem.peak", ... or "<addon>.<name>" */
    uint64_t    value;
    uint16_t    unit;          /* gptps_measure_unit */
    uint16_t    kind;          /* gptps_measure_kind */
    uint32_t    flags;         /* 0 today; ignore bits you do not know */
    const char *method;        /* how it was measured: source.scope[.what] */
} gptps_measure;

/* The core's names (docs/MEASUREMENTS.md has the methods behind each, by platform). */
#define GPTPS_M_MEM_PEAK       "mem.peak"        /* bytes, peak */
#define GPTPS_M_MEM_CURRENT    "mem.current"     /* bytes, current (SAMPLE only) */
#define GPTPS_M_MEM_CAP_HIT    "mem.cap_hit"     /* flag: reached its memory cap */
#define GPTPS_M_CPU_USER_MS    "cpu.user_ms"     /* ms, total */
#define GPTPS_M_CPU_SYS_MS     "cpu.sys_ms"      /* ms, total */
#define GPTPS_M_IO_READ_BYTES  "io.read_bytes"   /* bytes, total */
#define GPTPS_M_IO_WRITE_BYTES "io.write_bytes"  /* bytes, total */
/* ABI 2.6: time the job spent held back by its CPU cap (cpu_max_millicpus). Reported
 * only where that cap was enforced through the job's cgroup, so its presence is also
 * the proof the cap was in force; 0 is a real value - the cap never bit. */
#define GPTPS_M_CPU_THROTTLED_MS "cpu.throttled_ms" /* ms, total */
/* ABI 2.7: how a GPTPS_EXEC_PROGRAM job ended, on its FINISHED / FAILED - reported, never
 * acted on: the attempt's status is still 0 => OK, anything else => GPTPS_E_TASK. One
 * of the two, and only when the program ended ON ITS OWN: neither when GPTPS stopped
 * it (timeout, cancel, oversized output), since that status already says why.
 *   exit.code    the exit status: 0-255 on POSIX; the full 32-bit code on Windows,
 *                where a crash shows as an NTSTATUS such as 0xC0000005.
 *   exit.signal  POSIX: the signal that ended it (9 when the kernel's OOM killer, or
 *                anything else outside GPTPS, killed it). */
#define GPTPS_M_EXIT_CODE      "exit.code"       /* code, current */
#define GPTPS_M_EXIT_SIGNAL    "exit.signal"     /* code, current */
/* ABI 2.8: a GPTPS_EXEC_PROGRAM job that never started - its work_dir could not be
 * entered, the program could not be found or run - carries the OS error instead of an
 * exit code: errno on POSIX ("posix.chdir", "posix.exec", "posix.setup"), the Win32
 * error on Windows ("win.createprocess"). The status is GPTPS_E_TASK as before; this
 * says it was never the program's doing (a POSIX exit status 127 alone cannot), and
 * the first such failure of a task type also logs a WARN with the error's text. */
#define GPTPS_M_START_ERROR    "start.error"     /* code, current */
/* ABI 2.12: on GPTPS_EV_PROGRESS only - what a body reported through gptps_progress,
 * in its own units (rows, bytes, frames: a count either way), method "task.reported":
 * the body's word, not a measurement the engine took. progress.total is absent when
 * the body passed 0 (it does not know). */
#define GPTPS_M_PROGRESS_DONE  "progress.done"   /* count, current */
#define GPTPS_M_PROGRESS_TOTAL "progress.total"  /* count, current */

typedef struct {
    size_t           struct_size;   /* = sizeof(gptps_event) */
    gptps_event_kind kind;
    gptps_handle     handle;
    const char      *task_name;
    uint64_t         ts_ms;         /* monotonic */
    gptps_status     status;        /* terminal status for FINISHED/FAILED */
    uint32_t         attempt;
    /* memory: the task's DECLARED cost (cost.mem_bytes), for both in-process and
     * OOP/PROGRAM tasks - never a measurement. What a process job actually used is
     * in `measures` (ABI 2.5) below, next to this declaration. */
    uint64_t         mem_bytes;
    /* task result bytes, present on GPTPS_EV_FINISHED (NULL/0 otherwise).
     * Valid only for the duration of the callback - copy it if you need it. */
    const void      *result;
    size_t           result_len;
    /* ABI 2.3: OR of GPTPS_EV_FLAG_*. Read it only if struct_size covers it
     * (offsetof(gptps_event, flags) + sizeof(uint32_t) <= struct_size): an engine
     * older than 2.3 hands you a shorter struct, and so, even on a newer engine,
     * does a binary add-on built against an older header that emits through the
     * host table's emit_event - its struct reaches the event callback as is. */
    uint32_t         flags;
    /* ABI 2.5: always 0, never read. Where uint64_t aligns to 8 on a 32-bit ABI
     * (ARMv7, Win32) a 2.4 event ended in 4 bytes of tail padding after `flags`, and
     * its struct_size counts them. This fills them, so `measures` starts past the end
     * of a 2.4 event on every ABI and a struct_size check can tell the two apart. */
    uint32_t         reserved;
    /* ABI 2.5: what the attempt used (see MEASUREMENTS above), on FINISHED / FAILED of
     * a process job (and of an in-process one, with measure.inproc_cpu) and on SAMPLE; NULL / 0 everywhere else, and when nothing could be
     * measured. At most one entry per name. Valid only for the duration of the
     * callback - copy what you keep. Read them only if struct_size covers them, or
     * use gptps_event_measure(), which checks. */
    const gptps_measure *measures;
    size_t               n_measures;
    /* ABI 2.7: on FAILED of a GPTPS_EXEC_PROGRAM job whose type sets
     * stderr_tail_bytes, the last bytes it wrote to stderr (not NUL-terminated, may be
     * cut mid-character); NULL / 0 everywhere else, and when it wrote nothing. Valid
     * only for the duration of the callback. Read only if struct_size covers it. */
    const char          *stderr_tail;
    size_t               stderr_tail_len;
    /* ABI 2.12: the item's tag (GPTPS_SUBMIT_TAG), on every kind of event an item has,
     * from QUEUED to its terminal one; 0 when its submit gave none. And its due time
     * (GPTPS_SUBMIT_DEADLINE) on the engine's monotonic clock, the clock of ts_ms -
     * the value the scheduler and constraint seams see as their deadline_ms; 0 = none.
     * So an observer alone can tell work that finished late (ts_ms > deadline_ms on a
     * FINISHED) without a table of its own filled at submit. An event an add-on emits
     * itself (the host table's emit_event) holds what that add-on put in it. Read only
     * if struct_size covers them. */
    uint64_t             tag;
    uint64_t             deadline_ms;
} gptps_event;

/* On a GPTPS_EV_DEAD_LETTERED or GPTPS_EV_DROPPED: teardown imposed this disposition
 * - the shutdown grace expired on work still queued or waiting in backoff, or the
 * drain refused a REQUEUE item another cycle (see gptps_shutdown) - rather than the
 * item's failure policy running its course. Such an event's status is
 * GPTPS_E_SHUTDOWN. A task body may return GPTPS_E_SHUTDOWN too, and its
 * disposition then carries that status WITHOUT this flag: the flag, not the
 * status, is what says teardown ended the item. Never set on any other kind of
 * event. */
#define GPTPS_EV_FLAG_SHUTDOWN 0x1u
/* On a GPTPS_EV_FAILED carrying GPTPS_E_CANCELLED: the task body (or its child
 * process) returned that status itself - no gptps_cancel, removal or shutdown
 * stopped it - and so ended its item (see run()). Without the flag, a stop from
 * outside was requested by the time the attempt ended - even if the body had
 * already returned the status on its own. Never set on any other kind of event. */
#define GPTPS_EV_FLAG_SELF_CANCELLED 0x2u
/* On a GPTPS_EV_SNOOZED (ABI 2.12): the attempt was preempted (gptps_cancel_ex with
 * GPTPS_CANCEL_REQUEUE), not snoozed by its body. Never set on any other kind. */
#define GPTPS_EV_FLAG_PREEMPTED 0x4u

/* The event's measurement called `name`, or NULL: none by that name, an event from a
 * build before 2.5 (struct_size too short), or a NULL argument. */
GPTPS_API const gptps_measure *gptps_event_measure(const gptps_event *ev, const char *name);

typedef void (*gptps_event_cb)(const gptps_event *ev, void *user_data);
GPTPS_API gptps_status gptps_set_event_cb(gptps *e, gptps_event_cb cb, void *user_data);

/* ============================================================================
 * DEAD LETTER (retained terminal failures; inspect / reprocess)
 *
 * Tasks that exhaust retries under the dead_letter policy, and tasks a
 * constraint DENYs, are retained in-memory. Pull them back out to log, audit,
 * or re-submit them. gptps_shutdown() frees any that were never drained.
 *
 * BOUNDED: this is the one queue a host is not required to drain, so it is capped
 * at `limits.max_dead_letters` (default 1024, live-settable, 0 = unbounded; at
 * open, gptps_config.max_dead_letters, where GPTPS_LIMIT_NONE is unbounded) and
 * the OLDEST entry is evicted past the cap - otherwise a long-running host with a
 * persistently failing task grew forever, each entry pinning its original payload.
 * The truncation is never silent: the `stats.dead_letters_evicted` setting counts
 * what was dropped (write to it to reset the counter).
 * ==========================================================================*/
typedef struct {
    size_t       struct_size;   /* = sizeof(gptps_dead_letter) */
    gptps_handle handle;        /* the original submit handle */
    const char  *task_name;
    gptps_status status;        /* the terminal failure status */
    uint32_t     attempts;      /* the attempt the item had reached: 1 for the first. A retry
                                 * counts from when it is SCHEDULED, so one refused before it
                                 * ran (a constraint's E_DENIED - gptps_retry's NEVER rule -
                                 * or a missed deadline) is counted too, and an item refused
                                 * before its first run reports 1. Attempts that RAN are the
                                 * FAILED events its handle got. Under on_failure = requeue,
                                 * counted within the current cycle (each cycle starts at 1). */
    const void  *payload;       /* original payload (valid only for the callback) */
    size_t       payload_len;
    /* ABI 2.6: the per-submit options the item was given (gptps_submit_ex), ready to
     * pass back to gptps_submit_ex to re-drive it as it was submitted. `flags` holds
     * only the GPTPS_SUBMIT_* the submit applied - 0 for a plain gptps_submit, whose
     * item took the type's defaults then and takes its defaults as they are now - and
     * the fields they name hold what the item ran under. A due time
     * (GPTPS_SUBMIT_DEADLINE) is given as what is left of it at this drain:
     * deadline_in_ms 0 once it has passed, which re-submitted means "due now". Drop
     * the flag to re-drive late work without one - a shed-late constraint would
     * otherwise refuse it again. Read only if struct_size covers it. */
    gptps_submit_options options;
    /* ABI 2.7: the stderr tail of the attempt that failed last (see
     * gptps_task_def.stderr_tail_bytes); NULL / 0 when there is none. Valid only for
     * the callback. Read only if struct_size covers it. */
    const char          *stderr_tail;
    size_t               stderr_tail_len;
    /* ABI 2.8: what the attempt that failed last measured - its exit.code or
     * start.error among them - so a report can say why without having kept the
     * events. NULL / 0 for an item that never ran, or one with nothing measured (an
     * in-process task). Valid only for the callback. Read only if struct_size covers
     * it. */
    const gptps_measure *measures;
    size_t               n_measures;
    /* ABI 2.11: the attempts that RAN - each one execute() started, a start that failed
     * (start.error) included - in the same span `attempts` counts (a requeue cycle, a
     * service restart start again at 0). attempts - attempts_run is the attempts
     * scheduled and refused before they ran (a constraint's E_DENIED, a missed
     * deadline, a cancel); 0 for an item refused before its first run. Read only if
     * struct_size covers it. */
    uint32_t             attempts_run;
    /* ABI 2.12: what is left of a GPTPS_SUBMIT_NOT_BEFORE start (options.flags has the
     * flag): its ms still to wait at this drain, 0 once it has passed - so work handed
     * back by gptps_shutdown_ex before its start can be re-submitted to start when it
     * was meant to. options cannot carry it (see gptps_submit_ext): to re-drive with it,
     * copy options into a gptps_submit_ext's base, set base.struct_size to
     * sizeof(gptps_submit_ext) and not_before_in_ms to this. &options alone re-drives
     * with the flag ignored: start now. Read only if struct_size covers it. */
    uint64_t             not_before_in_ms;
    /* ABI 2.12: the item's tag (GPTPS_SUBMIT_TAG: options.flags has the flag when its
     * submit gave one). options cannot carry it either: to re-drive with it, copy
     * options into a gptps_submit_ext's base as for not_before_in_ms and set its tag to
     * this. Read only if struct_size covers it. */
    uint64_t             tag;
} gptps_dead_letter;

/* Current number of retained dead-lettered tasks (does not drain). */
GPTPS_API size_t gptps_dead_letter_count(gptps *e);

typedef void (*gptps_dead_letter_cb)(const gptps_dead_letter *dl, void *user_data);

/* Drain all retained dead-lettered tasks. For each, `cb` is invoked (the payload
 * is valid only for that call) and the item is then freed. The callback runs
 * with the engine lock RELEASED, so it MAY re-submit (e.g. gptps_submit) to retry
 * the work. Pass cb == NULL to simply discard them. Returns the number drained.
 * Each dead letter's task_name is copied before any callback runs, since a callback
 * may unregister the type. If memory runs out for a copy, the drain stops at that
 * dead letter: it and those after it stay retained, in order, for the next drain,
 * and the count returned is less than gptps_dead_letter_count said.
 * Call it BEFORE gptps_shutdown: shutdown frees the engine and every dead letter it
 * still retains, and a drain after it is a use after free (see gptps_shutdown). */
GPTPS_API size_t gptps_dead_letter_drain(gptps *e, gptps_dead_letter_cb cb, void *user_data);

/* ABI 2.11: gptps_shutdown, and the dead letters it leaves. */
typedef struct {
    size_t               struct_size;   /* = sizeof(gptps_shutdown_options) */
    /* Called once for every dead letter the engine still retains when its work has
     * ended - the ones never drained, AND the ones this shutdown made itself: work
     * its grace ended (queued, waiting to retry, between REQUEUE cycles, DEFERred),
     * status GPTPS_E_SHUTDOWN - oldest first, as gptps_dead_letter_drain would hand
     * them over, before any add-on is torn down and before the engine is freed. So a
     * night that ends in a shutdown can still re-drive in the morning what it cut off.
     * NULL: they are freed, as gptps_shutdown does.
     *   The dead letter (payload, stderr tail, measures) is valid only for the call:
     * copy what you keep. The engine is stopping: a gptps_submit from the callback is
     * refused with GPTPS_E_SHUTDOWN (keep the dead letter and submit it to the next
     * engine), and gptps_shutdown / gptps_shutdown_ex from it with GPTPS_E_BUSY.
     * Called on the thread that called gptps_shutdown_ex. A dead letter the
     * limits.max_dead_letters cap evicted is not among them (it is counted in
     * stats.dead_letters_evicted). */
    gptps_dead_letter_cb dead_letter;
    void                *dead_letter_user_data;
} gptps_shutdown_options;

/* gptps_shutdown, with `opt` (NULL: exactly gptps_shutdown). GPTPS_E_INVAL when
 * opt->struct_size is smaller than the 2.11 struct; otherwise as gptps_shutdown, and
 * `e` is freed when it returns GPTPS_OK. */
GPTPS_API gptps_status gptps_shutdown_ex(gptps *e, const gptps_shutdown_options *opt);

/* ============================================================================
 * SETTINGS - a unified, typed, introspectable + validated configuration registry.
 *
 * Every knob (core limits/scheduler, per-task policy, and add-on settings) is a
 * registered entry with a dotted key (e.g. "scheduler.reserve_after_skips",
 * "tasks.resize.timeout_seconds", "tui.refresh_ms"). The registry is SCHEMA +
 * ACCESSOR BINDING: the live engine/add-on state stays the source of truth, so
 * reads never go stale. set() parses + validates (range / enum / type) before
 * applying, and applies LIVE when the setting is `hot`.
 * ==========================================================================*/
typedef enum {
    GPTPS_SETTING_INT = 0,   /* signed integer        */
    GPTPS_SETTING_UINT,      /* unsigned integer      */
    GPTPS_SETTING_DOUBLE,
    GPTPS_SETTING_BOOL,      /* "true" / "false"      */
    GPTPS_SETTING_ENUM,      /* one of a fixed choice set */
    GPTPS_SETTING_STRING
} gptps_setting_type;

#define GPTPS_SETTINGS_VALUE_MAX 256   /* cap for any rendered/parsed value string */

/* Flags for the convenience registration helpers below (gptps_define_global /
 * gptps_define_task_setting). Default (0) is a `hot` setting that applies live. */
#define GPTPS_SETTING_HOT      0x0u /* applies live (default) */
#define GPTPS_SETTING_RESTART  0x1u /* effective only after restart (sets info.hot = 0) */

/* Schema + accessor binding for ONE setting, supplied at registration. `key`,
 * `desc` are copied; `choices` (enum only) is BORROWED and must outlive the engine
 * (use a static array). `target` is opaque, passed back to read/write. */
typedef struct {
    size_t              struct_size;   /* = sizeof(gptps_setting_def) */
    const char         *key;
    gptps_setting_type  type;
    const char         *desc;
    int                 hot;           /* 1 = applies live; 0 = effective on restart */
    int                 has_range;     /* 1 => min/max apply (numeric types) */
    double              min, max;
    const char *const  *choices;       /* NULL-terminated; NULL unless ENUM */
    void               *target;
    size_t            (*read)(void *target, char *buf, size_t cap);  /* render current value */
    gptps_status      (*write)(void *target, const char *value);     /* parse + apply (takes its own lock) */
} gptps_setting_def;

/* Introspection record (struct_size first; value/defval rendered inline). */
typedef struct {
    size_t              struct_size;   /* = sizeof(gptps_setting_info) */
    const char         *key;           /* borrowed: valid while the setting exists - until its
                                        * task is unregistered, or its add-on's setup fails */
    gptps_setting_type  type;
    const char         *desc;          /* borrowed */
    int                 hot;
    int                 has_range;
    double              min, max;
    const char *const  *choices;       /* borrowed; NULL unless ENUM */
    char                value[GPTPS_SETTINGS_VALUE_MAX];   /* current, rendered */
    char                defval[GPTPS_SETTINGS_VALUE_MAX];  /* default at registration */
    /* ABI 2.8 - COPIES of `key` and `desc`, taken under the registry's lock, so they
     * stay valid after the call returns even if another thread unregisters the task
     * (or the add-on) the setting belongs to. A reader that keeps the record past the
     * call, or that runs while tasks come and go - a dashboard, a control plane - uses
     * these, not the borrowed pointers above.
     *   key_copy   the whole key, or "" when the key is GPTPS_SETTINGS_VALUE_MAX bytes
     *              or longer (never a shortened key, which could name another setting).
     *   desc_copy  the description, cut to fit at a UTF-8 character boundary - for
     *              display. */
    char                key_copy[GPTPS_SETTINGS_VALUE_MAX];
    char                desc_copy[GPTPS_SETTINGS_VALUE_MAX];
} gptps_setting_info;

/* Register a setting into the engine's registry (GPTPS_E_DUP on a duplicate key). From a
 * setting's write accessor nothing can be registered: GPTPS_E_BUSY, or GPTPS_E_DUP for a
 * key that exists (release 1.17; before, the call waited for itself for ever). */
GPTPS_API gptps_status gptps_register_setting(gptps *e, const gptps_setting_def *def);

/* ---- generic settings without write-your-own get/set glue --------------------
 * The primitive above binds a setting to YOUR live state via read/write callbacks.
 * The two helpers below let you declare arbitrary typed knobs that the engine
 * stores and validates for you - so a host (or a control plane) can grow the
 * configuration surface at runtime without per-key code.
 * Defaults and updates for these engine-owned settings must contain fewer than
 * GPTPS_SETTINGS_VALUE_MAX bytes (excluding NUL), for every type. Longer textual
 * representations are rejected with GPTPS_E_CONFIG, not shortened. A rejected
 * update leaves that setting's current value unchanged.
 *
 *   `constraint` shapes validation by type:
 *     numeric  -> "min..max"  (e.g. "0..4096"); NULL for unbounded
 *     enum     -> "a|b|c"     (the allowed choices; required for GPTPS_SETTING_ENUM)
 *     other    -> ignored (pass NULL)
 *   `default_val` is the initial rendered value (validated; NULL => type's zero).
 *   `flags` is GPTPS_SETTING_HOT (default) or GPTPS_SETTING_RESTART.
 */

/* A GLOBAL knob, engine-stored. Appears under its full dotted `key` (no tasks.
 * prefix), round-trips through TOML, and shows up in the settings editor like any
 * core setting. Read/write it with gptps_settings_get/set. GPTPS_E_DUP on a
 * duplicate key, GPTPS_E_CONFIG if default_val/constraint is invalid. */
GPTPS_API gptps_status gptps_define_global(gptps *e, const char *key, gptps_setting_type type,
                                           const char *default_val, const char *constraint,
                                           unsigned flags);

/* A PER-TASK knob schema. The engine materializes `tasks.<name>.<leaf>` for every
 * registered task (existing and future), each task instance carrying its own value
 * (defaulted from `default_val`, overridable via TOML or the settings API). `leaf`
 * must be a bare key with no dots. GPTPS_E_DUP if the leaf is already defined, or is
 * defined by another thread while this call runs. Every task gets the setting, or, on
 * GPTPS_E_NOMEM, none does and the leaf is not defined.
 * Like task registration, this is a SETUP-time call: it walks the registry to
 * apply the schema to existing tasks, so do not run it concurrently with
 * gptps_unregister_task / gptps_clone_task on this engine. */
GPTPS_API gptps_status gptps_define_task_setting(gptps *e, const char *leaf, gptps_setting_type type,
                                                 const char *default_val, const char *constraint,
                                                 unsigned flags);

/* Read THIS task instance's resolved value for a generic per-task setting, from
 * inside its run() (closes the loop opened by gptps_define_task_setting). `key` is
 * the bare leaf. GPTPS_OK on success; GPTPS_E_NOTFOUND if no such per-task setting;
 * GPTPS_E_INVAL for a bad arg or when the value does not parse as the requested
 * type. Available only to in-process (INPROC) tasks - an OOP/PROGRAM body runs in a
 * separate process with no live engine handle and gets GPTPS_E_INVAL.
 *
 * SIZE buf AT GPTPS_SETTINGS_VALUE_MAX. Nothing this registry renders can
 * exceed that cap, so a buffer of that size can never come back short - which is
 * why there is no truncation status to check, and why gptps_task_setting_int
 * sizes its own scratch buffer the same way. A SMALLER buffer is not rejected:
 * the value is truncated to fit, stays NUL-terminated, and GPTPS_OK is still
 * returned, so an under-sized read is indistinguishable from a complete one.
 * That is a real edge to walk off - a path or a socket name cut mid-string and
 * then used - and the cap above is the whole defence, which is why it is stated
 * here rather than left to be discovered. An error would be the right call for a
 * NEW api; it is the wrong one here, because it would start failing callers that
 * work today, for a case a caller who follows this paragraph cannot reach.
 * gptps_settings_get behaves identically, by design: a reader should not have to
 * remember which of the two is in hand. */
GPTPS_API gptps_status gptps_task_setting_int(gptps_ctx *ctx, const char *key, long *out);
GPTPS_API gptps_status gptps_task_setting_str(gptps_ctx *ctx, const char *key, char *buf, size_t cap);

/* Introspection (index-based; indices are stable until a new task/add-on registers).
 * get_info accepts any struct_size from the 1.0 layout (ending at `defval`) up; the
 * ABI 2.8 copies are filled only when struct_size covers them. get_info is O(1) an
 * index (the first call after a removal refills the registry's positional index, O(s),
 * allocating nothing), so listing every setting is O(s). */
GPTPS_API size_t       gptps_settings_count(gptps *e);
GPTPS_API gptps_status gptps_settings_get_info(gptps *e, size_t index, gptps_setting_info *out);

/* String get/set by key, through a hash index: O(L) expected for a key of L bytes,
 * however many settings there are. set() validates then applies; GPTPS_E_NOTFOUND for an
 * unknown key, GPTPS_E_CONFIG for an invalid value. get() takes the same buffer
 * contract as gptps_task_setting_str above, and for the same reason: size `buf`
 * at GPTPS_SETTINGS_VALUE_MAX and it can never come back short; a smaller one
 * truncates, stays NUL-terminated, and still returns GPTPS_OK. From a setting's write
 * accessor get() is GPTPS_E_BUSY (release 1.17; before, it waited for itself for ever). */
GPTPS_API gptps_status gptps_settings_get(gptps *e, const char *key, char *buf, size_t cap);
GPTPS_API gptps_status gptps_settings_set(gptps *e, const char *key, const char *value);
/* As gptps_settings_set, and when it refuses, `why` says why, for a UI to show:
 * "70000 must be a whole number between 0 and 65536", "no setting is named
 * limits.max_conc (did you mean limits.max_concurrent_tasks?)". `why` may be NULL;
 * it is "" on success. ABI 2.4. */
GPTPS_API gptps_status gptps_settings_set_ex(gptps *e, const char *key, const char *value,
                                             char *why, size_t cap);

/* Config file check. A config file is validated as it is read:
 * gptps_open / gptps_open_ex fail with GPTPS_E_CONFIG on a line that does not parse,
 * a value out of range or of the wrong type, a key no engine-owned table has, or a
 * key longer than 383 bytes, which a file cannot set -
 * and log each problem, naming the file, the line and the key, through the log sink.
 * Memory that runs out reading or applying the file is not a mistake in it: the open
 * fails with GPTPS_E_NOMEM, and the open made again says what else there was.
 * A key only a later definition can claim (a [tasks.<name>] table for a task not yet
 * registered, a plug-in's or the host's own setting) waits for it. Call this once
 * setup is done: it logs every key nothing has claimed, and every value found invalid
 * after open, and returns GPTPS_E_CONFIG if there was any. Without a call, the first
 * submit logs the same keys once, as warnings. GPTPS_OK when opened without a file.
 * Every key, with its type, range and default: docs/CONFIG.md. ABI 2.4. */
GPTPS_API gptps_status gptps_config_check(gptps *e);

/* Persistence. save() writes the values set live (gptps_settings_set) into the file,
 * atomically, and saves from several threads take turns. A file that exists is
 * updated in place: each changed value is rewritten on its own line, which keeps its
 * comment; a changed setting the file lacks is added next to its siblings; every
 * other line - comments, order, values nobody changed, keys that are not settings -
 * stays as it was, so a "0 = auto" stays auto. A file that does not parse is left
 * untouched: save() logs why and returns GPTPS_E_CONFIG. A new path gets a copy of
 * the config file the engine loaded - add-ons, [task_defaults], comments and all -
 * with the live changes made in it; without one, the values changed live and those
 * the loaded file set. Either way no value the engine refused goes in: the setting's
 * current value takes its place, and a refused key no setting has is left out.
 * Memory that runs out is GPTPS_E_NOMEM, with the file left as it was - also while
 * reading the loaded file for a new path's copy, which a save without it would leave
 * out.
 * While a reload is applying a file, save() returns GPTPS_E_BUSY: try again. So
 * does reload() while another reload runs, while a save runs, or while an add-on's
 * setup does.
 * reload() re-reads the file and applies it with the same checks as gptps_open, as
 * set() would, so a key the file sets overrides a limit the host passed at open in
 * cfg->limits, cfg->max_dead_letters or cfg->shutdown_grace_ms, and a 0 in the file
 * means what the setting's 0 means: auto for max_concurrent_tasks and
 * max_memory_bytes, no limit for the rest. A file that does not parse applies
 * nothing; otherwise every valid value is applied, each problem is logged, and the
 * result is GPTPS_E_CONFIG if there was any. Memory that runs out is not a problem
 * with the file: the result is GPTPS_E_NOMEM - nothing applied if it ran out reading
 * the file, every other value if it ran out applying one - and the reload, made
 * again, applies that value and reports anything else. For both, path==NULL uses the
 * path the engine was opened with (GPTPS_E_INVAL if none).
 * THE FILE'S ORDER (ABI 2.10). A write accessor may check one setting against another
 * - a size against a budget, a low mark against a high one - so in the file's order a
 * file that raises both, the size listed first, would have the size refused: a value
 * the file as a whole makes valid. So at open, at a reload and when settings are
 * defined together (an add-on's setup, gptps_settings_hold), a value its WRITE
 * ACCESSOR refuses is put off and tried again after the other keys, in passes, while
 * one more applies; only what is still refused when a pass applies nothing more is
 * refused - with the same message, counted once in the errors and the result, and
 * marked refused for save. The guarantee: when each key applied only ever lets more of
 * the file's other keys apply - a value within a bound another key sets is that kind -
 * the outcome does not depend on the order of the keys, and a file that some order
 * applies whole is applied whole. (Checks that conflict - applying one key makes
 * another refused that a different order would take - get the greedy result: what
 * applies, in passes, in the file's order.) Not put off, and refused at once as
 * before: a value of the wrong type, out of range or not a choice (no other key
 * changes that), and GPTPS_E_NOMEM from an accessor (memory, not the file: it is not
 * retried, and the result is GPTPS_E_NOMEM). The cost: one pass when every key
 * applies; a key refused for good is tried once more for each pass in which another
 * key applied after it, plus its last try; at worst a pass per key, O(n^2) accessor
 * calls for n keys. A try that nothing could change before a retry - the last key a
 * pass tries, when no key applied after a refusal in that pass: a setting defined on
 * its own, or a file's one refused key at its end - is the last try at once, so such a
 * key's accessor is called once, as before 2.10. Every other try but the last is
 * PROVISIONAL: the accessor can ask gptps_settings_provisional, and should then refuse
 * without counting or logging the refusal - the last try, which is not provisional,
 * reports it. A provisional try that applies is an ordinary set: whatever hears a
 * file's value (an add-on's watcher - a host watcher hears none) hears it once, and a
 * set that watcher makes is a live set, not provisional. One that refuses must change
 * nothing, so nothing fires. An accessor that does not ask reports each try as it
 * comes: the same refusal, more than once. A refusal put off is reported at its last
 * try, so its ERROR line follows those of the file's other keys rather than sitting in
 * line order; the messages, the count and the result are as before.
 * On Windows a file cannot be replaced while another handle has it open, nor opened
 * while it is being replaced. A save that lands while something else reads the file
 * fails with GPTPS_E_IO. A reload, or an open, that lands while an editor or another
 * process is replacing the file cannot open it: "cannot open the file" in the log,
 * and GPTPS_E_CONFIG. Neither ever applies or writes part of a file: try again. */
GPTPS_API gptps_status gptps_settings_save(gptps *e, const char *path);
GPTPS_API gptps_status gptps_settings_reload(gptps *e, const char *path);

/* ABI 2.10. For a WRITE ACCESSOR (gptps_setting_def.write): 1 when the write of `key`
 * now running on the calling thread is a config file's value tried PROVISIONALLY - if
 * it is refused, it is tried again once other keys of the file have applied (THE
 * FILE'S ORDER, above), and a later try reports it. An accessor that counts or logs a
 * refusal skips that while this says 1, and refuses as usual (changing nothing); a
 * loss that is not a refusal of the value - memory that ran out - it reports as ever.
 * 1 only while that write accessor runs: 0 for a live set - one a watcher makes on
 * hearing the provisional value applied included - for the last try of a file's
 * value, on any other thread, and for NULL arguments. Cheap: the engine lock, a short
 * list. Also in the host table. */
GPTPS_API int gptps_settings_provisional(gptps *e, const char *key);

/* ABI 2.10. Define settings together: while the calling thread holds (hold != 0), the
 * config file's values for the settings it defines (gptps_register_setting,
 * gptps_define_global, ...) wait, as an add-on's do during its setup; letting go (hold
 * == 0) applies what waited together, in THE FILE'S ORDER's passes - so a file's value
 * checked against a setting defined after it is checked against that setting's value
 * from the file, not its default. Holds nest on one thread (each hold needs its let-go;
 * the last applies); GPTPS_E_BUSY while another thread holds, GPTPS_E_INVAL to let go
 * of a hold this thread does not have. Only the file's values for SETTING DEFINITIONS
 * wait (gptps_register_setting, gptps_define_global, gptps_define_task_setting - the
 * last one's values for the tasks already registered too): a task registered or a
 * resource defined while holding takes the file's values at once - its per-task
 * settings and resource costs are in force before the let-go, so an item of it never
 * runs without them. The let-go applies only what this hold kept waiting, not another
 * thread's (an add-on's setup's values wait for its loader). A definition, a live set
 * and a reload go ahead; a reload meanwhile applies its file to every setting defined,
 * held or not. Inside an add-on's setup the setup's own waiting applies instead, and
 * its loader applies everything when the setup returns. A dashboard or other module
 * that defines several settings checked against each other holds around them
 * (addons/gptps_tui does). A plug-in loaded at runtime has it as the host table's
 * settings_hold (2.10), for settings it defines outside its setup. */
GPTPS_API gptps_status gptps_settings_hold(gptps *e, int hold);

/* Watch for changes: `cb` fires (with the settings lock RELEASED) after each
 * successful gptps_settings_set, with the key and its newly-applied value - for
 * audit logs, auto-save, re-rendering, etc. A config file's values do not fire it -
 * at open, at a reload, or when a definition takes one - so a watcher that saves
 * never saves once per key a reload reads, nor over the file being read. Register
 * watchers before concurrent settings activity.
 * An add-on's watcher (the host table's settings_watch) hears a config file's
 * values as well, as settings take them: that is how a plug-in learns its
 * configuration. Its own settings take the file's values when its setup returns,
 * so a watcher it registers there hears them - best registered first in setup, so
 * it is listening before anything it watches exists. If its setup fails, its
 * watchers hear nothing more and the settings it registered (register_setting,
 * define_global) are removed; a per-task setting it defined stays, held in cells
 * the engine owns, so none of its code runs for it. (The built-in per-task values
 * a task takes from the file as it registers - timeout_seconds, priority and the
 * rest - go straight into its definition, and [resources] budgets straight to the
 * resources: no watcher hears those.) */
typedef void (*gptps_settings_cb)(const char *key, const char *value, void *user_data);
GPTPS_API gptps_status gptps_settings_watch(gptps *e, gptps_settings_cb cb, void *user_data);

/* ============================================================================
 * HOST-TABLE ABI (for dlopen'd add-ons)
 *
 * The add-on calls the core ONLY through a passed, version-stamped table of
 * function pointers and links NO core symbols. This is the permanent contract;
 * grow `gptps_api_routines` by APPENDING only.
 *
 * Add-on .so exports exactly one symbol:
 *     GPTPS_ADDON_EXPORT const gptps_addon *gptps_addon_init(const gptps_api_routines *api);
 * The core checks magic / abi_version_major / struct_size BEFORE using it.
 *
 * NOTE: in the amalgamated `cc gptps.c yourapp.c` build, core symbols live in
 * the host executable; -fvisibility=hidden/RTLD_LOCAL do NOT protect them, so
 * core symbols are namespaced (gptps_/gptps__) to avoid add-on capture.
 * ==========================================================================*/
/* FOUR CALLED SEAMS and ONE COMPOSED PATTERN. The distinction is the first thing an
 * add-on author needs, because it says which SIDE of the engine you are writing on:
 * a called seam is a function the CORE invokes; a composed module calls the core.
 * Everything here is ADVISORY metadata - see gptps_addon.seam. */
typedef enum {
    GPTPS_SEAM_TASK = 0,   /* frozen v1.0: gptps_run_fn / gptps_cost_fn */

    /* Value 1, spelled GPTPS_SEAM_TRANSPORT before ABI 2.1.
     *
     * It is NOT a core interface and never was: there is no transport struct, no
     * function-pointer typedef, and no register call anywhere in this library. It
     * names the COMPOSITION pattern in which a module moves work OUT of this engine
     * entirely - addons/gptps_xport forks worker processes and marshals over a
     * socketpair, and the core is not on that path at all.
     *
     * That is the point rather than a gap. A transport sits on the far side of the
     * engine and calls IN, so an interface for it would be a vtable with no call
     * site - and it would make the admission budget a lie, since the dispatcher
     * reserves cost.mem_bytes for work that will not run in this address space.
     * That the pattern needs nothing from the core is the strongest evidence for
     * this library's "compose, don't extend" thesis, not a hole in it.
     *
     * The enumerator cannot be removed without renumbering the three below it - a
     * MAJOR bump this project has declared it will not take - so it is renamed to
     * what it actually is. Declare it if your module IS that pattern.
     *
     * What WOULD make this a real interface: a transport where the CORE must own
     * the routing decision, handing an item out and taking a result back.
     * gptps_xport proves the opposite case; until something proves the first, an
     * interface here would be a promise the engine cannot keep. */
    GPTPS_SEAM_COMPOSITION,

    GPTPS_SEAM_CONSTRAINT, /* frozen v1.9 (gptps_constraint_input): admit/deny/defer hook; MUST be non-blocking */
    GPTPS_SEAM_OBSERVER,   /* frozen v1.9: analytics / dead-letter sink */
    GPTPS_SEAM_SCHEDULER   /* frozen v1.12 (gptps_sched_input): the admission ordering key; MUST be non-blocking */
} gptps_seam_kind;

/* Pre-2.1 spelling of GPTPS_SEAM_COMPOSITION. Same value, so every add-on already
 * compiled against it is binary-identical; source using it still compiles. */
#define GPTPS_SEAM_TRANSPORT GPTPS_SEAM_COMPOSITION

/* Constraint hook result (constraint seam, frozen v1.9). retry_after_ms is
 * honored on DEFER so the dispatcher schedules a wake at T (no busy-spin). It is
 * counted from the call's in->now_ms (when the struct has it): the item is not
 * consulted again before now_ms + retry_after_ms on that clock. */
typedef enum { GPTPS_ADMIT = 0, GPTPS_DENY, GPTPS_DEFER } gptps_admit_decision;

/* Per-item admission context handed to a constraint hook. `struct_size` is
 * first so future per-item fields are additive - the hook signature never has
 * to change again. All pointers are BORROWED and valid only for the duration of
 * the call. The `handle` gives the hook ITEM IDENTITY (not just the task type),
 * which is what makes per-item constraints - dependencies, dedup / idempotency,
 * per-tenant admission - buildable as pure add-ons. */
typedef struct {
    size_t            struct_size;   /* = sizeof(gptps_constraint_input) */
    const char       *task_name;     /* task type id */
    const gptps_cost *cost;          /* this item's declared cost */
    gptps_handle      handle;        /* the submitted work item being admitted */
    const void       *payload;       /* item payload bytes (NULL if none) */
    size_t            payload_len;
    /* ABI 2.6: when the item is due, on the engine's monotonic clock (the clock of
     * gptps_sched_input.enqueue_ms and of gptps_now_ms); 0 = no deadline was given
     * (GPTPS_SUBMIT_DEADLINE). `now_ms` is that clock as this admission decision is
     * made, so a hook can tell "late" without a clock of its own that might not be
     * the engine's. Check struct_size before reading either. */
    uint64_t          deadline_ms;
    uint64_t          now_ms;
    /* ABI 2.12: the item's tag (GPTPS_SUBMIT_TAG); 0 = none given. What a per-tenant or
     * per-key admission rule keys on without parsing the payload. Check struct_size
     * before reading it. */
    uint64_t          tag;
} gptps_constraint_input;

/* A constraint hook is consulted at admission time (in the dispatcher, so it
 * MUST be fast / non-blocking). Return GPTPS_ADMIT to allow, GPTPS_DENY to
 * reject (task is dead-lettered with GPTPS_E_DENIED), or GPTPS_DEFER and set
 * *retry_after_ms to re-check later. Inspect the item via `in` (check
 * in->struct_size before reading fields appended in a later minor). */
typedef gptps_admit_decision (*gptps_constraint_fn)(const gptps_constraint_input *in,
                                                    uint32_t *retry_after_ms,
                                                    void *user_data);

/* Per-item ORDERING context handed to a scheduler hook (scheduler seam, frozen
 * v1.12). struct_size first (additive). All pointers BORROWED, valid only for the
 * call. Declared here so the host-table below can reference gptps_sched_fn; the
 * public gptps_set_scheduler + full doc are in the SCHEDULER SEAM section. */
typedef struct {
    size_t            struct_size;   /* = sizeof(gptps_sched_input) */
    const char       *task_name;
    const gptps_cost *cost;
    gptps_handle      handle;
    int32_t           priority;      /* the item's priority (the default score) */
    uint32_t          attempt;       /* 1 = first try */
    uint64_t          enqueue_ms;    /* monotonic time it first entered intake */
    const void       *payload;
    size_t            payload_len;
    /* ABI 2.6: when the item is due, on the clock of enqueue_ms; 0 = none given
     * (GPTPS_SUBMIT_DEADLINE). It does not move while the item waits, so -deadline_ms
     * is the stable key the NOTE on the scheduler seam asks for. Check struct_size
     * before reading it. */
    uint64_t          deadline_ms;
    /* ABI 2.12: the item's tag (GPTPS_SUBMIT_TAG); 0 = none given. It does not move
     * while the item waits, so a score built from it is stable. Check struct_size
     * before reading it. */
    uint64_t          tag;
} gptps_sched_input;
typedef int64_t (*gptps_sched_fn)(const gptps_sched_input *in, void *user_data);

typedef struct {
    size_t   struct_size;          /* = sizeof(gptps_api_routines) */
    uint32_t abi_version_major;    /* == GPTPS_ABI_VERSION_MAJOR */
    uint32_t abi_version_minor;
    /* --- v1.0 routines (append below this line in later minors only) --- */
    gptps_status (*register_task)(gptps *e, const gptps_task_def *def);
    gptps_status (*emit_event)(gptps *e, const gptps_event *ev);
    void         (*log)(gptps_ctx *ctx, gptps_log_level lvl, const char *msg);
    /* result/result_nocopy/payload mirror the ctx accessors for OOP shims */
    gptps_status (*result_set)(gptps_ctx *ctx, const void *bytes, size_t len);
    const void  *(*payload)(const gptps_ctx *ctx, size_t *out_len);
    /* --- v1.1 routines (append-only) --- */
    gptps_status (*register_constraint)(gptps *e, gptps_constraint_fn fn, void *user_data);
    gptps_status (*register_observer)(gptps *e, gptps_event_cb fn, void *user_data);
    /* --- v1.4 routines (append-only); guard with `struct_size` before calling --- */
    gptps_status (*register_setting)(gptps *e, const gptps_setting_def *def);
    /* --- v1.8 routines (append-only); guard with `struct_size` before calling --- */
    gptps_status (*unregister_task)(gptps *e, const char *task_name, unsigned flags);
    int          (*task_exists)(gptps *e, const char *task_name);
    gptps_status (*define_global)(gptps *e, const char *key, gptps_setting_type type,
                                  const char *default_val, const char *constraint, unsigned flags);
    gptps_status (*define_task_setting)(gptps *e, const char *leaf, gptps_setting_type type,
                                        const char *default_val, const char *constraint, unsigned flags);
    /* --- v1.9 routines (append-only); guard with `struct_size` before calling --- */
    gptps_status (*cancel)(gptps *e, gptps_handle h);
    gptps_status (*unregister_constraint)(gptps *e, gptps_constraint_fn fn, void *user_data);
    gptps_status (*unregister_observer)(gptps *e, gptps_event_cb fn, void *user_data);
    /* --- v1.10 routines (append-only); guard with `struct_size` before calling --- */
    gptps_status (*define_resource)(gptps *e, const char *name, uint64_t budget);
    gptps_status (*set_task_resource_cost)(gptps *e, const char *task_name, const char *resource, uint64_t amount);
    gptps_status (*resource_usage)(gptps *e, const char *name, uint64_t *out_reserved, uint64_t *out_budget);
    /* --- v1.12 routines (append-only); guard with `struct_size` before calling --- */
    gptps_status (*set_scheduler)(gptps *e, gptps_sched_fn fn, void *user_data);

    /* --- ABI 2.1 routines (append-only); guard with `struct_size` before calling ---
     *
     * TRANCHE A - the ctx surface. Until 2.1 this table had NO way to reach the
     * running task's context beyond payload/result_set, and the omission was
     * disqualifying rather than merely inconvenient: without is_cancelled a
     * dlopen'd task body cannot poll for cancellation, so it cannot honour a
     * timeout, gptps_cancel, GPTPS_REMOVE_CANCEL or limits.shutdown_grace_ms. That
     * is not a missing convenience - it means a binary plugin could not meet the
     * liveness guarantees this library makes contractual and tests/test_hang.c
     * enforces. Nor could a plugin work around it by calling gptps_is_cancelled
     * directly: the default build is a STATIC library, so core symbols live in the
     * host executable behind the gptps_/gptps__ namespacing that exists precisely
     * to stop add-on capture (see the note at the top of this section).
     *
     * This gap, not packaging, is why the host-table ABI shipped with real
     * consumers numbering zero. It went unnoticed because the only plugin in the
     * tree - tests/addon_demo.c - returns GPTPS_OK immediately, which is the one
     * task shape that never needs to ask. */
    bool         (*is_cancelled)(const gptps_ctx *ctx);
    uint64_t     (*deadline_ms)(const gptps_ctx *ctx);
    uint64_t     (*now_ms)(const gptps_ctx *ctx);
    gptps_status (*result_set_nocopy)(gptps_ctx *ctx, void *bytes, size_t len,
                                      void (*free_cb)(void *bytes));
    gptps_status (*task_setting_int)(gptps_ctx *ctx, const char *key, long *out);
    gptps_status (*task_setting_str)(gptps_ctx *ctx, const char *key, char *buf, size_t cap);

    /* TRANCHE B - work flow. Observers deliberately run with the engine lock
     * RELEASED so they MAY re-enter the engine (see THREADING & REENTRANCY) - that
     * is exactly how addons/gptps_orch builds task dependencies. An add-on had no
     * way to accept the invitation. */
    gptps_status (*submit)(gptps *e, const char *task_name, const void *payload,
                           size_t len, gptps_handle *out_handle);
    gptps_status (*submit_ex)(gptps *e, const char *task_name, const void *payload,
                              size_t len, const gptps_submit_options *opts,
                              gptps_handle *out_handle);

    /* TRANCHE C - configuration and diagnostics. settings_watch is what lets a
     * purely CONFIG-DRIVEN add-on exist: one that a host never calls into, that is
     * loaded from a TOML `addons` line and reconfigured by an operator editing a
     * setting. That shape is the whole point of the binary tier. */
    gptps_status (*settings_get)(gptps *e, const char *key, char *buf, size_t cap);
    gptps_status (*settings_set)(gptps *e, const char *key, const char *value);
    gptps_status (*settings_watch)(gptps *e, gptps_settings_cb cb, void *user_data);
    gptps_status (*set_task_priority)(gptps *e, const char *task_name, int priority);
    const char  *(*strerror_fn)(gptps_status s);
    const char  *(*version)(void);

    /* TRANCHE D - seam ownership. An add-on installing a scheduler MUST use this
     * with flags == 0 and fail its setup() on GPTPS_E_BUSY, so a second add-on
     * wanting the same seam produces a diagnosable conflict instead of silently
     * replacing the first. See the SCHEDULER SEAM section. */
    gptps_status (*set_scheduler_ex)(gptps *e, gptps_sched_fn fn, void *user_data,
                                     const char *owner, unsigned flags);

    /* --- ABI 2.8: two lookups the compiled-in add-ons use that a binary plug-in could
     * not reach. task_flags tells a SERVICE type - whose handle has a terminal event
     * per RUN - from a one-shot (gptps_balance refuses services with it); event_measure
     * finds a measurement by name, struct_size-checked (gptps_retry and gptps_adapt
     * read exit.code / start.error / mem.peak with it). Check struct_size first: an
     * older core's table ends before them. */
    gptps_status         (*task_flags)(gptps *e, const char *task_name, uint64_t *out_flags);
    const gptps_measure *(*event_measure)(const gptps_event *ev, const char *name);

    /* --- ABI 2.10: for a plug-in's write accessor - whether this write is a config
     * file's value tried provisionally (gptps_settings_provisional). Check struct_size
     * first. */
    int                  (*settings_provisional)(gptps *e, const char *key);
    /* --- ABI 2.10, after it: gptps_settings_hold, for a plug-in that defines settings
     * checked against each other OUTSIDE its setup (a setup already holds). Check
     * struct_size first. */
    gptps_status         (*settings_hold)(gptps *e, int hold);
    /* --- ABI 2.12: gptps_ctx_handle and gptps_ctx_tag, so a dlopen'd body can learn
     * which item it is running as. Check struct_size first: an older core's table ends
     * before them. */
    gptps_handle         (*ctx_handle)(const gptps_ctx *ctx);
    uint64_t             (*ctx_tag)(const gptps_ctx *ctx);
    /* --- ABI 2.12, after them: the control-plane trio - gptps_set_task_dispatch_paused,
     * gptps_cancel_task_items and gptps_item_state - so an add-on that schedules or
     * supervises work (a dashboard, a drain controller) can hold a type, sweep it, and
     * ask why an item waits. Check struct_size first. */
    gptps_status         (*set_task_dispatch_paused)(gptps *e, const char *task_name, int paused);
    gptps_status         (*cancel_task_items)(gptps *e, const char *task_name, unsigned flags,
                                              size_t *out_count);
    gptps_status         (*item_state)(gptps *e, gptps_handle h, gptps_item_phase *out_phase,
                                       gptps_wait_reason *out_reason);
    /* --- ABI 2.12, after them: snooze, external completion and preemption - a body
     * of a plug-in that snoozes or hands its attempt to something asynchronous, and a
     * policy add-on that preempts. Check struct_size first (cancel_ex is the last). */
    gptps_status         (*snooze)(gptps_ctx *ctx, uint64_t ms);
    uint32_t             (*ctx_snoozes)(const gptps_ctx *ctx);
    gptps_status         (*complete_later)(gptps_ctx *ctx, gptps_completion *out_token);
    gptps_status         (*complete)(gptps *e, gptps_completion token, gptps_status status,
                                     const void *result, size_t len);
    gptps_status         (*cancel_ex)(gptps *e, gptps_handle h, unsigned flags);
    /* --- ABI 2.12, after them: gptps_progress, a plug-in body's progress report
     * (GPTPS_EV_PROGRESS). Check struct_size first. */
    gptps_status         (*progress)(gptps_ctx *ctx, uint64_t done, uint64_t total);
    /* --- ABI 2.12, after it: gptps_task_lookup - task_exists and task_flags under one
     * lock. Check struct_size first: it is the last member. */
    gptps_status         (*task_lookup)(gptps *e, const char *task_name, uint64_t *out_flags);

    /* DELIBERATELY ABSENT, so the omissions read as decisions rather than oversights:
     *   open / open_ex / shutdown / step / next_wake_ms - engine LIFECYCLE is the host's. A module
     *     that wants to own an engine is a compiled-in module by definition (it has
     *     to be called into); addons/gptps_pool and addons/gptps_xport are exactly
     *     that, and neither is loadable nor needs to be.
     *   set_allocator / set_log_sink    - process-wide, not per-engine. An add-on
     *     must not repoint the host's heap or its diagnostics underneath it.
     *   load_addon                      - docs/SECURITY.md is explicit that add-on
     *     paths are code. The decision to load code stays with the host; a plugin
     *     that can load plugins is a discovery mechanism nobody audited.
     *   set_event_cb                    - single-slot and the HOST's. Add-ons use
     *     register_observer, which is many-per-engine and already above.
     *   dead_letter_count / drain       - draining is destructive and exactly-once.
     *     Two consumers racing it is silent data loss. Observe
     *     GPTPS_EV_DEAD_LETTERED and keep your own view instead. */
} gptps_api_routines;

typedef struct {
    size_t          struct_size;     /* = sizeof(gptps_addon) */
    uint32_t        magic;           /* == GPTPS_ABI_MAGIC */
    uint32_t        abi_version_major;
    const char     *name;            /* required; reported by gptps_addon_get_info */
    /* What this add-on says it primarily is. ADVISORY: the loader does NOT inspect
     * this field and never will. A useful add-on routinely spans seams (a quota is a
     * resource plus settings; a dashboard is an observer plus settings) and this
     * field is single-valued - so enforcing it would force add-ons to MISDECLARE
     * themselves in order to work. It is also not a security boundary:
     * docs/SECURITY.md is explicit that a loaded add-on is code you already trust.
     * It is reported verbatim by gptps_addon_get_info so an operator can see what
     * each loaded add-on claims to be, which is its whole job and a real one. */
    gptps_seam_kind seam;
    /* Called once after load; register tasks/constraints/etc. via `api`.
     *
     * err_out: OPTIONAL, and OWNERSHIP TRANSFERS. On failure you may set *err_out to
     * a malloc'd NUL-terminated string saying why; the core logs it and frees it.
     * Leave it NULL if you have nothing to add. It is the only way an add-on can
     * explain itself to an operator who did not write it - "needs ABI 2.1 for
     * is_cancelled" beats a bare GPTPS_E_ABI. */
    gptps_status  (*setup)(gptps *e, const gptps_api_routines *api, char **err_out);
    void          (*teardown)(gptps *e);
    /* --- ABI 2.1: appended. Read only when struct_size proves they are present;
     * GPTPS_ADDON_MIN_SIZE stays frozen at the end of `teardown`, so every add-on
     * built against ABI 2.0 still loads here unchanged.
     *
     * BOTH are POINTER-WIDTH deliberately. Every member above is <= a pointer and
     * this struct's alignment IS pointer alignment, so it carries no trailing
     * padding on any supported ABI - meaning an appended POINTER lands exactly at
     * the predecessor's padded sizeof and can never hide inside old padding, which
     * would make a struct_size test give a false positive. That is the same hazard
     * gptps_task_def.flags documents, and the same fix. Never append a uint32_t. */

    /* Optional namespace token: [a-z][a-z0-9_]* , no dots, <= 31 chars. NULL means
     * unnamespaced - the pre-2.1 behaviour, still fully supported.
     *
     * Declaring one buys a GUARANTEE and accepts a RULE:
     *   guarantee - the loader CLAIMS this token. A second add-on declaring the same
     *               one is refused with GPTPS_E_DUP at load, so nothing can shadow
     *               you and an operator gets a diagnosable collision.
     *   rule      - every task name, setting key, per-task setting leaf and resource
     *               name you register during setup() must begin with "<ns>." or the
     *               registration is refused and the reason logged.
     *
     * The enforcement window is setup() ONLY, and is pinned to the calling thread.
     * An add-on that registers something later - from an observer, say - is not
     * policed. This is ATTRIBUTION, not a sandbox: a check the core could not
     * enforce everywhere would be worse than an honest partial one. */
    const char   *ns;

    /* Optional: asked to stop participating, without being unloaded. See
     * gptps_addon_disable. NULL means this add-on cannot be disabled. */
    gptps_status (*disable)(gptps *e);
} gptps_addon;

typedef const gptps_addon *(*gptps_addon_init_fn)(const gptps_api_routines *api);

/* Ergonomic entry-point macro (EXTENSION_INIT-style): keeps the api table
 * stashed so call sites read normally. Use once per add-on translation unit. */
#define GPTPS_ADDON_INIT(name_str, seam_kind, setup_fn, teardown_fn)            \
    GPTPS_ADDON_INIT_NS(name_str, 0, seam_kind, setup_fn, teardown_fn, 0)

/* Full form (ABI 2.1): declares a namespace and a disable hook as well. Prefer this
 * for anything distributed out of tree - the namespace is what stops two unrelated
 * plug-ins colliding on a task name or a settings key. Pass 0 for either to opt out;
 * GPTPS_ADDON_INIT is exactly this with both zeroed. */
#define GPTPS_ADDON_INIT_NS(name_str, ns_str, seam_kind, setup_fn, teardown_fn, disable_fn) \
    static const gptps_api_routines *gptps__api = 0;                            \
    GPTPS_ADDON_EXPORT const gptps_addon *                                      \
    gptps_addon_init(const gptps_api_routines *api) {                           \
        static const gptps_addon a = {                                          \
            sizeof(gptps_addon), GPTPS_ABI_MAGIC, GPTPS_ABI_VERSION_MAJOR,      \
            (name_str), (seam_kind), (setup_fn), (teardown_fn),                 \
            (ns_str), (disable_fn)                                              \
        };                                                                      \
        gptps__api = api;                                                       \
        return &a;                                                              \
    }

/* Introspection: what is loaded, what it claims to be, and whether it is still
 * participating. Same shape as gptps_task_info - struct_size first, index-based,
 * all pointers BORROWED and stable until the next gptps_load_addon. Declared here
 * rather than beside gptps_load_addon because it reports a gptps_seam_kind. */
typedef struct {
    size_t          struct_size;       /* = sizeof(gptps_addon_info) */
    const char     *name;              /* the add-on's self-declared name */
    const char     *ns;                /* namespace token, or NULL if unnamespaced */
    const char     *path;              /* the path it was loaded from */
    gptps_seam_kind seam;              /* ADVISORY - never verified; see gptps_addon.seam */
    uint32_t        abi_version_major; /* what it was built against */
    int             enabled;           /* 0 once gptps_addon_disable has succeeded */
} gptps_addon_info;

/* Number of add-ons loaded into this engine. */
GPTPS_API size_t gptps_addon_count(gptps *e);
/* Snapshot add-on `index` (0-based, newest first). GPTPS_E_NOTFOUND if out of range,
 * GPTPS_E_INVAL if out is NULL or its struct_size is below sizeof(gptps_addon_info). */
GPTPS_API gptps_status gptps_addon_get_info(gptps *e, size_t index, gptps_addon_info *out);

/* ============================================================================
 * CONSTRAINTS & OBSERVERS (extension points; also reachable by add-ons through
 * the api-routines table above)
 * ==========================================================================*/

/* Consulted at admission for every task (in registration order). Keep it fast. */
GPTPS_API gptps_status gptps_register_constraint(gptps *e, gptps_constraint_fn fn, void *user_data);

/* Additional event sink beyond gptps_set_event_cb (many allowed). Register
 * before submitting work. */
GPTPS_API gptps_status gptps_register_observer(gptps *e, gptps_event_cb fn, void *user_data);

/* Remove a constraint / observer previously registered with the same (fn,
 * user_data). Like registration, this is a SETUP-time operation: do not call it
 * while the engine is actively emitting events or admitting work (sinks are
 * iterated lock-free on the hot path) - unregister when quiescent / before
 * submitting. Enables add-on hot-unload. GPTPS_E_NOTFOUND if no match. */
GPTPS_API gptps_status gptps_unregister_constraint(gptps *e, gptps_constraint_fn fn, void *user_data);
GPTPS_API gptps_status gptps_unregister_observer(gptps *e, gptps_event_cb fn, void *user_data);

/* ============================================================================
 * SCHEDULER SEAM (swappable admission ORDER; the mechanism stays in the core)
 *
 * The dispatcher's mechanism is fixed and general: it admits the best-ordered
 * pending item that fits the live budget, skips a too-large item to backfill
 * smaller work behind it (no head-of-line blocking), and reserves for a
 * repeatedly-skipped item so it cannot starve (every item a backfill passes is
 * charged a skip, the highest-ranked one that has used up its skips is reserved
 * for) - unless what it lacks is held by
 * running GPTPS_TASK_SERVICE instances, which do not drain: then it waits for a
 * service to stop, other work goes on, and a WARN says so once per task type
 * (reserving would stop all admission for as long as the services live). What
 * "best-ordered" MEANS is
 * the one policy knob - by default it is scheduling PRIORITY (higher first, ties
 * FIFO). Install a scheduler to replace that ordering key with your own discipline
 * (deadline-first, per-tenant fair-share, cost-aware, aging, ...) WITHOUT touching
 * the core: return a score for an item; the dispatcher admits the highest score
 * that fits, keeping all of the skip-to-fit / budget / starvation machinery.
 *
 * The hook returns an int64 score; the dispatcher admits the HIGHEST-scoring
 * pending item that fits the live budget (ties resolve FIFO: whichever entered
 * the queue first). It runs on the dispatcher thread UNDER the engine lock on the
 * hot path, so it MUST be fast / non-blocking and MUST NOT call back into this
 * engine. `gptps_sched_input` and `gptps_sched_fn` are declared up in the
 * host-table ABI section (so add-ons can install a scheduler through the routines
 * table); check in->struct_size before reading fields appended in a later minor.
 *
 * NOTE: a score should be a reasonably STABLE ordering key for a given item across
 * passes. The starvation guard charges "skips" to the items a backfill passes in the
 * current order, so a scheduler that returns wildly fluctuating scores for the same
 * item can spread those skips across different items and weaken the per-item
 * anti-starvation bound. Age-based aging is fine (it is monotonic); prefer a key
 * that only moves an item UP over time (e.g. -deadline, or priority + age).
 * ==========================================================================*/

/* Install (or, with fn == NULL, reset to the built-in priority ordering) the
 * scheduler. One per engine; a later call replaces the previous. A SETUP-time call
 * like the other seams - set it before submitting work / while quiescent.
 *
 * Equivalent to gptps_set_scheduler_ex(e, fn, ud, "host", GPTPS_SCHED_REPLACE):
 * unchanged behaviour, for a host that knows it is the only one installing. */
GPTPS_API gptps_status gptps_set_scheduler(gptps *e, gptps_sched_fn fn, void *user_data);

/* Take the seam regardless of who holds it (the pre-2.1 behaviour). */
#define GPTPS_SCHED_REPLACE 0x1u
/* ABI 2.6: the hook's score for an item never changes while the item waits - it
 * depends only on the item (its priority, due time, enqueue time, payload ...), not on
 * the time of the pass or on other items. The engine then asks the hook ONCE per wait:
 * as the item enters the queue (gptps_submit, or a retry / requeue coming back), and
 * once for everything already queued when the hook is installed. Without the flag it
 * rescores and re-sorts every pending item on every admission pass, under the engine
 * lock: O(n log n) per pass, so a backlog drains in O(n^2 log n). Keys like
 * -deadline, or priority * k - enqueue_ms (aging by a fixed rate), are stable; a score
 * that reads the clock is not. With the flag the hook also runs on the SUBMITTING
 * thread, under the engine lock, with the same must-not-block rules. addons/gptps_sched
 * sets it for all three of its orderings. */
#define GPTPS_SCHED_STABLE  0x2u

/* Install the scheduler, declaring an OWNER (ABI 2.1).
 *
 * The seam is SINGLE-SLOT by design, and that is not a limitation to work around:
 * an ordering key is a TOTAL ORDER, and a total order has one definition. Two
 * independent scorers cannot be composed - gptps_sched_fn returns an int64 on no
 * defined scale, so summing or chaining two of them produces an ordering neither
 * author intended, silently. It would also weaken the starvation guard, which needs
 * a stable top-of-order (see the NOTE above), and it would multiply an O(n)
 * under-the-lock cost by the number of installed scorers.
 *
 * So two definitions is a CONFLICT, and the core reports it rather than picking:
 *   flags == 0                   install only if the seam is FREE. GPTPS_E_BUSY if
 *                                it is owned, and the incumbent is NOT replaced.
 *   flags == GPTPS_SCHED_REPLACE take it regardless.
 * fn == NULL releases the seam back to the built-in priority ordering.
 *
 * `owner` is a borrowed, human-readable id - an add-on should pass its namespace
 * token - reported by gptps_scheduler_owner so an operator can see who holds it.
 *
 * AN ADD-ON MUST pass flags == 0 and fail its setup() on GPTPS_E_BUSY. The loader
 * then unwinds it cleanly and the operator gets a diagnosable "seam already owned"
 * instead of a policy that vanished without a word. Before 2.1 a second installer
 * silently replaced the first and both believed they held it - fine for a single
 * host, wrong for an ecosystem.
 *
 * If you want to INFLUENCE ordering without OWNING it, use the constraint seam:
 * GPTPS_DEFER with retry_after_ms reorders in time, composes by construction, and
 * is many-per-engine. That is the right answer for the second plug-in. */
GPTPS_API gptps_status gptps_set_scheduler_ex(gptps *e, gptps_sched_fn fn, void *user_data,
                                              const char *owner, unsigned flags);

/* Who holds the scheduler seam, or NULL if the built-in priority ordering is in
 * effect. Borrowed; stable until the seam is next installed or released. */
GPTPS_API const char *gptps_scheduler_owner(gptps *e);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GPTPS_H */
