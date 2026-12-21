/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_timer_threaded.c - addons/gptps_timer driven by its own thread, on a THREADED
 * engine and the real clock.
 *
 *  1) an interval schedule (50 ms) run for ~600 ms of releases: every occurrence starts
 *     no EARLIER than its release t0 + (k-1)*50 - it was submitted up to lead_ms ahead
 *     with a start time, and the engine held it - each occurrence runs once, and no
 *     more ran than the grid has releases up to the remove, counted on the timer's own
 *     clock (not assumed from the sleep, which a loaded or macOS host overshoots);
 *  2) QUEUE_ONE with a body that takes 120 ms against a 50 ms period: never two runs at
 *     once, and no backlog - about one run per 120 ms, not one per release;
 *  3) schedules added and removed while the thread runs: after a remove returns, at
 *     most the occurrence already released starts (the parked one is cancelled);
 *  4) stop joins the thread before gptps_shutdown, and every handle reaches exactly one
 *     terminal event.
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
    uint64_t t0, t_rm, due;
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
    CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
    /* Read after remove returned, on the timer's clock: no occurrence whose release is
     * later than this may run (remove cancels the one parked for its release). */
    t_rm = gptps_now_ms(NULL);
    n = __atomic_load_n(&g_n, __ATOMIC_SEQ_CST);
    sleep_ms(150);
    /* An occurrence already released when remove ran is due work and runs on (it may
     * not have started yet); the one parked for its release was cancelled. So at most
     * one more start, never the 3 more 150 ms of releases would bring. */
    CHECK(__atomic_load_n(&g_n, __ATOMIC_SEQ_CST) <= n + 1);
    n = __atomic_load_n(&g_n, __ATOMIC_SEQ_CST);
    /* The releases the grid had reached by the remove: t0, t0+50, ..., <= t_rm. The sleep
     * asks for 700 ms (100 ms to t0, then ~600 ms: 13 releases), but a sleep may run
     * long - macOS routinely overshoots by tens of ms under load - and every release it
     * passes is due work. So the bound is what the timer's clock covered, not 13. */
    due = t_rm < t0 ? 0 : (t_rm - t0) / 50 + 1;
    printf("interval: %d runs, %llu releases due by the remove (%llu ms after t0)\n", n,
           (unsigned long long)due, (unsigned long long)(t_rm - t0));
    /* At most one run per release (a starved timer may coalesce several into one, so
     * fewer is allowed), and still a series, not one or two runs. */
    CHECK(n >= 5 && (uint64_t)n <= due);
    CHECK(gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL) == GPTPS_OK);
    gptps_shutdown(e);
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
    int n;
    CHECK(e != NULL);
    if (!e) return;
    g_slow_ms = 120;
    tm = gptps_timer_create(e, NULL);
    CHECK(tm != NULL);
    CHECK(gptps_timer_start(tm) == GPTPS_OK);
    job_init(&j, GPTPS_TIMER_OVERLAP_QUEUE_ONE);
    CHECK(gptps_timer_add_interval(tm, &j, 50, 0, &id) == GPTPS_OK);   /* added while running */
    CHECK(gptps_timer_add_cron(tm, &j, "0 0 1 1 *", 0, &extra) == GPTPS_OK);
    sleep_ms(800);
    CHECK(gptps_timer_remove(tm, extra) == GPTPS_OK);
    CHECK(gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL) == GPTPS_OK);
    memset(&in, 0, sizeof in); in.struct_size = sizeof in;
    CHECK(gptps_timer_get_info(tm, id, &in) == GPTPS_OK);
    n = __atomic_load_n(&g_n, __ATOMIC_SEQ_CST);
    printf("queue_one: %d runs, %llu skipped, max %d at once\n", n,
           (unsigned long long)in.skipped_overlap, g_max_running);
    CHECK(g_max_running == 1);
    CHECK(n >= 3 && n <= 8);
    CHECK(in.skipped_overlap >= 3);
    gptps_shutdown(e);
    CHECK(g_queued == g_terminal);
    gptps_timer_close(tm);
}

int main(void)
{
    case_interval();
    case_queue_one();
    if (fails) { printf("test_timer_threaded: %d failure(s)\n", fails); return 1; }
    printf("test_timer_threaded: OK\n");
    return 0;
}
