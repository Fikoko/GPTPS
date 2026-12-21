/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_saturation_perf.c - admission stays LINEAR when memory, not slots, is what
 * binds. A complexity gate like test_admission_perf.c: it asserts on the SHAPE of
 * the curve (n against 2n), never on a rate.
 *
 * test_admission_perf.c drains a queue whose head always fits, the case admission
 * was built to make O(1). These are the shapes it does not reach, where the first
 * item that fits is deep in intake or absent, so every pass used to walk the queue:
 *
 *  1) saturated by memory: one item pending (gptps_complete_later) holds the whole
 *     memory budget, and n more that each need all of it arrive one step at a time,
 *     then the holder completes and the n drain one by one. Every step's pass used to
 *     walk all of intake to find nothing fits - O(n) a submit and O(n) a completion,
 *     quadratic in all (80k items took 4.2 s of dispatcher time). The admission memo
 *     makes each pass O(1) ("the admission memo" in src/engine.c).
 *  2) a constraint DEFERring a run of n fitting items queued behind n that do not
 *     fit, in one step: the walk restarted from the head after each DEFER, O(n) each,
 *     and now resumes where it stood.
 *
 * MANUAL mode keeps it deterministic and thread-free. Linear reads ~2; quadratic ~4.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <time.h>
#endif

/* A fine clock of its own, as in delayed_perf: the engine's millisecond one is too
 * coarse on Windows for a ratio. */
static double now_ms(void)
{
#if defined(_WIN32)
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

/* Linear is 2.0, quadratic 4.0; the bar sits between, as in admission_perf. */
#define MAX_RATIO 3.0

#define BUDGET 100u

static gptps_completion g_tok;
static int              g_have_tok;

static gptps_status noop(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

/* holds its memory after it returns, until the test completes it */
static gptps_status hold(gptps_ctx *c, void *u)
{
    (void)u;
    if (gptps_complete_later(c, &g_tok) != GPTPS_OK) return GPTPS_E_TASK;
    g_have_tok = 1;
    return GPTPS_PENDING;
}

/* DEFERs every item of type "d" for an hour: none comes back during the timing */
static gptps_admit_decision defer_d(const gptps_constraint_input *in, uint32_t *retry_after, void *u)
{
    (void)u;
    if (strcmp(in->task_name, "d") != 0) return GPTPS_ADMIT;
    *retry_after = 3600000u;
    return GPTPS_DEFER;
}

static int reg(gptps *e, const char *name, gptps_run_fn fn, uint64_t mem)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_cost.mem_bytes = mem;
    d.default_policy.struct_size = sizeof d.default_policy;
    return gptps_register_task(e, &d) == GPTPS_OK;
}

static gptps *open_manual(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 4;   /* slots to spare: memory is what binds */
    cfg.limits.max_memory_bytes = BUDGET;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK || !e) return NULL;
    return e;
}

/* Shape 1: ms for n arrivals behind a holder of the whole budget, one step each,
 * and then their drain. */
static double saturated(int n)
{
    gptps *e = open_manual();
    double t0, t;
    size_t ran = 0, total = 0;
    int i;
    if (!e) { ++fails; return 0.0; }
    if (!reg(e, "h", hold, BUDGET) || !reg(e, "w", noop, BUDGET)) { ++fails; gptps_shutdown(e); return 0.0; }
    g_have_tok = 0;
    if (gptps_submit(e, "h", NULL, 0, NULL) != GPTPS_OK || gptps_step(e, &ran) != GPTPS_OK || !g_have_tok) {
        ++fails; gptps_shutdown(e); return 0.0;
    }
    t0 = now_ms();
    for (i = 0; i < n; ++i) {
        if (gptps_submit(e, "w", NULL, 0, NULL) != GPTPS_OK) { ++fails; break; }
        if (gptps_step(e, &ran) != GPTPS_OK || ran != 0) { ++fails; break; }   /* nothing fits */
    }
    if (gptps_complete(e, g_tok, GPTPS_OK, NULL, 0) != GPTPS_OK) ++fails;
    while (!fails && gptps_step(e, &ran) == GPTPS_OK && ran) total += ran;
    t = now_ms() - t0;
    if (!fails && total != (size_t)n) { printf("FAIL: drained %lu of %d\n", (unsigned long)total, n); ++fails; }
    gptps_shutdown(e);
    return t;
}

/* Shape 2: ms for one step in which n fitting items are DEFERred, queued behind n
 * that do not fit (the holder has 60 of 100; each "b" needs 60, each "d" 10). */
static double deferred(int n)
{
    gptps *e = open_manual();
    double t0, t;
    size_t ran = 0;
    gptps_submit_options hi;
    int i;
    memset(&hi, 0, sizeof hi); hi.struct_size = sizeof hi;
    hi.flags = GPTPS_SUBMIT_PRIORITY; hi.priority = 10;   /* "b" ranks ahead of every "d" */
    if (!e) { ++fails; return 0.0; }
    if (!reg(e, "h", hold, 60) || !reg(e, "b", noop, 60) || !reg(e, "d", noop, 10) ||
        gptps_register_constraint(e, defer_d, NULL) != GPTPS_OK) { ++fails; gptps_shutdown(e); return 0.0; }
    g_have_tok = 0;
    if (gptps_submit(e, "h", NULL, 0, NULL) != GPTPS_OK || gptps_step(e, &ran) != GPTPS_OK || !g_have_tok) {
        ++fails; gptps_shutdown(e); return 0.0;
    }
    for (i = 0; i < n && !fails; ++i)
        if (gptps_submit_ex(e, "b", NULL, 0, &hi, NULL) != GPTPS_OK || gptps_submit(e, "d", NULL, 0, NULL) != GPTPS_OK) ++fails;
    t0 = now_ms();
    if (!fails && (gptps_step(e, &ran) != GPTPS_OK || ran != 0)) ++fails;
    t = now_ms() - t0;
    {   gptps_engine_totals tot;
        memset(&tot, 0, sizeof tot); tot.struct_size = sizeof tot;
        CHECK(gptps_engine_counts(e, &tot) == GPTPS_OK && tot.delayed == (uint64_t)n);   /* every "d" deferred */
    }
    if (gptps_complete(e, g_tok, GPTPS_OK, NULL, 0) != GPTPS_OK) ++fails;
    gptps_shutdown(e);
    return t;
}

/* n against 2n, best of three, sized up until the small run is long enough to time;
 * confirmed before failing, as in admission_perf. */
static void gate_shape(const char *what, double (*run)(int), int n, int n_max)
{
    double a, b, ratio;
    int i;
    for (;;) {
        a = run(n);
        if (fails) return;
        if (a >= 60.0 || n >= n_max) break;
        n *= 2;
    }
    b = run(2 * n);
    for (i = 0; i < 2 && !fails; ++i) {
        double a2 = run(n), b2 = fails ? 0.0 : run(2 * n);
        if (a2 < a) a = a2;
        if (b2 < b) b = b2;
    }
    ratio = (a > 0.0) ? b / a : 0.0;
    for (i = 0; i < 6 && ratio >= MAX_RATIO && ratio < 2.0 * MAX_RATIO && !fails; ++i) {
        double a2 = run(n), b2 = fails ? 0.0 : run(2 * n);
        printf("  %s over the bar (%.2f): measuring again - %.1fms / %.1fms\n", what, ratio, a2, b2);
        fflush(stdout);
        if (a2 < a) a = a2;
        if (b2 < b) b = b2;
        ratio = (a > 0.0) ? b / a : 0.0;
    }
    if (fails) return;
    printf("%s: n=%d %.1fms | 2n %.1fms | ratio %.2f (linear ~2.0, quadratic ~4.0)\n", what, n, a, b, ratio);
    CHECK(ratio < MAX_RATIO);
    if (ratio >= MAX_RATIO)
        printf("       super-linear - see \"the admission memo\" in src/engine.c\n");
}

static void gate(const char *what, double (*run)(int), int n, int n_max)
{
    int before = fails;
    fails = 0;              /* each shape on its own: the runs stop at the first failure */
    gate_shape(what, run, n, n_max);
    fails += before;
}

int main(void)
{
    gate("saturated by memory", saturated, 5000, 320000);
    gate("DEFER run behind items that do not fit", deferred, 5000, 320000);
    printf("test_saturation_perf: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
