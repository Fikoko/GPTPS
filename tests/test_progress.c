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
 *     events, not one per call: no two that got through closer than the limit, and
 *     none refused once the limit had passed since the last one that got through;
 * "Inside the window" is judged on the body's own clock readings around each call,
 * never assumed from two calls being adjacent or from a busy-wait ending on time: a
 * host may stall the body anywhere (a loaded runner; s390x under qemu), and a report
 * made after such a stall rightly gets through;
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
static int  g_tight;               /* task_steps: its second call was surely inside the window */
static int  g_flood_calls, g_flood_ok, g_flood_bad, g_attempt_fail;
static uint64_t g_flood_ms;        /* the flood's span on its clock */

/* The engine's limit, GPTPS_PROGRESS_MIN_MS (src/engine.c): 100 ms. */
#define MIN_MS 100u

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

/* 1, 2: a report, one refused inside the window, one after it, one with no total.
 * A report that gets through is stamped with a clock reading taken inside the call,
 * so the stamp lies between this body's readings just before and just after it (the
 * same clock). So the second call is surely inside the window when both lie within
 * MIN_MS of one reading span, and a wait of MIN_MS from the reading after the last
 * report that got through surely ends the window - where a wait counted from the
 * body's start did not: a stall between the start and the first report, or one that
 * made a wait end late, left the next "after the window" call inside it. */
static gptps_status task_steps(gptps_ctx *c, void *u)
{
    uint64_t t0 = gptps_now_ms(c), t1, ok_at;
    (void)u;
    g_rc[0] = (int)gptps_progress(c, 0, 10);
    ok_at = gptps_now_ms(c);
    g_rc[1] = (int)gptps_progress(c, 1, 10);          /* inside the window, unless stalled */
    t1 = gptps_now_ms(c);
    g_tight = t1 - t0 < MIN_MS;
    if (g_rc[1] == GPTPS_OK) ok_at = t1;
    wait_past(c, ok_at, MIN_MS);
    g_rc[2] = (int)gptps_progress(c, 5, 10);
    ok_at = gptps_now_ms(c);
    wait_past(c, ok_at, MIN_MS);
    g_rc[3] = (int)gptps_progress(c, 7, 0);           /* total unknown */
    return GPTPS_OK;
}

/* 3: a flood for ~300 ms (and on until three got through: a stall can eat the 300 ms).
 * Each call is judged against the last one that got through, as task_steps judges. */
static gptps_status task_flood(gptps_ctx *c, void *u)
{
    uint64_t t0 = gptps_now_ms(c), i = 0, ok_before = 0, ok_after = 0, b, a;
    int rc, any = 0;
    (void)u;
    while ((gptps_now_ms(c) - t0 < 300 || g_flood_ok < 3) && gptps_now_ms(c) - t0 < 30000) {
        b = gptps_now_ms(c);
        rc = (int)gptps_progress(c, ++i, 0);
        a = gptps_now_ms(c);
        ++g_flood_calls;
        if (rc == GPTPS_OK) {
            if (any && a - ok_before < MIN_MS) ++g_flood_bad;       /* two inside one window */
            ++g_flood_ok; any = 1; ok_before = b; ok_after = a;
        } else if (rc != GPTPS_E_BUSY || !any || b - ok_after >= MIN_MS) {
            ++g_flood_bad;                                        /* refused past the window */
        }
    }
    g_flood_ms = gptps_now_ms(c) - t0;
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

static void reset(void) { g_n = 0; g_obs_progress = 0; g_terminal = 0; g_tight = 0; memset(g_rc, -1, sizeof g_rc); }

/* task_steps' reports, as its calls' returns say they went: three, or four when a
 * stall let the second one through. */
static int steps_expected(void)
{
    if (g_tight) CHECK(g_rc[1] == GPTPS_E_BUSY);      /* surely inside the window: refused */
    CHECK(g_rc[1] == GPTPS_E_BUSY || g_rc[1] == GPTPS_OK);
    CHECK(g_rc[0] == GPTPS_OK && g_rc[2] == GPTPS_OK && g_rc[3] == GPTPS_OK);
    return g_rc[1] == GPTPS_OK ? 4 : 3;
}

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
    int i, k, np;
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
    np = steps_expected();
    CHECK(g_n == np + 3);                              /* QUEUED STARTED P (P) P P FINISHED */
    if (g_n == np + 3) {
        static const uint64_t done4[4] = { 0, 1, 5, 7 }, done3[3] = { 0, 5, 7 };
        const uint64_t *want = np == 4 ? done4 : done3;
        CHECK(g_log[0].kind == GPTPS_EV_QUEUED && g_log[1].kind == GPTPS_EV_STARTED);
        for (k = 0; k < np; ++k) {
            i = 2 + k;
            CHECK(g_log[i].kind == GPTPS_EV_PROGRESS);
            CHECK(g_log[i].handle == h && g_log[i].tag == 0xBEEF && g_log[i].attempt == 1);
            CHECK(g_log[i].has_done && g_log[i].meta_ok && g_log[i].done == want[k]);
            if (k < np - 1) CHECK(g_log[i].has_total && g_log[i].total == 10);
            else CHECK(!g_log[i].has_total);           /* total unknown */
        }
        CHECK(g_log[np + 2].kind == GPTPS_EV_FINISHED);
    }
    CHECK(g_terminal == 1);

    /* 3: ~300 ms of reporting is a handful of events, not one per call */
    reset(); g_flood_calls = 0; g_flood_ok = 0; g_flood_bad = 0; g_flood_ms = 0;
    CHECK(gptps_submit(e, "flood", NULL, 0, NULL) == GPTPS_OK);
    drain(e);
    printf("flood: %d calls, %d through, in %llu ms\n", g_flood_calls, g_flood_ok,
           (unsigned long long)g_flood_ms);
    CHECK(g_flood_bad == 0);                           /* the limit, call by call */
    CHECK(count_kind(GPTPS_EV_PROGRESS) == g_flood_ok);   /* one event per report through */
    CHECK(g_flood_ok >= 3);
    /* the reports through are stamped MIN_MS apart within the flood's span */
    CHECK((uint64_t)g_flood_ok <= g_flood_ms / MIN_MS + 1u);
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
    int i, n, np, pi = -1, fi = -1;
    uint64_t t0;
    if (!e) return;
    gptps_set_event_cb(e, on_event, NULL);
    CHECK(gptps_register_observer(e, on_obs, NULL) == GPTPS_OK);
    reg(e, "steps", task_steps, 0);
    reset();
    CHECK(gptps_submit(e, "steps", NULL, 0, NULL) == GPTPS_OK);
    /* Bounded by the engine clock (which a simulated HAL sees read), not by a count of
     * spins: 200000 of them can end well inside the body's ~200 ms on a fast host. */
    t0 = gptps_now_ms(NULL);
    for (;;) {
        gptps_mutex_lock(g_m); n = g_terminal; gptps_mutex_unlock(g_m);
        if (n || gptps_now_ms(NULL) - t0 >= 30000u) break;
    }
    gptps_shutdown(e);
    np = steps_expected();                             /* the body's writes: the shutdown joined it */
    CHECK(g_terminal == 1 && g_obs_progress == np);
    for (i = 0; i < g_n; ++i) {
        if (g_log[i].kind == GPTPS_EV_PROGRESS && pi < 0) pi = i;
        if (g_log[i].kind == GPTPS_EV_FINISHED) fi = i;
    }
    CHECK(count_kind(GPTPS_EV_PROGRESS) == np && pi >= 0 && fi > pi);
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
