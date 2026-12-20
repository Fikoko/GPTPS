/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_preempt.c - ABI 2.12's gptps_cancel_ex(e, h, GPTPS_CANCEL_REQUEUE): stop an
 * item's attempt and queue the SAME handle again, with no terminal event and no
 * attempt spent. In-process bodies here (portable); process jobs are in
 * test_preempt_proc.c.
 *
 *  1) MANUAL, a body that preempts itself and returns GPTPS_E_CANCELLED: one
 *     GPTPS_EV_SNOOZED with GPTPS_SNOOZE and GPTPS_EV_FLAG_PREEMPTED, no FAILED or
 *     RETRIED, attempt 1 again on the next STARTED, then FINISHED; gptps_ctx_snoozes
 *     does not count a preempt; a second preempt of the same attempt is NOTFOUND;
 *  2) a body that was preempted but returns GPTPS_OK finishes: the work is done;
 *  3) a gptps_cancel after the preempt wins: FAILED / GPTPS_E_CANCELLED;
 *  4) an admitted item that has not started is given back unstarted (no event) and
 *     runs at a later step; a pending one (gptps_complete_later) is set aside at once,
 *     on the calling thread, and its token goes stale;
 *  5) waiting items are left alone (GPTPS_OK, nothing emitted); argument errors;
 *     flags 0 is gptps_cancel;
 *  6) THREADED: a running body preempted from another thread runs again and
 *     finishes; during shutdown the call is GPTPS_E_SHUTDOWN;
 *  7) an item that snoozed and is then preempted after admission but before it starts
 *     still counts its one attempt once: its dead letter says attempts_run 1. The
 *     give-back used to reset the snooze's continuation mark, so the next run counted
 *     the attempt again (attempts_run 2).
 * Every handle reaches exactly one terminal event.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include <stddef.h>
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

#define LD(x)   __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define ST(x,v) __atomic_store_n(&(x), (v), __ATOMIC_SEQ_CST)
#define INC(x)  __atomic_add_fetch(&(x), 1, __ATOMIC_SEQ_CST)

#define HMAX 64
static int g_term[HMAX], g_kind[HMAX], g_status[HMAX];
static int g_started[HMAX], g_snoozed[HMAX], g_preempted[HMAX], g_failed[HMAX], g_retried[HMAX];
static int g_finished[HMAX];
static int g_bad_attempt;          /* a STARTED with attempt != 1 */
static int g_runs[HMAX];
static int g_rc1, g_rc2;           /* probes from inside a body */
static int g_snz_seen;             /* gptps_ctx_snoozes on the last run */
static int g_mode;
static gptps_handle g_other;       /* the item a body preempts */
static gptps_completion g_tok;
static int g_go;
static gptps *g_eng;

static void reset(void)
{
    memset(g_term, 0, sizeof g_term); memset(g_kind, 0, sizeof g_kind);
    memset(g_status, 0, sizeof g_status); memset(g_started, 0, sizeof g_started);
    memset(g_snoozed, 0, sizeof g_snoozed); memset(g_preempted, 0, sizeof g_preempted);
    memset(g_failed, 0, sizeof g_failed); memset(g_retried, 0, sizeof g_retried);
    memset(g_finished, 0, sizeof g_finished); memset(g_runs, 0, sizeof g_runs);
    ST(g_bad_attempt, 0); ST(g_rc1, -1000); ST(g_rc2, -1000); ST(g_snz_seen, -1);
    ST(g_mode, 0); g_other = 0; g_tok.handle = 0; g_tok.gen = 0; ST(g_go, 0);
}

static void on_event(const gptps_event *ev, void *ud)
{
    int terminal = 0;
    gptps_handle h = ev->handle;
    (void)ud;
    if (h >= HMAX) return;
    switch (ev->kind) {
    case GPTPS_EV_STARTED: INC(g_started[h]); if (ev->attempt != 1) INC(g_bad_attempt); break;
    case GPTPS_EV_SNOOZED:
        INC(g_snoozed[h]);
        if (ev->status == GPTPS_SNOOZE && (ev->flags & GPTPS_EV_FLAG_PREEMPTED) && ev->attempt == 1)
            INC(g_preempted[h]);
        break;
    case GPTPS_EV_RETRIED: INC(g_retried[h]); break;
    case GPTPS_EV_FINISHED: INC(g_finished[h]); terminal = 1; break;
    case GPTPS_EV_DROPPED: case GPTPS_EV_DEAD_LETTERED: terminal = 1; break;
    case GPTPS_EV_FAILED: INC(g_failed[h]); terminal = (ev->status == GPTPS_E_CANCELLED); break;
    default: break;
    }
    if (terminal) { ST(g_kind[h], (int)ev->kind); ST(g_status[h], (int)ev->status); INC(g_term[h]); }
}

#define M_SELF_PREEMPT   0   /* preempt itself on the first run, return E_CANCELLED */
#define M_PREEMPT_OK     1   /* preempt itself, return OK anyway */
#define M_PREEMPT_CANCEL 2   /* preempt itself, then gptps_cancel itself */
#define M_PREEMPT_OTHER  3   /* preempt g_other (admitted, not started) */
#define M_PEND           4   /* take a token and pend */
#define M_SNOOZE_PREEMPT 5   /* snooze on the first run, fail on the next */

static gptps_status body(gptps_ctx *c, void *u)
{
    gptps_handle h = gptps_ctx_handle(c);
    int run;
    (void)u;
    run = INC(g_runs[h]);
    ST(g_snz_seen, (int)gptps_ctx_snoozes(c));
    switch (LD(g_mode)) {
    case M_SELF_PREEMPT:
        if (run > 1) return GPTPS_OK;
        ST(g_rc1, (int)gptps_cancel_ex(g_eng, h, GPTPS_CANCEL_REQUEUE));
        ST(g_rc2, (int)gptps_cancel_ex(g_eng, h, GPTPS_CANCEL_REQUEUE));
        return gptps_is_cancelled(c) ? GPTPS_E_CANCELLED : GPTPS_E_TASK;
    case M_PREEMPT_OK:
        ST(g_rc1, (int)gptps_cancel_ex(g_eng, h, GPTPS_CANCEL_REQUEUE));
        return GPTPS_OK;
    case M_PREEMPT_CANCEL:
        ST(g_rc1, (int)gptps_cancel_ex(g_eng, h, GPTPS_CANCEL_REQUEUE));
        ST(g_rc2, (int)gptps_cancel(g_eng, h));
        return GPTPS_E_CANCELLED;
    case M_PREEMPT_OTHER:
        if (h != g_other && LD(g_rc1) == -1000)
            ST(g_rc1, (int)gptps_cancel_ex(g_eng, g_other, GPTPS_CANCEL_REQUEUE));
        return GPTPS_OK;
    case M_PEND:
        if (gptps_complete_later(c, &g_tok) != GPTPS_OK) return GPTPS_E_TASK;
        return GPTPS_PENDING;
    case M_SNOOZE_PREEMPT:
        return run == 1 ? gptps_snooze(c, 0) : GPTPS_E_TASK;
    default: break;
    }
    return GPTPS_OK;
}

/* THREADED: runs until stopped on its first run, finishes at once on the next. */
static gptps_status spinner(gptps_ctx *c, void *u)
{
    gptps_handle h = gptps_ctx_handle(c);
    (void)u;
    if (INC(g_runs[h]) > 1) return GPTPS_OK;
    ST(g_go, 1);
    while (!gptps_is_cancelled(c)) { (void)gptps_now_ms(NULL); sleep_ms(1); }
    return GPTPS_E_CANCELLED;
}

static gptps *open_eng(gptps_run_mode mode, uint32_t conc)
{
    gptps_config cfg;
    gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc;
    cfg.limits.max_memory_bytes = 1u << 30;
    cfg.shutdown_grace_ms = 200;        /* a spinner runs until the grace stops it */
    cfg.mode = mode;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    gptps_set_event_cb(e, on_event, NULL);
    g_eng = e;
    return e;
}

static void reg(gptps *e, const char *name, gptps_run_fn fn)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d;
    d.name = name; d.exec = GPTPS_EXEC_INPROC; d.run = fn;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = 2;
    d.default_policy.on_failure = GPTPS_ON_FAILURE_DEAD_LETTER;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

/* 1) 2) 3) */
static void test_self(void)
{
    gptps *e;
    gptps_handle a = 0, b = 0, c = 0;
    size_t n;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 2);
    CHECK(e != NULL); if (!e) return;
    reg(e, "t", body);

    ST(g_mode, M_SELF_PREEMPT);
    CHECK(gptps_submit(e, "t", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_rc1) == GPTPS_OK && LD(g_rc2) == GPTPS_E_NOTFOUND);
    CHECK(LD(g_snoozed[a]) == 1 && LD(g_preempted[a]) == 1 && LD(g_term[a]) == 0);
    CHECK(LD(g_failed[a]) == 0 && LD(g_retried[a]) == 0);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);           /* again, at once */
    CHECK(LD(g_started[a]) == 2 && LD(g_finished[a]) == 1 && LD(g_term[a]) == 1);
    CHECK(LD(g_snz_seen) == 0);                               /* a preempt is not a snooze */

    reset(); ST(g_mode, M_PREEMPT_OK);
    CHECK(gptps_submit(e, "t", NULL, 0, &b) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_rc1) == GPTPS_OK && LD(g_snoozed[b]) == 0 && LD(g_finished[b]) == 1 && LD(g_term[b]) == 1);

    reset(); ST(g_mode, M_PREEMPT_CANCEL);
    CHECK(gptps_submit(e, "t", NULL, 0, &c) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    (void)gptps_step(e, &n);
    CHECK(LD(g_rc1) == GPTPS_OK && LD(g_rc2) == GPTPS_OK);
    CHECK(LD(g_snoozed[c]) == 0 && LD(g_term[c]) == 1);
    CHECK(LD(g_kind[c]) == GPTPS_EV_FAILED && LD(g_status[c]) == GPTPS_E_CANCELLED);
    CHECK(LD(g_runs[c]) == 1 && LD(g_retried[c]) == 0);
    CHECK(LD(g_bad_attempt) == 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[c]) == 1);
}

/* 4) */
static void test_ready_and_pending(void)
{
    gptps *e;
    gptps_handle a = 0, b = 0, p = 0;
    gptps_completion old;
    gptps_item_phase ph; gptps_wait_reason why;
    size_t n;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 2);
    CHECK(e != NULL); if (!e) return;
    reg(e, "t", body);
    ST(g_mode, M_PREEMPT_OTHER);
    CHECK(gptps_submit(e, "t", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_submit(e, "t", NULL, 0, &b) == GPTPS_OK);
    g_other = b;
    CHECK(gptps_step(e, &n) == GPTPS_OK);                     /* both admitted; a runs first */
    CHECK(LD(g_rc1) == GPTPS_OK);
    CHECK(n == 1 && LD(g_finished[a]) == 1 && LD(g_started[b]) == 0 && LD(g_snoozed[b]) == 0);
    CHECK(gptps_item_state(e, b, &ph, &why) == GPTPS_OK && ph != GPTPS_ITEM_GONE);   /* still its handle */
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_started[b]) == 1 && LD(g_finished[b]) == 1 && LD(g_term[b]) == 1);

    reset(); ST(g_mode, M_PEND);
    CHECK(gptps_submit(e, "t", NULL, 0, &p) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1 && g_tok.handle == p);
    old = g_tok;
    CHECK(gptps_cancel_ex(e, p, GPTPS_CANCEL_REQUEUE) == GPTPS_OK);
    CHECK(LD(g_preempted[p]) == 1 && LD(g_term[p]) == 0);   /* emitted before it returned */
    CHECK(gptps_complete(e, old, GPTPS_OK, NULL, 0) == GPTPS_E_NOTFOUND);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);           /* runs again, pends again */
    CHECK(g_tok.gen != old.gen && LD(g_started[p]) == 2);
    CHECK(gptps_complete(e, g_tok, GPTPS_OK, NULL, 0) == GPTPS_OK);
    CHECK(LD(g_finished[p]) == 1 && LD(g_term[p]) == 1 && LD(g_failed[p]) == 0);
    CHECK(LD(g_bad_attempt) == 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[p]) == 1);
}

/* 5) */
static void test_noops_args(void)
{
    gptps *e;
    gptps_handle a = 0, b = 0;
    gptps_submit_ext o;
    gptps_item_phase ph; gptps_wait_reason why;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 2);
    CHECK(e != NULL); if (!e) return;
    reg(e, "t", body);
    CHECK(gptps_submit(e, "t", NULL, 0, &a) == GPTPS_OK);
    memset(&o, 0, sizeof o); o.base.struct_size = sizeof o;
    o.base.flags = GPTPS_SUBMIT_NOT_BEFORE; o.not_before_in_ms = 100000;
    CHECK(gptps_submit_ex(e, "t", NULL, 0, &o.base, &b) == GPTPS_OK);
    CHECK(gptps_cancel_ex(e, a, GPTPS_CANCEL_REQUEUE) == GPTPS_OK);
    CHECK(gptps_cancel_ex(e, b, GPTPS_CANCEL_REQUEUE) == GPTPS_OK);
    CHECK(gptps_item_state(e, a, &ph, &why) == GPTPS_OK && ph == GPTPS_ITEM_QUEUED);
    CHECK(gptps_item_state(e, b, &ph, &why) == GPTPS_OK && ph == GPTPS_ITEM_DELAYED);
    CHECK(LD(g_snoozed[a]) + LD(g_snoozed[b]) + LD(g_term[a]) + LD(g_term[b]) == 0);
    CHECK(gptps_cancel_ex(e, 9999, GPTPS_CANCEL_REQUEUE) == GPTPS_E_NOTFOUND);
    CHECK(gptps_cancel_ex(e, a, 0x80u) == GPTPS_E_INVAL);
    CHECK(gptps_cancel_ex(e, a, GPTPS_CANCEL_RUNNING) == GPTPS_E_INVAL);   /* not a cancel_ex flag */
    CHECK(gptps_cancel_ex(NULL, a, GPTPS_CANCEL_REQUEUE) == GPTPS_E_INVAL);
    CHECK(gptps_cancel_ex(e, 0, GPTPS_CANCEL_REQUEUE) == GPTPS_E_INVAL);
    CHECK(gptps_cancel_ex(e, a, 0) == GPTPS_OK);                         /* gptps_cancel */
    CHECK(LD(g_term[a]) == 1 && LD(g_status[a]) == GPTPS_E_CANCELLED);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[b]) == 1);
}

/* 6) */
static gptps_status g_sd_rc;
static void sd_cb(const gptps_event *ev, void *ud)
{
    (void)ud;
    on_event(ev, NULL);
    if (ev->kind == GPTPS_EV_FAILED || ev->kind == GPTPS_EV_DEAD_LETTERED || ev->kind == GPTPS_EV_DROPPED)
        ST(g_sd_rc, gptps_cancel_ex(g_eng, ev->handle, GPTPS_CANCEL_REQUEUE));
}

static void test_threaded(void)
{
    gptps *e;
    gptps_handle a = 0, b = 0;
    unsigned w = 0;
    reset();
    e = open_eng(GPTPS_RUN_THREADED, 2);
    CHECK(e != NULL); if (!e) return;
    reg(e, "s", spinner);
    CHECK(gptps_submit(e, "s", NULL, 0, &a) == GPTPS_OK);
    while (!LD(g_go) && w < 5000) { (void)gptps_now_ms(NULL); sleep_ms(1); ++w; }
    CHECK(gptps_cancel_ex(e, a, GPTPS_CANCEL_REQUEUE) == GPTPS_OK);
    w = 0;
    while (!LD(g_term[a]) && w < 5000) { (void)gptps_now_ms(NULL); sleep_ms(1); ++w; }
    CHECK(LD(g_preempted[a]) == 1 && LD(g_started[a]) == 2 && LD(g_finished[a]) == 1);
    CHECK(LD(g_failed[a]) == 0 && LD(g_term[a]) == 1 && LD(g_bad_attempt) == 0);

    /* during teardown: refused */
    ST(g_go, 0);
    ST(g_sd_rc, (gptps_status)-1000);
    gptps_set_event_cb(e, sd_cb, NULL);
    CHECK(gptps_submit(e, "s", NULL, 0, &b) == GPTPS_OK);
    w = 0;
    while (!LD(g_go) && w < 5000) { (void)gptps_now_ms(NULL); sleep_ms(1); ++w; }
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[b]) == 1 && LD(g_sd_rc) == GPTPS_E_SHUTDOWN);
}

/* 7) */
static uint32_t g_dl_runs, g_dl_n;
static void on_dl(const gptps_dead_letter *dl, void *ud)
{
    (void)ud;
    ++g_dl_n;
    if (dl->struct_size >= offsetof(gptps_dead_letter, attempts_run) + sizeof dl->attempts_run)
        g_dl_runs = dl->attempts_run;
}

static void test_snooze_then_give_back(void)
{
    gptps *e;
    gptps_task_def d;
    gptps_handle b = 0;
    gptps_item_phase ph; gptps_wait_reason why;
    size_t n;
    int k;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 2);
    CHECK(e != NULL); if (!e) return;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d;
    d.name = "once"; d.exec = GPTPS_EXEC_INPROC; d.run = body;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = 0;                 /* its first failure dead-letters it */
    d.default_policy.on_failure = GPTPS_ON_FAILURE_DEAD_LETTER;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    ST(g_mode, M_SNOOZE_PREEMPT);
    CHECK(gptps_submit(e, "once", NULL, 0, &b) == GPTPS_OK);
    g_other = b;
    /* The step runs b, which snoozes for 0 ms; the step's closing pass parks it,
     * promotes it at once and admits it, so it waits in `ready`, not started. */
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_runs[b]) == 1 && LD(g_snoozed[b]) == 1);
    CHECK(gptps_item_state(e, b, &ph, &why) == GPTPS_OK && ph == GPTPS_ITEM_RUNNING);
    CHECK(gptps_cancel_ex(e, b, GPTPS_CANCEL_REQUEUE) == GPTPS_OK);   /* given back unstarted */
    for (k = 0; k < 10 && LD(g_term[b]) == 0; ++k) CHECK(gptps_step(e, &n) == GPTPS_OK);
    CHECK(LD(g_runs[b]) == 2 && LD(g_started[b]) == 2);
    CHECK(LD(g_term[b]) == 1 && LD(g_kind[b]) == GPTPS_EV_DEAD_LETTERED);
    g_dl_runs = 0; g_dl_n = 0;
    CHECK(gptps_dead_letter_drain(e, on_dl, NULL) == 1 && g_dl_n == 1);
    CHECK(g_dl_runs == 1);                            /* one attempt, set aside twice */
    CHECK(LD(g_bad_attempt) == 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
}

int main(void)
{
    test_self();
    test_ready_and_pending();
    test_noops_args();
    test_threaded();
    test_snooze_then_give_back();
    if (fails) { printf("%d preempt check(s) FAILED\n", fails); return 1; }
    printf("all preempt checks passed\n");
    return 0;
}
