/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_complete.c - ABI 2.12's external completion: a body takes a token
 * (gptps_complete_later), returns GPTPS_PENDING, and any thread ends the attempt later
 * with gptps_complete(e, token, status, result, len).
 *
 * MANUAL (deterministic):
 *  1) the attempt stays open - STARTED only - and the item is GPTPS_ITEM_PENDING,
 *     counted running and pending; its slot is free (another item runs meanwhile) but
 *     its memory is held (an item that would not fit waits for GPTPS_WAIT_MEMORY);
 *     gptps_complete emits FINISHED with the result before it returns; a second
 *     complete is GPTPS_E_NOTFOUND; the memory-bound item then runs;
 *  2) a failing completion follows the policy (FAILED, RETRIED); the retry takes a
 *     fresh token and the first one is stale;
 *  3) an early completion - from inside the body, before it returns PENDING - is
 *     applied on the return (OK with its result, or a failure);
 *  4) a token taken and then not used (the body returns OK) is void; once a token is
 *     taken gptps_result_set is refused; PENDING without a token fails GPTPS_E_INVAL;
 *  5) the attempt's deadline applies while pending (FAILED / GPTPS_E_TIMEOUT at the
 *     next step) and the late completion is GPTPS_E_NOTFOUND;
 *  6) gptps_cancel ends a pending item at once, on the calling thread; a
 *     REMOVE_CANCEL removal, gptps_cancel_task_items(RUNNING) and a MANUAL shutdown
 *     end the others; gptps_complete is GPTPS_E_SHUTDOWN once the shutdown began;
 *  7) argument errors; a service cannot pend; a bounded engine caps the result.
 * THREADED (races):
 *  8) completers, a canceller and short deadlines race on many pending items: every
 *     handle reaches exactly one terminal event, and every completion that returned
 *     GPTPS_OK is the one that ended its item;
 *  9) gptps_shutdown waits through its grace for pending attempts that are being
 *     completed, and past a short grace ends abandoned ones FAILED / GPTPS_E_CANCELLED.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include "gptps_hal.h"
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

/* Every wait below is bounded by the engine's monotonic clock, never by a count of
 * sleeps: a sleep is promised to last at least as long as asked, not at most - a
 * macOS runner oversleeps a 1 ms nanosleep by several ms - so a bound of "N sleeps"
 * can stretch any wait past ctest's timeout. */
static int waited_out(uint64_t since, uint64_t ms) { return gptps_now_ms(NULL) - since >= ms; }

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define LD(x)   __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define ST(x,v) __atomic_store_n(&(x), (v), __ATOMIC_SEQ_CST)
#define INC(x)  __atomic_add_fetch(&(x), 1, __ATOMIC_SEQ_CST)

#define HMAX 1024
static int g_term[HMAX], g_kind[HMAX], g_status[HMAX], g_finished[HMAX], g_failed[HMAX];
static int g_started[HMAX], g_retried[HMAX];
static int g_res_ok[HMAX];          /* the FINISHED carried the expected result */
static gptps_handle g_tok_h[HMAX];  /* the token each body took, published by g_tok_ready */
static uint64_t g_tok_gen[HMAX];
static int g_tok_ready[HMAX];
static int g_body_rc;               /* what a probe in the body returned */
static int g_mode;                  /* what the pending body does (P_* below) */
static gptps *g_eng;

static void reset(void)
{
    memset(g_term, 0, sizeof g_term); memset(g_kind, 0, sizeof g_kind);
    memset(g_status, 0, sizeof g_status); memset(g_finished, 0, sizeof g_finished);
    memset(g_failed, 0, sizeof g_failed); memset(g_started, 0, sizeof g_started);
    memset(g_retried, 0, sizeof g_retried); memset(g_res_ok, 0, sizeof g_res_ok);
    memset(g_tok_h, 0, sizeof g_tok_h); memset(g_tok_gen, 0, sizeof g_tok_gen);
    memset(g_tok_ready, 0, sizeof g_tok_ready);
    ST(g_body_rc, -1000); ST(g_mode, 0);
}

static void on_event(const gptps_event *ev, void *ud)
{
    int terminal = 0;
    gptps_handle h = ev->handle;
    (void)ud;
    if (h >= HMAX) return;
    switch (ev->kind) {
    case GPTPS_EV_STARTED: INC(g_started[h]); break;
    case GPTPS_EV_RETRIED: INC(g_retried[h]); break;
    case GPTPS_EV_FINISHED:
        INC(g_finished[h]); terminal = 1;
        if (ev->result_len == 2 && memcmp(ev->result, "ok", 2) == 0) ST(g_res_ok[h], 1);
        break;
    case GPTPS_EV_DROPPED: case GPTPS_EV_DEAD_LETTERED: terminal = 1; break;
    case GPTPS_EV_FAILED:
        INC(g_failed[h]);
        terminal = (ev->status == GPTPS_E_CANCELLED);
        if (!terminal) ST(g_status[h], (int)ev->status);
        break;
    default: break;
    }
    if (terminal) {
        ST(g_kind[h], (int)ev->kind);
        if (ev->kind != GPTPS_EV_DEAD_LETTERED || LD(g_status[h]) == 0) ST(g_status[h], (int)ev->status);
        INC(g_term[h]);
    }
}

#define P_PEND        0   /* take a token, publish it, return PENDING */
#define P_EARLY_OK    1   /* take a token, complete it OK at once, return PENDING */
#define P_EARLY_FAIL  2   /* the same with GPTPS_E_TASK */
#define P_VOID        3   /* take a token, try gptps_result_set, return OK */
#define P_NO_TOKEN    4   /* return PENDING without a token */

static gptps_status pend_body(gptps_ctx *c, void *u)
{
    gptps_completion t;
    gptps_completion t2;
    gptps_handle h = gptps_ctx_handle(c);
    (void)u;
    if (LD(g_mode) == P_NO_TOKEN) return GPTPS_PENDING;
    if (gptps_complete_later(c, &t) != GPTPS_OK) return GPTPS_E_TASK;
    /* the same token again within one run */
    if (gptps_complete_later(c, &t2) != GPTPS_OK || t2.handle != t.handle || t2.gen != t.gen)
        return GPTPS_E_TASK;
    if (t.handle != h || t.gen == 0) return GPTPS_E_TASK;
    switch (LD(g_mode)) {
    case P_EARLY_OK:   ST(g_body_rc, (int)gptps_complete(g_eng, t, GPTPS_OK, "ok", 2)); break;
    case P_EARLY_FAIL: ST(g_body_rc, (int)gptps_complete(g_eng, t, GPTPS_E_TASK, NULL, 0)); break;
    case P_VOID:
        ST(g_body_rc, (int)gptps_result_set(c, "no", 2));
        g_tok_h[h] = t.handle; g_tok_gen[h] = t.gen; ST(g_tok_ready[h], 1);
        return GPTPS_OK;
    default: break;
    }
    if (h < HMAX) {
        g_tok_h[h] = t.handle; g_tok_gen[h] = t.gen;
        ST(g_tok_ready[h], LD(g_tok_ready[h]) + 1);
    }
    return GPTPS_PENDING;
}

static gptps_status quick(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

static gptps_status svc_body(gptps_ctx *c, void *u)
{
    gptps_completion t;
    (void)u;
    ST(g_body_rc, (int)gptps_complete_later(c, &t));
    while (!gptps_is_cancelled(c)) { (void)gptps_now_ms(NULL); sleep_ms(2); }
    return GPTPS_E_CANCELLED;
}

static gptps_completion tok(gptps_handle h)
{
    gptps_completion t;
    t.handle = g_tok_h[h]; t.gen = g_tok_gen[h];
    return t;
}

static gptps *open_eng(gptps_run_mode mode, uint32_t conc, uint64_t mem, uint32_t grace)
{
    gptps_config cfg;
    gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc;
    cfg.limits.max_memory_bytes = mem;
    cfg.shutdown_grace_ms = grace;      /* 0: not set, the default */
    cfg.mode = mode;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    gptps_set_event_cb(e, on_event, NULL);
    g_eng = e;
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

/* 1) */
static void test_basic(void)
{
    gptps *e;
    gptps_handle a = 0, b = 0, m = 0;
    gptps_item_phase ph; gptps_wait_reason why;
    gptps_engine_totals t;
    size_t n;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 1, 100, 0);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0, 60);
    reg(e, "q", quick, 0, 0);
    reg(e, "m", quick, 0, 60);
    CHECK(gptps_submit(e, "p", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_tok_ready[a]) == 1 && LD(g_started[a]) == 1 && LD(g_term[a]) == 0 && LD(g_failed[a]) == 0);
    CHECK(gptps_item_state(e, a, &ph, &why) == GPTPS_OK && ph == GPTPS_ITEM_PENDING);
    memset(&t, 0, sizeof t); t.struct_size = sizeof t;
    CHECK(gptps_engine_counts(e, &t) == GPTPS_OK && t.running == 1 && t.pending == 1);
    CHECK(gptps_submit(e, "q", NULL, 0, &b) == GPTPS_OK);
    CHECK(gptps_submit(e, "m", NULL, 0, &m) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_finished[b]) == 1);                           /* the slot was free */
    CHECK(gptps_item_state(e, m, &ph, &why) == GPTPS_OK);
    CHECK(ph == GPTPS_ITEM_QUEUED && why == GPTPS_WAIT_MEMORY);   /* the memory was not */
    CHECK(gptps_complete(e, tok(a), GPTPS_OK, "ok", 2) == GPTPS_OK);
    CHECK(LD(g_term[a]) == 1 && LD(g_finished[a]) == 1 && LD(g_res_ok[a]) == 1);  /* before it returned */
    CHECK(gptps_complete(e, tok(a), GPTPS_OK, "ok", 2) == GPTPS_E_NOTFOUND);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1 && LD(g_finished[m]) == 1);
    CHECK(gptps_item_state(e, a, &ph, &why) == GPTPS_E_NOTFOUND);     /* reaped by that step */
    memset(&t, 0, sizeof t); t.struct_size = sizeof t;
    CHECK(gptps_engine_counts(e, &t) == GPTPS_OK && t.running == 0 && t.pending == 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[a]) == 1 && LD(g_term[b]) == 1 && LD(g_term[m]) == 1);
}

/* 2) */
static void test_retry(void)
{
    gptps *e;
    gptps_handle a = 0;
    gptps_completion first;
    size_t n;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 2, 1u << 30, 0);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 1, 0);
    CHECK(gptps_submit(e, "p", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1 && LD(g_tok_ready[a]) == 1);
    first = tok(a);
    CHECK(gptps_complete(e, first, GPTPS_E_TASK, NULL, 0) == GPTPS_OK);
    CHECK(LD(g_failed[a]) == 1 && LD(g_term[a]) == 0);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1 && LD(g_tok_ready[a]) == 2);   /* the policy, then the retry */
    CHECK(LD(g_retried[a]) == 1);
    CHECK(tok(a).gen != first.gen);
    CHECK(gptps_complete(e, first, GPTPS_OK, "ok", 2) == GPTPS_E_NOTFOUND);
    CHECK(gptps_complete(e, tok(a), GPTPS_OK, "ok", 2) == GPTPS_OK);
    CHECK(LD(g_term[a]) == 1 && LD(g_finished[a]) == 1 && LD(g_started[a]) == 2);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[a]) == 1);
}

/* 3) and 4) */
static void test_early_void(void)
{
    gptps *e;
    gptps_handle a = 0, b = 0, c = 0, d = 0;
    size_t n;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 2, 1u << 30, 0);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0, 0);
    ST(g_mode, P_EARLY_OK);
    CHECK(gptps_submit(e, "p", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_body_rc) == GPTPS_OK && LD(g_finished[a]) == 1 && LD(g_res_ok[a]) == 1 && LD(g_term[a]) == 1);

    ST(g_mode, P_EARLY_FAIL); ST(g_body_rc, -1000);
    CHECK(gptps_submit(e, "p", NULL, 0, &b) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_body_rc) == GPTPS_OK && LD(g_term[b]) == 1);
    CHECK(LD(g_kind[b]) == GPTPS_EV_DEAD_LETTERED && LD(g_status[b]) == GPTPS_E_TASK);

    ST(g_mode, P_VOID); ST(g_body_rc, -1000);
    CHECK(gptps_submit(e, "p", NULL, 0, &c) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_body_rc) == GPTPS_E_INVAL);                    /* no result_set once a token is out */
    CHECK(LD(g_finished[c]) == 1 && LD(g_res_ok[c]) == 0 && LD(g_term[c]) == 1);
    CHECK(gptps_complete(e, tok(c), GPTPS_OK, NULL, 0) == GPTPS_E_NOTFOUND);   /* void */

    ST(g_mode, P_NO_TOKEN);
    CHECK(gptps_submit(e, "p", NULL, 0, &d) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(LD(g_term[d]) == 1 && LD(g_kind[d]) == GPTPS_EV_DEAD_LETTERED && LD(g_status[d]) == GPTPS_E_INVAL);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
}

/* 5) */
static void test_timeout(void)
{
    gptps *e;
    gptps_handle a = 0;
    gptps_submit_options o;
    size_t n;
    uint64_t t0, ts;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 2, 1u << 30, 0);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0, 0);
    memset(&o, 0, sizeof o); o.struct_size = sizeof o;
    o.flags = GPTPS_SUBMIT_TIMEOUT_MS; o.timeout_ms = 200;
    ts = gptps_now_ms(NULL);            /* no later than the attempt's start */
    CHECK(gptps_submit_ex(e, "p", NULL, 0, &o, &a) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1 && LD(g_tok_ready[a]) == 1);
    CHECK(gptps_step(e, &n) == GPTPS_OK);
    /* "Not yet" where the clock says the deadline cannot have passed: the attempt
     * started no earlier than ts, and that step read the clock no later than now. A
     * host that stalled this thread past the timeout (a loaded runner; and on a 16 ms
     * clock the 40 ms this used to be is two or three ticks) rightly sees it timed out
     * already. 200 ms, so that on such a clock the check still applies. */
    if (gptps_now_ms(NULL) - ts < o.timeout_ms) CHECK(LD(g_term[a]) == 0);   /* not yet */
    t0 = gptps_now_ms(NULL);
    while (LD(g_term[a]) == 0 && !waited_out(t0, 10000)) { sleep_ms(10); (void)gptps_step(e, &n); }
    CHECK(LD(g_term[a]) == 1 && LD(g_failed[a]) == 1 && LD(g_status[a]) == GPTPS_E_TIMEOUT);
    CHECK(gptps_complete(e, tok(a), GPTPS_OK, "ok", 2) == GPTPS_E_NOTFOUND);
    CHECK(LD(g_term[a]) == 1 && LD(g_finished[a]) == 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[a]) == 1);
}

/* 6) */
static void test_cancel_remove_shutdown(void)
{
    gptps *e;
    gptps_handle a = 0, b = 0, c = 0, d = 0;
    size_t n, cnt = 0;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 1, 1u << 30, 0);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 3, 0);
    reg(e, "r", pend_body, 3, 0);
    reg(e, "k", pend_body, 3, 0);
    CHECK(gptps_submit(e, "p", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_submit(e, "r", NULL, 0, &b) == GPTPS_OK);
    CHECK(gptps_submit(e, "k", NULL, 0, &c) == GPTPS_OK);
    CHECK(gptps_submit(e, "p", NULL, 0, &d) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);       /* one slot, four pending */
    CHECK(LD(g_tok_ready[a]) && LD(g_tok_ready[b]) && LD(g_tok_ready[c]) && LD(g_tok_ready[d]));

    CHECK(gptps_cancel(e, a) == GPTPS_OK);
    CHECK(LD(g_term[a]) == 1 && LD(g_kind[a]) == GPTPS_EV_FAILED && LD(g_status[a]) == GPTPS_E_CANCELLED);
    CHECK(gptps_complete(e, tok(a), GPTPS_OK, NULL, 0) == GPTPS_E_NOTFOUND);
    (void)gptps_step(e, &n);                                 /* reaps it */
    CHECK(gptps_cancel(e, a) == GPTPS_E_NOTFOUND);

    CHECK(gptps_unregister_task(e, "r", GPTPS_REMOVE_CANCEL) == GPTPS_OK);
    (void)gptps_step(e, &n);
    CHECK(LD(g_term[b]) == 1 && LD(g_kind[b]) == GPTPS_EV_FAILED && LD(g_status[b]) == GPTPS_E_CANCELLED);
    CHECK(gptps_complete(e, tok(b), GPTPS_OK, NULL, 0) == GPTPS_E_NOTFOUND);

    CHECK(gptps_cancel_task_items(e, "k", GPTPS_CANCEL_RUNNING, &cnt) == GPTPS_OK && cnt == 1);
    (void)gptps_step(e, &n);
    CHECK(LD(g_term[c]) == 1 && LD(g_status[c]) == GPTPS_E_CANCELLED);

    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[d]) == 1 && LD(g_kind[d]) == GPTPS_EV_FAILED && LD(g_status[d]) == GPTPS_E_CANCELLED);
    CHECK(LD(g_failed[a]) == 1 && LD(g_failed[b]) == 1 && LD(g_failed[c]) == 1 && LD(g_failed[d]) == 1);
    CHECK(LD(g_retried[a]) + LD(g_retried[b]) + LD(g_retried[c]) + LD(g_retried[d]) == 0);
}

/* gptps_complete from an event callback during a MANUAL shutdown is refused. */
static gptps_completion g_sd_tok;
static int g_sd_rc;
static void sd_cb(const gptps_event *ev, void *ud)
{
    (void)ud;
    on_event(ev, NULL);
    if (ev->kind == GPTPS_EV_FAILED && ev->handle == g_sd_tok.handle)
        ST(g_sd_rc, (int)gptps_complete(g_eng, g_sd_tok, GPTPS_OK, NULL, 0));
}

static void test_manual_shutdown_refuses(void)
{
    gptps *e;
    gptps_handle a = 0;
    size_t n;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 1, 1u << 30, 0);
    CHECK(e != NULL); if (!e) return;
    gptps_set_event_cb(e, sd_cb, NULL);
    reg(e, "p", pend_body, 0, 0);
    CHECK(gptps_submit(e, "p", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    g_sd_tok = tok(a); ST(g_sd_rc, -1000);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[a]) == 1 && LD(g_sd_rc) == GPTPS_E_SHUTDOWN);
}

/* 7) (services exist in THREADED mode only: test_service_threaded) */
static void test_args(void)
{
    gptps *e;
    gptps_handle a = 0;
    gptps_completion z;
    size_t n;
    reset();
    e = open_eng(GPTPS_RUN_MANUAL, 2, 1u << 30, 0);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0, 0);
    CHECK(gptps_submit(e, "p", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    z.handle = 0; z.gen = 1;
    CHECK(gptps_complete(NULL, tok(a), GPTPS_OK, NULL, 0) == GPTPS_E_INVAL);
    CHECK(gptps_complete(e, z, GPTPS_OK, NULL, 0) == GPTPS_E_INVAL);
    z.handle = a; z.gen = 0;
    CHECK(gptps_complete(e, z, GPTPS_OK, NULL, 0) == GPTPS_E_INVAL);
    z.gen = (uint64_t)UINT32_MAX + 1u;
    CHECK(gptps_complete(e, z, GPTPS_OK, NULL, 0) == GPTPS_E_INVAL);
    z.gen = tok(a).gen + 7u;
    CHECK(gptps_complete(e, z, GPTPS_OK, NULL, 0) == GPTPS_E_NOTFOUND);
    z.handle = a + 500u; z.gen = 1;
    CHECK(gptps_complete(e, z, GPTPS_OK, NULL, 0) == GPTPS_E_NOTFOUND);
    CHECK(gptps_complete(e, tok(a), GPTPS_SNOOZE, NULL, 0) == GPTPS_E_INVAL);
    CHECK(gptps_complete(e, tok(a), GPTPS_PENDING, NULL, 0) == GPTPS_E_INVAL);
    CHECK(gptps_complete_later(NULL, &z) == GPTPS_E_INVAL);
    CHECK(LD(g_term[a]) == 0);                                /* none of those touched it */
    CHECK(gptps_complete(e, tok(a), GPTPS_OK, "ok", 2) == GPTPS_OK && LD(g_res_ok[a]) == 1);
    CHECK(strcmp(gptps_strerror(GPTPS_PENDING), gptps_strerror(GPTPS_SNOOZE)) != 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[a]) == 1);
}

static void test_service_threaded(void)
{
    gptps *e;
    gptps_handle s = 0;
    gptps_task_def d;
    uint64_t t0;
    reset();
    e = open_eng(GPTPS_RUN_THREADED, 2, 1u << 30, 0);
    CHECK(e != NULL); if (!e) return;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d;
    d.name = "svc"; d.exec = GPTPS_EXEC_INPROC; d.run = svc_body; d.flags = GPTPS_TASK_SERVICE;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    CHECK(gptps_submit(e, "svc", NULL, 0, &s) == GPTPS_OK);
    t0 = gptps_now_ms(NULL);
    while (LD(g_body_rc) == -1000 && !waited_out(t0, 20000)) sleep_ms(2);
    CHECK(LD(g_body_rc) == GPTPS_E_INVAL);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(LD(g_term[s]) == 1);
}

static void test_bounded(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_handle a = 0;
    size_t n;
    static const char big[32] = { 0 };
    reset();
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = GPTPS_RUN_MANUAL;
    cfg.max_items = 8; cfg.max_payload_bytes = 16; cfg.max_result_bytes = 16;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return;
    g_eng = e;
    gptps_set_event_cb(e, on_event, NULL);
    reg(e, "p", pend_body, 0, 0);
    CHECK(gptps_submit(e, "p", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(gptps_complete(e, tok(a), GPTPS_OK, big, sizeof big) == GPTPS_E_INVAL);
    CHECK(LD(g_term[a]) == 0);
    CHECK(gptps_complete(e, tok(a), GPTPS_OK, "ok", 2) == GPTPS_OK);
    CHECK(LD(g_term[a]) == 1 && LD(g_res_ok[a]) == 1);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
}

/* 8) THREADED races */
#define RN 400
static gptps_handle g_h[RN];
static int g_ok_completes;     /* gptps_complete calls that returned GPTPS_OK */
static int g_okc[HMAX];        /* ... per handle */
static int g_ok_cancels;       /* gptps_cancel calls that returned GPTPS_OK */
static int g_stop;
static int g_unstarted;        /* items the completers found ended before their body ran */

static void *completer(void *arg)
{
    int i, from = (int)(size_t)arg;
    for (i = from; i < RN; i += 2) {
        gptps_handle h = g_h[i];
        gptps_status st;
        uint64_t t0 = gptps_now_ms(NULL);
        /* Wait for the body to hand out its token - or for the item to end without
         * one: the canceller can stop an item that is still queued or admitted and
         * not started, and then no body runs and no token ever comes. Waiting for a
         * token there (as this did, for 10000 sleeps) held up every item after it
         * in this completer's share: they stayed pending, the main thread waited
         * for their terminal events, and on a host whose 1 ms sleep takes ~8 ms
         * one such item alone kept the test running for ~80 s, two past ctest's
         * 90 s timeout - silently, the output still in stdout's buffer. A token
         * is published before the body returns, and no terminal event comes
         * before the body returned, so "ended and no token" is final. */
        while (!LD(g_tok_ready[h]) && !LD(g_term[h]) && !LD(g_stop) && !waited_out(t0, 20000))
            sleep_ms(1);
        if (!LD(g_tok_ready[h])) { if (LD(g_term[h])) INC(g_unstarted); continue; }
        if ((i % 6) == 0) sleep_ms(1);   /* half the canceller's targets: let it win some */
        st = gptps_complete(g_eng, tok(h), (i % 5) ? GPTPS_OK : GPTPS_E_TASK, "ok", 2);
        if (st == GPTPS_OK) { INC(g_ok_completes); ST(g_okc[h], 1); }
        else if (st != GPTPS_E_NOTFOUND) { printf("complete: %d\n", (int)st); ST(fails, fails + 1); }
    }
    return NULL;
}

static void *canceller(void *arg)
{
    int i;
    (void)arg;
    for (i = 0; i < RN; i += 3) {
        gptps_status st = gptps_cancel(g_eng, g_h[i]);
        if (st == GPTPS_OK) INC(g_ok_cancels);
        if ((i % 9) == 0) sleep_ms(1);
    }
    return NULL;
}

static void test_threaded_races(void)
{
    gptps *e;
    gptps_submit_options o;
    gptps_thread *t1, *t2, *t3;
    int i, done, terms = 0, finished = 0, multi = 0;
    uint64_t t0;
    reset();
    ST(g_ok_completes, 0); ST(g_ok_cancels, 0); ST(g_stop, 0); ST(g_unstarted, 0);
    memset(g_okc, 0, sizeof g_okc);
    e = open_eng(GPTPS_RUN_THREADED, 4, 1u << 30, 5000);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0, 0);
    memset(&o, 0, sizeof o); o.struct_size = sizeof o;
    for (i = 0; i < RN; ++i) {
        o.flags = (i % 4 == 0) ? GPTPS_SUBMIT_TIMEOUT_MS : 0;
        o.timeout_ms = 1u + (uint32_t)(i % 13);
        CHECK(gptps_submit_ex(e, "p", NULL, 0, &o, &g_h[i]) == GPTPS_OK);
        CHECK(g_h[i] < HMAX);
    }
    t1 = gptps_thread_start(completer, (void *)(size_t)0);
    t2 = gptps_thread_start(completer, (void *)(size_t)1);
    t3 = gptps_thread_start(canceller, NULL);
    CHECK(t1 && t2 && t3);
    t0 = gptps_now_ms(NULL);
    do {
        done = 0;
        for (i = 0; i < RN; ++i) done += LD(g_term[g_h[i]]) > 0;
        if (done < RN) sleep_ms(5);
    } while (done < RN && !waited_out(t0, 30000));
    CHECK(done == RN);          /* every item ended while the racers ran, none by the shutdown */
    ST(g_stop, 1);
    if (t1) gptps_thread_join(t1);
    if (t2) gptps_thread_join(t2);
    if (t3) gptps_thread_join(t3);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    for (i = 0; i < RN; ++i) {
        gptps_handle h = g_h[i];
        terms += LD(g_term[h]);
        finished += LD(g_finished[h]);
        if (LD(g_term[h]) != 1) ++multi;
    }
    CHECK(multi == 0 && terms == RN);
    /* Each OK completion ended its item - FINISHED for an OK, a FAILED for E_TASK - and
     * nothing else did. Except one way: a completion that came while the body still
     * ran is only recorded (GPTPS_OK), and a stop raised before the body returned
     * overrules it, as a stop overrules a body's own return ("one that was asked to
     * stop meanwhile ends as the stop says"): that item ends cancelled or timed out. */
    {
        int ended_by_complete = 0, overruled = 0, bad = 0;
        for (i = 0; i < RN; ++i) {
            gptps_handle h = g_h[i];
            int st = LD(g_status[h]);
            int by = LD(g_finished[h]) || st == GPTPS_E_TASK;
            ended_by_complete += by;
            if (by && !LD(g_okc[h])) ++bad;                    /* ended by no completion */
            if (!by && LD(g_okc[h])) {
                if (st == GPTPS_E_CANCELLED || st == GPTPS_E_TIMEOUT) ++overruled;
                else ++bad;
            }
        }
        CHECK(bad == 0);
        CHECK(ended_by_complete + overruled == LD(g_ok_completes));
    }
    CHECK(finished > 0);
    printf("races: %d completed, %d cancelled (%d before they started), %d finished of %d\n",
           LD(g_ok_completes), LD(g_ok_cancels), LD(g_unstarted), finished, RN);
}

/* 9) */
static void *shut_thread(void *arg) { ST(g_body_rc, (int)gptps_shutdown((gptps *)arg)); return NULL; }

static void test_threaded_shutdown(void)
{
    gptps *e;
    gptps_handle h[8];
    gptps_thread *st;
    int i;
    uint64_t t0;
    reset();
    e = open_eng(GPTPS_RUN_THREADED, 2, 1u << 30, 10000);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0, 0);
    for (i = 0; i < 8; ++i) CHECK(gptps_submit(e, "p", NULL, 0, &h[i]) == GPTPS_OK);
    t0 = gptps_now_ms(NULL);
    for (i = 0; i < 8; ++i)
        while (!LD(g_tok_ready[h[i]]) && !waited_out(t0, 20000)) sleep_ms(2);
    st = gptps_thread_start(shut_thread, e);
    CHECK(st != NULL); if (!st) return;
    sleep_ms(100);                                   /* the shutdown is in its grace */
    CHECK(LD(g_body_rc) == -1000);                   /* and waits for the pending ones */
    for (i = 0; i < 8; ++i)
        CHECK(gptps_complete(e, tok(h[i]), GPTPS_OK, "ok", 2) == GPTPS_OK);
    gptps_thread_join(st);
    CHECK(LD(g_body_rc) == GPTPS_OK);
    for (i = 0; i < 8; ++i) CHECK(LD(g_term[h[i]]) == 1 && LD(g_finished[h[i]]) == 1);

    /* abandoned tokens: a short grace ends them */
    reset();
    e = open_eng(GPTPS_RUN_THREADED, 2, 1u << 30, 100);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 3, 0);
    for (i = 0; i < 8; ++i) CHECK(gptps_submit(e, "p", NULL, 0, &h[i]) == GPTPS_OK);
    t0 = gptps_now_ms(NULL);
    for (i = 0; i < 8; ++i)
        while (!LD(g_tok_ready[h[i]]) && !waited_out(t0, 20000)) sleep_ms(2);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    for (i = 0; i < 8; ++i) {
        CHECK(LD(g_term[h[i]]) == 1 && LD(g_kind[h[i]]) == GPTPS_EV_FAILED);
        CHECK(LD(g_status[h[i]]) == GPTPS_E_CANCELLED && LD(g_retried[h[i]]) == 0);
    }
}

/* Each case's name before it runs, flushed: ctest reads stdout through a pipe, where
 * it is fully buffered, so a test killed by its timeout showed nothing at all. */
#define RUN(fn) do { printf("-- %s\n", #fn); fflush(stdout); fn(); fflush(stdout); } while (0)

int main(void)
{
    RUN(test_basic);
    RUN(test_retry);
    RUN(test_early_void);
    RUN(test_timeout);
    RUN(test_cancel_remove_shutdown);
    RUN(test_manual_shutdown_refuses);
    RUN(test_args);
    RUN(test_service_threaded);
    RUN(test_bounded);
    RUN(test_threaded_races);
    RUN(test_threaded_shutdown);
    if (fails) { printf("%d completion check(s) FAILED\n", fails); return 1; }
    printf("all completion checks passed\n");
    return 0;
}
