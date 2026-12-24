/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_watchdog.c - addons/gptps_watchdog: stop runs that stopped beating.
 *
 *   1) MANUAL, ticked by the host, on a pending attempt (deterministic: nothing runs
 *      between ticks): beats keep it alive past its interval; silence past it gets it
 *      cancelled - one FAILED / GPTPS_E_CANCELLED, once, and the stale token is dead.
 *      next_ms counts down to the interval; nothing watched is UINT64_MAX.
 *   2) a type with no interval is not watched (beat: GPTPS_E_NOTFOUND).
 *   3) on_stale: SPARE gives another interval, REQUEUE preempts - the same handle runs
 *      again and FINISHES, no attempt spent.
 *   4) capacity: a run past it is counted unwatched, never refused.
 *   5) THREADED with the add-on's thread: a body that beats (gptps_progress, then
 *      gptps_watchdog_beat) for longer than its interval finishes; one that goes
 *      silent is cancelled no sooner than its interval after its last beat; a type
 *      with interval 0 may be silent as long as it likes.
 *   6) the wall clock set back an hour (POSIX): the thread still cancels a silent run,
 *      since its timed wait is not on that clock.
 *   7) the settings: listed, checked, read back; an interval holds for runs that start
 *      after it was set and not for the ones under way, the action for the next run
 *      found stale, the period at once; a config file wins over the host's config and its
 *      first set_task, and a later set_task over the file; saved and opened again; two
 *      watchdogs on one engine; set by one thread while others run and beat.
 *
 * The intervals are long next to the gaps between beats (and, in 1 and 3, next to the
 * time between a beat and the tick that reads it): a run's thread can be stopped by
 * the OS for tens of ms on a loaded runner, and a watchdog is right to cancel a run
 * whose beats stall past its interval - so a short margin fails the test, not the
 * add-on.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps_watchdog.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

/* The clock an add-on's timed wait builds its deadline from, with the wall clock reading
 * g_ahead_s ahead: what a deadline made just before the clock was set back that far is
 * to the condvar. The add-on's source is compiled in, so its wait reads this one. */
#if !defined(_WIN32)
#  include <pthread.h>
static int g_ahead_s;
static int stepped_clock_gettime(clockid_t clk, struct timespec *ts)
{
    int rc = clock_gettime(clk, ts);
    if (rc == 0 && clk == CLOCK_REALTIME) ts->tv_sec += __atomic_load_n(&g_ahead_s, __ATOMIC_SEQ_CST);
    return rc;
}
#  define clock_gettime stepped_clock_gettime
#  include "../addons/gptps_watchdog.c"
#  undef clock_gettime
#endif

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#include "addon_settings.h"

static void spin_ms(uint64_t ms) { uint64_t t = gptps_now_ms(NULL); while (gptps_now_ms(NULL) - t < ms) { } }

/* --- terminal events per handle ------------------------------------------- */
#define MAXH 16
static gptps_handle g_h[MAXH];
static int          g_end[MAXH];       /* terminal events seen */
static gptps_status g_st[MAXH];
static int          g_preempt[MAXH];   /* SNOOZED with PREEMPTED */
static int          g_nh;

static int slot_of(gptps_handle h)
{
    int i;
    for (i = 0; i < g_nh; ++i) if (g_h[i] == h) return i;
    return -1;
}
static void track(gptps_handle h) { g_h[g_nh] = h; g_end[g_nh] = 0; g_preempt[g_nh] = 0; ++g_nh; }

static void obs(const gptps_event *ev, void *u)
{
    int i = slot_of(ev->handle);
    (void)u;
    if (i < 0) return;
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DEAD_LETTERED || ev->kind == GPTPS_EV_DROPPED
        || (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED)) {
        __atomic_store_n(&g_st[i], ev->status, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&g_end[i], 1, __ATOMIC_SEQ_CST);
    }
    if (ev->kind == GPTPS_EV_SNOOZED && (ev->flags & GPTPS_EV_FLAG_PREEMPTED)) g_preempt[i] += 1;
}

/* --- bodies --------------------------------------------------------------- */
static gptps_completion g_tok[MAXH];
static int g_pend_runs;
static gptps_status pend_body(gptps_ctx *c, void *u)
{
    (void)u;
    /* the second run of a requeued handle just finishes */
    if (g_pend_runs++ > 0 && gptps_ctx_tag(c) == 2) return GPTPS_OK;
    CHECK(gptps_complete_later(c, &g_tok[slot_of(gptps_ctx_handle(c))]) == GPTPS_OK);
    return GPTPS_PENDING;
}
static gptps_status ok_body(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

static gptps_watchdog *g_wd;
static gptps_status steady_body(gptps_ctx *c, void *u)      /* beats for 1000 ms */
{
    uint64_t t0 = gptps_now_ms(c), last = 0;
    (void)u;
    while (gptps_now_ms(c) - t0 < 1000) {
        if (gptps_is_cancelled(c)) return GPTPS_E_CANCELLED;
        if (gptps_now_ms(c) - last >= 20) {
            last = gptps_now_ms(c);
            /* both kinds of beat: the first half by progress, the rest directly */
            if (last - t0 < 500) gptps_progress(c, last - t0, 1000);
            else CHECK(gptps_watchdog_beat(g_wd, c) == GPTPS_OK);
        }
    }
    return GPTPS_OK;
}
/* Plain: written by the body before it returns, read by main only after the run's end
 * event published g_end (an atomic), which orders them. (The atomics the suite maps
 * for MSVC are 32-bit, so a uint64_t cannot go through them.) */
static uint64_t g_hang_last_beat, g_hang_cancel_seen;
static gptps_status hang_body(gptps_ctx *c, void *u)        /* beats 150 ms, then hangs */
{
    uint64_t t0 = gptps_now_ms(c), now;
    (void)u;
    for (;;) {
        now = gptps_now_ms(c);
        if (gptps_is_cancelled(c)) { g_hang_cancel_seen = gptps_now_ms(c); return GPTPS_OK; }
        if (now - t0 < 150 && gptps_progress(c, now - t0, 0) == GPTPS_OK)
            g_hang_last_beat = now;
        if (now - t0 > 10000) return GPTPS_E_TASK;           /* never cancelled: fail */
    }
}
static gptps_status quiet_body(gptps_ctx *c, void *u) { (void)u; spin_ms(600); return gptps_is_cancelled(c) ? GPTPS_E_CANCELLED : GPTPS_OK; }

static void reg(gptps *e, const char *n, gptps_run_fn f)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = n; d.run = f;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.on_failure = GPTPS_ON_FAILURE_DEAD_LETTER;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static gptps *open_engine(gptps_run_mode mode, unsigned conc)
{
    gptps_config cfg; gptps *e = NULL;
    g_nh = 0;                      /* handles start again at 1 in a new engine */
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc; cfg.limits.max_memory_bytes = 1u << 20;
    cfg.mode = mode;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return NULL;
    CHECK(gptps_register_observer(e, obs, NULL) == GPTPS_OK);
    reg(e, "pend", pend_body);
    reg(e, "ok", ok_body);
    return e;
}

static gptps_handle submit_tag(gptps *e, const char *task, uint64_t tag)
{
    gptps_submit_ext x;
    gptps_handle h = 0;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_TAG; x.tag = tag;
    CHECK(gptps_submit_ex(e, task, NULL, 0, &x.base, &h) == GPTPS_OK);
    track(h);
    return h;
}

static int g_calls;
static uint64_t g_cb_tag;
static gptps_watchdog_action spare_then_requeue(gptps_handle h, const char *task, uint64_t tag,
                                                uint64_t idle_ms, void *u)
{
    (void)h; (void)u;
    CHECK(strcmp(task, "pend") == 0 && idle_ms >= 200);
    g_cb_tag = tag;
    return g_calls++ == 0 ? GPTPS_WATCHDOG_SPARE : GPTPS_WATCHDOG_REQUEUE;
}

/* one pending run of `task`; watched or not? */
static int run_is_watched(gptps *e, gptps_watchdog *wd, const char *task, uint64_t tag, gptps_handle *h)
{
    size_t n;
    *h = submit_tag(e, task, tag);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    return gptps_watchdog_beat_handle(wd, *h) == GPTPS_OK;
}

/* A bounded engine takes no definition after its first submit: a set_task then is as good
 * as ever, and says nothing of a setting that is there already. */
static gptps_status t_nothing(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }
static void case_settings_bounded(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_watchdog *wd = NULL;
    gptps_task_def d;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.mode = GPTPS_RUN_MANUAL; cfg.limits.max_concurrent_tasks = 1;
    cfg.limits.max_memory_bytes = 1u << 20; cfg.max_items = 4; cfg.max_payload_bytes = 16;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "x"; d.run = t_nothing;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    CHECK(gptps_watchdog_install(e, NULL, &wd) == GPTPS_OK);
    CHECK(gptps_watchdog_set_task(wd, "x", 100) == GPTPS_OK);
    CHECK(gptps_submit(e, "x", NULL, 0, NULL) == GPTPS_OK);
    gptps_set_log_sink(as_sink, NULL);
    as_warns = 0;
    CHECK(gptps_watchdog_set_task(wd, "x", 200) == GPTPS_OK && as_warns == 0);
    CHECK(as_is(e, "tasks.x.watchdog.stale_ms", "200"));
    CHECK(gptps_watchdog_set_task(wd, "late", 200) == GPTPS_OK && as_warns == 1);   /* this one has none */
    gptps_set_log_sink(NULL, NULL);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_watchdog_close(wd);
}

static void case_settings(void)
{
    static const char PATH[] = "test_watchdog_settings.toml", SAVED[] = "test_watchdog_saved.toml";
    static const char *const MS[] = { "100000", "200000" };
    gptps *e;
    gptps_watchdog *wd, *w2;
    gptps_watchdog_config c;
    gptps_watchdog_stats st;
    gptps_handle h1, h2, h3, h4;
    size_t acted;
    uint64_t t0;
    int i;

    /* --- nothing set: the settings say what the config said, and it behaves the same --- */
    e = open_engine(GPTPS_RUN_MANUAL, 4); if (!e) return;
    gptps_set_log_sink(as_sink, NULL);
    as_warns = 0;
    CHECK(gptps_watchdog_install(e, NULL, &wd) == GPTPS_OK);
    CHECK(as_warns == 0);
    CHECK(as_listed(e, "watchdog.default_stale_ms", GPTPS_SETTING_UINT, "0"));
    CHECK(as_listed(e, "watchdog.action", GPTPS_SETTING_ENUM, "cancel"));
    CHECK(as_absent(e, "watchdog.period_ms"));               /* no thread, so no period */
    CHECK(as_absent(e, "tasks.pend.watchdog.stale_ms"));     /* not until set_task names it */
    CHECK(as_refused(e, "watchdog.default_stale_ms", "-1"));
    CHECK(as_refused(e, "watchdog.default_stale_ms", "4294967296"));
    CHECK(as_refused(e, "watchdog.default_stale_ms", "soon"));
    CHECK(as_refused(e, "watchdog.action", "spare"));        /* on_stale's answer, not an action to set */

    /* --- an interval holds for the runs that start after it --- */
    CHECK(!run_is_watched(e, wd, "pend", 1, &h1));
    CHECK(as_set(e, "watchdog.default_stale_ms", "4294967295"));
    CHECK(as_set(e, "watchdog.default_stale_ms", "200"));
    CHECK(gptps_watchdog_beat_handle(wd, h1) == GPTPS_E_NOTFOUND);   /* under way: stays unwatched */
    CHECK(run_is_watched(e, wd, "pend", 1, &h2));
    CHECK(as_set(e, "watchdog.default_stale_ms", "3600000"));        /* h2 keeps its 200 */
    CHECK(run_is_watched(e, wd, "pend", 1, &h3));
    CHECK(as_set(e, "watchdog.action", "requeue"));                  /* for the next one found stale */
    spin_ms(250);
    g_pend_runs = 0;                                                 /* the requeued h2 pends again */
    CHECK(gptps_watchdog_tick(wd, &acted, NULL) == GPTPS_OK && acted == 1);
    CHECK(g_preempt[slot_of(h2)] == 1 && g_end[slot_of(h2)] == 0);   /* requeued, not cancelled */
    CHECK(g_end[slot_of(h3)] == 0 && g_preempt[slot_of(h3)] == 0);
    CHECK(gptps_watchdog_stats_get(wd, &st) == GPTPS_OK && st.requeued == 1 && st.cancelled == 0);

    /* --- a type of its own: 0 = never, -1 = the default again --- */
    CHECK(gptps_watchdog_set_task(wd, "pend", 150) == GPTPS_OK);
    CHECK(as_listed(e, "tasks.pend.watchdog.stale_ms", GPTPS_SETTING_INT, "150"));
    CHECK(as_refused(e, "tasks.pend.watchdog.stale_ms", "-2"));
    CHECK(as_refused(e, "tasks.pend.watchdog.stale_ms", "4294967295"));
    CHECK(as_set(e, "tasks.pend.watchdog.stale_ms", "4294967294"));
    CHECK(as_set(e, "tasks.pend.watchdog.stale_ms", "0"));
    CHECK(gptps_cancel(e, h2) == GPTPS_OK);
    CHECK(!run_is_watched(e, wd, "pend", 1, &h4));
    CHECK(gptps_cancel(e, h4) == GPTPS_OK);
    CHECK(as_set(e, "tasks.pend.watchdog.stale_ms", "-1"));
    CHECK(run_is_watched(e, wd, "pend", 1, &h4));
    CHECK(gptps_cancel(e, h4) == GPTPS_OK);
    CHECK(gptps_watchdog_set_task(wd, "pend", 7) == GPTPS_OK && as_is(e, "tasks.pend.watchdog.stale_ms", "7"));
    CHECK(gptps_watchdog_set_task(wd, "pend", GPTPS_WATCHDOG_INHERIT) == GPTPS_OK);
    CHECK(as_is(e, "tasks.pend.watchdog.stale_ms", "-1"));
    CHECK(as_warns == 0);

    /* --- the setting goes with its type, and comes back with the next set_task --- */
    CHECK(gptps_watchdog_set_task(wd, "ok", 9) == GPTPS_OK && as_is(e, "tasks.ok.watchdog.stale_ms", "9"));
    CHECK(gptps_unregister_task(e, "ok", GPTPS_REMOVE_CANCEL) == GPTPS_OK);
    CHECK(as_absent(e, "tasks.ok.watchdog.stale_ms"));
    reg(e, "ok", ok_body);
    CHECK(gptps_watchdog_set_task(wd, "ok", 11) == GPTPS_OK && as_is(e, "tasks.ok.watchdog.stale_ms", "11"));

    /* --- a second watchdog on the engine: no settings, its own config, one WARN --- */
    memset(&c, 0, sizeof c);
    c.default_stale_ms = 5000;
    CHECK(gptps_watchdog_install(e, &c, &w2) == GPTPS_OK && as_warns == 1);
    CHECK(strstr(as_last_warn, "watchdog.default_stale_ms") != NULL);
    CHECK(as_is(e, "watchdog.default_stale_ms", "3600000"));         /* the first one's */
    CHECK(gptps_watchdog_set_task(w2, "hang", 5) == GPTPS_OK && as_absent(e, "tasks.hang.watchdog.stale_ms"));
    CHECK(as_set(e, "watchdog.default_stale_ms", "0"));              /* moves the first only */
    CHECK(!run_is_watched(e, wd, "pend", 1, &h4));
    CHECK(gptps_watchdog_beat_handle(w2, h4) == GPTPS_OK);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_watchdog_close(w2);
    gptps_watchdog_close(wd);

    /* --- a config file, read before the add-on is there --- */
    e = as_open(PATH, "[watchdog]\ndefault_stale_ms = 1234\naction = \"requeue\"\nperiod_ms = 50\n"
                      "[tasks.pend.watchdog]\nstale_ms = 0\n", GPTPS_RUN_MANUAL, 4);
    if (!e) return;
    reg(e, "pend", pend_body);
    memset(&c, 0, sizeof c);
    c.default_stale_ms = 1; c.period_ms = 3600000;
    CHECK(gptps_watchdog_install(e, &c, &wd) == GPTPS_OK);
    CHECK(as_is(e, "watchdog.default_stale_ms", "1234"));    /* over the config's 1 */
    CHECK(as_is(e, "watchdog.action", "requeue"));
    CHECK(as_is(e, "watchdog.period_ms", "50"));
    CHECK(gptps_watchdog_set_task(wd, "pend", 77) == GPTPS_OK);
    CHECK(as_is(e, "tasks.pend.watchdog.stale_ms", "0"));    /* over the first set_task */
    CHECK(gptps_config_check(e) == GPTPS_OK && as_warns == 0);
    CHECK(gptps_watchdog_set_task(wd, "pend", 77) == GPTPS_OK);
    CHECK(as_is(e, "tasks.pend.watchdog.stale_ms", "77"));   /* the latest change wins */
    CHECK(as_refused(e, "watchdog.period_ms", "0"));         /* the thread is not the operator's to end */
    /* save, and open again on what was saved */
    CHECK(as_set(e, "watchdog.default_stale_ms", "4321"));
    CHECK(as_set(e, "watchdog.action", "cancel"));
    CHECK(as_set(e, "watchdog.period_ms", "60"));
    CHECK(as_set(e, "tasks.pend.watchdog.stale_ms", "-1"));
    CHECK(gptps_settings_save(e, SAVED) == GPTPS_OK);
    gptps_watchdog_stop(wd);
    CHECK(as_set(e, "watchdog.period_ms", "70"));            /* after stop: kept, and harmless */
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_watchdog_close(wd);
    e = as_open(SAVED, NULL, GPTPS_RUN_MANUAL, 4);
    if (!e) return;
    reg(e, "pend", pend_body);
    CHECK(gptps_watchdog_install(e, &c, &wd) == GPTPS_OK);
    CHECK(gptps_watchdog_set_task(wd, "pend", 77) == GPTPS_OK);
    CHECK(as_is(e, "watchdog.default_stale_ms", "4321") && as_is(e, "watchdog.action", "cancel"));
    CHECK(as_is(e, "watchdog.period_ms", "60") && as_is(e, "tasks.pend.watchdog.stale_ms", "-1"));
    gptps_watchdog_stop(wd);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_watchdog_close(wd);
    remove(PATH); remove(SAVED);

    /* --- the period, live: a thread an hour from its next look is woken by a new one --- */
    e = open_engine(GPTPS_RUN_THREADED, 4); if (!e) return;
    reg(e, "hang", hang_body); reg(e, "steady", steady_body);
    memset(&c, 0, sizeof c);
    c.default_stale_ms = 400; c.period_ms = 3600000;
    CHECK(gptps_watchdog_install(e, &c, &g_wd) == GPTPS_OK);
    wd = g_wd;
    CHECK(as_listed(e, "watchdog.period_ms", GPTPS_SETTING_UINT, "3600000"));
    CHECK(gptps_set_task_dispatch_paused(e, "hang", 1) == GPTPS_OK);
    h1 = submit_tag(e, "hang", 0);
    CHECK(gptps_set_task_dispatch_paused(e, "hang", 0) == GPTPS_OK);
    spin_ms(1000);
    /* Silent, and as a rule nobody has looked. Not checked: a condition wait may return
     * early (hal_sim makes it), and the thread then looks, and rightly acts. */
    CHECK(as_set(e, "watchdog.period_ms", "10"));
    t0 = gptps_now_ms(NULL);
    while (__atomic_load_n(&g_end[slot_of(h1)], __ATOMIC_SEQ_CST) == 0 && gptps_now_ms(NULL) - t0 < 8000) { }
    CHECK(g_end[slot_of(h1)] == 1 && g_st[slot_of(h1)] == GPTPS_E_CANCELLED);
    /* --- set from here while bodies beat, runs start and end, and the thread ticks --- */
    CHECK(as_set(e, "watchdog.default_stale_ms", "100000"));
    CHECK(gptps_set_task_dispatch_paused(e, "steady", 1) == GPTPS_OK);
    h2 = submit_tag(e, "steady", 0);
    h3 = submit_tag(e, "steady", 0);
    CHECK(gptps_set_task_dispatch_paused(e, "steady", 0) == GPTPS_OK);
    for (i = 0; (__atomic_load_n(&g_end[slot_of(h2)], __ATOMIC_SEQ_CST) == 0 ||
                 __atomic_load_n(&g_end[slot_of(h3)], __ATOMIC_SEQ_CST) == 0) && i < 2000000; ++i) {
        gptps_handle h;
        CHECK(as_set(e, "watchdog.default_stale_ms", MS[i & 1]));
        CHECK(as_set(e, "watchdog.action", i & 1 ? "requeue" : "cancel"));
        CHECK(as_set(e, "watchdog.period_ms", i & 1 ? "1" : "2"));
        CHECK(gptps_watchdog_set_task(wd, "steady", 100000u + (unsigned)(i & 1)) == GPTPS_OK);
        CHECK(as_set(e, "tasks.steady.watchdog.stale_ms", MS[i & 1]));
        if (i < 500) CHECK(gptps_submit(e, "ok", NULL, 0, &h) == GPTPS_OK);
    }
    CHECK(g_end[slot_of(h2)] == 1 && g_st[slot_of(h2)] == GPTPS_OK);
    CHECK(g_end[slot_of(h3)] == 1 && g_st[slot_of(h3)] == GPTPS_OK);
    gptps_watchdog_stop(wd);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_watchdog_close(wd);
    gptps_set_log_sink(NULL, NULL);
}

int main(void)
{
    gptps *e;
    gptps_watchdog *wd;
    gptps_watchdog_config c;
    gptps_watchdog_stats st = { 0 };
    gptps_handle h, h2, hq;
    size_t acted, n;
    uint64_t next;
    int i, s;

    /* ===== 1) MANUAL, host ticks, a pending attempt ===== */
    e = open_engine(GPTPS_RUN_MANUAL, 1); if (!e) return 1;
    CHECK(gptps_watchdog_install(e, NULL, &wd) == GPTPS_OK);
    CHECK(gptps_watchdog_tick(wd, &acted, &next) == GPTPS_OK && acted == 0 && next == UINT64_MAX);
    /* 200 ms: each tick below follows a beat at once, but a stall of the test's
     * thread between the two (or between the step and the first tick) longer than the
     * interval would rightly count as silence */
    CHECK(gptps_watchdog_set_task(wd, "pend", 200) == GPTPS_OK);
    h = submit_tag(e, "pend", 1);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);            /* runs, returns PENDING */
    CHECK(gptps_watchdog_stats_get(wd, &st) == GPTPS_OK && st.watched == 1);
    CHECK(gptps_watchdog_tick(wd, &acted, &next) == GPTPS_OK && acted == 0 && next > 0 && next <= 200);
    for (i = 0; i < 4; ++i) {                                  /* 4 x 100 ms > 200, kept alive */
        spin_ms(100);
        CHECK(gptps_watchdog_beat_handle(wd, h) == GPTPS_OK);
        CHECK(gptps_watchdog_tick(wd, &acted, NULL) == GPTPS_OK && acted == 0);
    }
    s = slot_of(h);
    CHECK(g_end[s] == 0);
    spin_ms(250);                                               /* silent past 200 ms */
    CHECK(gptps_watchdog_tick(wd, &acted, &next) == GPTPS_OK && acted == 1);
    CHECK(g_end[s] == 1 && g_st[s] == GPTPS_E_CANCELLED);       /* closed at once, once */
    CHECK(gptps_watchdog_tick(wd, &acted, &next) == GPTPS_OK && acted == 0 && next == UINT64_MAX);
    CHECK(gptps_complete(e, g_tok[s], GPTPS_OK, NULL, 0) == GPTPS_E_NOTFOUND);
    CHECK(gptps_watchdog_stats_get(wd, &st) == GPTPS_OK && st.watched == 0 && st.cancelled == 1);
    CHECK(gptps_watchdog_beat_handle(wd, h) == GPTPS_E_NOTFOUND);

    /* ===== 2) no interval: not watched ===== */
    CHECK(gptps_watchdog_set_task(wd, "pend", 0) == GPTPS_OK);
    h2 = submit_tag(e, "pend", 1);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(gptps_watchdog_beat_handle(wd, h2) == GPTPS_E_NOTFOUND);
    spin_ms(250);
    CHECK(gptps_watchdog_tick(wd, &acted, NULL) == GPTPS_OK && acted == 0);
    CHECK(gptps_complete(e, g_tok[slot_of(h2)], GPTPS_OK, NULL, 0) == GPTPS_OK);
    CHECK(g_end[slot_of(h2)] == 1 && g_st[slot_of(h2)] == GPTPS_OK);
    /* INHERIT: back to the default, which is 0 here - still not watched */
    CHECK(gptps_watchdog_set_task(wd, "pend", GPTPS_WATCHDOG_INHERIT) == GPTPS_OK);
    CHECK(gptps_watchdog_set_task(wd, "", 5) == GPTPS_E_INVAL);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_watchdog_close(wd);

    /* ===== 3) on_stale: SPARE, then REQUEUE ===== */
    e = open_engine(GPTPS_RUN_MANUAL, 1); if (!e) return 1;
    memset(&c, 0, sizeof c);
    c.default_stale_ms = 200;
    c.on_stale = spare_then_requeue;
    CHECK(gptps_watchdog_install(e, &c, &wd) == GPTPS_OK);
    CHECK(gptps_watchdog_set_task(wd, "ok", 0) == GPTPS_OK);
    g_pend_runs = 0;
    hq = submit_tag(e, "pend", 2);
    s = slot_of(hq);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    spin_ms(250);
    CHECK(gptps_watchdog_tick(wd, &acted, &next) == GPTPS_OK && acted == 0);   /* spared */
    CHECK(g_calls == 1 && g_cb_tag == 2 && next > 0 && next <= 200);
    CHECK(gptps_watchdog_tick(wd, &acted, NULL) == GPTPS_OK && acted == 0 && g_calls == 1);
    spin_ms(250);
    CHECK(gptps_watchdog_tick(wd, &acted, NULL) == GPTPS_OK && acted == 1);   /* requeued */
    CHECK(g_preempt[s] == 1 && g_end[s] == 0);
    {
        int idle = 0;
        while (idle < 20) { if (gptps_step(e, &n) == GPTPS_OK && n) idle = 0; else ++idle; }
    }
    CHECK(g_end[s] == 1 && g_st[s] == GPTPS_OK && g_pend_runs == 2);
    CHECK(gptps_watchdog_stats_get(wd, &st) == GPTPS_OK);
    CHECK(st.spared == 1 && st.requeued == 1 && st.cancelled == 0 && st.watched == 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_watchdog_close(wd);

    /* ===== 4) capacity ===== */
    e = open_engine(GPTPS_RUN_MANUAL, 2); if (!e) return 1;
    memset(&c, 0, sizeof c);
    c.default_stale_ms = 1000; c.capacity = 1;
    CHECK(gptps_watchdog_install(e, &c, &wd) == GPTPS_OK);
    h = submit_tag(e, "pend", 1);
    h2 = submit_tag(e, "pend", 1);
    while (gptps_step(e, &n) == GPTPS_OK && n) { }
    CHECK(gptps_watchdog_stats_get(wd, &st) == GPTPS_OK && st.watched == 1 && st.unwatched == 1);
    CHECK(gptps_shutdown(e) == GPTPS_OK);                       /* ends both pending */
    CHECK(g_end[slot_of(h)] == 1 && g_end[slot_of(h2)] == 1);
    gptps_watchdog_close(wd);
    memset(&c, 0, sizeof c);
    c.action = (gptps_watchdog_action)7;
    e = open_engine(GPTPS_RUN_MANUAL, 1); if (!e) return 1;
    CHECK(gptps_watchdog_install(e, &c, &wd) == GPTPS_E_INVAL && wd == NULL);
    CHECK(gptps_shutdown(e) == GPTPS_OK);

    /* ===== 5) THREADED, the add-on's thread ticks ===== */
    {
        gptps_handle hs, hh, hl;
        uint64_t t0;
        e = open_engine(GPTPS_RUN_THREADED, 4); if (!e) return 1;
        reg(e, "steady", steady_body);
        reg(e, "hang", hang_body);
        reg(e, "quiet", quiet_body);
        memset(&c, 0, sizeof c);
        /* 400: gptps_progress lets one report through per 100 ms (GPTPS_PROGRESS_MIN_MS),
         * so steady's progress beats come 100-120 ms apart. With 150 the margin was
         * 30-50 ms, and a loaded runner (one CPU shared by the three bodies, the
         * watchdog's thread and this one's wait; hal_chaos's 16 ms clock) stalled
         * steady that long: it was cancelled while it still beat. */
        c.default_stale_ms = 400; c.period_ms = 10;
        CHECK(gptps_watchdog_install(e, &c, &wd) == GPTPS_OK);
        g_wd = wd;
        CHECK(gptps_watchdog_set_task(wd, "quiet", 0) == GPTPS_OK);
        /* held until tracked: a run could otherwise end before submit_tag records
         * its handle, and the observer would not know whose end it saw */
        CHECK(gptps_set_task_dispatch_paused(e, "steady", 1) == GPTPS_OK);
        CHECK(gptps_set_task_dispatch_paused(e, "hang", 1) == GPTPS_OK);
        CHECK(gptps_set_task_dispatch_paused(e, "quiet", 1) == GPTPS_OK);
        hs = submit_tag(e, "steady", 0);
        hh = submit_tag(e, "hang", 0);
        hl = submit_tag(e, "quiet", 0);
        CHECK(gptps_set_task_dispatch_paused(e, "steady", 0) == GPTPS_OK);
        CHECK(gptps_set_task_dispatch_paused(e, "hang", 0) == GPTPS_OK);
        CHECK(gptps_set_task_dispatch_paused(e, "quiet", 0) == GPTPS_OK);
        t0 = gptps_now_ms(NULL);
        while ((__atomic_load_n(&g_end[slot_of(hs)], __ATOMIC_SEQ_CST) == 0
                || __atomic_load_n(&g_end[slot_of(hh)], __ATOMIC_SEQ_CST) == 0
                || __atomic_load_n(&g_end[slot_of(hl)], __ATOMIC_SEQ_CST) == 0)
               && gptps_now_ms(NULL) - t0 < 20000) { }
        CHECK(g_end[slot_of(hs)] == 1 && g_st[slot_of(hs)] == GPTPS_OK);
        CHECK(g_end[slot_of(hl)] == 1 && g_st[slot_of(hl)] == GPTPS_OK);
        CHECK(g_end[slot_of(hh)] == 1 && g_st[slot_of(hh)] == GPTPS_E_CANCELLED);
        /* Not cancelled while it still beat. g_hang_last_beat is read before the
         * gptps_progress call that delivers the beat, so a hang thread stalled inside
         * that call while the watchdog scans counts as silent from the beat before: with
         * 150 that happened on a loaded runner (the last call took 60-150 ms to return,
         * and the cancel came from the beat at t0). Beats stop at 150 ms, so with 400 it
         * takes a stall of 250 ms inside one call. */
        if (g_hang_cancel_seen < g_hang_last_beat + 400)
            printf("hang: last beat %llu, cancel seen %llu\n", (unsigned long long)g_hang_last_beat, (unsigned long long)g_hang_cancel_seen);
        CHECK(g_hang_cancel_seen >= g_hang_last_beat + 400);
        gptps_watchdog_stop(wd);
        gptps_watchdog_stop(wd);                                  /* idempotent */
        CHECK(gptps_watchdog_stats_get(wd, &st) == GPTPS_OK && st.cancelled == 1 && st.watched == 0);
        CHECK(gptps_shutdown(e) == GPTPS_OK);
        gptps_watchdog_close(wd);
    }

#if !defined(_WIN32)
    /* ===== 6) the wall clock set back an hour: the thread still wakes ===== */
    {
        gptps_handle hh;
        uint64_t t0;
        __atomic_store_n(&g_ahead_s, 3600, __ATOMIC_SEQ_CST);
        (void)stepped_clock_gettime;     /* macOS waits relatively and may not call it */
        e = open_engine(GPTPS_RUN_THREADED, 1); if (!e) return 1;
        reg(e, "hang", hang_body);                /* gives up by itself after 10 s */
        memset(&c, 0, sizeof c);
        c.default_stale_ms = 400; c.period_ms = 10;
        CHECK(gptps_watchdog_install(e, &c, &wd) == GPTPS_OK);
        CHECK(gptps_set_task_dispatch_paused(e, "hang", 1) == GPTPS_OK);
        hh = submit_tag(e, "hang", 0);
        CHECK(gptps_set_task_dispatch_paused(e, "hang", 0) == GPTPS_OK);
        t0 = gptps_now_ms(NULL);
        while (__atomic_load_n(&g_end[slot_of(hh)], __ATOMIC_SEQ_CST) == 0
               && gptps_now_ms(NULL) - t0 < 20000) { }
        CHECK(g_end[slot_of(hh)] == 1 && g_st[slot_of(hh)] == GPTPS_E_CANCELLED);
        gptps_watchdog_stop(wd);
        CHECK(gptps_shutdown(e) == GPTPS_OK);
        gptps_watchdog_close(wd);
        __atomic_store_n(&g_ahead_s, 0, __ATOMIC_SEQ_CST);
    }
#endif

    /* ===== 7) the settings ===== */
    case_settings();
    case_settings_bounded();

    if (fails) { printf("test_watchdog: %d failure(s)\n", fails); return 1; }
    printf("test_watchdog: OK\n");
    return 0;
}
