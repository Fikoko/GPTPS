/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_delayed_perf.c - the delayed queue must cost a dispatcher pass nothing per
 * PARKED item, and parking must stay O(log d).
 *
 * A complexity gate like tests/test_cancel_perf.c: it asserts on the SHAPE of a
 * curve, never on a rate. The regression it exists for: every dispatcher pass walked
 * all of `delayed` to find what was due - and a pass runs on every submit, start,
 * completion and cancel. With d items parked (retries in backoff, REQUEUE cycles,
 * service restarts, DEFERred work, starts not yet come) every pass cost O(d), so an
 * engine with a backlog of parked work spent its time re-reading it. It is kept in
 * due order now (src/engine.c, "the delayed queue"): a pass with nothing due reads its
 * head and stops.
 *
 * Two shapes, MANUAL mode so nothing runs unless stepped and every pass is one we
 * asked for:
 *  1) passes over a parked backlog: park d items an hour out (GPTPS_SUBMIT_NOT_BEFORE,
 *     each its own due time), then time a fixed number of gptps_step calls, at d and at
 *     8d. Flat is 1.0; the old walk read ~8.
 *  2) parking itself: n start-later submits, each due EARLIER than every one before
 *     it - the worst case for a sorted list kept by walking - into one engine, and
 *     the same n dealt round-robin over PARTS engines, n/PARTS in each queue. Parking
 *     is O(log d) a submit, so the two read about the same (~1.0); a walk reads
 *     ~PARTS.
 *
 * Why shape 2 compares the same n split two ways and not n against 2n: what n items
 * cost depends on where they live as well as on the code. 64,000 parked items are some
 * 29 MB, which still fits a 32 MB last-level cache; 128,000 do not, and on a CI runner
 * with that cache each submit then waits for memory it did not wait for at 64,000 -
 * doubling n tripled the time (3.1-3.3) with the instructions run exactly doubled
 * (callgrind: 84M and 168M). Split PARTS ways the same n items are in memory, made
 * and touched in the same interleaved order, so a cache costs both runs alike and the
 * ratio is left with what the code does per item: the depth of the queue it parks in.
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
 * on a loaded runner, and the runs a ratio compares meet different ones: with 8 jobs
 * on 2 cores here, one run of shape 1 that lost the core read 50 ms at 8,000 steps,
 * stopped the sizing there - 1 ms of work - and its best of three still read 49 against
 * the bigger backlog's 1 (a ratio of 0.02: a gate that could not have failed; a stall
 * on the other side reads 50 and fails). CPU time leaves the wait out and counts what
 * the code did. Windows has no fine thread CPU clock (GetThreadTimes moves in ~15.6 ms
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

/* Shape 1: the d-independent pass is ~1.0 and the old walk read about 8 here; the
 * bar leaves room for a noisy runner while a walk cannot pass it. */
#define MAX_PASS_RATIO 2.5
/* Shape 2: one queue of n against PARTS of n/PARTS. O(log d) a park reads ~1.0 (the
 * log of the depth, 17 levels against 13, is a small part of a submit), a walk
 * ~PARTS: the bar sits between, with room either side. */
#define PARTS 16
#define MAX_PARK_RATIO 3.0

static gptps_status noop(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

static gptps *open_manual(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_task_def d;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK || !e) return NULL;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "n"; d.run = noop; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(e, &d) != GPTPS_OK) { gptps_shutdown(e); return NULL; }
    return e;
}

/* Park n items, dealt round-robin over the `parts` engines e[], the i-th due an hour
 * plus `stride` * i ms from now (a negative stride: each due before every one parked
 * before it, in its own engine as well). */
static int park(gptps **e, int parts, int n, int stride)
{
    gptps_submit_ext x;
    int i;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x;
    x.base.flags = GPTPS_SUBMIT_NOT_BEFORE;
    for (i = 0; i < n; ++i) {
        x.not_before_in_ms = (uint64_t)(3600000 + (long)stride * i + (stride < 0 ? (long)n * -stride : 0));
        if (gptps_submit_ex(e[i % parts], "n", NULL, 0, &x.base, NULL) != GPTPS_OK) return 0;
    }
    return 1;
}

/* ms that `steps` gptps_step calls take over d parked items */
static double passes(int d, int steps)
{
    gptps *e = open_manual();
    double t0, t;
    size_t ran = 0;
    int i;
    if (!e) { ++fails; return 0.0; }
    if (!park(&e, 1, d, 1)) { ++fails; gptps_shutdown(e); return 0.0; }
    t0 = now_ms();
    for (i = 0; i < steps; ++i)
        if (gptps_step(e, &ran) != GPTPS_OK || ran != 0) { ++fails; break; }
    t = now_ms() - t0;
    gptps_shutdown(e);
    return t;
}

/* ms that parking n items, each due before the last, takes `reps` times over: into
 * `parts` engines, n/parts each */
static double parking(int n, int parts, int reps)
{
    gptps *e[PARTS];
    double t = 0.0, t0;
    int p, r;
    for (r = 0; r < reps && !fails; ++r) {
        for (p = 0; p < parts; ++p)
            if (!(e[p] = open_manual())) { ++fails; parts = p; break; }
        if (!fails) {
            t0 = now_ms();
            if (!park(e, parts, n, -1)) ++fails;
            t += now_ms() - t0;
        }
        for (p = 0; p < parts; ++p) gptps_shutdown(e[p]);
    }
    return t;
}

int main(void)
{
    int d = 1000, steps = 2000, n = 1000 * PARTS, reps = 1, i;
    double a, b, ratio;

    /* shape 1: enough steps that the small backlog's run takes 50ms */
    for (;;) {
        a = passes(d, steps);
        if (fails) { printf("test_delayed_perf: FAILED (engine error)\n"); return 1; }
        if (a >= 50.0 || steps >= 1 << 22) break;
        steps *= 2;
    }
    b = passes(8 * d, steps);
    for (i = 0; i < 2 && !fails; ++i) {          /* best of three per size */
        double a2 = passes(d, steps), b2 = fails ? 0.0 : passes(8 * d, steps);
        if (a2 < a) a = a2;
        if (!fails && b2 < b) b = b2;
    }
    ratio = (a > 0.0) ? b / a : 0.0;
    /* Over the bar, confirm before failing: a stall does not repeat, a walk does. */
    for (i = 0; i < 6 && ratio >= MAX_PASS_RATIO && !fails; ++i) {
        double a2 = passes(d, steps), b2 = fails ? 0.0 : passes(8 * d, steps);
        printf("  over the bar (%.2f): measuring again - %.0fms / %.0fms\n", ratio, a2, b2);
        if (a2 < a) a = a2;
        if (!fails && b2 < b) b = b2;
        ratio = (a > 0.0) ? b / a : 0.0;
    }
    if (fails) { printf("test_delayed_perf: FAILED (engine error)\n"); return 1; }
    printf("%d steps over %d parked: %.0fms | over %d parked: %.0fms | ratio %.2f (flat ~1.0, a walk ~8)\n",
           steps, d, a, 8 * d, b, ratio);
    CHECK(ratio < MAX_PASS_RATIO);
    if (ratio >= MAX_PASS_RATIO)
        printf("       a pass looks linear in the parked backlog - see \"the delayed queue\" in src/engine.c\n");

    /* shape 2: grow n until the split run takes 50ms - past 128,000 items (some 58 MB),
     * repeat instead - then time the one queue. a is the split run, b the one queue. */
    for (;;) {
        a = parking(n, PARTS, reps);
        if (fails) { printf("test_delayed_perf: FAILED (engine error)\n"); return 1; }
        if (a >= 50.0 || reps >= 16) break;
        if (n < 128000) n *= 2; else reps *= 2;
    }
    b = parking(n, 1, reps);
    for (i = 0; i < 2 && !fails; ++i) {
        double a2 = parking(n, PARTS, reps), b2 = fails ? 0.0 : parking(n, 1, reps);
        if (a2 < a) a = a2;
        if (!fails && b2 < b) b = b2;
    }
    ratio = (a > 0.0) ? b / a : 0.0;
    /* (not past twice the bar: that is no stall) */
    for (i = 0; i < 6 && ratio >= MAX_PARK_RATIO && ratio < 2.0 * MAX_PARK_RATIO && !fails; ++i) {
        double a2 = parking(n, PARTS, reps), b2 = fails ? 0.0 : parking(n, 1, reps);
        printf("  over the bar (%.2f): measuring again - %.0fms / %.0fms\n", ratio, a2, b2);
        if (a2 < a) a = a2;
        if (!fails && b2 < b) b = b2;
        ratio = (a > 0.0) ? b / a : 0.0;
    }
    if (fails) { printf("test_delayed_perf: FAILED (engine error)\n"); return 1; }
    printf("park %d x%d in %d queues: %.0fms | in one: %.0fms | ratio %.2f (log d ~1.0, a walk ~%d)\n",
           n, reps, PARTS, a, b, ratio, PARTS);
    CHECK(ratio < MAX_PARK_RATIO);
    if (ratio >= MAX_PARK_RATIO)
        printf("       parking looks super-linear - see \"the delayed queue\" in src/engine.c\n");

    printf("test_delayed_perf: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
