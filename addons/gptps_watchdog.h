/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_watchdog.h - stop a run that has stopped making progress (add-on).
 *
 * A task's timeout (timeout_seconds, GPTPS_SUBMIT_TIMEOUT_MS) bounds how long a run may
 * take. It cannot tell a run that is slow from one that is stuck: set it for the
 * longest honest run and a hung one holds its slot that long; set it shorter and long
 * honest runs fail. A heartbeat can tell them apart. Bodies say they are alive, and a
 * run that has said nothing for its task's STALE INTERVAL is acted on - by default
 * cancelled - while one that keeps beating may run as long as it needs:
 *
 *   gptps_watchdog_config c = { 0 };
 *   c.default_stale_ms = 30000;      any run silent for 30 s
 *   c.period_ms        = 1000;       checked by a thread every second
 *   gptps_watchdog_install(e, &c, &wd);             BEFORE you submit anything
 *   gptps_watchdog_set_task(wd, "import", 120000);  one type gets longer
 *   gptps_watchdog_set_task(wd, "stream", 0);       one is never watched
 *
 *   in a body:  gptps_progress(ctx, rows, total);   a report is a beat
 *               gptps_watchdog_beat(wd, ctx);       so is this
 *
 *   gptps_watchdog_stop(wd);          BEFORE gptps_shutdown (joins the thread)
 *   gptps_shutdown(e);
 *   gptps_watchdog_close(wd);         AFTER it
 *
 * WHAT A BEAT IS
 *   The run's STARTED is its first beat. After that, every GPTPS_EV_PROGRESS of the run
 *   (ABI 2.12 gptps_progress: rate-limited by the engine, so a body may call it from
 *   its inner loop; a call the limit refuses was preceded by one that got through), and
 *   every gptps_watchdog_beat / gptps_watchdog_beat_handle for its handle. A run that
 *   ends (FINISHED, FAILED, SNOOZED) stops being watched; the next run of the same
 *   handle starts afresh. An attempt that pends (gptps_complete_later) stays watched
 *   after its body returns: whatever will complete it can beat with
 *   gptps_watchdog_beat_handle, and if nothing does, the watchdog ends it.
 *
 * WHAT HAPPENS TO A STALE RUN
 *   The action is the config's (GPTPS_WATCHDOG_CANCEL, the default, or
 *   GPTPS_WATCHDOG_REQUEUE), or what the on_stale callback returns for that run:
 *     CANCEL   gptps_cancel: the handle ends with FAILED / GPTPS_E_CANCELLED - one
 *              terminal event, the engine's. A process job (PROGRAM, OOP) is killed;
 *              an in-process body is ASKED to stop and must poll gptps_is_cancelled,
 *              as for any cancel - a body that never polls cannot be stopped in-proc.
 *     REQUEUE  gptps_cancel_ex(GPTPS_CANCEL_REQUEUE): the run is preempted and the same
 *              handle queues again, without spending an attempt (a SNOOZED with
 *              GPTPS_EV_FLAG_PREEMPTED). For work that hung on something transient.
 *     SPARE    nothing now: the run gets another full interval, as if it had beaten.
 *   A run is acted on once: a cancelled body that takes a while to notice is not
 *   cancelled again at every tick.
 *
 * PROCESS JOBS
 *   A GPTPS_EXEC_OOP child or a PROGRAM cannot beat - gptps_progress refuses there, and
 *   a beat the child makes lands in its own copy of this object. For them the stale
 *   interval is a bound on the run since it STARTED, unless the parent beats for them
 *   (beat_handle). Give such types no interval (0) or one meant as that bound.
 *
 * TICKS
 *   With period_ms > 0 a thread of the add-on ticks that often (and sooner when a run
 *   is due sooner). With 0 the host calls gptps_watchdog_tick itself - from its own
 *   loop, or a MANUAL host between gptps_step calls; its out_next_ms says when the next
 *   run could go stale, for a tickless host. A MANUAL engine runs bodies inside
 *   gptps_step on the host's thread, so a tick from that same thread can only meet a
 *   pending attempt or one another thread runs; tick from a second thread to watch
 *   bodies that run inside gptps_step.
 *
 * SETTINGS
 *   Install registers these in the engine's settings registry, so a config file, a
 *   dashboard or gptps_settings_set can change them while the engine runs:
 *     watchdog.default_stale_ms  the config's; 0 = types with no interval of their own are
 *                                not watched
 *     watchdog.action            "cancel" or "requeue"; unused with an on_stale
 *     watchdog.period_ms         the config's, 1 or more; only with the thread
 *   and gptps_watchdog_set_task registers, the first time it names a type,
 *     tasks.<name>.watchdog.stale_ms   that type's interval; 0 = never watched, -1 = as
 *                                watchdog.default_stale_ms (GPTPS_WATCHDOG_INHERIT)
 *   What a change does to a run already under way: an interval applies to runs that
 *   STARTED after it - as gptps_watchdog_set_task's always has - so a run keeps the one it
 *   started with, and one that started unwatched stays so. The action applies to every
 *   run found stale from the next tick on; one acted on already is not acted on again.
 *   A new period ends the thread's sleep, so it holds at once.
 *   Who wins: a config file's value over the one the host passed, when the setting is
 *   registered (at install; at the first set_task of a name); after that the latest
 *   change, a set_task included. A per-task setting goes away with its task type
 *   (gptps_unregister_task); the interval stays, and a later set_task registers the
 *   setting again. With two watchdogs on one engine the first has the settings, per-task
 *   ones too; the second runs on what the host gives it, and a WARN says so.
 *   Not settings: `capacity` sizes tables allocated once, at install; on_stale is code;
 *   and whether there is a thread at all (period_ms 0) is the host's, because a host
 *   without one need not call gptps_watchdog_stop before gptps_shutdown.
 *
 * BOUNDED
 *   At most `capacity` runs are watched at once, all allocated at install. A run that
 *   starts when that many are watched is not watched, and is counted in
 *   gptps_watchdog_stats.unwatched - size capacity for your slots plus pending
 *   attempts. Each set_task name takes one entry in a table that grows with the
 *   number of distinct names given (host-chosen, not per item).
 *
 * COSTS
 *   Every event and beat O(1) expected (an open-addressed index by handle; a STARTED
 *   also looks its type's interval up by name, O(name length)). A tick is O(runs
 *   watched) - bounded by slots plus pending attempts, not by the queue - plus one
 *   engine call per run it acts on.
 *
 * THREADS
 *   Every call is safe from any thread, including a body or an event callback, except:
 *   on_stale must not call gptps_watchdog_tick or _stop (it runs inside a tick), and
 *   tick must not be called from inside an on_stale. The engine is called with the
 *   watchdog's locks released where a cancel can call back into it.
 *
 * Portable: public C99 API, addon_compat.h's mutex and condvar, and a thread
 * (pthreads, or the Win32 API). No core change.
 */
#ifndef GPTPS_WATCHDOG_H
#define GPTPS_WATCHDOG_H

#include "gptps.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gptps_watchdog gptps_watchdog;

typedef enum {
    GPTPS_WATCHDOG_CANCEL  = 0,  /* gptps_cancel the handle */
    GPTPS_WATCHDOG_REQUEUE = 1,  /* gptps_cancel_ex(GPTPS_CANCEL_REQUEUE): run it again */
    GPTPS_WATCHDOG_SPARE   = 2   /* leave it: another full interval from now */
} gptps_watchdog_action;

/* Called once per stale run, on the ticking thread, with no watchdog lock held - it
 * may call the engine (gptps_item_state, gptps_log, ...). idle_ms is how long the run
 * has been silent. Must not call gptps_watchdog_tick or gptps_watchdog_stop. */
typedef gptps_watchdog_action (*gptps_watchdog_stale_fn)(gptps_handle h, const char *task,
                                                         uint64_t tag, uint64_t idle_ms,
                                                         void *user_data);

typedef struct {
    uint32_t                default_stale_ms; /* a type with no set_task gets this;
                                               * 0 = such types are not watched */
    uint32_t                period_ms;        /* > 0: a thread ticks this often;
                                               * 0: no thread, call gptps_watchdog_tick */
    size_t                  capacity;         /* runs watched at once; 0 = 1024 */
    gptps_watchdog_action   action;           /* used when on_stale is NULL */
    gptps_watchdog_stale_fn on_stale;         /* optional: choose per run */
    void                   *user_data;        /* for on_stale */
} gptps_watchdog_config;

/* set_task's value that drops a type's own interval: it gets default_stale_ms again. */
#define GPTPS_WATCHDOG_INHERIT 0xFFFFFFFFu

typedef struct {
    size_t   watched;       /* runs watched now */
    uint64_t cancelled;     /* runs acted on with CANCEL that the engine accepted */
    uint64_t requeued;      /* ... with REQUEUE */
    uint64_t spared;        /* stale runs the callback spared */
    uint64_t unwatched;     /* runs not watched because capacity was full */
} gptps_watchdog_stats;

/* Install on an engine: registers one observer and, with period_ms > 0, starts the
 * ticking thread. cfg NULL = all defaults (nothing is watched until set_task names a
 * type). Call BEFORE submitting work. GPTPS_E_INVAL for a bad argument (an action
 * outside the enum), GPTPS_E_NOMEM (also when the thread could not be started), or
 * what gptps_register_observer returned. Registers the settings (SETTINGS). */
gptps_status gptps_watchdog_install(gptps *e, const gptps_watchdog_config *cfg,
                                    gptps_watchdog **out);

/* A task type's stale interval in ms: 0 = never watch it, GPTPS_WATCHDOG_INHERIT = use
 * default_stale_ms. Applies to runs that start afterwards; the name need not be
 * registered yet. Registers the type's setting the first time (SETTINGS), so do not call
 * it after gptps_shutdown, nor from a hook that runs under the engine lock (gptps.h,
 * THREADING). If registering fails - it does in a setting's write accessor, when the
 * type has no setting yet - the interval holds all the same and a WARN says so.
 * GPTPS_E_INVAL for a NULL / empty / over-long name, GPTPS_E_NOMEM. */
gptps_status gptps_watchdog_set_task(gptps_watchdog *wd, const char *task_name, uint32_t stale_ms);

/* A beat for the run ctx belongs to (gptps_ctx_handle), or for handle h's current run.
 * GPTPS_E_NOTFOUND if that run is not watched (its type has no interval, it ended, or
 * capacity was full when it started); GPTPS_E_INVAL for NULL. */
gptps_status gptps_watchdog_beat(gptps_watchdog *wd, const gptps_ctx *ctx);
gptps_status gptps_watchdog_beat_handle(gptps_watchdog *wd, gptps_handle h);

/* Act on every watched run silent for its interval or longer. *out_acted (may be NULL)
 * gets how many were cancelled or requeued; *out_next_ms (may be NULL) how many ms
 * until the next watched run could go stale - 0 if one already may, UINT64_MAX if
 * none is watched. Concurrent ticks are serialised. */
gptps_status gptps_watchdog_tick(gptps_watchdog *wd, size_t *out_acted, uint64_t *out_next_ms);

/* Counts so far. */
gptps_status gptps_watchdog_stats_get(gptps_watchdog *wd, gptps_watchdog_stats *out);

/* Stop and join the ticking thread, if there is one; idempotent. Call BEFORE
 * gptps_shutdown when period_ms > 0: the thread calls the engine, and gptps_shutdown
 * frees it. Ticks by the host still work afterwards. */
void gptps_watchdog_stop(gptps_watchdog *wd);

/* Free (stops the thread first if it still runs). Call AFTER gptps_shutdown, like the
 * other observer add-ons: the observer registration goes with the engine. */
void gptps_watchdog_close(gptps_watchdog *wd);

#ifdef __cplusplus
}
#endif

#endif /* GPTPS_WATCHDOG_H */
