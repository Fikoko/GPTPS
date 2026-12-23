/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_control_plane.c - ABI 2.12's control plane: a per-type dispatch pause
 * (gptps_set_task_dispatch_paused), the per-type intake cap (gptps_task_def.max_queued,
 * tasks.<name>.max_queued), a sweep of one type's items (gptps_cancel_task_items) and
 * where an item is and why it waits (gptps_item_state).
 *
 *  1) pause: a paused type's queued work stays queued, counted as queued and paused,
 *     and takes new submits; the other type runs; work already admitted is not
 *     pulled back; a resume runs the held work in its submission order, the late
 *     submits after it;
 *  2) the reasons, THREADED, with tasks held open: MEMORY, RESOURCE, RESERVED (the
 *     starvation guard reserving for a big item), PAUSED - and pausing the big item's
 *     type lifts the reservation, so the small work behind it starts: a paused type
 *     blocks no other - then SLOTS, and the resumed item back in line;
 *  3) the waiting reasons, MANUAL: NOT_BEFORE, BACKOFF, DEFERRED, RUNNING (admitted
 *     for the next step), SLOTS, GONE and the argument errors;
 *  4) the intake cap: from the def and from the setting, refusing with GPTPS_E_FULL,
 *     counting held and parked work, per type only, reported in gptps_task_info;
 *  5) gptps_cancel_task_items: queued, parked and held items each end with one
 *     FAILED / GPTPS_E_CANCELLED, the other type untouched, the count returned;
 *     GPTPS_CANCEL_RUNNING stops running work too (THREADED);
 *  6) shutdown with held work: MANUAL shutdown_ex hands it back as dead letters
 *     (DEAD_LETTERED / GPTPS_E_SHUTDOWN, flagged); THREADED with no grace bound
 *     returns at once rather than waiting for a resume that cannot come;
 *  7) removal: a THREADED DRAIN of a paused type resumes it and drains; MANUAL DRAIN
 *     is busy, CANCEL ends the held work;
 *  8) a resume starts held work at once (THREADED: no wait for a timer).
 * Every handle reaches exactly one terminal event throughout (per-handle ledger).
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#  include <windows.h>
#endif

static void sleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u); ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0) { }
#endif
}

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

/* Per-handle terminal ledger: handles are small and engine-local, each engine starts
 * over (reset()). */
#define HMAX 4096
static int g_term[HMAX];             /* terminal events per handle */
static int g_kind[HMAX];             /* the last terminal event's kind */
static int g_status[HMAX];           /* ... and status */
static int g_order[256];             /* payload byte of each run, in run order */
static int g_n;
static int g_gate;                   /* blocking bodies wait while this is 0 */
static int g_dl_back;                /* dead letters handed back by shutdown_ex */

/* Read what the event callback and bodies write from other threads (THREADED) */
#define TERM(h)   __atomic_load_n(&g_term[(h)], __ATOMIC_SEQ_CST)
#define KIND(h)   __atomic_load_n(&g_kind[(h)], __ATOMIC_SEQ_CST)
#define STATUS(h) __atomic_load_n(&g_status[(h)], __ATOMIC_SEQ_CST)
#define N_RAN()   __atomic_load_n(&g_n, __ATOMIC_SEQ_CST)
#define DL_BACK() __atomic_load_n(&g_dl_back, __ATOMIC_SEQ_CST)
#define ORD(i)    __atomic_load_n(&g_order[(i)], __ATOMIC_SEQ_CST)

static void reset(void)
{
    memset(g_term, 0, sizeof g_term); memset(g_kind, 0, sizeof g_kind);
    memset(g_status, 0, sizeof g_status); memset(g_order, 0, sizeof g_order);
    g_n = 0; g_gate = 0; g_dl_back = 0;
}

static void on_event(const gptps_event *ev, void *ud)
{
    int terminal = 0;
    (void)ud;
    switch (ev->kind) {
    case GPTPS_EV_FINISHED: case GPTPS_EV_DROPPED: case GPTPS_EV_DEAD_LETTERED: terminal = 1; break;
    case GPTPS_EV_FAILED: terminal = (ev->status == GPTPS_E_CANCELLED); break;
    default: break;
    }
    if (terminal && ev->handle < HMAX) {
        __atomic_store_n(&g_kind[ev->handle], (int)ev->kind, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_status[ev->handle], (int)ev->status, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&g_term[ev->handle], 1, __ATOMIC_SEQ_CST);
    }
}

static gptps_status job(gptps_ctx *c, void *u)
{
    size_t len;
    const unsigned char *p = (const unsigned char *)gptps_payload(c, &len);
    int k = __atomic_fetch_add(&g_n, 1, __ATOMIC_SEQ_CST);
    (void)u;
    if (k < 256) __atomic_store_n(&g_order[k], (p && len) ? (int)p[0] : -1, __ATOMIC_SEQ_CST);
    return GPTPS_OK;
}

static gptps_status failing(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_E_TASK; }

/* Held open until g_gate, or until cancelled. The clock call keeps a busy loop visible
 * to the simulated HAL (docs/HAL.md). */
static gptps_status blocker(gptps_ctx *c, void *u)
{
    (void)u;
    while (!__atomic_load_n(&g_gate, __ATOMIC_SEQ_CST)) {
        if (gptps_is_cancelled(c)) return GPTPS_E_CANCELLED;
        (void)gptps_now_ms(NULL);
        sleep_ms(2);
    }
    return GPTPS_OK;
}

static gptps *open_engine(int manual, uint32_t conc, uint64_t mem)
{
    gptps_config cfg;
    gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc;
    cfg.limits.max_memory_bytes = mem;
    cfg.mode = manual ? GPTPS_RUN_MANUAL : GPTPS_RUN_THREADED;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK || !e) return NULL;
    gptps_set_event_cb(e, on_event, NULL);
    reset();
    return e;
}

static int reg(gptps *e, const char *name, gptps_run_fn fn, uint64_t mem, uint64_t max_queued)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_cost.mem_bytes = mem;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.max_queued = max_queued;
    return gptps_register_task(e, &d) == GPTPS_OK;
}

static gptps_handle sub(gptps *e, const char *name, int tag)
{
    gptps_handle h = 0;
    unsigned char p = (unsigned char)tag;
    if (gptps_submit(e, name, &p, 1, &h) != GPTPS_OK) return 0;
    return h;
}

static void step_all(gptps *e, int limit)
{
    size_t ran = 1;
    while (limit-- > 0 && ran) CHECK(gptps_step(e, &ran) == GPTPS_OK);
}

static int task_row(gptps *e, const char *name, gptps_task_info *out)
{
    size_t i, n = gptps_task_count(e);
    for (i = 0; i < n; ++i) {
        memset(out, 0, sizeof *out); out->struct_size = sizeof *out;
        if (gptps_task_get_info(e, i, out) == GPTPS_OK && strcmp(out->name_copy, name) == 0) return 1;
    }
    return 0;
}

static gptps_engine_totals totals(gptps *e)
{
    gptps_engine_totals t;
    memset(&t, 0, sizeof t); t.struct_size = sizeof t;
    CHECK(gptps_engine_counts(e, &t) == GPTPS_OK);
    return t;
}

static int phase_of(gptps *e, gptps_handle h, gptps_wait_reason *why)
{
    gptps_item_phase ph = GPTPS_ITEM_GONE;
    (void)gptps_item_state(e, h, &ph, why);
    return (int)ph;
}

/* THREADED: wait up to 3 s for an item to reach `phase` (and `why`, unless -1). */
static int wait_state(gptps *e, gptps_handle h, int phase, int why)
{
    int k;
    for (k = 0; k < 1500; ++k) {
        gptps_wait_reason w = GPTPS_WAIT_NONE;
        if (phase_of(e, h, &w) == phase && (why < 0 || (int)w == why)) return 1;
        sleep_ms(2);
    }
    return 0;
}

static int wait_terms(gptps_handle first, gptps_handle last)
{
    int k;
    for (k = 0; k < 2500; ++k) {
        gptps_handle h;
        int all = 1;
        for (h = first; h <= last; ++h) if (h < HMAX && __atomic_load_n(&g_term[h], __ATOMIC_SEQ_CST) < 1) all = 0;
        if (all) return 1;
        sleep_ms(2);
    }
    return 0;
}

/* exactly one terminal event for every handle in [first, last] */
static void check_ledger(gptps_handle first, gptps_handle last)
{
    gptps_handle h;
    for (h = first; h <= last && h < HMAX; ++h)
        if (TERM(h) != 1) { printf("  handle %llu: %d terminal events\n", (unsigned long long)h, TERM(h)); CHECK(TERM(h) == 1); }
}

static void case_pause_order(void)
{
    gptps *e = open_engine(1, 1, 0);
    gptps_handle h[8];
    gptps_task_info ti;
    gptps_engine_totals t;
    gptps_wait_reason why = GPTPS_WAIT_NONE;
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "a", job, 0, 0) && reg(e, "b", job, 0, 0));
    h[0] = sub(e, "a", 1); h[1] = sub(e, "a", 2); h[2] = sub(e, "a", 3);
    h[3] = sub(e, "b", 11); h[4] = sub(e, "b", 12);
    CHECK(gptps_set_task_dispatch_paused(e, "a", 1) == GPTPS_OK);
    CHECK(gptps_set_task_dispatch_paused(e, "a", 1) == GPTPS_OK);        /* idempotent */
    CHECK(task_row(e, "a", &ti) && ti.dispatch_paused == 1 && ti.queued == 3 && ti.enabled == 1);
    CHECK(task_row(e, "b", &ti) && ti.dispatch_paused == 0 && ti.queued == 2);
    t = totals(e);
    CHECK(t.queued == 5 && t.paused == 3 && t.delayed == 0);
    CHECK(phase_of(e, h[0], &why) == GPTPS_ITEM_QUEUED && why == GPTPS_WAIT_PAUSED);
    h[5] = sub(e, "a", 4);                                              /* still accepted */
    CHECK(h[5] != 0);
    CHECK(phase_of(e, h[5], &why) == GPTPS_ITEM_QUEUED && why == GPTPS_WAIT_PAUSED);
    step_all(e, 50);
    CHECK(N_RAN() == 2 && ORD(0) == 11 && ORD(1) == 12);            /* only b ran */
    CHECK(task_row(e, "a", &ti) && ti.queued == 4);
    CHECK(totals(e).paused == 4);
    CHECK(gptps_set_task_dispatch_paused(e, "a", 0) == GPTPS_OK);
    CHECK(task_row(e, "a", &ti) && ti.dispatch_paused == 0 && ti.queued == 4);
    CHECK(totals(e).paused == 0);
    step_all(e, 50);
    CHECK(N_RAN() == 6);
    CHECK(ORD(2) == 1 && ORD(3) == 2 && ORD(4) == 3 && ORD(5) == 4);
    check_ledger(h[0], h[5]);
    CHECK(gptps_set_task_dispatch_paused(e, "nope", 1) == GPTPS_E_NOTFOUND);
    CHECK(gptps_set_task_dispatch_paused(NULL, "a", 1) == GPTPS_E_INVAL);
    CHECK(gptps_set_task_dispatch_paused(e, NULL, 1) == GPTPS_E_INVAL);
    gptps_shutdown(e);

    /* What is already admitted runs: MANUAL admits the next item for the next step,
     * and a pause does not pull it back. Equal scores interleave by submission, and a
     * resume puts held work back where it was, not behind what came meanwhile. */
    e = open_engine(1, 1, 0);
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "a", job, 0, 0) && reg(e, "b", job, 0, 0));
    h[0] = sub(e, "a", 1); h[1] = sub(e, "a", 2); h[2] = sub(e, "b", 21); h[3] = sub(e, "a", 3);
    {   size_t ran = 0;
        CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1 && ORD(0) == 1);
    }
    CHECK(phase_of(e, h[1], NULL) == GPTPS_ITEM_RUNNING);              /* admitted for the next step */
    CHECK(gptps_set_task_dispatch_paused(e, "a", 1) == GPTPS_OK);
    CHECK(phase_of(e, h[1], NULL) == GPTPS_ITEM_RUNNING);
    CHECK(phase_of(e, h[3], &why) == GPTPS_ITEM_QUEUED && why == GPTPS_WAIT_PAUSED);
    h[4] = sub(e, "b", 22);
    step_all(e, 50);
    CHECK(N_RAN() == 4 && ORD(1) == 2 && ORD(2) == 21 && ORD(3) == 22);
    h[5] = sub(e, "b", 23);
    CHECK(gptps_set_task_dispatch_paused(e, "a", 0) == GPTPS_OK);
    step_all(e, 50);
    CHECK(N_RAN() == 6 && ORD(4) == 3 && ORD(5) == 23);             /* a3 is older than b23 */
    check_ledger(h[0], h[5]);
    gptps_shutdown(e);

    /* Work of a paused type waiting for a time is held when it falls due, not run. */
    e = open_engine(1, 1, 0);
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "a", job, 0, 0));
    {   gptps_submit_ext x;
        unsigned char p = 5;
        memset(&x, 0, sizeof x); x.base.struct_size = sizeof x;
        x.base.flags = GPTPS_SUBMIT_NOT_BEFORE; x.not_before_in_ms = 40;
        CHECK(gptps_submit_ex(e, "a", &p, 1, &x.base, &h[0]) == GPTPS_OK);
    }
    CHECK(gptps_set_task_dispatch_paused(e, "a", 1) == GPTPS_OK);
    CHECK(phase_of(e, h[0], &why) == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_NOT_BEFORE);
    sleep_ms(80);
    step_all(e, 10);
    CHECK(N_RAN() == 0);
    CHECK(phase_of(e, h[0], &why) == GPTPS_ITEM_QUEUED && why == GPTPS_WAIT_PAUSED);
    CHECK(totals(e).paused == 1 && totals(e).delayed == 0);
    CHECK(gptps_set_task_dispatch_paused(e, "a", 0) == GPTPS_OK);
    step_all(e, 10);
    CHECK(N_RAN() == 1 && ORD(0) == 5);
    check_ledger(h[0], h[0]);
    gptps_shutdown(e);
}

static void case_reasons_threaded(void)
{
    gptps *e = open_engine(0, 4, 100);
    gptps_handle x, y, g1, g2, s1, s2, s3;
    gptps_wait_reason why = GPTPS_WAIT_NONE;
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "big", blocker, 60, 0) && reg(e, "gpu", blocker, 0, 0) && reg(e, "small", blocker, 10, 0));
    CHECK(gptps_define_resource(e, "gpu", 1) == GPTPS_OK);
    CHECK(gptps_set_task_resource_cost(e, "gpu", "gpu", 1) == GPTPS_OK);
    CHECK(gptps_settings_set(e, "scheduler.reserve_after_skips", "1") == GPTPS_OK);

    x = sub(e, "big", 1);
    CHECK(wait_state(e, x, GPTPS_ITEM_RUNNING, GPTPS_WAIT_NONE));
    y = sub(e, "big", 2);
    CHECK(wait_state(e, y, GPTPS_ITEM_QUEUED, GPTPS_WAIT_MEMORY));      /* 60 + 60 > 100 */
    g1 = sub(e, "gpu", 3);                                              /* admitted past y: y is charged a skip */
    CHECK(wait_state(e, g1, GPTPS_ITEM_RUNNING, -1));
    g2 = sub(e, "gpu", 4);
    CHECK(wait_state(e, g2, GPTPS_ITEM_QUEUED, GPTPS_WAIT_RESOURCE));
    s1 = sub(e, "small", 5);
    /* y has used its one skip and draining x would let it fit: the guard reserves for
     * it, so s1 - which fits - waits behind it */
    CHECK(wait_state(e, s1, GPTPS_ITEM_QUEUED, GPTPS_WAIT_RESERVED));
    CHECK(phase_of(e, y, &why) == GPTPS_ITEM_QUEUED && why == GPTPS_WAIT_MEMORY);
    CHECK(phase_of(e, g2, &why) == GPTPS_ITEM_QUEUED && why == GPTPS_WAIT_RESOURCE);
    sleep_ms(30);
    CHECK(phase_of(e, s1, NULL) == GPTPS_ITEM_QUEUED);                 /* still held back */

    /* Hold "big": y leaves the line, the reservation for it goes, s1 starts. */
    CHECK(gptps_set_task_dispatch_paused(e, "big", 1) == GPTPS_OK);
    CHECK(phase_of(e, y, &why) == GPTPS_ITEM_QUEUED && why == GPTPS_WAIT_PAUSED);
    CHECK(wait_state(e, s1, GPTPS_ITEM_RUNNING, -1));
    /* s1 went past g2, which has used its skip now too: raise the bar, or the guard
     * would reserve for g2 next */
    CHECK(gptps_settings_set(e, "scheduler.reserve_after_skips", "1000") == GPTPS_OK);
    s2 = sub(e, "small", 6);                                            /* x, g1, s1, s2: four slots */
    CHECK(wait_state(e, s2, GPTPS_ITEM_RUNNING, -1));
    s3 = sub(e, "small", 7);
    CHECK(wait_state(e, s3, GPTPS_ITEM_QUEUED, GPTPS_WAIT_SLOTS));
    CHECK(gptps_set_task_dispatch_paused(e, "big", 0) == GPTPS_OK);
    CHECK(wait_state(e, y, GPTPS_ITEM_QUEUED, GPTPS_WAIT_SLOTS));

    __atomic_store_n(&g_gate, 1, __ATOMIC_SEQ_CST);
    CHECK(wait_terms(x, s3));
    /* Wait for GONE, not read it once: a worker emits FINISHED before the dispatcher
     * takes the item out of the index, and until then it is RUNNING ("run and awaiting
     * the engine's verdict"). GONE follows the terminal event; it need not precede it. */
    CHECK(wait_state(e, y, GPTPS_ITEM_GONE, GPTPS_WAIT_NONE));
    {   gptps_item_phase ph = GPTPS_ITEM_QUEUED;
        CHECK(gptps_item_state(e, y, &ph, NULL) == GPTPS_E_NOTFOUND && ph == GPTPS_ITEM_GONE);
    }
    gptps_shutdown(e);
    check_ledger(x, s3);
}

static gptps_admit_decision defer_d(const gptps_constraint_input *in, uint32_t *retry_after, void *ud)
{
    (void)ud;
    if (strcmp(in->task_name, "d") == 0) { *retry_after = 600000u; return GPTPS_DEFER; }
    return GPTPS_ADMIT;
}

static void case_reasons_manual(void)
{
    gptps *e = open_engine(1, 1, 0);
    gptps_handle nb, f, d, r1, r2, r3, done;
    gptps_wait_reason why = GPTPS_WAIT_NONE;
    gptps_item_phase ph;
    gptps_task_def fd;
    gptps_submit_ext x;
    unsigned char p = 9;
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "job", job, 0, 0) && reg(e, "d", job, 0, 0));
    memset(&fd, 0, sizeof fd); fd.struct_size = sizeof fd;
    fd.name = "flaky"; fd.run = failing; fd.exec = GPTPS_EXEC_INPROC;
    fd.default_cost.struct_size = sizeof fd.default_cost;
    fd.default_policy.struct_size = sizeof fd.default_policy;
    fd.default_policy.max_retries = 1; fd.default_policy.retry_backoff_seconds = 3600;
    CHECK(gptps_register_task(e, &fd) == GPTPS_OK);
    CHECK(gptps_register_constraint(e, defer_d, NULL) == GPTPS_OK);

    done = sub(e, "job", 1);
    step_all(e, 10);
    CHECK(N_RAN() == 1);
    CHECK(gptps_item_state(e, done, &ph, &why) == GPTPS_E_NOTFOUND && ph == GPTPS_ITEM_GONE && why == GPTPS_WAIT_NONE);
    CHECK(gptps_item_state(e, 0, &ph, &why) == GPTPS_E_NOTFOUND && ph == GPTPS_ITEM_GONE);
    CHECK(gptps_item_state(e, 999999, &ph, NULL) == GPTPS_E_NOTFOUND);
    CHECK(gptps_item_state(NULL, done, &ph, &why) == GPTPS_E_INVAL);
    CHECK(gptps_item_state(e, done, NULL, &why) == GPTPS_E_INVAL);

    memset(&x, 0, sizeof x); x.base.struct_size = sizeof x;
    x.base.flags = GPTPS_SUBMIT_NOT_BEFORE; x.not_before_in_ms = 3600000u;
    CHECK(gptps_submit_ex(e, "job", &p, 1, &x.base, &nb) == GPTPS_OK);
    CHECK(phase_of(e, nb, &why) == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_NOT_BEFORE);
    f = sub(e, "flaky", 2);
    d = sub(e, "d", 3);
    step_all(e, 10);
    CHECK(phase_of(e, f, &why) == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_BACKOFF);
    CHECK(phase_of(e, d, &why) == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_DEFERRED);
    CHECK(totals(e).delayed == 3);

    /* One slot: a step runs one item and admits the next for the next step. */
    r1 = sub(e, "job", 4); r2 = sub(e, "job", 5); r3 = sub(e, "job", 6);
    CHECK(phase_of(e, r1, &why) == GPTPS_ITEM_QUEUED && why == GPTPS_WAIT_NONE);   /* next in line */
    {   size_t ran = 0;
        CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);
    }
    CHECK(phase_of(e, r2, &why) == GPTPS_ITEM_RUNNING && why == GPTPS_WAIT_NONE);
    CHECK(phase_of(e, r3, &why) == GPTPS_ITEM_QUEUED && why == GPTPS_WAIT_SLOTS);
    step_all(e, 10);
    CHECK(phase_of(e, r3, NULL) == GPTPS_ITEM_GONE);
    gptps_shutdown(e);
    /* the parked three end at teardown, once each */
    check_ledger(done, r3);
    CHECK(KIND(nb) == GPTPS_EV_DEAD_LETTERED && STATUS(nb) == GPTPS_E_SHUTDOWN);
}

static void case_cap(void)
{
    gptps *e = open_engine(1, 1, 0);
    gptps_handle h1, h2, h;
    gptps_task_info ti;
    char buf[32];
    gptps_submit_ext x;
    unsigned char p = 1;
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "capped", job, 0, 2) && reg(e, "free", job, 0, 0));
    CHECK(task_row(e, "capped", &ti) && ti.max_queued == 2);
    CHECK(gptps_settings_get(e, "tasks.capped.max_queued", buf, sizeof buf) == GPTPS_OK && strcmp(buf, "2") == 0);
    h1 = sub(e, "capped", 1); h2 = sub(e, "capped", 2);
    CHECK(h1 && h2);
    CHECK(gptps_submit(e, "capped", &p, 1, &h) == GPTPS_E_FULL);
    CHECK(sub(e, "free", 3) && sub(e, "free", 4) && sub(e, "free", 5));  /* its own lane only */
    /* parked and held work count too */
    CHECK(gptps_set_task_dispatch_paused(e, "capped", 1) == GPTPS_OK);
    CHECK(gptps_submit(e, "capped", &p, 1, &h) == GPTPS_E_FULL);
    CHECK(gptps_settings_set(e, "tasks.capped.max_queued", "3") == GPTPS_OK);
    CHECK(task_row(e, "capped", &ti) && ti.max_queued == 3);
    memset(&x, 0, sizeof x); x.base.struct_size = sizeof x;
    x.base.flags = GPTPS_SUBMIT_NOT_BEFORE; x.not_before_in_ms = 3600000u;
    CHECK(gptps_submit_ex(e, "capped", &p, 1, &x.base, &h) == GPTPS_OK);   /* the third */
    CHECK(gptps_submit(e, "capped", &p, 1, &h) == GPTPS_E_FULL);
    CHECK(task_row(e, "capped", &ti) && ti.queued == 3);
    CHECK(gptps_settings_set(e, "tasks.capped.max_queued", "0") == GPTPS_OK);   /* no cap */
    CHECK(sub(e, "capped", 9) != 0);
    /* limits.max_intake_depth counts held work as intake */
    CHECK(gptps_settings_set(e, "limits.max_intake_depth", "6") == GPTPS_OK);   /* 3 held + 3 free */
    CHECK(gptps_submit(e, "free", &p, 1, &h) == GPTPS_E_FULL);
    CHECK(gptps_settings_set(e, "limits.max_intake_depth", "0") == GPTPS_OK);
    CHECK(gptps_set_task_dispatch_paused(e, "capped", 0) == GPTPS_OK);
    step_all(e, 50);
    CHECK(N_RAN() == 6);                                                    /* 3 free + 3 capped; one still parked */
    gptps_shutdown(e);

    /* and from the config file, as the type registers */
    {
        FILE *f = fopen("control_plane_cap.toml", "w");
        gptps_config cfg;
        CHECK(f != NULL); if (!f) return;
        fprintf(f, "[tasks.filecap]\nmax_queued = 1\n");
        fclose(f);
        memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
        cfg.limits.struct_size = sizeof cfg.limits;
        cfg.mode = GPTPS_RUN_MANUAL;
        cfg.config_path = "control_plane_cap.toml";
        e = NULL;
        CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK && e);
        if (e) {
            CHECK(reg(e, "filecap", job, 0, 0));
            CHECK(task_row(e, "filecap", &ti) && ti.max_queued == 1);
            CHECK(gptps_submit(e, "filecap", &p, 1, &h) == GPTPS_OK);
            CHECK(gptps_submit(e, "filecap", &p, 1, &h) == GPTPS_E_FULL);
            gptps_shutdown(e);
        }
        remove("control_plane_cap.toml");
    }
}

static void case_cancel_type(void)
{
    gptps *e = open_engine(1, 1, 0);
    gptps_handle a1, a2, a3, b1, a4, a5, first;
    gptps_submit_ext x;
    unsigned char p = 3;
    size_t n = 99;
    gptps_task_info ti;
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "a", job, 0, 0) && reg(e, "b", job, 0, 0));
    first = a1 = sub(e, "a", 1); a2 = sub(e, "a", 2);
    memset(&x, 0, sizeof x); x.base.struct_size = sizeof x;
    x.base.flags = GPTPS_SUBMIT_NOT_BEFORE; x.not_before_in_ms = 3600000u;
    CHECK(gptps_submit_ex(e, "a", &p, 1, &x.base, &a3) == GPTPS_OK);
    b1 = sub(e, "b", 11);
    CHECK(gptps_cancel_task_items(e, "a", 0, &n) == GPTPS_OK && n == 3);
    CHECK(TERM(a1) == 1 && TERM(a2) == 1 && TERM(a3) == 1 && TERM(b1) == 0);
    CHECK(KIND(a3) == GPTPS_EV_FAILED && STATUS(a3) == GPTPS_E_CANCELLED);
    CHECK(task_row(e, "a", &ti) && ti.queued == 0);
    CHECK(gptps_cancel(e, a1) == GPTPS_E_NOTFOUND);                    /* gone from the index */
    /* held work too, and the pause survives the sweep */
    CHECK(gptps_set_task_dispatch_paused(e, "a", 1) == GPTPS_OK);
    a4 = sub(e, "a", 4); a5 = sub(e, "a", 5);
    CHECK(gptps_cancel_task_items(e, "a", 0, NULL) == GPTPS_OK);
    CHECK(TERM(a4) == 1 && TERM(a5) == 1);
    CHECK(task_row(e, "a", &ti) && ti.queued == 0 && ti.dispatch_paused == 1);
    CHECK(totals(e).paused == 0);
    CHECK(gptps_cancel_task_items(e, "a", 0, &n) == GPTPS_OK && n == 0);
    CHECK(gptps_cancel_task_items(e, "nope", 0, &n) == GPTPS_E_NOTFOUND && n == 0);
    CHECK(gptps_cancel_task_items(e, "a", 0x80u, &n) == GPTPS_E_INVAL);
    CHECK(gptps_cancel_task_items(NULL, "a", 0, &n) == GPTPS_E_INVAL);
    step_all(e, 20);
    CHECK(N_RAN() == 1 && ORD(0) == 11);
    gptps_shutdown(e);
    check_ledger(first, a5);
}

static void case_cancel_running(void)
{
    gptps *e = open_engine(0, 2, 0);
    gptps_handle r1, r2, q1;
    size_t n = 0;
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "slow", blocker, 0, 0));
    r1 = sub(e, "slow", 1); r2 = sub(e, "slow", 2); q1 = sub(e, "slow", 3);
    CHECK(wait_state(e, r1, GPTPS_ITEM_RUNNING, -1) && wait_state(e, r2, GPTPS_ITEM_RUNNING, -1));
    CHECK(wait_state(e, q1, GPTPS_ITEM_QUEUED, GPTPS_WAIT_SLOTS));
    /* without the flag, running work is not touched */
    CHECK(gptps_cancel_task_items(e, "slow", 0, &n) == GPTPS_OK && n == 1);
    CHECK(TERM(q1) == 1);
    sleep_ms(20);
    CHECK(phase_of(e, r1, NULL) == GPTPS_ITEM_RUNNING);
    CHECK(gptps_cancel_task_items(e, "slow", GPTPS_CANCEL_RUNNING, &n) == GPTPS_OK && n == 2);
    CHECK(wait_terms(r1, r2));
    CHECK(KIND(r1) == GPTPS_EV_FAILED && STATUS(r1) == GPTPS_E_CANCELLED);
    CHECK(KIND(r2) == GPTPS_EV_FAILED && STATUS(r2) == GPTPS_E_CANCELLED);
    gptps_shutdown(e);
    check_ledger(r1, q1);
}

static void dl_back(const gptps_dead_letter *dl, void *ud)
{
    (void)ud;
    if (dl->status == GPTPS_E_SHUTDOWN) __atomic_add_fetch(&g_dl_back, 1, __ATOMIC_SEQ_CST);
}

static void case_shutdown_held(void)
{
    gptps *e = open_engine(1, 1, 0);
    gptps_handle h1, h3;
    gptps_shutdown_options so;
    gptps_config cfg;
    uint64_t t0;
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "a", job, 0, 0));
    CHECK(gptps_set_task_dispatch_paused(e, "a", 1) == GPTPS_OK);
    h1 = sub(e, "a", 1); (void)sub(e, "a", 2); h3 = sub(e, "a", 3);
    memset(&so, 0, sizeof so); so.struct_size = sizeof so;
    so.dead_letter = dl_back;
    CHECK(gptps_shutdown_ex(e, &so) == GPTPS_OK);
    CHECK(DL_BACK() == 3 && N_RAN() == 0);
    check_ledger(h1, h3);
    CHECK(KIND(h1) == GPTPS_EV_DEAD_LETTERED && STATUS(h1) == GPTPS_E_SHUTDOWN);

    /* THREADED with no grace bound: held work cannot start, so it ends at once */
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.shutdown_grace_ms = GPTPS_LIMIT_NONE;
    e = NULL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK && e);
    if (!e) return;
    gptps_set_event_cb(e, on_event, NULL);
    reset();
    CHECK(reg(e, "a", job, 0, 0));
    {   /* and a SERVICE, whose held instance a stop owes FAILED / GPTPS_E_CANCELLED */
        gptps_task_def d;
        memset(&d, 0, sizeof d); d.struct_size = sizeof d;
        d.name = "svc"; d.run = blocker; d.exec = GPTPS_EXEC_INPROC; d.flags = GPTPS_TASK_SERVICE;
        d.default_cost.struct_size = sizeof d.default_cost;
        d.default_policy.struct_size = sizeof d.default_policy;
        CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    }
    CHECK(gptps_set_task_dispatch_paused(e, "a", 1) == GPTPS_OK);
    CHECK(gptps_set_task_dispatch_paused(e, "svc", 1) == GPTPS_OK);
    h1 = sub(e, "a", 1); (void)sub(e, "a", 2); h3 = sub(e, "svc", 3);
    t0 = gptps_now_ms(NULL);
    so.dead_letter = dl_back;
    CHECK(gptps_shutdown_ex(e, &so) == GPTPS_OK);
    CHECK(gptps_now_ms(NULL) - t0 < 5000);
    CHECK(DL_BACK() == 2 && N_RAN() == 0);
    check_ledger(h1, h3);
    CHECK(KIND(h3) == GPTPS_EV_FAILED && STATUS(h3) == GPTPS_E_CANCELLED);
}

static void case_unregister(void)
{
    gptps *e = open_engine(0, 2, 0);
    gptps_handle h1, h2;
    size_t ran = 0;
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "a", job, 0, 0));
    CHECK(gptps_set_task_dispatch_paused(e, "a", 1) == GPTPS_OK);
    h1 = sub(e, "a", 1); h2 = sub(e, "a", 2);
    CHECK(gptps_unregister_task(e, "a", GPTPS_REMOVE_REJECT_IF_BUSY) == GPTPS_E_BUSY);
    CHECK(gptps_unregister_task(e, "a", GPTPS_REMOVE_DRAIN) == GPTPS_OK);   /* resumes, then drains */
    CHECK(N_RAN() == 2);
    check_ledger(h1, h2);
    CHECK(KIND(h1) == GPTPS_EV_FINISHED);
    gptps_shutdown(e);

    e = open_engine(1, 1, 0);
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "a", job, 0, 0));
    CHECK(gptps_set_task_dispatch_paused(e, "a", 1) == GPTPS_OK);
    h1 = sub(e, "a", 1); h2 = sub(e, "a", 2);
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 0);
    CHECK(gptps_unregister_task(e, "a", GPTPS_REMOVE_DRAIN) == GPTPS_E_BUSY);
    CHECK(gptps_unregister_task(e, "a", GPTPS_REMOVE_CANCEL) == GPTPS_OK);
    CHECK(N_RAN() == 0);
    check_ledger(h1, h2);
    CHECK(KIND(h2) == GPTPS_EV_FAILED && STATUS(h2) == GPTPS_E_CANCELLED);
    CHECK(totals(e).paused == 0 && totals(e).queued == 0);
    gptps_shutdown(e);
}

static void case_resume_now(void)
{
    gptps *e = open_engine(0, 2, 0);
    gptps_handle h;
    uint64_t t0;
    CHECK(e != NULL); if (!e) return;
    CHECK(reg(e, "a", job, 0, 0));
    CHECK(gptps_set_task_dispatch_paused(e, "a", 1) == GPTPS_OK);
    h = sub(e, "a", 1);
    sleep_ms(50);
    CHECK(N_RAN() == 0 && phase_of(e, h, NULL) == GPTPS_ITEM_QUEUED);
    t0 = gptps_now_ms(NULL);
    CHECK(gptps_set_task_dispatch_paused(e, "a", 0) == GPTPS_OK);
    CHECK(wait_terms(h, h));
    CHECK(gptps_now_ms(NULL) - t0 < 1000);
    CHECK(N_RAN() == 1);
    gptps_shutdown(e);
    check_ledger(h, h);
}

int main(void)
{
    case_pause_order();
    case_reasons_threaded();
    case_reasons_manual();
    case_cap();
    case_cancel_type();
    case_cancel_running();
    case_shutdown_held();
    case_unregister();
    case_resume_now();
    if (fails) { printf("%d control-plane check(s) FAILED\n", fails); return 1; }
    printf("all control-plane checks passed\n");
    return 0;
}
