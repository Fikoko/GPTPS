/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_orch_perf.c - a terminal event must cost gptps_orch O(1 + gates it touches),
 * not O(gates held).
 *
 * A complexity gate, not a benchmark: it asserts on the SHAPE of the curve. The
 * orchestrator used to walk every held gate, and every dependency of each, on every
 * terminal event in the engine - including the events no gate cared about - so a host
 * holding n gates while n other items finished paid O(n^2) on the engine's emit path.
 * With the reverse index (dependency -> waiting gates) an event looks its handle up
 * once.
 *
 * Each run holds n gates, each on its own dependency, then delivers n terminal events
 * that no gate names, then the n events that release them, one gate each (each release
 * submits into a MANUAL engine, which only queues it). It runs twice: once with all n
 * in one orchestrator, once dealt round-robin over PARTS orchestrators (each on its own
 * engine), n/PARTS gates in each. O(1 + k) an event reads the same either way (~1.0);
 * the old walk, O(gates held) an event, reads ~PARTS less what memory order saves a
 * walk of one list over PARTS interleaved ones - 7 here, well past the bar.
 *
 * Why the same n split two ways and not n against 2n: what n gates cost depends on
 * where they live as well as on the code. On a CI runner with a 32 MB last-level cache
 * 128,000 gates and their engine items still mostly fit and 256,000 do not, and
 * doubling n took 3.5x the time while the instructions run exactly doubled (callgrind:
 * 401M, 803M, 1612M for 64,000, 128,000, 256,000; the simulated cache misses grew
 * 2.3x a doubling past 64,000). Split PARTS ways the same n gates are in memory, made
 * and touched in the same interleaved order, so a cache costs both runs alike and the
 * ratio is left with what an event costs against the gates held where it lands.
 *
 * The add-on is compiled into this file so the events can be handed straight to its
 * observer: what is timed is the orchestrator, not the engine running items. Portable.
 *
 * Timed in this thread's CPU time (now_ms), not the engine's millisecond clock: that
 * is wall time, which a loaded runner's preemptions land in on one side or the other,
 * and on Windows it moves in ~15.6 ms ticks - a sixth of the 100 ms a run is sized
 * to, on each side of the ratio, and the sizing itself read off one such run.
 */
#include "../addons/gptps_orch.c"   /* defines _POSIX_C_SOURCE for clock_gettime */
#include <stdio.h>
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <time.h>
#endif

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

/* One orchestrator of n gates against PARTS of n/PARTS: O(1 + k) an event reads ~1.0,
 * a walk over the gates held ~PARTS. The bar sits between, with room either side. */
#define PARTS 16
#define MAX_RATIO 3.0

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

/* Handles no submit in this test reaches: the dependencies, and the unrelated events. */
#define DEP_BASE   ((gptps_handle)1 << 40)
#define OTHER_BASE ((gptps_handle)1 << 41)

static gptps_status noop(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

static void deliver(gptps_orch *o, gptps_handle h)
{
    gptps_event ev;
    memset(&ev, 0, sizeof ev);
    ev.struct_size = sizeof ev;
    ev.kind = GPTPS_EV_FINISHED;
    ev.handle = h;
    orch_obs(&ev, o);
}

/* An engine with an orchestrator on it, or 0 (and *e NULL) */
static gptps_orch *open_one(gptps **e)
{
    gptps_config cfg; gptps_task_def d; gptps_orch *o;
    *e = NULL;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, e) != GPTPS_OK || !*e) { *e = NULL; return NULL; }
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "n"; d.run = noop; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(*e, &d) != GPTPS_OK || !(o = gptps_orch_install(*e))) {
        gptps_shutdown(*e); *e = NULL; return NULL;
    }
    return o;
}

/* ms for n gates and 2n events, dealt round-robin over `parts` orchestrators */
static double run(int n, int parts)
{
    gptps *e[PARTS]; gptps_orch *o[PARTS];
    gptps_orch_spec s;
    double t0, dt;
    size_t held = 0;
    int i, p;

    for (p = 0; p < parts; ++p)
        if (!(o[p] = open_one(&e[p]))) { ++fails; parts = p; break; }
    if (fails) { for (p = 0; p < parts; ++p) { gptps_shutdown(e[p]); gptps_orch_close(o[p]); } return 0.0; }

    t0 = now_ms();
    memset(&s, 0, sizeof s);
    s.struct_size = sizeof s; s.task = "n"; s.ndeps = 1;
    for (i = 0; i < n && !fails; ++i) {
        gptps_handle dep = DEP_BASE + (gptps_handle)i;
        /* half the gates have ids (and a forward node once released), half are
         * gptps_orch_after's: both kinds are on the index */
        if (i & 1) { s.deps = &dep; if (gptps_orch_gate(o[i % parts], &s, NULL) != GPTPS_OK) ++fails; }
        else if (gptps_orch_after(o[i % parts], "n", NULL, 0, &dep, 1, NULL) != GPTPS_OK) ++fails;
    }
    for (i = 0; i < n; ++i) deliver(o[i % parts], OTHER_BASE + (gptps_handle)i);   /* nobody's dependency */
    for (p = 0; p < parts; ++p) held += gptps_orch_pending(o[p]);
    CHECK(held == (size_t)n);
    for (i = 0; i < n; ++i) deliver(o[i % parts], DEP_BASE + (gptps_handle)i);     /* each releases one */
    dt = now_ms() - t0;
    for (p = 0; p < parts; ++p) {
        CHECK(gptps_orch_pending(o[p]) == 0);
        gptps_shutdown(e[p]);
        gptps_orch_close(o[p]);
    }
    return dt;
}

int main(void)
{
    int n = 500 * PARTS, i;
    double a, b, ratio;

    /* grow n until the split run is long enough that clock noise cannot dominate; a
     * is the split run, b the one orchestrator */
    for (;;) {
        a = run(n, PARTS);
        if (fails) { printf("test_orch_perf: FAILED\n"); return 1; }
        if (a >= 100.0 || n >= 512000) break;
        n *= 2;
    }
    b = run(n, 1);
    /* best of three each, then confirm before failing (see test_admission_perf):
     * a stall does not repeat, a walk over every gate is slow in every run */
    for (i = 0; i < 2 && !fails; ++i) {
        double a2 = run(n, PARTS), b2 = run(n, 1);
        if (a2 < a) a = a2;
        if (b2 < b) b = b2;
    }
    ratio = (a > 0.0) ? b / a : 0.0;
    for (i = 0; i < 6 && ratio >= MAX_RATIO && ratio < 2.0 * MAX_RATIO && !fails; ++i) {
        double a2 = run(n, PARTS), b2 = run(n, 1);
        printf("  over the bar (%.2f): measuring again - %.0fms / %.0fms\n", ratio, a2, b2);
        fflush(stdout);
        if (a2 < a) a = a2;
        if (b2 < b) b = b2;
        ratio = (a > 0.0) ? b / a : 0.0;
    }
    if (fails) { printf("test_orch_perf: FAILED\n"); return 1; }
    printf("gates %d in %d orchestrators: %.0fms | in one: %.0fms | ratio %.2f (O(1 + k) ~1.0, a walk ~%d)\n",
           n, PARTS, a, b, ratio, PARTS);
    CHECK(ratio < MAX_RATIO);
    if (ratio >= MAX_RATIO)
        printf("       a terminal event looks O(gates held) - see the reverse index in addons/gptps_orch.c\n");
    printf("test_orch_perf: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
