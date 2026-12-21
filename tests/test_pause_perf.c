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
 * Two shapes, MANUAL mode so every pass is one we asked for:
 *  1) admission past a held backlog: p items of a priority-100 type, then the type
 *     paused, then m items of a priority-0 type stepped through one by one, at p and
 *     8p. Flat is 1.0; the walk would read ~8.
 *  2) the resume itself: n held items put back into an intake of n others, at n and
 *     2n. O(n log n) reads ~2.1; an ordered insert that walks would read ~4.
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

#define MAX_PASS_RATIO   2.5   /* shape 1: flat ~1.0, a walk ~8 */
#define MAX_RESUME_RATIO 3.0   /* shape 2: n log n ~2.1, a walk ~4 */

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

static int fill(gptps *e, const char *name, int n)
{
    int i;
    for (i = 0; i < n; ++i) if (gptps_submit(e, name, NULL, 0, NULL) != GPTPS_OK) return 0;
    return 1;
}

/* ms to run m cold items, one step each, beside p held hot ones */
static double passes(int p, int m)
{
    gptps *e = open_manual();
    double t0, t;
    size_t ran = 0;
    int i;
    if (!e) { ++fails; return 0.0; }
    if (!fill(e, "hot", p) || gptps_set_task_dispatch_paused(e, "hot", 1) != GPTPS_OK ||
        !fill(e, "cold", m)) { ++fails; gptps_shutdown(e); return 0.0; }
    t0 = now_ms();
    for (i = 0; i < m; ++i)
        if (gptps_step(e, &ran) != GPTPS_OK || ran != 1) { ++fails; break; }
    t = now_ms() - t0;
    gptps_shutdown(e);
    return t;
}

/* ms to resume n held items into an intake holding n others */
static double resuming(int n)
{
    gptps *e = open_manual();
    double t0, t;
    if (!e) { ++fails; return 0.0; }
    /* one score and interleaved, so the held items go back between the others */
    if (gptps_set_task_priority(e, "hot", 0) != GPTPS_OK) { ++fails; gptps_shutdown(e); return 0.0; }
    {   int i;
        for (i = 0; i < n; ++i)
            if (gptps_submit(e, "hot", NULL, 0, NULL) != GPTPS_OK ||
                gptps_submit(e, "cold", NULL, 0, NULL) != GPTPS_OK) { ++fails; gptps_shutdown(e); return 0.0; }
    }
    if (gptps_set_task_dispatch_paused(e, "hot", 1) != GPTPS_OK) { ++fails; gptps_shutdown(e); return 0.0; }
    t0 = now_ms();
    if (gptps_set_task_dispatch_paused(e, "hot", 0) != GPTPS_OK) ++fails;
    t = now_ms() - t0;
    gptps_shutdown(e);
    return t;
}

typedef double (*measure_fn)(int a, int b);
static double m_passes(int p, int m)  { return passes(p, m); }
static double m_resume(int n, int u)  { (void)u; return resuming(n); }

/* best of three at each size, then confirm before failing: a stall does not repeat */
static double ratio_of(measure_fn f, int small, int big, int arg, double bar, double *pa, double *pb)
{
    double a = f(small, arg), b = fails ? 0.0 : f(big, arg), r;
    int i;
    for (i = 0; i < 2 && !fails; ++i) {
        double a2 = f(small, arg), b2 = fails ? 0.0 : f(big, arg);
        if (a2 < a) a = a2;
        if (!fails && b2 < b) b = b2;
    }
    r = (a > 0.0) ? b / a : 0.0;
    for (i = 0; i < 6 && r >= bar && !fails; ++i) {
        double a2 = f(small, arg), b2 = fails ? 0.0 : f(big, arg);
        printf("  over the bar (%.2f): measuring again - %.0fms / %.0fms\n", r, a2, b2);
        if (a2 < a) a = a2;
        if (!fails && b2 < b) b = b2;
        r = (a > 0.0) ? b / a : 0.0;
    }
    *pa = a; *pb = b;
    return r;
}

int main(void)
{
    int p = 2000, m = 2000, n = 4000;
    double a, b, ratio;

    /* shape 1: enough cold items that the small backlog's run takes 30ms */
    for (;;) {
        a = passes(p, m);
        if (fails) { printf("test_pause_perf: FAILED (engine error)\n"); return 1; }
        if (a >= 30.0 || m >= 1 << 20) break;
        m *= 2;
    }
    ratio = ratio_of(m_passes, p, 8 * p, m, MAX_PASS_RATIO, &a, &b);
    if (fails) { printf("test_pause_perf: FAILED (engine error)\n"); return 1; }
    printf("%d admissions beside %d held: %.0fms | beside %d held: %.0fms | ratio %.2f (flat ~1.0, a walk ~8)\n",
           m, p, a, 8 * p, b, ratio);
    CHECK(ratio < MAX_PASS_RATIO);
    if (ratio >= MAX_PASS_RATIO)
        printf("       admission looks linear in the held backlog - see \"the dispatch pause\" in src/engine.c\n");

    /* shape 2: grow n until the smaller resume takes 10ms */
    for (;;) {
        a = resuming(n);
        if (fails) { printf("test_pause_perf: FAILED (engine error)\n"); return 1; }
        if (a >= 10.0 || n >= 256000) break;
        n *= 2;
    }
    ratio = ratio_of(m_resume, n, 2 * n, 0, MAX_RESUME_RATIO, &a, &b);
    if (fails) { printf("test_pause_perf: FAILED (engine error)\n"); return 1; }
    printf("resume %d: %.1fms | resume %d: %.1fms | ratio %.2f (n log n ~2.1, a walk ~4.0)\n",
           n, a, 2 * n, b, ratio);
    CHECK(ratio < MAX_RESUME_RATIO);
    if (ratio >= MAX_RESUME_RATIO)
        printf("       a resume looks super-linear - see \"the dispatch pause\" in src/engine.c\n");

    printf("test_pause_perf: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
