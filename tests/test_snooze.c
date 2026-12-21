/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_snooze.c - ABI 2.12's snooze: a body returns gptps_snooze(ctx, ms) and runs
 * again later on the SAME handle without spending an attempt.
 *
 *  1) MANUAL: three snoozes then OK - STARTED x4, SNOOZED x3 (status GPTPS_SNOOZE,
 *     attempt 1, no flag), one FINISHED, no FAILED or RETRIED; gptps_ctx_snoozes counts
 *     0..3; while it waits it is DELAYED / GPTPS_WAIT_SNOOZED, counted as delayed and
 *     not as running; it is not re-run before its time (each run begins at least the
 *     snooze after the last one returned, on the engine's clock);
 *  2) the retry budget is untouched: max_retries = 0 and a failure after snoozes still
 *     dead-letters at attempt 1, attempts_run 1 (each set-aside run continues the one
 *     attempt); a snooze on a retried attempt keeps that attempt's number;
 *  3) the slot and the memory are given back while it waits: with one slot and a
 *     memory budget that fits one item, the other item runs meanwhile;
 *  4) GPTPS_SNOOZE returned without gptps_snooze is a 0 ms snooze (runs next step);
 *  5) each run gets a fresh attempt deadline: runs far shorter than the timeout,
 *     snoozing until they span more than it from the first start to the last return;
 *  6) a snooze after the item was asked to stop ends as the stop says (FAILED /
 *     GPTPS_E_CANCELLED, no SNOOZED);
 *  7) a cancel, a REMOVE_CANCEL removal and a MANUAL shutdown each end a snoozed item
 *     with exactly one terminal event (the shutdown: DEAD_LETTERED, GPTPS_E_SHUTDOWN,
 *     flagged, handed back by gptps_shutdown_ex);
 *  8) THREADED: a body that snoozes while its engine shuts down is ended, not
 *     re-run (DEAD_LETTERED / GPTPS_E_SHUTDOWN), and the shutdown returns at once
 *     though the snooze was for an hour; a snoozing service restarts without a crash.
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

#define HMAX 256
static int g_term[HMAX], g_kind[HMAX], g_status[HMAX], g_flags[HMAX];
static int g_started[HMAX], g_snoozed[HMAX], g_failed[HMAX], g_retried[HMAX], g_finished[HMAX];
static int g_sn_attempt[HMAX];       /* attempt the last SNOOZED carried */
static int g_sn_bad;                 /* a SNOOZED with the wrong status or a flag */
static int g_runs;                   /* body runs, all items */
static int g_last_snoozes;           /* gptps_ctx_snoozes on the last run */
static int g_plan;                   /* how many times the body snoozes before it ends */
static int g_end;                    /* what it returns then (a gptps_status) */
static unsigned g_snooze_ms;
static int g_go;                     /* THREADED: let the body go on */
static int g_dl;                     /* dead letters handed back */

#define LD(x)   __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define ST(x,v) __atomic_store_n(&(x), (v), __ATOMIC_SEQ_CST)
#define INC(x)  __atomic_add_fetch(&(x), 1, __ATOMIC_SEQ_CST)

static void reset(void)
{
    memset(g_term, 0, sizeof g_term); memset(g_kind, 0, sizeof g_kind);
    memset(g_status, 0, sizeof g_status); memset(g_flags, 0, sizeof g_flags);
    memset(g_started, 0, sizeof g_started); memset(g_snoozed, 0, sizeof g_snoozed);
    memset(g_failed, 0, sizeof g_failed); memset(g_retried, 0, sizeof g_retried);
    memset(g_finished, 0, sizeof g_finished); memset(g_sn_attempt, 0, sizeof g_sn_attempt);
    ST(g_sn_bad, 0); ST(g_runs, 0); ST(g_last_snoozes, -1); ST(g_plan, 0); ST(g_end, GPTPS_OK);
    g_snooze_ms = 0; ST(g_go, 0); ST(g_dl, 0);
}

static void on_event(const gptps_event *ev, void *ud)
{
    int terminal = 0;
    gptps_handle h = ev->handle;
    (void)ud;
    if (h >= HMAX) return;
    switch (ev->kind) {
    case GPTPS_EV_STARTED:  INC(g_started[h]); break;
    case GPTPS_EV_SNOOZED:
        INC(g_snoozed[h]); ST(g_sn_attempt[h], (int)ev->attempt);
        if (ev->status != GPTPS_SNOOZE || ev->flags != 0) INC(g_sn_bad);
        break;
    case GPTPS_EV_RETRIED:  INC(g_retried[h]); break;
    case GPTPS_EV_FINISHED: INC(g_finished[h]); terminal = 1; break;
    case GPTPS_EV_DROPPED: case GPTPS_EV_DEAD_LETTERED: terminal = 1; break;
    case GPTPS_EV_FAILED:   INC(g_failed[h]); terminal = (ev->status == GPTPS_E_CANCELLED); break;
    default: break;
    }
    if (terminal) {
        ST(g_kind[h], (int)ev->kind); ST(g_status[h], (int)ev->status); ST(g_flags[h], (int)ev->flags);
        INC(g_term[h]);
    }
}

/* Snoozes g_plan times, then returns g_end. Run k (counted by its snoozes so far)
 * notes when it began and when it returned, on the engine's clock (MANUAL: only the
 * gptps_step thread writes these). */
#define RUN_LOG 8
static uint64_t g_run_began[RUN_LOG], g_run_ended[RUN_LOG];
static gptps_status sleepy(gptps_ctx *c, void *u)
{
    uint32_t k = gptps_ctx_snoozes(c);
    (void)u;
    INC(g_runs);
    if (k < RUN_LOG) g_run_began[k] = gptps_now_ms(c);
    ST(g_last_snoozes, (int)k);
    if (k < RUN_LOG) g_run_ended[k] = gptps_now_ms(c);
    if ((int)k < LD(g_plan)) return gptps_snooze(c, g_snooze_ms);
    return (gptps_status)LD(g_end);
}

static gptps_status quick(gptps_ctx *c, void *u) { (void)c; (void)u; INC(g_runs); return GPTPS_OK; }

/* Snoozes by returning the status alone: a 0 ms snooze. */
static int g_bare_left;
static gptps_status bare(gptps_ctx *c, void *u)
{
    (void)c; (void)u; INC(g_runs);
    if (g_bare_left > 0) { --g_bare_left; return GPTPS_SNOOZE; }
    return GPTPS_OK;
}

/* 5) Runs SLOW_RUN_MS a time and snoozes 0 ms until its runs span more than
 * SLOW_TIMEOUT_MS, the attempt's timeout, from the first one's start to the last one's
 * return. Each run is a twentieth of the timeout, so a run is only late if the host
 * stalls it for nearly two seconds: a sleep may overrun by any amount (a loaded CI
 * machine took 60 ms sleeps to 250 ms and more), and a fixed run length against a
 * tight timeout failed there on a deadline the engine was right to enforce. What is checked is what
 * the contract promises: the deadline restarts with each run, so runs that together
 * pass it still finish - a deadline carried over from the first run would time out the
 * last. Measured on the engine's clock (gptps_now_ms), the one the deadline uses. */
#define SLOW_TIMEOUT_MS 2000u
#define SLOW_RUN_MS     100u
static uint64_t g_slow_first, g_slow_last;  /* MANUAL: only the gptps_step thread writes */
static gptps_status slow_snoozer(gptps_ctx *c, void *u)
{
    (void)u; INC(g_runs);
    if (gptps_ctx_snoozes(c) == 0) g_slow_first = gptps_now_ms(c);
    sleep_ms(SLOW_RUN_MS);
    g_slow_last = gptps_now_ms(c);
    if (gptps_is_cancelled(c)) return GPTPS_E_CANCELLED;
    if (g_slow_last - g_slow_first <= SLOW_TIMEOUT_MS) return gptps_snooze(c, 0);
    return GPTPS_OK;
}

/* Cancels its own item, then asks to snooze anyway. */
static gptps *g_eng;
static gptps_status self_cancel_snooze(gptps_ctx *c, void *u)
{
    (void)u; INC(g_runs);
    gptps_cancel(g_eng, gptps_ctx_handle(c));
    return gptps_snooze(c, 10);
}

/* Fails its first attempt, snoozes its second once, then succeeds. */
static gptps_status fail_then_snooze(gptps_ctx *c, void *u)
{
    (void)u; INC(g_runs);
    if (LD(g_runs) == 1) return GPTPS_E_TASK;
    if (gptps_ctx_snoozes(c) == 0) return gptps_snooze(c, 0);
    return GPTPS_OK;
}

/* THREADED: waits for g_go, then snoozes for an hour. */
static gptps_status late_snoozer(gptps_ctx *c, void *u)
{
    (void)u; INC(g_runs);
    while (!LD(g_go)) { (void)gptps_now_ms(NULL); sleep_ms(2); }
    sleep_ms(100);                  /* let gptps_shutdown mark the engine stopping */
    return gptps_snooze(c, 3600000u);
}

/* A service that snoozes on its first run and then stays up. */
static gptps_status svc_body(gptps_ctx *c, void *u)
{
    (void)u; INC(g_runs);
    if (gptps_ctx_snoozes(c) == 0) return gptps_snooze(c, 20);
    while (!gptps_is_cancelled(c)) { (void)gptps_now_ms(NULL); sleep_ms(2); }
    return GPTPS_E_CANCELLED;
}

static void dl_cb(const gptps_dead_letter *dl, void *ud) { (void)dl; (void)ud; INC(g_dl); }

static gptps *open_manual(uint32_t conc, uint64_t mem)
{
    gptps_config cfg;
    gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc;
    cfg.limits.max_memory_bytes = mem;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    gptps_set_event_cb(e, on_event, NULL);
    return e;
}

static gptps *open_threaded(uint32_t conc)
{
    gptps_config cfg;
    gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc;
    cfg.limits.max_memory_bytes = 1u << 30;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    gptps_set_event_cb(e, on_event, NULL);
    return e;
}

static void reg(gptps *e, const char *name, gptps_run_fn fn, uint32_t retries, uint64_t mem)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d;
    d.name = name; d.exec = GPTPS_EXEC_INPROC; d.run = fn;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_cost.mem_bytes = mem;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = retries;
    d.default_policy.on_failure = GPTPS_ON_FAILURE_DEAD_LETTER;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static void drain(gptps *e) { size_t n; int k = 0; while (gptps_step(e, &n) == GPTPS_OK && n && ++k < 1000) { } }

static void wait_until(int *flag, int want, unsigned ms)
{
    unsigned w = 0;
    while (LD(*flag) < want && w < ms) { (void)gptps_now_ms(NULL); sleep_ms(2); w += 2; }
}

/* 1) */
static void test_manual_basic(void)
{
    gptps *e;
    gptps_handle h = 0, w = 0;
    gptps_item_phase ph; gptps_wait_reason why;
    gptps_engine_totals t;
    uint64_t t0;
    uint32_t k;
    size_t n;
    reset();
    e = open_manual(4, 1u << 30);
    CHECK(e != NULL); if (!e) return;
    reg(e, "s", sleepy, 0, 0);
    /* While it waits. Checked on an item that snoozes for 100 s: a snooze short
     * enough to end in the test would let a host that stalls this thread past it -
     * gptps_step itself took over 500 ms on a loaded runner - make the item due
     * before the checks, and then it is rightly queued, not DELAYED. */
    ST(g_plan, 1); g_snooze_ms = 100000;
    CHECK(gptps_submit(e, "s", NULL, 0, &w) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_snoozed[w]) == 1 && LD(g_last_snoozes) == 0);
    CHECK(gptps_item_state(e, w, &ph, &why) == GPTPS_OK);
    CHECK(ph == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_SNOOZED);
    memset(&t, 0, sizeof t); t.struct_size = sizeof t;
    CHECK(gptps_engine_counts(e, &t) == GPTPS_OK && t.delayed == 1 && t.running == 0 && t.pending == 0);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 0 && LD(g_runs) == 1);   /* not before its time */
    CHECK(gptps_cancel(e, w) == GPTPS_OK);
    CHECK(LD(g_term[w]) == 1 && LD(g_started[w]) == 1);

    /* Three snoozes then OK. "Not re-run before its time" is read off the runs' own
     * times, on the clock the engine keeps the snooze by: each run began no sooner
     * than the snooze after the previous one returned. That holds however late this
     * thread gets round to stepping; a check made "right after" the step does not. */
    ST(g_runs, 0); ST(g_last_snoozes, -1);
    ST(g_plan, 3); g_snooze_ms = 40;
    CHECK(gptps_submit(e, "s", NULL, 0, &h) == GPTPS_OK);
    t0 = gptps_now_ms(NULL);
    /* bounded by the clock, not a count of fixed sleeps, which a stalled host stretches */
    while (LD(g_term[h]) == 0 && gptps_now_ms(NULL) - t0 < 30000u) { (void)gptps_step(e, &n); sleep_ms(5); }
    CHECK(LD(g_runs) == 4 && LD(g_last_snoozes) == 3);
    CHECK(LD(g_started[h]) == 4 && LD(g_snoozed[h]) == 3 && LD(g_sn_attempt[h]) == 1);
    CHECK(LD(g_failed[h]) == 0 && LD(g_retried[h]) == 0 && LD(g_finished[h]) == 1);
    CHECK(LD(g_term[h]) == 1 && LD(g_sn_bad) == 0);
    for (k = 1; k <= 3; ++k) CHECK(g_run_began[k] >= g_run_ended[k - 1] + 40u);
    CHECK(gptps_item_state(e, h, &ph, &why) == GPTPS_E_NOTFOUND);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[h]) == 1 && LD(g_term[w]) == 1);
}

/* 2) */
static void test_budget_untouched(void)
{
    gptps *e;
    gptps_handle h = 0, h2 = 0;
    gptps_shutdown_options so;
    int k; size_t n;
    reset();
    e = open_manual(4, 1u << 30);
    CHECK(e != NULL); if (!e) return;
    reg(e, "s", sleepy, 0, 0);
    reg(e, "r", fail_then_snooze, 1, 0);
    ST(g_plan, 2); g_snooze_ms = 0; ST(g_end, GPTPS_E_TASK);
    CHECK(gptps_submit(e, "s", NULL, 0, &h) == GPTPS_OK);
    for (k = 0; k < 20 && LD(g_term[h]) == 0; ++k) (void)gptps_step(e, &n);
    CHECK(LD(g_snoozed[h]) == 2 && LD(g_failed[h]) == 1 && LD(g_retried[h]) == 0);
    CHECK(LD(g_term[h]) == 1 && LD(g_kind[h]) == GPTPS_EV_DEAD_LETTERED && LD(g_status[h]) == GPTPS_E_TASK);
    CHECK(LD(g_sn_attempt[h]) == 1);
    /* the retried attempt keeps its number through its snooze */
    ST(g_runs, 0);
    CHECK(gptps_submit(e, "r", NULL, 0, &h2) == GPTPS_OK);
    for (k = 0; k < 20 && LD(g_term[h2]) == 0; ++k) (void)gptps_step(e, &n);
    CHECK(LD(g_retried[h2]) == 1 && LD(g_snoozed[h2]) == 1 && LD(g_sn_attempt[h2]) == 2);
    CHECK(LD(g_finished[h2]) == 1 && LD(g_term[h2]) == 1);
    /* the dead letter is handed back by the shutdown */
    memset(&so, 0, sizeof so); so.struct_size = sizeof so;
    so.dead_letter = dl_cb;
    CHECK(gptps_dead_letter_count(e) == 1);
    CHECK(gptps_shutdown_ex(e, &so) == GPTPS_OK);
    CHECK(LD(g_dl) == 1);
}

static uint32_t g_dl_att, g_dl_run;
static void dl_attempts(const gptps_dead_letter *dl, void *ud)
{
    (void)ud;
    g_dl_att = dl->attempts;
    if (dl->struct_size >= sizeof *dl) g_dl_run = dl->attempts_run;
}

static void test_attempts_run(void)
{
    gptps *e;
    gptps_handle h = 0;
    int k; size_t n;
    reset();
    e = open_manual(4, 1u << 30);
    CHECK(e != NULL); if (!e) return;
    reg(e, "s", sleepy, 0, 0);
    ST(g_plan, 3); g_snooze_ms = 0; ST(g_end, GPTPS_E_TASK);
    CHECK(gptps_submit(e, "s", NULL, 0, &h) == GPTPS_OK);
    for (k = 0; k < 20 && LD(g_term[h]) == 0; ++k) (void)gptps_step(e, &n);
    CHECK(LD(g_term[h]) == 1 && LD(g_runs) == 4);
    g_dl_att = g_dl_run = 99;
    CHECK(gptps_dead_letter_drain(e, dl_attempts, NULL) == 1);
    CHECK(g_dl_att == 1 && g_dl_run == 1);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
}

/* 3) */
static void test_slot_released(void)
{
    gptps *e;
    gptps_handle a = 0, b = 0;
    size_t n;
    gptps_item_phase ph; gptps_wait_reason why;
    reset();
    e = open_manual(1, 100);
    CHECK(e != NULL); if (!e) return;
    reg(e, "s", sleepy, 0, 60);
    reg(e, "q", quick, 0, 60);
    ST(g_plan, 1); g_snooze_ms = 100000;
    CHECK(gptps_submit(e, "s", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_submit(e, "q", NULL, 0, &b) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);          /* a runs and snoozes */
    CHECK(LD(g_snoozed[a]) == 1);
    CHECK(gptps_item_state(e, b, &ph, &why) == GPTPS_OK);
    CHECK(ph == GPTPS_ITEM_RUNNING);                         /* b admitted: slot and memory free */
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_finished[b]) == 1 && LD(g_term[a]) == 0);
    CHECK(gptps_cancel(e, a) == GPTPS_OK);                   /* 7: cancel a snoozed item */
    CHECK(LD(g_term[a]) == 1 && LD(g_kind[a]) == GPTPS_EV_FAILED && LD(g_status[a]) == GPTPS_E_CANCELLED);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[a]) == 1 && LD(g_term[b]) == 1);
}

/* 4) and 5) and 6) */
static void test_bare_deadline_stop(void)
{
    gptps *e;
    gptps_handle h = 0, h2 = 0, h3 = 0;
    gptps_submit_options o;
    size_t n;
    int k;
    reset();
    e = open_manual(4, 1u << 30);
    CHECK(e != NULL); if (!e) return;
    g_eng = e;
    reg(e, "b", bare, 0, 0);
    reg(e, "slow", slow_snoozer, 0, 0);
    reg(e, "sc", self_cancel_snooze, 0, 0);
    g_bare_left = 2;
    CHECK(gptps_submit(e, "b", NULL, 0, &h) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1 && LD(g_snoozed[h]) == 1);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1 && LD(g_snoozed[h]) == 2);   /* 0 ms: the next step */
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1 && LD(g_finished[h]) == 1);
    CHECK(LD(g_term[h]) == 1);

    memset(&o, 0, sizeof o); o.struct_size = sizeof o;
    o.flags = GPTPS_SUBMIT_TIMEOUT_MS; o.timeout_ms = SLOW_TIMEOUT_MS;
    ST(g_runs, 0);
    CHECK(gptps_submit_ex(e, "slow", NULL, 0, &o, &h2) == GPTPS_OK);
    /* one run per step, about SLOW_TIMEOUT_MS / SLOW_RUN_MS + 1 of them (fewer when
     * the sleeps run long); the bound only stops a broken engine looping for ever */
    for (k = 0; k < 1000 && LD(g_term[h2]) == 0; ++k) (void)gptps_step(e, &n);
    CHECK(LD(g_finished[h2]) == 1 && LD(g_failed[h2]) == 0 && LD(g_term[h2]) == 1);
    CHECK(LD(g_runs) >= 2 && LD(g_snoozed[h2]) == LD(g_runs) - 1);
    CHECK(g_slow_last - g_slow_first > SLOW_TIMEOUT_MS);     /* together they passed it */

    CHECK(gptps_submit(e, "sc", NULL, 0, &h3) == GPTPS_OK);
    drain(e);
    CHECK(LD(g_snoozed[h3]) == 0 && LD(g_term[h3]) == 1);
    CHECK(LD(g_kind[h3]) == GPTPS_EV_FAILED && LD(g_status[h3]) == GPTPS_E_CANCELLED);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[h3]) == 1);
}

/* 7) removal and MANUAL shutdown */
static void test_removal_shutdown(void)
{
    gptps *e;
    gptps_handle h = 0, h2 = 0;
    gptps_shutdown_options so;
    size_t n;
    reset();
    e = open_manual(4, 1u << 30);
    CHECK(e != NULL); if (!e) return;
    reg(e, "s", sleepy, 0, 0);
    reg(e, "t", sleepy, 0, 0);
    ST(g_plan, 5); g_snooze_ms = 100000;
    CHECK(gptps_submit(e, "s", NULL, 0, &h) == GPTPS_OK);
    CHECK(gptps_submit(e, "t", NULL, 0, &h2) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 2);
    CHECK(LD(g_snoozed[h]) == 1 && LD(g_snoozed[h2]) == 1);
    CHECK(gptps_unregister_task(e, "s", GPTPS_REMOVE_DRAIN) == GPTPS_E_BUSY);
    CHECK(gptps_unregister_task(e, "s", GPTPS_REMOVE_CANCEL) == GPTPS_OK);
    CHECK(LD(g_term[h]) == 1 && LD(g_kind[h]) == GPTPS_EV_FAILED && LD(g_status[h]) == GPTPS_E_CANCELLED);
    memset(&so, 0, sizeof so); so.struct_size = sizeof so;
    so.dead_letter = dl_cb;
    CHECK(gptps_shutdown_ex(e, &so) == GPTPS_OK);
    CHECK(LD(g_term[h2]) == 1 && LD(g_kind[h2]) == GPTPS_EV_DEAD_LETTERED);
    CHECK(LD(g_status[h2]) == GPTPS_E_SHUTDOWN && (LD(g_flags[h2]) & GPTPS_EV_FLAG_SHUTDOWN));
    CHECK(LD(g_dl) == 1 && LD(g_term[h]) == 1);
}

/* 8) */
static void test_threaded(void)
{
    gptps *e;
    gptps_handle h = 0, sv = 0;
    gptps_task_def d;
    uint64_t t0;
    reset();
    e = open_threaded(4);
    CHECK(e != NULL); if (!e) return;
    reg(e, "late", late_snoozer, 3, 0);
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d;
    d.name = "svc"; d.exec = GPTPS_EXEC_INPROC; d.run = svc_body; d.flags = GPTPS_TASK_SERVICE;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    CHECK(gptps_submit(e, "svc", NULL, 0, &sv) == GPTPS_OK);
    wait_until(&g_started[sv], 2, 5000);                     /* snoozed once, then back up */
    CHECK(LD(g_started[sv]) == 2 && LD(g_snoozed[sv]) == 1 && LD(g_failed[sv]) == 0 && LD(g_term[sv]) == 0);
    CHECK(gptps_submit(e, "late", NULL, 0, &h) == GPTPS_OK);
    wait_until(&g_started[h], 1, 5000);
    ST(g_go, 1);
    t0 = gptps_now_ms(NULL);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(gptps_now_ms(NULL) - t0 < 20000u);                 /* not the hour it asked for */
    CHECK(LD(g_snoozed[h]) == 1 && LD(g_started[h]) == 1);   /* set aside once, never re-run */
    CHECK(LD(g_term[h]) == 1 && LD(g_kind[h]) == GPTPS_EV_DEAD_LETTERED);
    CHECK(LD(g_status[h]) == GPTPS_E_SHUTDOWN && (LD(g_flags[h]) & GPTPS_EV_FLAG_SHUTDOWN));
    CHECK(LD(g_term[sv]) == 1 && LD(g_kind[sv]) == GPTPS_EV_FAILED && LD(g_status[sv]) == GPTPS_E_CANCELLED);
    CHECK(LD(g_sn_bad) == 0);
}

int main(void)
{
    test_manual_basic();
    test_budget_untouched();
    test_attempts_run();
    test_slot_released();
    test_bare_deadline_stop();
    test_removal_shutdown();
    test_threaded();
    if (fails) { printf("%d snooze check(s) FAILED\n", fails); return 1; }
    printf("all snooze checks passed\n");
    return 0;
}
