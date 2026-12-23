/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_pause_perf.c - a dispatch pause (ABI 2.12, gptps_set_task_dispatch_paused) must
 * cost admission nothing per HELD item, and a resume must stay O(k log n).
 *
 * A complexity gate like tests/test_delayed_perf.c: it asserts on the SHAPE of a
 * curve, never on a rate. The design it guards: a paused type's queued work is moved
 * out of intake into a list of its own (src/engine.c, "the dispatch pause"). The
 * obvious alternative - leave it in intake and have the admission walk step over a
 * paused type's items - is O(held) per admission whenever the held work outranks the
 * rest, which is exactly when a pause is used: a high-priority lane stopped while its
 * downstream recovers. Every admission of every other type would re-read the whole
 * held backlog.
 *
 * Two shapes, MANUAL mode so every pass is one we asked for. Each runs the same work
 * twice: all of it in one engine, and dealt round-robin over PARTS engines, 1/PARTS
 * of it in each.
 *  1) admission past a held backlog: P items of a priority-100 type, then the type
 *     paused, then M items of a priority-0 type stepped through one by one (in the
 *     split run, the engines' steps in turn). Flat reads ~1.0 (the same M admissions,
 *     split); the walk, O(held) an admission, reads ~PARTS.
 *  2) the resume itself: n held items put back into an intake of n others. O(n log n)
 *     reads ~1.2 (log n against log n/PARTS); an ordered insert that walks, O(n) an
 *     item, reads ~PARTS.
 *
 * Why the same work split two ways and not p against 8p, or n against 2n: what n items
 * cost depends on where they live as well as on the code. An item is some 450 bytes
 * (tests/test_delayed_perf.c), so the 2n a resume was timed at reached 512,000 items,
 * some 230 MB, and on its way crossed every cache size there is. On a CI runner with
 * a 32 MB last-level cache, the doubling that steps out of it cost 3.1-3.5x with the
 * instructions run exactly doubled (tests/test_delayed_perf.c, tests/test_orch_perf.c)
 * - over the resume bar of 3.0 from a correct engine - and 8p held items pushed the
 * cold ones' handles and queue apart (1.3 here, where the cache is large). Split PARTS
 * ways the same items are in memory, made and touched in the same interleaved order,
 * so a cache costs both runs alike and the ratio is left with what the code does
 * with the size of the engine it works in.
 *
 * Timed in this thread's CPU time (now_ms). With 8 jobs on 2 cores the old gate, on
 * the wall clock and a resume sized to 10 ms, failed 9 runs in 20 from a correct
 * engine (resume ratios up to 21).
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

/* One engine against PARTS: flat (shape 1) reads ~1.0 and n log n (shape 2) ~1.2, a
 * walk ~PARTS. The bars sit between, with room either side. */
#define PARTS            16
#define MAX_PASS_RATIO   3.0
#define MAX_RESUME_RATIO 3.0

static gptps_status nop(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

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
    d.run = nop; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.name = "hot";  if (gptps_register_task(e, &d) != GPTPS_OK) { gptps_shutdown(e); return NULL; }
    d.name = "cold"; if (gptps_register_task(e, &d) != GPTPS_OK) { gptps_shutdown(e); return NULL; }
    if (gptps_set_task_priority(e, "hot", 100) != GPTPS_OK) { gptps_shutdown(e); return NULL; }
    return e;
}

/* `parts` engines, or 0 (none left open) */
static int open_n(gptps **e, int parts)
{
    int p;
    for (p = 0; p < parts; ++p)
        if (!(e[p] = open_manual())) {
            while (p-- > 0) gptps_shutdown(e[p]);
            ++fails;
            return 0;
        }
    return 1;
}

static void close_n(gptps **e, int parts)
{
    int p;
    for (p = 0; p < parts; ++p) gptps_shutdown(e[p]);
}

/* n items of `name`, dealt round-robin over the engines */
static int fill(gptps **e, int parts, const char *name, int n)
{
    int i;
    for (i = 0; i < n; ++i) if (gptps_submit(e[i % parts], name, NULL, 0, NULL) != GPTPS_OK) return 0;
    return 1;
}

/* ms to run m cold items, one step each, beside p held hot ones - all dealt over
 * `parts` engines, stepped in turn */
static double passes(int parts, int p, int m)
{
    gptps *e[PARTS];
    double t0, t;
    size_t ran = 0;
    int i, ok = 1;
    if (!open_n(e, parts)) return 0.0;
    if (!fill(e, parts, "hot", p)) ok = 0;
    for (i = 0; ok && i < parts; ++i)
        if (gptps_set_task_dispatch_paused(e[i], "hot", 1) != GPTPS_OK) ok = 0;
    if (!ok || !fill(e, parts, "cold", m)) { ++fails; close_n(e, parts); return 0.0; }
    t0 = now_ms();
    for (i = 0; i < m; ++i)
        if (gptps_step(e[i % parts], &ran) != GPTPS_OK || ran != 1) { ++fails; break; }
    t = now_ms() - t0;
    close_n(e, parts);
    return t;
}

/* ms to resume n held items into an intake holding n others, all dealt over `parts`
 * engines, `reps` times over */
static double resuming(int parts, int n, int reps)
{
    gptps *e[PARTS];
    double t = 0.0, t0;
    int i, r;
    for (r = 0; r < reps && !fails; ++r) {
        if (!open_n(e, parts)) return 0.0;
        /* one score and interleaved, so the held items go back between the others */
        for (i = 0; i < parts; ++i)
            if (gptps_set_task_priority(e[i], "hot", 0) != GPTPS_OK) ++fails;
        for (i = 0; i < n && !fails; ++i)
            if (gptps_submit(e[i % parts], "hot", NULL, 0, NULL) != GPTPS_OK ||
                gptps_submit(e[i % parts], "cold", NULL, 0, NULL) != GPTPS_OK) ++fails;
        for (i = 0; i < parts && !fails; ++i)
            if (gptps_set_task_dispatch_paused(e[i], "hot", 1) != GPTPS_OK) ++fails;
        if (!fails) {
            t0 = now_ms();
            for (i = 0; i < parts; ++i)
                if (gptps_set_task_dispatch_paused(e[i], "hot", 0) != GPTPS_OK) ++fails;
            t += now_ms() - t0;
        }
        close_n(e, parts);
    }
    return t;
}

typedef double (*measure_fn)(int parts, int a, int b);

/* PARTS engines (a) against one (b): best of three each, then confirm before failing -
 * a stall does not repeat, a walk is slow in every run. Not past twice the bar: that
 * is no stall. */
static double ratio_of(measure_fn f, int x, int y, double bar, double *pa, double *pb)
{
    double a = f(PARTS, x, y), b = fails ? 0.0 : f(1, x, y), r;
    int i;
    for (i = 0; i < 2 && !fails; ++i) {
        double a2 = f(PARTS, x, y), b2 = fails ? 0.0 : f(1, x, y);
        if (a2 < a) a = a2;
        if (!fails && b2 < b) b = b2;
    }
    r = (a > 0.0) ? b / a : 0.0;
    for (i = 0; i < 6 && r >= bar && r < 2.0 * bar && !fails; ++i) {
        double a2 = f(PARTS, x, y), b2 = fails ? 0.0 : f(1, x, y);
        printf("  over the bar (%.2f): measuring again - %.0fms / %.0fms\n", r, a2, b2);
        fflush(stdout);
        if (a2 < a) a = a2;
        if (!fails && b2 < b) b = b2;
        r = (a > 0.0) ? b / a : 0.0;
    }
    *pa = a; *pb = b;
    return r;
}

int main(void)
{
    int p = 16000, m = 2000, n = 500 * PARTS, reps = 1;
    double a, b, ratio;

    /* shape 1: enough cold items that the split run takes 50ms */
    for (;;) {
        a = passes(PARTS, p, m);
        if (fails) { printf("test_pause_perf: FAILED (engine error)\n"); return 1; }
        if (a >= 50.0 || m >= 1 << 20) break;
        m *= 2;
    }
    ratio = ratio_of(passes, p, m, MAX_PASS_RATIO, &a, &b);
    if (fails) { printf("test_pause_perf: FAILED (engine error)\n"); return 1; }
    printf("%d admissions beside %d held, in %d engines: %.0fms | in one: %.0fms | ratio %.2f (flat ~1.0, a walk ~%d)\n",
           m, p, PARTS, a, b, ratio, PARTS);
    CHECK(ratio < MAX_PASS_RATIO);
    if (ratio >= MAX_PASS_RATIO)
        printf("       admission looks linear in the held backlog - see \"the dispatch pause\" in src/engine.c\n");

    /* shape 2: grow n until the split resume takes 20ms - past 256,000 (512,000 items),
     * repeat instead. From a small n up, so that a resume gone quadratic stops the
     * growth early: started at 64,000, one engine's walk took 54 s a run. */
    for (;;) {
        a = resuming(PARTS, n, reps);
        if (fails) { printf("test_pause_perf: FAILED (engine error)\n"); return 1; }
        if (a >= 20.0 || reps >= 16) break;
        if (n < 256000) n *= 2; else reps *= 2;
    }
    ratio = ratio_of(resuming, n, reps, MAX_RESUME_RATIO, &a, &b);
    if (fails) { printf("test_pause_perf: FAILED (engine error)\n"); return 1; }
    printf("resume %d x%d in %d engines: %.1fms | in one: %.1fms | ratio %.2f (n log n ~1.2, a walk ~%d)\n",
           n, reps, PARTS, a, b, ratio, PARTS);
    CHECK(ratio < MAX_RESUME_RATIO);
    if (ratio >= MAX_RESUME_RATIO)
        printf("       a resume looks super-linear - see \"the dispatch pause\" in src/engine.c\n");

    printf("test_pause_perf: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
