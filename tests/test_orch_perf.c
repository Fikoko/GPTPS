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
 * submits into a MANUAL engine, which only queues it). Doubling n must roughly double
 * the time (~2); the old walk shows ~4.
 *
 * The add-on is compiled into this file so the events can be handed straight to its
 * observer: what is timed is the orchestrator, not the engine running items. Portable.
 */
#include "../addons/gptps_orch.c"
#include "gptps_hal.h"   /* the engine's own monotonic clock */
#include <stdio.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

/* Linear is 2.0 and quadratic 4.0: the bar sits between, as in test_admission_perf. */
#define MAX_RATIO 3.0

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

static double run(int n)
{
    gptps_config cfg; gptps *e = NULL; gptps_task_def d; gptps_orch *o;
    gptps_orch_spec s;
    uint64_t t0;
    double dt;
    int i;

    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK || !e) { ++fails; return 0.0; }
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "n"; d.run = noop; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(e, &d) != GPTPS_OK) { ++fails; gptps_shutdown(e); return 0.0; }
    o = gptps_orch_install(e);
    if (!o) { ++fails; gptps_shutdown(e); return 0.0; }

    t0 = gptps_hal_monotonic_ms();
    memset(&s, 0, sizeof s);
    s.struct_size = sizeof s; s.task = "n"; s.ndeps = 1;
    for (i = 0; i < n && !fails; ++i) {
        gptps_handle dep = DEP_BASE + (gptps_handle)i;
        /* half the gates have ids (and a forward node once released), half are
         * gptps_orch_after's: both kinds are on the index */
        if (i & 1) { s.deps = &dep; if (gptps_orch_gate(o, &s, NULL) != GPTPS_OK) ++fails; }
        else if (gptps_orch_after(o, "n", NULL, 0, &dep, 1, NULL) != GPTPS_OK) ++fails;
    }
    for (i = 0; i < n; ++i) deliver(o, OTHER_BASE + (gptps_handle)i);   /* nobody's dependency */
    CHECK(gptps_orch_pending(o) == (size_t)n);
    for (i = 0; i < n; ++i) deliver(o, DEP_BASE + (gptps_handle)i);     /* each releases one */
    dt = (double)(gptps_hal_monotonic_ms() - t0);
    CHECK(gptps_orch_pending(o) == 0);
    gptps_shutdown(e);
    gptps_orch_close(o);
    return dt;
}

int main(void)
{
    int n = 4000, i;
    double a, b, ratio;

    /* grow n until the smaller run is long enough that clock noise cannot dominate */
    for (;;) {
        a = run(n);
        if (fails) { printf("test_orch_perf: FAILED\n"); return 1; }
        if (a >= 100.0 || n >= 512000) break;
        n *= 2;
    }
    b = run(2 * n);
    /* best of three per size, then confirm before failing (see test_admission_perf):
     * a stall does not repeat, a walk over every gate is slow in every run */
    for (i = 0; i < 2 && !fails; ++i) {
        double a2 = run(n), b2 = run(2 * n);
        if (a2 < a) a = a2;
        if (b2 < b) b = b2;
    }
    ratio = (a > 0.0) ? b / a : 0.0;
    for (i = 0; i < 6 && ratio >= MAX_RATIO && ratio < 2.0 * MAX_RATIO && !fails; ++i) {
        double a2 = run(n), b2 = run(2 * n);
        printf("  over the bar (%.2f): measuring again - %.0fms / %.0fms\n", ratio, a2, b2);
        fflush(stdout);
        if (a2 < a) a = a2;
        if (b2 < b) b = b2;
        ratio = (a > 0.0) ? b / a : 0.0;
    }
    if (fails) { printf("test_orch_perf: FAILED\n"); return 1; }
    printf("gates %d: %.0fms | gates %d: %.0fms | ratio %.2f (linear ~2.0, quadratic ~4.0)\n",
           n, a, 2 * n, b, ratio);
    CHECK(ratio < MAX_RATIO);
    if (ratio >= MAX_RATIO)
        printf("       a terminal event looks O(gates held) - see the reverse index in addons/gptps_orch.c\n");
    printf("test_orch_perf: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
