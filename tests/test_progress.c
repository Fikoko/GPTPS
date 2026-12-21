/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_progress.c - ABI 2.12: gptps_progress, a running in-process body's report of how
 * far it has got, as GPTPS_EV_PROGRESS.
 *
 *  1) MANUAL: the events of one run are STARTED, PROGRESS..., FINISHED in that order,
 *     each PROGRESS with the item's handle, tag and attempt and the measurements
 *     progress.done / progress.total (count, current, method "task.reported");
 *     progress.total is absent when the body passed 0;
 *  2) the rate limit: a second report inside GPTPS_PROGRESS_MIN_MS returns
 *     GPTPS_E_BUSY and emits nothing; one after it gets through;
 *  3) a flood: a body that reports in a tight loop for ~300 ms emits a handful of
 *     events (one per 100 ms, give or take one), not one per call;
 *  4) the limit is per attempt: a retry's first report gets through at once, however
 *     recently the attempt before it reported;
 *  5) nobody observing: GPTPS_OK, nothing built;
 *  6) THREADED: a report reaches the event callback and observers on the worker, before
 *     the run's FINISHED, and an observer sees the same event;
 *  7) a NULL ctx is GPTPS_E_INVAL (an OOP child's ctx: tests/test_preempt_proc.c).
 * A PROGRESS ends nothing: every handle still reaches exactly one terminal event.
 */
#include "gptps.h"
#include "gptps_hal.h"     /* gptps_mutex_*: the THREADED case's event log */
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define LOG_MAX 256
typedef struct {
    int          kind;
    gptps_handle handle;
    uint64_t     tag;
    uint32_t     attempt;
    int          has_done, has_total;
    uint64_t     done, total;
    int          meta_ok;          /* unit, kind and method as documented */
} rec;

static gptps_mutex *g_m;
static rec  g_log[LOG_MAX];
static int  g_n, g_obs_progress, g_terminal;
static int  g_rc[8];               /* what the body's gptps_progress calls returned */
static int  g_flood_calls, g_attempt_fail;

static void record(const gptps_event *ev)
{
    const gptps_measure *d = gptps_event_measure(ev, GPTPS_M_PROGRESS_DONE);
    const gptps_measure *t = gptps_event_measure(ev, GPTPS_M_PROGRESS_TOTAL);
    rec *r;
    gptps_mutex_lock(g_m);
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DEAD_LETTERED) ++g_terminal;
    if (g_n < LOG_MAX) {
        r = &g_log[g_n++];
        memset(r, 0, sizeof *r);
        r->kind = (int)ev->kind; r->handle = ev->handle; r->tag = ev->tag; r->attempt = ev->attempt;
        r->meta_ok = 1;
        if (d) {
            r->has_done = 1; r->done = d->value;
            if (d->unit != GPTPS_UNIT_COUNT || d->kind != GPTPS_MEASURE_CURRENT ||
                !d->method || strcmp(d->method, "task.reported") != 0) r->meta_ok = 0;
        }
        if (t) {
            r->has_total = 1; r->total = t->value;
            if (t->unit != GPTPS_UNIT_COUNT || t->kind != GPTPS_MEASURE_CURRENT) r->meta_ok = 0;
        }
    }
    gptps_mutex_unlock(g_m);
}

static void on_event(const gptps_event *ev, void *u) { (void)u; record(ev); }
static void on_obs(const gptps_event *ev, void *u)
{
    (void)u;
    if (ev->kind == GPTPS_EV_PROGRESS) { gptps_mutex_lock(g_m); ++g_obs_progress; gptps_mutex_unlock(g_m); }
}

static void wait_past(gptps_ctx *c, uint64_t from, uint64_t ms)
{
    while (gptps_now_ms(c) - from < ms) { }
}

/* 1, 2: a report, one refused inside the window, one after it, one with no total */
static gptps_status task_steps(gptps_ctx *c, void *u)
{
    uint64_t t0 = gptps_now_ms(c);
    (void)u;
    g_rc[0] = (int)gptps_progress(c, 0, 10);
    g_rc[1] = (int)gptps_progress(c, 1, 10);          /* inside the window */
    wait_past(c, t0, 120);
    g_rc[2] = (int)gptps_progress(c, 5, 10);
    wait_past(c, t0, 240);
    g_rc[3] = (int)gptps_progress(c, 7, 0);           /* total unknown */
    return GPTPS_OK;
}

/* 3: a flood for ~300 ms */
static gptps_status task_flood(gptps_ctx *c, void *u)
{
    uint64_t t0 = gptps_now_ms(c), i = 0;
    (void)u;
    while (gptps_now_ms(c) - t0 < 300) { (void)gptps_progress(c, ++i, 0); ++g_flood_calls; }
    return GPTPS_OK;
}

/* 4: the first attempt reports and fails; the retry reports at once */
static gptps_status task_retry(gptps_ctx *c, void *u)
{
    (void)u;
    if (g_attempt_fail) {
        g_attempt_fail = 0;
        g_rc[4] = (int)gptps_progress(c, 1, 2);
        return GPTPS_E_TASK;
    }
    g_rc[5] = (int)gptps_progress(c, 2, 2);
    return GPTPS_OK;
}

/* 5: nobody listening */
static gptps_status task_quiet(gptps_ctx *c, void *u)
{
    (void)u;
    g_rc[6] = (int)gptps_progress(c, 3, 4);
    return GPTPS_OK;
}

static void reg(gptps *e, const char *name, gptps_run_fn fn, uint32_t retries)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = retries;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static gptps *open_eng(int manual)
{
    gptps *e = NULL;
    gptps_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 2;
    cfg.mode = manual ? GPTPS_RUN_MANUAL : GPTPS_RUN_THREADED;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    return e;
}

static void reset(void) { g_n = 0; g_obs_progress = 0; g_terminal = 0; memset(g_rc, -1, sizeof g_rc); }

static int count_kind(int kind)
{
    int i, n = 0;
    for (i = 0; i < g_n; ++i) if (g_log[i].kind == kind) ++n;
    return n;
}

static void drain(gptps *e)
{
    size_t ran;
    int guard = 0;
    while (gptps_step(e, &ran) == GPTPS_OK && ran && ++guard < 100) { }
}

static void test_manual(void)
{
    gptps *e = open_eng(1);
    gptps_submit_ext x;
    gptps_handle h = 0;
    int i;
    if (!e) return;
    gptps_set_event_cb(e, on_event, NULL);
    reg(e, "steps", task_steps, 0);
    reg(e, "flood", task_flood, 0);
    reg(e, "retry", task_retry, 1);
    reg(e, "quiet", task_quiet, 0);

    /* 1, 2 */
    reset();
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_TAG; x.tag = 0xBEEF;
    CHECK(gptps_submit_ex(e, "steps", NULL, 0, &x.base, &h) == GPTPS_OK);
    drain(e);
    CHECK(g_rc[0] == GPTPS_OK && g_rc[1] == GPTPS_E_BUSY && g_rc[2] == GPTPS_OK && g_rc[3] == GPTPS_OK);
    CHECK(g_n == 6);                                   /* QUEUED STARTED P P P FINISHED */
    if (g_n == 6) {
        CHECK(g_log[0].kind == GPTPS_EV_QUEUED && g_log[1].kind == GPTPS_EV_STARTED);
        for (i = 2; i <= 4; ++i) {
            CHECK(g_log[i].kind == GPTPS_EV_PROGRESS);
            CHECK(g_log[i].handle == h && g_log[i].tag == 0xBEEF && g_log[i].attempt == 1);
            CHECK(g_log[i].has_done && g_log[i].meta_ok);
        }
        CHECK(g_log[2].done == 0 && g_log[2].has_total && g_log[2].total == 10);
        CHECK(g_log[3].done == 5 && g_log[3].has_total && g_log[3].total == 10);
        CHECK(g_log[4].done == 7 && !g_log[4].has_total);
        CHECK(g_log[5].kind == GPTPS_EV_FINISHED);
    }
    CHECK(g_terminal == 1);

    /* 3: ~300 ms of reporting is a handful of events, not one per call */
    reset(); g_flood_calls = 0;
    CHECK(gptps_submit(e, "flood", NULL, 0, NULL) == GPTPS_OK);
    drain(e);
    CHECK(count_kind(GPTPS_EV_PROGRESS) >= 3 && count_kind(GPTPS_EV_PROGRESS) <= 5);
    CHECK(g_flood_calls > 50);                         /* it did try: the limit held it */
    CHECK(g_terminal == 1);

    /* 4: per attempt */
    reset(); g_attempt_fail = 1;
    CHECK(gptps_submit(e, "retry", NULL, 0, NULL) == GPTPS_OK);
    drain(e);
    CHECK(g_rc[4] == GPTPS_OK && g_rc[5] == GPTPS_OK);
    CHECK(count_kind(GPTPS_EV_PROGRESS) == 2);
    CHECK(g_terminal == 1);

    /* 5: nobody listening */
    gptps_set_event_cb(e, NULL, NULL);
    reset();
    CHECK(gptps_submit(e, "quiet", NULL, 0, NULL) == GPTPS_OK);
    drain(e);
    CHECK(g_rc[6] == GPTPS_OK && g_n == 0);

    gptps_shutdown(e);
}

static void test_threaded(void)
{
    gptps *e = open_eng(0);
    int i, n, guard, pi = -1, fi = -1;
    if (!e) return;
    gptps_set_event_cb(e, on_event, NULL);
    CHECK(gptps_register_observer(e, on_obs, NULL) == GPTPS_OK);
    reg(e, "steps", task_steps, 0);
    reset();
    CHECK(gptps_submit(e, "steps", NULL, 0, NULL) == GPTPS_OK);
    for (guard = 0; guard < 200000; ++guard) {         /* reads the engine clock: a simulated HAL sees it */
        gptps_mutex_lock(g_m); n = g_terminal; gptps_mutex_unlock(g_m);
        if (n) break;
        (void)gptps_now_ms(NULL);
    }
    gptps_shutdown(e);
    CHECK(g_terminal == 1 && g_obs_progress == 3);
    for (i = 0; i < g_n; ++i) {
        if (g_log[i].kind == GPTPS_EV_PROGRESS && pi < 0) pi = i;
        if (g_log[i].kind == GPTPS_EV_FINISHED) fi = i;
    }
    CHECK(count_kind(GPTPS_EV_PROGRESS) == 3 && pi >= 0 && fi > pi);
}

int main(void)
{
    g_m = gptps_mutex_create();
    if (!g_m) { printf("FAIL: no mutex\n"); return 1; }
    CHECK(gptps_progress(NULL, 1, 2) == GPTPS_E_INVAL);
    test_manual();
    test_threaded();
    gptps_mutex_destroy(g_m);
    if (fails) { printf("test_progress: %d failure(s)\n", fails); return 1; }
    printf("test_progress: OK\n");
    return 0;
}
