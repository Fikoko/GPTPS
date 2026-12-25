/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_inproc_cpu.c - ABI 2.12: measure.inproc_cpu, the CPU time of an in-process
 * body, read from the HAL's gptps_hal_thread_cpu around run().
 *
 *  1) the setting: default "false", a non-boolean refused;
 *  2) off: a body that burns CPU finishes with no cpu.user_ms / cpu.sys_ms;
 *  3) on, MANUAL: the FINISHED event carries both, TOTAL in ms, with the HAL's method,
 *     and user + sys covers the CPU the body itself saw burn (within a tick at each
 *     end: the HAL's counters may move in ticks - GetThreadTimes in 15.6 ms ones - and
 *     the step the burn saw them take is measured, not assumed);
 *     a HAL that answers NULL leaves both absent (measured or absent);
 *  4) an idle body is charged next to nothing (a few ms, or one counter step if a
 *     tick landed in it): the engine's own work around run() is not the body's;
 *  5) a failure: the FAILED event and the retained dead letter carry it;
 *     a pending attempt that fails (completed with an error, or past its deadline)
 *     measured nothing, so its dead letter shows nothing - not the attempt before's;
 *  6) THREADED: the worker thread's own time is what is measured.
 */
#include "gptps.h"
#include "gptps_hal.h"     /* gptps_hal_thread_cpu: what the body itself saw; gptps_mutex_* */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static gptps_mutex *g_m;
static const char  *g_hal;             /* the HAL's method, NULL if it cannot measure */
static uint64_t     g_burnt_ms;        /* what the last burning body saw itself use */
static uint64_t     g_grain_us;        /* the largest step the burns saw the counters take */
static int          g_have_user, g_have_sys, g_meta_ok, g_terminals;
static uint64_t     g_user, g_sys;
static int          g_dl_seen, g_dl_has_cpu;

static void note_cpu(const gptps_measure *u, const gptps_measure *s)
{
    g_have_user = u != NULL; g_have_sys = s != NULL;
    g_user = u ? u->value : 0; g_sys = s ? s->value : 0;
    g_meta_ok = 1;
    if (u && (u->unit != GPTPS_UNIT_MS || u->kind != GPTPS_MEASURE_TOTAL || !u->method ||
              !g_hal || strcmp(u->method, g_hal) != 0)) g_meta_ok = 0;
    if (s && (s->unit != GPTPS_UNIT_MS || s->kind != GPTPS_MEASURE_TOTAL || !s->method ||
              !g_hal || strcmp(s->method, g_hal) != 0)) g_meta_ok = 0;
}

static void on_event(const gptps_event *ev, void *ud)
{
    (void)ud;
    gptps_mutex_lock(g_m);
    /* the attempt's measurements ride its FINISHED or FAILED event, as a process job's
     * do; DEAD_LETTERED only says where the item went, and the dead letter keeps them */
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_FAILED)
        note_cpu(gptps_event_measure(ev, GPTPS_M_CPU_USER_MS), gptps_event_measure(ev, GPTPS_M_CPU_SYS_MS));
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DEAD_LETTERED) ++g_terminals;
    gptps_mutex_unlock(g_m);
}

/* Burn until the thread's own counters say 60 ms went by (or, on a HAL that cannot
 * tell, 60 ms of the clock), so the expectation is the body's own reading. */
/* File scope, so the compiler keeps the burn: newer GCCs call a local volatile
 * that is only ever written set-but-unused (-Werror on the Windows runner). */
static volatile uint64_t g_burn_sink;

static gptps_status task_burn(gptps_ctx *c, void *u)
{
    uint64_t u0 = 0, s0 = 0, u1 = 0, s1 = 0, t0 = gptps_now_ms(c), i, rounds, prev;
    const char *how = gptps_hal_thread_cpu(&u0, &s0);
    (void)u;
    prev = u0 + s0;
    /* bounded by rounds, not the clock: on the simulated HAL the clock is virtual */
    for (rounds = 0; rounds < 100000u; ++rounds) {
        for (i = 0; i < 100000u; ++i) g_burn_sink += i ^ (i << 3);
        if (how) {
            if (!gptps_hal_thread_cpu(&u1, &s1)) break;
            /* How coarsely the counters move: the engine's readings around run() may
             * each fall a step away from the body's own, so the step bounds the gap.
             * (Where they are fine-grained this is one burn round's CPU, a fraction of
             * a millisecond: it only ever loosens a bound by what was observed.) */
            if (u1 + s1 > prev && u1 + s1 - prev > g_grain_us) g_grain_us = u1 + s1 - prev;
            prev = u1 + s1;
            if ((u1 - u0) + (s1 - s0) >= 60000u) break;
        } else if (gptps_now_ms(c) - t0 >= 60u) break;
    }
    g_burnt_ms = how ? ((u1 - u0) + (s1 - s0)) / 1000u : 0;
    return GPTPS_OK;
}

static gptps_status task_idle(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

static gptps_status task_fail(gptps_ctx *c, void *u)
{
    (void)task_burn(c, u);
    return GPTPS_E_TASK;
}

/* burns and fails, then leaves its retry pending */
static gptps_completion g_tok;
static int              g_tries, g_pended;
static gptps_status task_burn_pend(gptps_ctx *c, void *u)
{
    if (++g_tries == 1) return task_fail(c, u);
    CHECK(gptps_complete_later(c, &g_tok) == GPTPS_OK);
    ++g_pended;
    return GPTPS_PENDING;
}

static size_t g_dl_n;
static void on_dl(const gptps_dead_letter *dl, void *ud)
{
    size_t i;
    (void)ud;
    ++g_dl_seen;
    if (dl->struct_size < offsetof(gptps_dead_letter, n_measures) + sizeof dl->n_measures) return;
    g_dl_n = dl->n_measures;
    for (i = 0; i < dl->n_measures; ++i)
        if (dl->measures[i].name && strcmp(dl->measures[i].name, GPTPS_M_CPU_USER_MS) == 0) g_dl_has_cpu = 1;
}

static void reg(gptps *e, const char *name, gptps_run_fn fn)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static gptps *open_eng(int manual)
{
    gptps *e = NULL;
    gptps_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = manual ? GPTPS_RUN_MANUAL : GPTPS_RUN_THREADED;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (e) {
        gptps_set_event_cb(e, on_event, NULL);
        reg(e, "burn", task_burn);
        reg(e, "idle", task_idle);
        reg(e, "fail", task_fail);
    }
    return e;
}

static void reset(void)
{
    gptps_mutex_lock(g_m);
    g_have_user = g_have_sys = 0; g_meta_ok = 0; g_terminals = 0; g_user = g_sys = 0; g_burnt_ms = 0;
    gptps_mutex_unlock(g_m);
}

static void run_manual(gptps *e, const char *task)
{
    gptps_handle h = 0;
    size_t ran;
    int guard = 0;
    reset();
    CHECK(gptps_submit(e, task, NULL, 0, &h) == GPTPS_OK);
    while (gptps_step(e, &ran) == GPTPS_OK && ran && ++guard < 100) { }
    CHECK(g_terminals == 1);
}

/* the expectation for a body that saw itself burn g_burnt_ms: the engine's figure is
 * the same two readings truncated to ms, with the engine's own few calls on top - and,
 * where the counters move in steps (a tick), up to one step at each end: the engine
 * reads just before the body's first reading and just after its last, and a tick that
 * lands between them is charged whole. */
static void expect_burn(void)
{
    uint64_t grain_ms = g_grain_us / 1000u + 1u;
    if (!g_hal) { CHECK(!g_have_user && !g_have_sys); return; }
    CHECK(g_have_user && g_have_sys && g_meta_ok);
    CHECK(g_user + g_sys + 2u >= g_burnt_ms);
    if (g_user + g_sys > g_burnt_ms + 20u + 2u * grain_ms)
        printf("burn: engine %llu ms, body %llu ms, counter step %llu us\n",
               (unsigned long long)(g_user + g_sys), (unsigned long long)g_burnt_ms,
               (unsigned long long)g_grain_us);
    CHECK(g_user + g_sys <= g_burnt_ms + 20u + 2u * grain_ms);
    CHECK(g_burnt_ms >= 60u);
}

static void test_manual(void)
{
    gptps *e = open_eng(1);
    char buf[16], why[160];
    if (!e) return;

    /* 1 */
    CHECK(gptps_settings_get(e, "measure.inproc_cpu", buf, sizeof buf) == GPTPS_OK && strcmp(buf, "false") == 0);
    CHECK(gptps_settings_set_ex(e, "measure.inproc_cpu", "sometimes", why, sizeof why) != GPTPS_OK);

    /* 2 */
    run_manual(e, "burn");
    CHECK(!g_have_user && !g_have_sys);

    /* 3 */
    CHECK(gptps_settings_set(e, "measure.inproc_cpu", "true") == GPTPS_OK);
    run_manual(e, "burn");
    expect_burn();

    /* 4 */
    run_manual(e, "idle");
    /* next to nothing: a few ms, or one counter step if a tick landed in the run */
    if (g_hal) CHECK(g_have_user && g_have_sys && g_user + g_sys <= 5u + g_grain_us / 1000u + 1u);
    else CHECK(!g_have_user && !g_have_sys);

    /* 5 */
    run_manual(e, "fail");
    expect_burn();
    g_dl_seen = 0; g_dl_has_cpu = 0;
    CHECK(gptps_dead_letter_drain(e, on_dl, NULL) == 1);
    CHECK(g_dl_seen == 1 && g_dl_has_cpu == (g_hal != NULL));

    /* 5, a last attempt that pended: completed with an error, then timed out */
    {
        gptps_task_def d;
        gptps_submit_options o;
        int k, guard;
        uint64_t t0;
        memset(&d, 0, sizeof d);
        d.struct_size = sizeof d; d.name = "burnpend"; d.run = task_burn_pend; d.exec = GPTPS_EXEC_INPROC;
        d.default_cost.struct_size = sizeof d.default_cost;
        d.default_policy.struct_size = sizeof d.default_policy;
        d.default_policy.max_retries = 1;
        CHECK(gptps_register_task(e, &d) == GPTPS_OK);
        for (k = 0; k < 2; ++k) {
            memset(&o, 0, sizeof o);
            o.struct_size = sizeof o;
            if (k) { o.flags = GPTPS_SUBMIT_TIMEOUT_MS; o.timeout_ms = 1000; }
            reset();
            g_tries = g_pended = 0;
            CHECK(gptps_submit_ex(e, "burnpend", NULL, 0, &o, NULL) == GPTPS_OK);
            for (guard = 0; !g_pended && guard < 100; ++guard) CHECK(gptps_step(e, NULL) == GPTPS_OK);
            CHECK(g_pended == 1);
            CHECK(g_have_user == (g_hal != NULL));       /* attempt 1's FAILED had them */
            if (!k) CHECK(gptps_complete(e, g_tok, GPTPS_E_IO, NULL, 0) == GPTPS_OK);
            t0 = gptps_now_ms(NULL);
            while (!g_terminals && gptps_now_ms(NULL) - t0 < 20000u) CHECK(gptps_step(e, NULL) == GPTPS_OK);
            CHECK(g_terminals == 1 && !g_have_user && !g_have_sys);
            g_dl_seen = 0; g_dl_has_cpu = 0; g_dl_n = 99;
            CHECK(gptps_dead_letter_drain(e, on_dl, NULL) == 1);
            CHECK(g_dl_seen == 1 && !g_dl_has_cpu && g_dl_n == 0);
        }
    }

    /* back off: nothing again */
    CHECK(gptps_settings_set(e, "measure.inproc_cpu", "false") == GPTPS_OK);
    run_manual(e, "burn");
    CHECK(!g_have_user && !g_have_sys);
    gptps_shutdown(e);
}

/* 6 */
static void test_threaded(void)
{
    gptps *e = open_eng(0);
    gptps_handle h = 0;
    uint64_t t0;
    int n;
    if (!e) return;
    CHECK(gptps_settings_set(e, "measure.inproc_cpu", "true") == GPTPS_OK);
    reset();
    CHECK(gptps_submit(e, "burn", NULL, 0, &h) == GPTPS_OK);
    t0 = gptps_now_ms(NULL);
    for (;;) {                         /* reads the engine clock: a simulated HAL sees it */
        gptps_mutex_lock(g_m); n = g_terminals; gptps_mutex_unlock(g_m);
        if (n || gptps_now_ms(NULL) - t0 > 10000u) break;
    }
    gptps_shutdown(e);
    CHECK(g_terminals == 1);
    expect_burn();
}

int main(void)
{
    uint64_t u = 0, s = 0;
    g_m = gptps_mutex_create();
    if (!g_m) { printf("FAIL: no mutex\n"); return 1; }
    g_hal = gptps_hal_thread_cpu(&u, &s);
    printf("thread CPU: %s\n", g_hal ? g_hal : "not measurable on this HAL (checks that it stays absent)");
    test_manual();
    test_threaded();
    gptps_mutex_destroy(g_m);
    if (fails) { printf("%d failure(s)\n", fails); return 1; }
    printf("OK\n");
    return 0;
}
