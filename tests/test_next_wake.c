/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_next_wake.c - ABI 2.12: gptps_next_wake_ms, the next step a MANUAL host that
 * sleeps between steps (a tickless one) has to take.
 *
 *  1) an idle engine has nothing scheduled (GPTPS_WAKE_NONE); a submit makes it 0;
 *     the step that runs the work makes it GPTPS_WAKE_NONE again;
 *  2) a start time (GPTPS_SUBMIT_NOT_BEFORE): after a step that ran nothing the wake
 *     is in (0, start]; a host that sleeps exactly that long and steps runs the item
 *     in a handful of steps - not one per millisecond, which is what polling costs -
 *     and never before its start;
 *  3) a snooze: the wake is the snooze's end;
 *  4) intake held back by a budget a PENDING attempt holds is not "due now": the
 *     wake is GPTPS_WAKE_NONE (only the completion can help), and gptps_complete makes
 *     it 0 - then a step runs the held item;
 *  5) a pending attempt with a deadline: the wake is that deadline, and stepping at it
 *     ends the attempt with GPTPS_E_TIMEOUT;
 *  6) a cancel and a dispatch resume poke the engine (0), and so does a
 *     GPTPS_REMOVE_CANCEL of the type whose pending attempt holds the budget: the
 *     tickless loop then runs what waited for it;
 *  7) NULL arguments are GPTPS_E_INVAL, and a THREADED engine answers too.
 * A wait "not over yet" (a wake > 0, a step that runs nothing) is checked only where
 * the clock, read around the calls, says the wait cannot have ended: a host may stall
 * this thread past a 120-200 ms wait anywhere (a loaded runner, s390x under qemu), and
 * then the engine rightly says the time has come.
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

static void sleep_ms(uint64_t ms)
{
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u); ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0) { }
#endif
}

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static int              g_runs;
static uint64_t         g_ran_at;
static int              g_snooze_once;
static gptps_completion g_tok;
static int              g_timeouts, g_finished;

static gptps_status task_quick(gptps_ctx *c, void *u)
{
    (void)u;
    ++g_runs;
    g_ran_at = gptps_now_ms(c);
    return GPTPS_OK;
}

static gptps_status task_snooze(gptps_ctx *c, void *u)
{
    (void)u;
    ++g_runs;
    if (g_snooze_once) { g_snooze_once = 0; return gptps_snooze(c, 150); }
    return GPTPS_OK;
}

static gptps_status task_hold(gptps_ctx *c, void *u)
{
    (void)u;
    ++g_runs;
    if (gptps_complete_later(c, &g_tok) != GPTPS_OK) return GPTPS_E_TASK;
    return GPTPS_PENDING;
}

static void on_event(const gptps_event *ev, void *u)
{
    (void)u;
    if (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_TIMEOUT) ++g_timeouts;
    if (ev->kind == GPTPS_EV_FINISHED) ++g_finished;
}

static gptps *open_manual(void)
{
    gptps *e = NULL;
    gptps_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 2;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    gptps_set_event_cb(e, on_event, NULL);
    return e;
}

static void reg(gptps *e, const char *name, gptps_run_fn fn, uint32_t timeout_s)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.timeout_seconds = timeout_s;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static uint64_t wake(gptps *e)
{
    uint64_t ms = 12345;
    CHECK(gptps_next_wake_ms(e, &ms) == GPTPS_OK);
    return ms;
}

static void test_idle_and_submit(void)
{
    gptps *e = open_manual();
    size_t ran = 0;
    CHECK(e != NULL);
    if (!e) return;
    reg(e, "quick", task_quick, 0);
    CHECK(wake(e) == GPTPS_WAKE_NONE);
    CHECK(gptps_submit(e, "quick", NULL, 0, NULL) == GPTPS_OK);
    CHECK(wake(e) == 0);                                   /* a submit wants a step */
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);
    CHECK(wake(e) == GPTPS_WAKE_NONE);                     /* ...and nothing after it */
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 0);
    CHECK(wake(e) == GPTPS_WAKE_NONE);
    gptps_shutdown(e);
}

static void test_start_time(void)
{
    gptps *e = open_manual();
    gptps_submit_ext x;
    uint64_t t0, w;
    size_t ran = 0;
    int steps = 0;
    CHECK(e != NULL);
    if (!e) return;
    reg(e, "quick", task_quick, 0);
    g_runs = 0;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x;
    x.base.flags = GPTPS_SUBMIT_NOT_BEFORE;
    x.not_before_in_ms = 200;
    t0 = gptps_now_ms(NULL);
    CHECK(gptps_submit_ex(e, "quick", NULL, 0, &x.base, NULL) == GPTPS_OK);
    CHECK(wake(e) == 0);
    CHECK(gptps_step(e, &ran) == GPTPS_OK);
    w = wake(e);
    if (gptps_now_ms(NULL) < t0 + 200)                     /* the start cannot have come */
        CHECK(ran == 0 && g_runs == 0 && w > 0 && w <= 200);
    else                                                   /* it may have run in that step */
        CHECK(w == GPTPS_WAKE_NONE ? (ran == 1 && g_runs == 1) : (ran == 0 && w <= 200));
    /* the tickless loop: sleep for exactly what the engine says, step, repeat */
    while (g_runs == 0 && steps < 50) {
        w = wake(e);
        if (w == GPTPS_WAKE_NONE) break;
        if (w) sleep_ms(w);
        CHECK(gptps_step(e, &ran) == GPTPS_OK);
        ++steps;
    }
    CHECK(g_runs == 1);
    CHECK(g_ran_at >= t0 + 200);                           /* never early */
    CHECK(steps <= 3);                                     /* one sleep, give or take the clock */
    CHECK(wake(e) == GPTPS_WAKE_NONE);
    gptps_shutdown(e);
}

static void test_snooze(void)
{
    gptps *e = open_manual();
    size_t ran = 0;
    uint64_t w, t0;
    CHECK(e != NULL);
    if (!e) return;
    reg(e, "snz", task_snooze, 0);
    g_runs = 0; g_snooze_once = 1;
    CHECK(gptps_submit(e, "snz", NULL, 0, NULL) == GPTPS_OK);
    t0 = gptps_now_ms(NULL);                               /* before the body returned */
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);
    w = wake(e);
    CHECK(w <= 150);
    if (gptps_now_ms(NULL) < t0 + 150) CHECK(w > 0);       /* the snooze cannot have ended */
    /* The hint is in the engine's clock, which a HAL may coarsen (hal_chaos steps it
     * 16 ms at a time), so one sleep of it can end just short: sleep again on what
     * is left, as a tickless host does. It is never early, and never far off. */
    {
        int sleeps = 0;
        while (w > 0 && w != GPTPS_WAKE_NONE && sleeps < 10) { sleep_ms(w); w = wake(e); ++sleeps; }
        CHECK(sleeps <= 3);
    }
    CHECK(wake(e) == 0);                                   /* its time has come */
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);
    CHECK(g_runs == 2);
    CHECK(wake(e) == GPTPS_WAKE_NONE);
    gptps_shutdown(e);
}

static void test_blocked_by_pending(void)
{
    gptps *e = open_manual();
    size_t ran = 0;
    gptps_handle hq = 0;
    gptps_item_phase ph;
    CHECK(e != NULL);
    if (!e) return;
    reg(e, "hold", task_hold, 0);
    reg(e, "quick", task_quick, 0);
    CHECK(gptps_define_resource(e, "slot", 1) == GPTPS_OK);
    CHECK(gptps_set_task_resource_cost(e, "hold", "slot", 1) == GPTPS_OK);
    CHECK(gptps_set_task_resource_cost(e, "quick", "slot", 1) == GPTPS_OK);
    g_runs = 0; g_finished = 0;
    CHECK(gptps_submit(e, "hold", NULL, 0, NULL) == GPTPS_OK);
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);    /* it pends, holding "slot" */
    CHECK(gptps_submit(e, "quick", NULL, 0, &hq) == GPTPS_OK);
    CHECK(wake(e) == 0);
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 0);    /* blocked on the budget */
    CHECK(gptps_item_state(e, hq, &ph, NULL) == GPTPS_OK && ph == GPTPS_ITEM_QUEUED);
    CHECK(wake(e) == GPTPS_WAKE_NONE);                     /* queued, but not due */
    CHECK(gptps_complete(e, g_tok, GPTPS_OK, NULL, 0) == GPTPS_OK);
    CHECK(wake(e) == 0);                                   /* the completion freed it */
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);
    CHECK(g_runs == 2 && g_finished == 2);
    CHECK(wake(e) == GPTPS_WAKE_NONE);
    gptps_shutdown(e);
}

static void test_pending_deadline(void)
{
    gptps *e = open_manual();
    gptps_submit_options o;
    size_t ran = 0;
    uint64_t w, t0;
    int steps = 0;
    CHECK(e != NULL);
    if (!e) return;
    reg(e, "hold", task_hold, 0);
    g_timeouts = 0;
    memset(&o, 0, sizeof o);
    o.struct_size = sizeof o; o.flags = GPTPS_SUBMIT_TIMEOUT_MS; o.timeout_ms = 120;
    CHECK(gptps_submit_ex(e, "hold", NULL, 0, &o, NULL) == GPTPS_OK);
    t0 = gptps_now_ms(NULL);                               /* before the attempt started */
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);
    w = wake(e);
    if (gptps_now_ms(NULL) < t0 + 120)                     /* the deadline cannot have come */
        CHECK(g_timeouts == 0 && w > 0 && w <= 120);
    else                                                   /* that step may have ended it */
        CHECK(w == GPTPS_WAKE_NONE ? g_timeouts == 1 : (g_timeouts == 0 && w <= 120));
    while (g_timeouts == 0 && steps < 50) {
        w = wake(e);
        if (w == GPTPS_WAKE_NONE) break;
        if (w) sleep_ms(w);
        CHECK(gptps_step(e, NULL) == GPTPS_OK);
        ++steps;
    }
    CHECK(g_timeouts == 1 && steps <= 3);
    gptps_shutdown(e);
}

static void test_pokes(void)
{
    gptps *e = open_manual();
    gptps_submit_ext x;
    gptps_handle h = 0;
    size_t ran = 0;
    CHECK(e != NULL);
    if (!e) return;
    reg(e, "quick", task_quick, 0);
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_NOT_BEFORE;
    x.not_before_in_ms = 60000;
    CHECK(gptps_submit_ex(e, "quick", NULL, 0, &x.base, &h) == GPTPS_OK);
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 0);
    CHECK(wake(e) > 1000 && wake(e) != GPTPS_WAKE_NONE);
    CHECK(gptps_cancel(e, h) == GPTPS_OK);
    CHECK(wake(e) == 0);
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 0);
    CHECK(wake(e) == GPTPS_WAKE_NONE);                     /* nothing parked any more */
    /* a paused type's work is held, not due; the resume wants a step */
    CHECK(gptps_set_task_dispatch_paused(e, "quick", 1) == GPTPS_OK);
    CHECK(gptps_submit(e, "quick", NULL, 0, NULL) == GPTPS_OK);
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 0);
    CHECK(wake(e) == GPTPS_WAKE_NONE);
    CHECK(gptps_set_task_dispatch_paused(e, "quick", 0) == GPTPS_OK);
    CHECK(wake(e) == 0);
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);
    gptps_shutdown(e);
}

/* `by_res`: the named resource is what the pending attempt holds, else memory. */
static void test_removal_frees_budget(int by_res)
{
    gptps *e = open_manual();
    size_t ran = 0;
    CHECK(e != NULL);
    if (!e) return;
    CHECK(gptps_settings_set(e, "limits.max_memory_bytes", "1000") == GPTPS_OK);
    reg(e, "hold", task_hold, 0);
    reg(e, "quick", task_quick, 0);
    if (by_res) {
        CHECK(gptps_define_resource(e, "slot", 1) == GPTPS_OK);
        CHECK(gptps_set_task_resource_cost(e, "hold", "slot", 1) == GPTPS_OK);
        CHECK(gptps_set_task_resource_cost(e, "quick", "slot", 1) == GPTPS_OK);
    } else {
        CHECK(gptps_settings_set(e, "tasks.hold.mem_bytes", "700") == GPTPS_OK);
        CHECK(gptps_settings_set(e, "tasks.quick.mem_bytes", "700") == GPTPS_OK);
    }
    g_runs = 0;
    CHECK(gptps_submit(e, "hold", NULL, 0, NULL) == GPTPS_OK);
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);    /* it pends, holding the budget */
    CHECK(gptps_submit(e, "quick", NULL, 0, NULL) == GPTPS_OK);
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 0);
    CHECK(wake(e) == GPTPS_WAKE_NONE);                     /* only the host can help... */
    CHECK(gptps_unregister_task(e, "hold", GPTPS_REMOVE_CANCEL) == GPTPS_OK);
    CHECK(wake(e) == 0);                                   /* ...and it just did */
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);
    CHECK(g_runs == 2);
    CHECK(wake(e) == GPTPS_WAKE_NONE);
    gptps_shutdown(e);
}

static void test_args_and_threaded(void)
{
    gptps *e = NULL;
    gptps_config cfg;
    uint64_t ms = 7;
    CHECK(gptps_next_wake_ms(NULL, &ms) == GPTPS_E_INVAL && ms == GPTPS_WAKE_NONE);
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return;
    CHECK(gptps_next_wake_ms(e, NULL) == GPTPS_E_INVAL);
    CHECK(gptps_next_wake_ms(e, &ms) == GPTPS_OK);         /* the dispatcher's view */
    gptps_shutdown(e);
}

int main(void)
{
    test_idle_and_submit();
    test_start_time();
    test_snooze();
    test_blocked_by_pending();
    test_pending_deadline();
    test_pokes();
    test_removal_frees_budget(0);
    test_removal_frees_budget(1);
    test_args_and_threaded();
    if (fails) { printf("test_next_wake: %d failure(s)\n", fails); return 1; }
    printf("test_next_wake: OK\n");
    return 0;
}
