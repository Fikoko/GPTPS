/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_timer.h - recurring work: interval and cron schedules (add-on).
 *
 * A schedule submits one named task, with a payload of its own, at a series of
 * RELEASE times. Two kinds:
 *
 *   interval   release k is t0 + k*P on the engine's monotonic clock (gptps_now_ms),
 *              where t0 = the add time + first_in_ms. Each release is computed from
 *              t0, never from the previous run's end, so the series does not drift:
 *              however long a body runs or how late a tick comes, release 1000 is
 *              still t0 + 1000*P.
 *   cron       a 5-field cron spec on the WALL clock (UTC, or UTC plus a fixed offset
 *              in minutes): the subset is described at gptps_timer_add_cron.
 *
 *   tm = gptps_timer_create(e, NULL);              (before submitting anything)
 *   job.task_name = "report"; job.payload = "daily"; job.len = 5;
 *   gptps_timer_add_cron(tm, &job, "30 2 * * *", 0, &id);   (02:30 UTC daily)
 *   gptps_timer_add_interval(tm, &job2, 60000, 0, &id2);    (every minute, from now)
 *   gptps_timer_start(tm);                         (THREADED: one timer thread)
 *   ...
 *   gptps_timer_stop(tm, 0);                       (BEFORE gptps_shutdown)
 *   gptps_shutdown(e);
 *   gptps_timer_close(tm);                         (AFTER gptps_shutdown)
 *
 * HOW AN OCCURRENCE IS SUBMITTED: AHEAD, WITH A START TIME
 *   The timer does not sleep until a release and submit then. It submits each
 *   occurrence up to `lead_ms` (default 1000) before its release, with
 *   GPTPS_SUBMIT_NOT_BEFORE set to the time left, so the occurrence waits in the
 *   engine's delayed queue - holding no slot or budget - and the engine's own
 *   dispatcher admits it at the release. The engine reads its clock after the timer
 *   does, so an occurrence starts no EARLIER than its release; how much later depends
 *   on the engine being free, as for any work. The occurrence is visible from the
 *   moment it is submitted (gptps_item_state: DELAYED, NOT_BEFORE) and cancellable.
 *   At most ONE occurrence of a schedule is ever waiting for its release: the next is
 *   not submitted until that one's release has passed.
 *
 *   Every occurrence carries GPTPS_SUBMIT_TAG = (schedule id << 32) | occurrence
 *   number, so a body (gptps_ctx_tag) or an observer (gptps_event.tag) can tell which
 *   schedule and which occurrence it is: GPTPS_TIMER_TAG_ID / GPTPS_TIMER_TAG_SEQ.
 *   The timer finds its own items by that tag, in O(1), with no table per item.
 *
 * MISFIRES: NO CATCH-UP STORM
 *   A release is MISSED when the timer did not get to it in time: the host did not
 *   tick (MANUAL), the machine was suspended, the timer thread was starved. When the
 *   timer next runs, every release that is already past is handled at once - never
 *   one submit per missed release:
 *     GPTPS_TIMER_MISFIRE_COALESCE (default)  submit ONE occurrence now for all of
 *                     them, and count the rest as missed;
 *     GPTPS_TIMER_MISFIRE_SKIP     submit none, unless the latest missed release is
 *                     within misfire_grace_ms, and count them all as missed.
 *   Then the schedule continues at its next FUTURE release on the same grid
 *   (interval: computed in O(1) from t0; cron: the next match after now). A release
 *   that is late by no more than misfire_grace_ms (default 1000) is not a misfire: it
 *   is simply submitted, to start at once.
 *
 * OVERLAP: WHAT HAPPENS WHEN THE PREVIOUS OCCURRENCE IS STILL RUNNING
 *   An occurrence is OUTSTANDING from its submit until its terminal event (FINISHED,
 *   DROPPED, DEAD_LETTERED, or FAILED with GPTPS_E_CANCELLED) - which the timer
 *   learns from an observer it registers. A snooze (GPTPS_EV_SNOOZED) does not end it,
 *   and neither does a FAILED attempt that will be retried.
 *     GPTPS_TIMER_OVERLAP_ALLOW (default)  submit regardless; occurrences may run
 *                     side by side, as many as the engine admits;
 *     GPTPS_TIMER_OVERLAP_SKIP      a release reached while the previous occurrence
 *                     is outstanding is skipped (counted in skipped_overlap);
 *     GPTPS_TIMER_OVERLAP_QUEUE_ONE  the first such release is held and submitted the
 *                     moment the previous occurrence ends (late, to start at once);
 *                     any further release while one is held is skipped - so at most
 *                     one run is owed, however long the previous one takes.
 *   With SKIP and QUEUE_ONE nothing is submitted ahead while the previous occurrence
 *   is outstanding: the decision is taken at the release itself, or earlier if the
 *   previous one ends first. A GPTPS_ON_FAILURE_REQUEUE type never ends while it
 *   keeps failing, so under SKIP its schedule skips until it does.
 *
 * WHO DRIVES IT
 *   THREADED   gptps_timer_start runs ONE timer thread, which sleeps until the next
 *              decision (at most GPTPS_TIMER_MAX_SLEEP_MS, so a wall-clock step is
 *              noticed within it) and is woken early by add, remove and the observer.
 *   MANUAL     no thread: the host calls gptps_timer_tick before gptps_step. It
 *              returns how many ms until the timer next has something to do, which a
 *              tickless loop combines with gptps_next_wake_ms:
 *                for (;;) { gptps_timer_tick(tm, &t); gptps_step(e, NULL);
 *                           gptps_timer_next_ms(tm, &t); gptps_next_wake_ms(e, &w);
 *                           sleep min(t, w); }
 *              (gptps_timer_next_ms after the step, because the step's terminal events
 *              can make a held QUEUE_ONE occurrence due at once.)
 *   Either works with either engine mode: the timer only submits and cancels.
 *
 * COST AND MEMORY: BOUNDED
 *   Every schedule lives in a fixed table of max_schedules slots and every payload is
 *   at most max_payload bytes, both set at create, so the timer's memory is fixed
 *   there and nothing is allocated per occurrence. Schedules are kept in a binary
 *   heap by their next decision time: a tick costs O(1) when nothing is due and
 *   O(k log S) for k due schedules out of S, add and remove are O(log S), and the
 *   observer is O(1) per event (O(log S) when it frees a SKIP / QUEUE_ONE schedule).
 *   Cron's next match is found by skipping whole months and days with bit masks:
 *   bounded, never a minute-by-minute scan. A cron spec is at most
 *   GPTPS_TIMER_CRON_MAX bytes and is parsed in one pass; anything outside the subset
 *   is GPTPS_E_INVAL, never a crash (tests/fuzz has a harness).
 *
 * SETTINGS
 *   Create registers two settings, so a config file, a dashboard or gptps_settings_set
 *   can change them while the engine runs:
 *     timer.lead_ms           the config's lead_ms; 0 = at the release itself
 *     timer.misfire_grace_ms  the grace of every schedule whose job left its
 *                             misfire_grace_ms at 0 (default 1000); 0 = none. A schedule
 *                             with a grace of its own, GPTPS_TIMER_ZERO included, keeps it.
 *   (0 is plain zero here; it stands for the default only in the structs.) A new lead
 *   holds from the next decision: a longer one can submit an occurrence at once, a
 *   shorter one leaves it to later, and an occurrence already submitted ahead keeps its
 *   start. Release times never move. A new grace is what the next late release is measured
 *   by. The change costs O(S). A config file's value wins over the config's as the
 *   settings are registered; after that the latest change does. With two timers on one
 *   engine the first has the settings; the second runs on its config, and a WARN says so.
 *   Not settings: max_schedules and max_payload bound what the host itself adds, and size
 *   tables allocated once; the clocks are code. Nor is anything per schedule: a schedule
 *   has an id, not a name - one task type may have many - so there is no key an
 *   operator's file could name it by, and what it runs and when is the host's code.
 *
 * LOCKING
 *   The timer's lock is a leaf: it is never held across a call into the engine, so
 *   add, remove, get_info and next_ms may be called from any thread, including event
 *   callbacks and task bodies, and never wait for a tick. Only gptps_timer_stop and
 *   gptps_timer_close wait (they join the thread): those belong to the host's own
 *   thread. The clock callbacks run under the lock - and, from a settings change,
 *   under the engine's settings lock too; they must call neither the timer nor the
 *   settings API.
 *
 * Portable: public C99 API plus addon_compat.h's mutex/condvar and a thread. No core
 * change.
 */
#ifndef GPTPS_TIMER_H
#define GPTPS_TIMER_H

#include "gptps.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gptps_timer gptps_timer;

/* A schedule's id: nonzero, unique among live schedules, and reused only after many
 * add/remove cycles of the same slot (a 16-bit generation). */
typedef uint32_t gptps_timer_id;

/* The schedule and occurrence an occurrence's tag (gptps_ctx_tag, gptps_event.tag)
 * names. The occurrence number counts submits of that schedule from 1 and wraps. */
#define GPTPS_TIMER_TAG_ID(tag)  ((gptps_timer_id)((uint64_t)(tag) >> 32))
#define GPTPS_TIMER_TAG_SEQ(tag) ((uint32_t)((uint64_t)(tag) & 0xFFFFFFFFu))

/* "Zero, not the default": for lead_ms and misfire_grace_ms, whose 0 means default. */
#define GPTPS_TIMER_ZERO UINT64_MAX

/* The longest a cron spec may be, in bytes, not counting the NUL. */
#define GPTPS_TIMER_CRON_MAX 255

/* The longest the timer thread sleeps without looking at the clocks again. */
#ifndef GPTPS_TIMER_MAX_SLEEP_MS
#define GPTPS_TIMER_MAX_SLEEP_MS 1000u
#endif

typedef enum {
    GPTPS_TIMER_OVERLAP_ALLOW     = 0,
    GPTPS_TIMER_OVERLAP_SKIP      = 1,
    GPTPS_TIMER_OVERLAP_QUEUE_ONE = 2
} gptps_timer_overlap;

typedef enum {
    GPTPS_TIMER_MISFIRE_COALESCE = 0,
    GPTPS_TIMER_MISFIRE_SKIP     = 1
} gptps_timer_misfire;

typedef struct {
    size_t   struct_size;      /* = sizeof(gptps_timer_config) */
    size_t   max_schedules;    /* 0 = 64; at most 65535 */
    size_t   max_payload;      /* largest payload a schedule may carry; 0 = 4096 */
    /* How long before its release an occurrence is submitted (with a NOT_BEFORE start).
     * 0 = 1000; GPTPS_TIMER_ZERO = at the release itself. A larger lead lets the
     * engine, not the timer thread, hit the release, and tolerates a late tick. */
    uint64_t lead_ms;
    /* Clocks, for tests and simulations; NULL = the real ones. mono_ms must be the
     * engine's clock (gptps_now_ms) in production: a start time is handed to the engine
     * as "ms from now", so a different clock shifts every release by the difference.
     * wall_ms is ms since 1970-01-01 UTC. Called with the timer's lock held. */
    uint64_t (*mono_ms)(void *user);
    int64_t  (*wall_ms)(void *user);
    void     *clock_user;
} gptps_timer_config;

/* What a schedule submits, and how. Copied at add: nothing here need outlive the call. */
typedef struct {
    size_t               struct_size;  /* = sizeof(gptps_timer_job) */
    const char          *task_name;    /* a registered task type (checked at each submit) */
    const void          *payload;      /* copied; at most max_payload bytes */
    size_t               len;
    /* Optional per-occurrence options (priority, policy, timeout, deadline), copied.
     * The timer owns the start time and the tag: GPTPS_SUBMIT_NOT_BEFORE and
     * GPTPS_SUBMIT_TAG here are ignored. A GPTPS_SUBMIT_DEADLINE's deadline_in_ms is
     * counted from the occurrence's RELEASE, not from its early submit. */
    const gptps_submit_options *opts;
    gptps_timer_overlap  overlap;
    gptps_timer_misfire  misfire;
    uint64_t             misfire_grace_ms;  /* 0 = the timer.misfire_grace_ms setting, 1000
                                             * unless changed; GPTPS_TIMER_ZERO = none */
} gptps_timer_job;

/* Create a timer on an engine and register its observer: create it before submitting
 * work. config may be NULL for the defaults. NULL on bad arguments or out of memory.
 * Registers the settings (SETTINGS). */
gptps_timer *gptps_timer_create(gptps *e, const gptps_timer_config *config);

/* Add an interval schedule: releases at add-time + first_in_ms + k*period_ms
 * (k = 0, 1, ...). first_in_ms 0 = the first release is now. period_ms is 1 ms to
 * 2^53 ms; first_in_ms at most 2^53 ms.
 * GPTPS_OK and *out_id; GPTPS_E_INVAL for bad arguments (an empty or over-long task
 * name, a payload over max_payload, a period out of range, an unknown policy);
 * GPTPS_E_FULL when max_schedules are live; GPTPS_E_NOMEM; GPTPS_E_SHUTDOWN after
 * gptps_timer_stop. The task name is not checked here: a schedule may be added before
 * its type is registered, and an occurrence whose type is missing counts as a submit
 * error. */
gptps_status gptps_timer_add_interval(gptps_timer *tm, const gptps_timer_job *job,
                                      uint64_t period_ms, uint64_t first_in_ms,
                                      gptps_timer_id *out_id);

/* Add a cron schedule. The spec is 5 fields separated by blanks:
 *
 *     minute (0-59)  hour (0-23)  day-of-month (1-31)  month (1-12)  day-of-week (0-7)
 *
 * Each field is a comma-separated list of: `*`; a number N; a range A-B; and either
 * of those, or `*`, followed by /S (every S-th value of it; A/S means A to the end).
 * Months may be JAN..DEC and days SUN..SAT, in any case; day-of-week 0 and 7 are both
 * Sunday. As in Vixie cron, when BOTH day-of-month and day-of-week are restricted
 * (neither field starts with `*`) a day matches if EITHER does. Also accepted, alone:
 * @yearly (= @annually), @monthly, @weekly, @daily (= @midnight), @hourly.
 * Not supported, so GPTPS_E_INVAL: seconds or year fields, `?`, L, W, #, ranges that
 * wrap (FRI-MON), and a spec no date can ever match (`0 0 30 2 *`).
 *
 * The times are wall-clock UTC plus utc_offset_min (-1440..1440): a fixed offset. Local
 * time with daylight saving is deliberately not offered: it makes some local times
 * happen twice and others never, which needs a time-zone database and a policy for
 * each - a host that wants it adds one schedule per offset period, or converts.
 * Wall-clock steps are followed: each release is mapped onto the monotonic clock when
 * it is next looked at, and the timer re-maps every cron schedule when the wall clock
 * has moved against the monotonic one by more than a second, in one step or in several.
 *   Set forward  the releases passed over are late ones: see MISFIRES above.
 *   Set back     the next release is again the first match after the wall clock, so a
 *                schedule goes on at once however far the clock went back. Releases
 *                that have run and now lie ahead again are repeated, unless the clock
 *                is behind the latest of them by no more than the schedule's own period
 *                (the gap to the match after it) and no more than 3 hours: then that
 *                one and those before it are not. (For one submitted ahead, how far the
 *                clock is behind its submit is what counts.) So a job of 02:30 daily
 *                that has run does not run again when the clock goes from 02:45 to
 *                02:15, but does when it goes back 5 hours; one of every minute, set
 *                back an hour, goes on every minute. An occurrence already submitted
 *                keeps its start.
 * The timer sees a step when it next looks at the clocks: the timer thread does within
 * GPTPS_TIMER_MAX_SLEEP_MS, a MANUAL host when it calls gptps_timer_tick or
 * gptps_timer_next_ms - one with cron schedules should look that often too, not sleep a
 * long next_ms whole: a release between a step back and a later look than that is lost.
 * Returns as gptps_timer_add_interval, with GPTPS_E_INVAL for a spec outside the
 * subset or longer than GPTPS_TIMER_CRON_MAX. */
gptps_status gptps_timer_add_cron(gptps_timer *tm, const gptps_timer_job *job,
                                  const char *spec, int utc_offset_min,
                                  gptps_timer_id *out_id);

/* Remove a schedule: no further occurrence of it is submitted, and the one waiting for
 * its release, if any (gptps_item_state DELAYED), is cancelled - which, as any
 * gptps_cancel, emits its FAILED / GPTPS_E_CANCELLED. Occurrences already released
 * run on. If a tick is submitting an occurrence of it at this moment, that tick
 * cancels the occurrence itself right after its submit returns, so this never waits.
 * GPTPS_OK; GPTPS_E_NOTFOUND for an id that is not live; GPTPS_E_INVAL. */
gptps_status gptps_timer_remove(gptps_timer *tm, gptps_timer_id id);

/* MANUAL driving: submit every occurrence that is due (or within lead_ms of its
 * release), then report in *out_next_ms (may be NULL) how many ms until the timer has
 * something to do again - 0 for now, GPTPS_WAKE_NONE for nothing scheduled.
 * GPTPS_OK; GPTPS_E_BUSY while the timer thread runs (it drives the timer then) or
 * another tick is in progress; GPTPS_E_SHUTDOWN after gptps_timer_stop. */
gptps_status gptps_timer_tick(gptps_timer *tm, uint64_t *out_next_ms);

/* The same "ms until the timer has something to do" without doing it. Cheap: O(1)
 * unless a wall-clock step forces a re-map. GPTPS_OK or GPTPS_E_INVAL. */
gptps_status gptps_timer_next_ms(gptps_timer *tm, uint64_t *out_next_ms);

/* THREADED driving: start the timer thread. GPTPS_OK; GPTPS_E_BUSY if it runs already;
 * GPTPS_E_SHUTDOWN after gptps_timer_stop; GPTPS_E_NOMEM if no thread could start. */
gptps_status gptps_timer_start(gptps_timer *tm);

/* Stop for good: join the timer thread (if started), refuse further ticks and adds,
 * and with GPTPS_TIMER_STOP_CANCEL cancel every occurrence still waiting for its
 * release. Call it BEFORE gptps_shutdown: the timer must not submit to an engine
 * that is going away. Without the flag, occurrences already submitted stay the
 * engine's and end with the engine's shutdown like any queued work. Idempotent.
 * It joins the timer thread, so call it from the host's own thread: not from an event
 * callback, an observer or a task body (any of which may be running on the timer
 * thread's submit, which would then wait for itself), nor from the clock callbacks. */
#define GPTPS_TIMER_STOP_CANCEL 0x1u
gptps_status gptps_timer_stop(gptps_timer *tm, unsigned flags);

/* Free. Call AFTER gptps_shutdown (as the other observer add-ons): the observer
 * registration goes with the engine, and until then the engine may still call it with
 * the timer's own items' events - so a timer is not freed under a running engine. To
 * be done with a timer early, gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL) it (it then
 * submits nothing and costs one O(1) check per terminal event) and close it after the
 * shutdown. Stops the thread first if the host has not. NULL is a no-op. */
void gptps_timer_close(gptps_timer *tm);

typedef struct {
    size_t       struct_size;      /* = sizeof(gptps_timer_info) */
    int          is_cron;
    /* the next release: on the monotonic clock (the timer's mono_ms), and for cron
     * also on the wall clock (ms since 1970 UTC; 0 for an interval) */
    uint64_t     next_mono_ms;
    int64_t      next_wall_ms;
    uint64_t     fired;            /* occurrences submitted successfully */
    uint64_t     missed;           /* releases not run because of a misfire */
    uint64_t     misfires;         /* misfire episodes (one late tick = one episode) */
    uint64_t     skipped_overlap;  /* releases skipped because of the overlap policy */
    uint64_t     submit_errors;    /* submits the engine refused (each such release is lost) */
    gptps_status last_status;      /* the last submit's status */
    gptps_handle last_handle;      /* the last occurrence submitted (0 = none yet) */
    int          outstanding;      /* the last occurrence has not reached its terminal event */
    int          held;             /* QUEUE_ONE: a release is held for when it ends */
} gptps_timer_info;

/* Snapshot one schedule. GPTPS_OK; GPTPS_E_NOTFOUND; GPTPS_E_INVAL (NULL, or
 * out->struct_size below sizeof(gptps_timer_info)). */
gptps_status gptps_timer_get_info(gptps_timer *tm, gptps_timer_id id, gptps_timer_info *out);

/* Pure cron arithmetic, no timer needed: the first time strictly after `after_ms`
 * (wall ms since 1970 UTC) that `spec` matches, at utc_offset_min. GPTPS_OK and
 * *out_ms; GPTPS_E_INVAL for a bad spec or offset, or |after_ms| over 2^53. Also the
 * way to validate a spec. */
gptps_status gptps_timer_cron_next(const char *spec, int utc_offset_min,
                                   int64_t after_ms, int64_t *out_ms);

#ifdef __cplusplus
}
#endif

#endif /* GPTPS_TIMER_H */
