/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_timer_threaded.c - addons/gptps_timer driven by its own thread, on a THREADED
 * engine and the real clock.
 *
 *  1) an interval schedule (50 ms) run for at least ~600 ms of releases and 5 runs:
 *     every occurrence starts no EARLIER than its release t0 + (k-1)*50 - it was
 *     submitted up to lead_ms ahead with a start time, and the engine held it - each
 *     occurrence runs once, and none released after the remove ever runs (the parked
 *     one is cancelled): no more ran than the grid has releases up to the remove,
 *     counted on the timer's own clock (not assumed from the sleep, which a loaded or
 *     macOS host overshoots);
 *  2) QUEUE_ONE with a body that takes 120 ms against a 50 ms period, added while the
 *     thread runs: never two runs at once, and no backlog - releases that come while
 *     one runs and one is held are skipped, and the runs are no more than the elapsed
 *     time fits;
 *  3) stop joins the thread before gptps_shutdown, and every handle reaches exactly one
 *     terminal event.
 *  4) the wall clock set back an hour (POSIX): an interval schedule keeps running, since
 *     the thread's timed wait is not on that clock.
 *  5) the settings, set from another thread while the timer's runs: a longer lead brings
 *     a schedule a minute off forward at once, parked for its release; and lead and grace
 *     changed all along a 5 ms schedule neither stall it nor start a run early.
 * Timing bounds are loose on purpose: a loaded runner delays starts, which is allowed;
 * an early start never is.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include "gptps_timer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#  include <windows.h>
#endif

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
#  include "../addons/gptps_timer.c"
#  undef clock_gettime
#endif

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static void sleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u); ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0) { }
#endif
}

/* Waits are bounded by the clock, never by a count of sleeps, and generously: what is
 * waited for is a number of runs, which a loaded runner or s390x under qemu delays. */
#define WAIT_MAX_MS 30000u

#define RMAX 1024
static uint64_t g_start[RMAX];
static uint64_t g_tag[RMAX];
static int      g_n, g_running, g_max_running, g_slow_ms;
static int      g_queued, g_terminal;

static gptps_status body(gptps_ctx *c, void *u)
{
    int k = __atomic_fetch_add(&g_n, 1, __ATOMIC_SEQ_CST);
    int r = __atomic_add_fetch(&g_running, 1, __ATOMIC_SEQ_CST);
    (void)u;
    if (k < RMAX) { g_start[k] = gptps_now_ms(NULL); g_tag[k] = gptps_ctx_tag(c); }
    for (;;) {
        int m = __atomic_load_n(&g_max_running, __ATOMIC_SEQ_CST);
        if (r <= m || __atomic_compare_exchange_n(&g_max_running, &m, r, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) break;
    }
    if (g_slow_ms) sleep_ms((unsigned)g_slow_ms);
    __atomic_sub_fetch(&g_running, 1, __ATOMIC_SEQ_CST);
    return GPTPS_OK;
}

static void on_event(const gptps_event *ev, void *u)
{
    (void)u;
    if (ev->kind == GPTPS_EV_QUEUED) __atomic_add_fetch(&g_queued, 1, __ATOMIC_SEQ_CST);
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DROPPED ||
        ev->kind == GPTPS_EV_DEAD_LETTERED ||
        (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED))
        __atomic_add_fetch(&g_terminal, 1, __ATOMIC_SEQ_CST);
}

static gptps *open_threaded(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_task_def d;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 8;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK || !e) return NULL;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "job"; d.run = body; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(e, &d) != GPTPS_OK) { gptps_shutdown(e); return NULL; }
    gptps_set_event_cb(e, on_event, NULL);
    g_n = g_running = g_max_running = g_slow_ms = 0;
    g_queued = g_terminal = 0;
    return e;
}

static void job_init(gptps_timer_job *j, gptps_timer_overlap ov)
{
    memset(j, 0, sizeof *j); j->struct_size = sizeof *j;
    j->task_name = "job"; j->overlap = ov;
}

static void case_interval(void)
{
    gptps *e = open_threaded();
    gptps_timer *tm;
    gptps_timer_job j;
    gptps_timer_id id;
    gptps_timer_info in;
    uint64_t t0, t_rm, due, tw;
    int i, k, n;
    CHECK(e != NULL);
    if (!e) return;
    tm = gptps_timer_create(e, NULL);
    CHECK(tm != NULL);
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW);
    CHECK(gptps_timer_add_interval(tm, &j, 50, 100, &id) == GPTPS_OK);
    memset(&in, 0, sizeof in); in.struct_size = sizeof in;
    CHECK(gptps_timer_get_info(tm, id, &in) == GPTPS_OK);
    t0 = in.next_mono_ms;
    CHECK(gptps_timer_start(tm) == GPTPS_OK);
    CHECK(gptps_timer_start(tm) == GPTPS_E_BUSY);
    CHECK(gptps_timer_tick(tm, NULL) == GPTPS_E_BUSY);     /* the thread drives it */
    sleep_ms(700);
    /* A series, not one or two runs: 700 ms is 13 releases, but a loaded host may start
     * them late, so wait - by the clock - until five have started. */
    tw = gptps_now_ms(NULL);
    while (__atomic_load_n(&g_n, __ATOMIC_SEQ_CST) < 5 && gptps_now_ms(NULL) - tw < WAIT_MAX_MS)
        sleep_ms(10);
    CHECK(__atomic_load_n(&g_n, __ATOMIC_SEQ_CST) >= 5);
    CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
    /* Read after remove returned, on the timer's clock: no occurrence whose release is
     * later than this may run (remove cancels the one parked for its release). */
    t_rm = gptps_now_ms(NULL);
    sleep_ms(150);
    CHECK(gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL) == GPTPS_OK);
    gptps_shutdown(e);
    /* Every run, counted once the shutdown has joined the workers. An occurrence already
     * released when remove ran is due work and runs on, however late - and a starved
     * dispatcher can hold several such, so "at most one more start after the remove"
     * (as this said) is not promised. What is: none released after it runs - the
     * per-run check below - so no more ran than the releases the grid had reached by
     * the remove: t0, t0+50, ..., <= t_rm. The sleeps ask for 700 ms (13 releases), but
     * a sleep may run long - macOS routinely overshoots by tens of ms under load - and
     * every release it passes is due work. So the bound is what the timer's clock
     * covered, not 13. */
    n = __atomic_load_n(&g_n, __ATOMIC_SEQ_CST);
    due = t_rm < t0 ? 0 : (t_rm - t0) / 50 + 1;
    printf("interval: %d runs, %llu releases due by the remove (%llu ms after t0)\n", n,
           (unsigned long long)due, (unsigned long long)(t_rm - t0));
    /* At most one run per release (a starved timer may coalesce several into one, so
     * fewer is allowed), and still a series, not one or two runs. */
    CHECK(n >= 5 && (uint64_t)n <= due);
    /* The runs' own records, read once the shutdown has joined the workers that wrote
     * them: before that, a body can still be writing its slot (TSan saw that race). */
    for (i = 0; i < n && i < RMAX; ++i) {
        uint32_t seq = GPTPS_TIMER_TAG_SEQ(g_tag[i]);
        uint64_t rel = t0 + (uint64_t)(seq - 1) * 50;
        CHECK(GPTPS_TIMER_TAG_ID(g_tag[i]) == id);
        /* Each submit consumes at least one release, so occurrence seq's release is no
         * earlier than t0 + (seq-1)*50: a seq past `due` is one released after remove. */
        CHECK(seq >= 1 && seq <= due);
        for (k = 0; k < i; ++k)            /* no occurrence ran twice */
            if (g_tag[k] == g_tag[i]) {
                printf("FAIL occurrence %u ran twice\n", seq);
                ++fails;
            }
        if (g_start[i] < rel) {
            printf("FAIL occurrence %u started at %llu, before its release %llu\n", seq,
                   (unsigned long long)g_start[i], (unsigned long long)rel);
            ++fails;
        }
    }
    CHECK(g_queued == g_terminal);
    gptps_timer_close(tm);
}

static void case_queue_one(void)
{
    gptps *e = open_threaded();
    gptps_timer *tm;
    gptps_timer_job j;
    gptps_timer_id id, extra;
    gptps_timer_info in;
    uint64_t t_begin, t_end, tw;
    int n;
    CHECK(e != NULL);
    if (!e) return;
    g_slow_ms = 120;
    tm = gptps_timer_create(e, NULL);
    CHECK(tm != NULL);
    CHECK(gptps_timer_start(tm) == GPTPS_OK);
    job_init(&j, GPTPS_TIMER_OVERLAP_QUEUE_ONE);
    t_begin = gptps_now_ms(NULL);
    CHECK(gptps_timer_add_interval(tm, &j, 50, 0, &id) == GPTPS_OK);   /* added while running */
    CHECK(gptps_timer_add_cron(tm, &j, "0 0 1 1 *", 0, &extra) == GPTPS_OK);
    sleep_ms(800);
    /* 800 ms is ~6 runs and ~9 skipped releases; a loaded host may get through fewer,
     * so wait - by the clock - until three runs and three skips have happened. */
    memset(&in, 0, sizeof in); in.struct_size = sizeof in;
    tw = gptps_now_ms(NULL);
    for (;;) {
        CHECK(gptps_timer_get_info(tm, id, &in) == GPTPS_OK);
        if ((__atomic_load_n(&g_n, __ATOMIC_SEQ_CST) >= 3 && in.skipped_overlap >= 3) ||
            gptps_now_ms(NULL) - tw >= WAIT_MAX_MS) break;
        sleep_ms(10);
    }
    CHECK(gptps_timer_remove(tm, extra) == GPTPS_OK);
    CHECK(gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL) == GPTPS_OK);
    memset(&in, 0, sizeof in); in.struct_size = sizeof in;
    CHECK(gptps_timer_get_info(tm, id, &in) == GPTPS_OK);
    n = __atomic_load_n(&g_n, __ATOMIC_SEQ_CST);
    t_end = gptps_now_ms(NULL);
    printf("queue_one: %d runs in %llu ms, %llu skipped, max %d at once\n", n,
           (unsigned long long)(t_end - t_begin), (unsigned long long)in.skipped_overlap,
           __atomic_load_n(&g_max_running, __ATOMIC_SEQ_CST));
    CHECK(__atomic_load_n(&g_max_running, __ATOMIC_SEQ_CST) == 1);
    /* No backlog: the runs never overlap and each sleeps at least 120 ms, so no more
     * started than the time from the add to now fits - counted at 100 ms a run, for a
     * clock coarser than the sleep - however long the host took (the 800 ms sleep may
     * run long, and every release it passes is a chance to run). Was "<= 8", which a
     * sleep that overshoots by a few hundred ms (macOS under load) rightly exceeds. */
    CHECK(n >= 3 && (uint64_t)n <= (t_end - t_begin) / 100u + 2u);
    CHECK(in.skipped_overlap >= 3);
    gptps_shutdown(e);
    CHECK(g_queued == g_terminal);
    gptps_timer_close(tm);
}

#if !defined(_WIN32)
static void case_wall_back(void)
{
    gptps *e = open_threaded();
    gptps_timer *tm;
    gptps_timer_config c;
    gptps_timer_job j;
    gptps_timer_id id;
    uint64_t tw;
    CHECK(e != NULL);
    if (!e) return;
    __atomic_store_n(&g_ahead_s, 3600, __ATOMIC_SEQ_CST);
    (void)stepped_clock_gettime;     /* macOS waits relatively and may not call it */
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    c.lead_ms = GPTPS_TIMER_ZERO;       /* every release needs the thread awake */
    tm = gptps_timer_create(e, &c);
    CHECK(tm != NULL);
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW);
    CHECK(gptps_timer_add_interval(tm, &j, 50, 50, &id) == GPTPS_OK);
    CHECK(gptps_timer_start(tm) == GPTPS_OK);
    tw = gptps_now_ms(NULL);
    while (__atomic_load_n(&g_n, __ATOMIC_SEQ_CST) < 5 && gptps_now_ms(NULL) - tw < WAIT_MAX_MS)
        sleep_ms(10);
    CHECK(__atomic_load_n(&g_n, __ATOMIC_SEQ_CST) >= 5);
    CHECK(gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL) == GPTPS_OK);
    gptps_shutdown(e);
    CHECK(g_queued == g_terminal);
    gptps_timer_close(tm);
    __atomic_store_n(&g_ahead_s, 0, __ATOMIC_SEQ_CST);
}
#endif

static void case_settings_live(void)
{
    static const char *const V[] = { "0", "3", "700" };
    gptps *e = open_threaded();
    gptps_timer *tm;
    gptps_timer_config c;
    gptps_timer_job j;
    gptps_timer_info in;
    gptps_timer_id far_off, id;
    gptps_item_phase ph;
    gptps_wait_reason why;
    uint64_t tw, t0;
    int i, n;
    CHECK(e != NULL);
    if (!e) return;
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    c.lead_ms = GPTPS_TIMER_ZERO;
    tm = gptps_timer_create(e, &c);
    CHECK(tm != NULL);
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW);
    CHECK(gptps_timer_add_interval(tm, &j, 600000, 600000, &far_off) == GPTPS_OK);
    CHECK(gptps_timer_start(tm) == GPTPS_OK);
    memset(&in, 0, sizeof in); in.struct_size = sizeof in;
    CHECK(gptps_settings_set(e, "timer.lead_ms", "3600000") == GPTPS_OK);
    tw = gptps_now_ms(NULL);
    do { CHECK(gptps_timer_get_info(tm, far_off, &in) == GPTPS_OK); sleep_ms(1); }
    while (!in.fired && gptps_now_ms(NULL) - tw < WAIT_MAX_MS);
    CHECK(in.fired == 1);
    CHECK(gptps_item_state(e, in.last_handle, &ph, &why) == GPTPS_OK);
    CHECK(ph == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_NOT_BEFORE);
    CHECK(gptps_settings_set(e, "timer.lead_ms", "0") == GPTPS_OK);

    n = __atomic_load_n(&g_n, __ATOMIC_SEQ_CST);
    CHECK(n == 0);
    CHECK(gptps_timer_add_interval(tm, &j, 5, 5, &id) == GPTPS_OK);
    CHECK(gptps_timer_get_info(tm, id, &in) == GPTPS_OK);
    t0 = in.next_mono_ms;               /* a release on the grid (every later one is t0 + 5k) */
    CHECK(t0 != 0);
    tw = gptps_now_ms(NULL);
    for (i = 0; __atomic_load_n(&g_n, __ATOMIC_SEQ_CST) < 60 && gptps_now_ms(NULL) - tw < WAIT_MAX_MS; ++i) {
        CHECK(gptps_settings_set(e, "timer.lead_ms", V[i % 3]) == GPTPS_OK);
        CHECK(gptps_settings_set(e, "timer.misfire_grace_ms", V[(i + 1) % 3]) == GPTPS_OK);
    }
    CHECK(__atomic_load_n(&g_n, __ATOMIC_SEQ_CST) >= 60);
    CHECK(gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL) == GPTPS_OK);
    gptps_shutdown(e);
    /* never early: the occurrence numbered s is of release s-1 or a later one */
    n = __atomic_load_n(&g_n, __ATOMIC_SEQ_CST);
    for (i = 0; i < n && i < RMAX; ++i)
        CHECK(g_start[i] >= t0 + 5u * (uint64_t)(GPTPS_TIMER_TAG_SEQ(g_tag[i]) - 1));
    CHECK(g_queued == g_terminal);
    gptps_timer_close(tm);
}

int main(void)
{
    case_interval();
    case_queue_one();
    case_settings_live();
#if !defined(_WIN32)
    case_wall_back();
#endif
    if (fails) { printf("test_timer_threaded: %d failure(s)\n", fails); return 1; }
    printf("test_timer_threaded: OK\n");
    return 0;
}
