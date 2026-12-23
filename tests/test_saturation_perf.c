/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_saturation_perf.c - admission stays LINEAR when memory, not slots, is what
 * binds. A complexity gate like test_admission_perf.c: it asserts on the SHAPE of
 * the curve, never on a rate.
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
 * Each shape runs the same n twice: all of it in one engine, and dealt round-robin
 * over PARTS engines, n/PARTS in each (the engines stepped in turn). Linear reads
 * ~1.0 (the same work, split); quadratic, O(intake) a pass, ~PARTS. MANUAL mode keeps
 * it deterministic and thread-free.
 *
 * Why the same n split two ways and not n against 2n: what n items cost depends on
 * where they live as well as on the code. An item is some 450 bytes
 * (tests/test_delayed_perf.c), so the 2n of shape 1 reached 160,000 items here (up
 * to 640,000 allowed) and crossed a last-level cache on the way: a correct engine read
 * 1.8-2.9 under load against a bar of 3.0, with quadratic at only 4. Split PARTS ways
 * the same items are in memory, made and touched in the same interleaved order, so a
 * cache costs both runs alike and the ratio is left with what a pass costs against
 * the intake it walks. Timed in this thread's CPU time (now_ms): on the wall clock a
 * run that lost the core stopped the sizing of shape 2 at 3 ms of work, and its ratio
 * read 30 from a correct engine.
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

/* This thread's CPU time in ms, on a fine clock. Wall time counts every preemption
 * on a loaded runner, and the two runs a ratio compares meet different ones (with 8
 * jobs on 2 cores, test_retry_perf's 3 ms runs read 40-49 ms on one side, and
 * test_delayed_perf's on the other). CPU time leaves the wait out and counts what the
 * code did. Windows has no fine thread CPU clock (GetThreadTimes moves in ~15.6 ms
 * ticks): the performance counter there. */
static double now_ms(void)
{
#if defined(_WIN32)
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec t;
#  if defined(CLOCK_THREAD_CPUTIME_ID)
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0)
        return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#  endif
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

/* One engine against PARTS: linear reads ~1.0, quadratic ~PARTS. The bar sits
 * between, with room either side. */
#define PARTS 16
#define MAX_RATIO 3.0

#define BUDGET 100u

/* the holders' tokens, one an engine, in the order the holders ran */
static gptps_completion g_tok[PARTS];
static int              g_have_tok;

static gptps_status noop(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

/* holds its memory after it returns, until the test completes it */
static gptps_status hold(gptps_ctx *c, void *u)
{
    (void)u;
    if (g_have_tok >= PARTS || gptps_complete_later(c, &g_tok[g_have_tok]) != GPTPS_OK) return GPTPS_E_TASK;
    ++g_have_tok;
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

/* `parts` engines, each with a holder that has run and holds `hmem` of BUDGET, "w"
 * items that need `wmem`, and - for shape 2 - "d" items of 10 that defer_d DEFERs;
 * or 0 (none left open) */
static int open_held(gptps **e, int parts, uint64_t hmem, uint64_t wmem, int with_d)
{
    size_t ran = 0;
    int p, ok = 1;
    for (p = 0; p < parts; ++p) e[p] = NULL;
    g_have_tok = 0;
    for (p = 0; p < parts && ok; ++p) {
        if (!(e[p] = open_manual())) { ok = 0; break; }
        if (!reg(e[p], "h", hold, hmem) || !reg(e[p], "w", noop, wmem) ||
            (with_d && (!reg(e[p], "d", noop, 10) || gptps_register_constraint(e[p], defer_d, NULL) != GPTPS_OK)) ||
            gptps_submit(e[p], "h", NULL, 0, NULL) != GPTPS_OK || gptps_step(e[p], &ran) != GPTPS_OK ||
            g_have_tok != p + 1) ok = 0;
    }
    if (!ok) {
        ++fails;
        for (p = 0; p < parts; ++p) if (e[p]) gptps_shutdown(e[p]);
    }
    return ok;
}

static void close_held(gptps **e, int parts)
{
    int p;
    for (p = 0; p < parts; ++p) gptps_shutdown(e[p]);
}

/* Shape 1: ms for n arrivals behind a holder of the whole budget, one step each,
 * and then their drain - dealt round-robin over `parts` engines. */
static double saturated(int n, int parts)
{
    gptps *e[PARTS];
    double t0, t;
    size_t ran = 0, total = 0, round;
    int i, p;
    if (!open_held(e, parts, BUDGET, BUDGET, 0)) return 0.0;
    t0 = now_ms();
    for (i = 0; i < n; ++i) {
        if (gptps_submit(e[i % parts], "w", NULL, 0, NULL) != GPTPS_OK) { ++fails; break; }
        if (gptps_step(e[i % parts], &ran) != GPTPS_OK || ran != 0) { ++fails; break; }   /* nothing fits */
    }
    for (p = 0; p < parts && !fails; ++p)
        if (gptps_complete(e[p], g_tok[p], GPTPS_OK, NULL, 0) != GPTPS_OK) ++fails;
    do {                                   /* the engines in turn, one step each */
        round = 0;
        for (p = 0; p < parts && !fails; ++p) {
            if (gptps_step(e[p], &ran) != GPTPS_OK) { ++fails; break; }
            round += ran;
        }
        total += round;
    } while (round && !fails);
    t = now_ms() - t0;
    if (!fails && total != (size_t)n) { printf("FAIL: drained %lu of %d\n", (unsigned long)total, n); ++fails; }
    close_held(e, parts);
    return t;
}

/* Shape 2: ms for one step of each of `parts` engines, in which their share of n
 * fitting items is DEFERred, queued behind their share of n that do not fit (the
 * holder has 60 of 100; each "w" needs 60, each "d" 10). */
static double deferred(int n, int parts)
{
    gptps *e[PARTS];
    double t0, t;
    size_t ran = 0;
    gptps_submit_options hi;
    gptps_engine_totals tot;
    uint64_t delayed = 0;
    int i, p;
    memset(&hi, 0, sizeof hi); hi.struct_size = sizeof hi;
    hi.flags = GPTPS_SUBMIT_PRIORITY; hi.priority = 10;   /* "w" ranks ahead of every "d" */
    if (!open_held(e, parts, 60, 60, 1)) return 0.0;
    for (i = 0; i < n && !fails; ++i)
        if (gptps_submit_ex(e[i % parts], "w", NULL, 0, &hi, NULL) != GPTPS_OK ||
            gptps_submit(e[i % parts], "d", NULL, 0, NULL) != GPTPS_OK) ++fails;
    t0 = now_ms();
    for (p = 0; p < parts && !fails; ++p)
        if (gptps_step(e[p], &ran) != GPTPS_OK || ran != 0) ++fails;
    t = now_ms() - t0;
    for (p = 0; p < parts && !fails; ++p) {
        memset(&tot, 0, sizeof tot); tot.struct_size = sizeof tot;
        CHECK(gptps_engine_counts(e[p], &tot) == GPTPS_OK);
        delayed += tot.delayed;
    }
    if (!fails) CHECK(delayed == (uint64_t)n);                /* every "d" deferred */
    for (p = 0; p < parts && !fails; ++p)
        if (gptps_complete(e[p], g_tok[p], GPTPS_OK, NULL, 0) != GPTPS_OK) ++fails;
    close_held(e, parts);
    return t;
}

/* PARTS engines (a) against one (b), sized up until the split run is long enough to
 * time, best of three each; then, over the bar, confirmed before failing: a stall
 * does not repeat, a walk is slow in every run. Not past twice the bar: that is no
 * stall. */
static void gate_shape(const char *what, double (*run)(int, int), int n, int n_max)
{
    double a, b, ratio;
    int i;
    for (;;) {
        a = run(n, PARTS);
        if (fails) return;
        if (a >= 50.0 || n >= n_max) break;
        n *= 2;
    }
    b = run(n, 1);
    for (i = 0; i < 2 && !fails; ++i) {
        double a2 = run(n, PARTS), b2 = fails ? 0.0 : run(n, 1);
        if (a2 < a) a = a2;
        if (!fails && b2 < b) b = b2;
    }
    ratio = (a > 0.0) ? b / a : 0.0;
    for (i = 0; i < 6 && ratio >= MAX_RATIO && ratio < 2.0 * MAX_RATIO && !fails; ++i) {
        double a2 = run(n, PARTS), b2 = fails ? 0.0 : run(n, 1);
        printf("  %s over the bar (%.2f): measuring again - %.1fms / %.1fms\n", what, ratio, a2, b2);
        fflush(stdout);
        if (a2 < a) a = a2;
        if (!fails && b2 < b) b = b2;
        ratio = (a > 0.0) ? b / a : 0.0;
    }
    if (fails) return;
    printf("%s: n=%d in %d engines %.1fms | in one %.1fms | ratio %.2f (linear ~1.0, quadratic ~%d)\n",
           what, n, PARTS, a, b, ratio, PARTS);
    CHECK(a > 0.0 && ratio < MAX_RATIO);
    if (ratio >= MAX_RATIO)
        printf("       super-linear - see \"the admission memo\" in src/engine.c\n");
}

static void gate(const char *what, double (*run)(int, int), int n, int n_max)
{
    int before = fails;
    fails = 0;              /* each shape on its own: the runs stop at the first failure */
    gate_shape(what, run, n, n_max);
    fails += before;
}

int main(void)
{
    gate("saturated by memory", saturated, 128 * PARTS, 640000);
    gate("DEFER run behind items that do not fit", deferred, 128 * PARTS, 640000);
    printf("test_saturation_perf: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
