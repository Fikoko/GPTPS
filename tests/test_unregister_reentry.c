/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_unregister_reentry.c - gptps_unregister_task called from the engine's own
 * threads (THREADED mode) refuses with GPTPS_E_BUSY instead of waiting for a drain
 * that needs the very thread it is waiting on, and leaves the type untouched.
 *
 * On the dispatcher (a RETRIED callback), with the type's work in each place a drain
 * would wait on:
 *   - running on a worker ("blk")            DRAIN, CANCEL -> E_BUSY
 *   - finished but not yet accounted ("d")   DRAIN, CANCEL -> E_BUSY
 *   - only queued ("q")                      DRAIN -> E_BUSY; CANCEL -> OK, the type is
 *                                            gone and its handle gets one terminal event
 *   - the retried type itself ("flaky")      DRAIN, REJECT_IF_BUSY -> E_BUSY
 *   - an idle type ("idle")                  DRAIN -> OK
 * On a worker:
 *   - a task body removing its own type ("self")          CANCEL, DRAIN -> E_BUSY
 *   - a FINISHED callback removing its own type ("fin")   CANCEL, DRAIN -> E_BUSY
 * On a thread of our own, inside the callback of a pending attempt it is ending -
 * the FINISHED of gptps_complete, the FAILED of gptps_cancel, the SNOOZED of
 * gptps_cancel_ex:
 *   - its own type ("pend")                  CANCEL, DRAIN -> E_BUSY, type untouched
 *   - another type with work in flight       CANCEL -> E_BUSY
 *   - an idle type                           CANCEL -> OK
 * but inside a QUEUED callback, which holds no work up, a DRAIN still waits -> OK; and
 * so does a CANCEL on another thread, while the callback is still running -> OK.
 * Then, from a thread of our own, every removal goes through.
 *
 * Before the fix this test does not fail, it hangs; the CTest TIMEOUT is its verdict.
 * Headless / portable.
 */
#include "gptps.h"
#include "gptps_hal.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static int get(int *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static void put(int *p, int v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }
static void bump(int *p) { __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }

static gptps *eng;
static int go, blk_running, d_running, d_release, d_returned, flaky_calls;
static int cb_done, self_done, fin_done, q_terminal;
static int st_blk_drain, st_blk_cancel, st_d_drain, st_d_cancel, st_q_submit, st_q_drain,
           st_q_cancel, st_q_exists, st_fl_drain, st_fl_reject, st_idle, st_self_cancel,
           st_self_drain, st_fin_cancel, st_fin_drain;

/* Spin (portable: no sleep API needed) until *flag is set or 5 s pass. */
static int wait_flag(int *flag)
{
    uint64_t t0 = gptps_now_ms(NULL);
    while (!get(flag)) if (gptps_now_ms(NULL) - t0 > 5000) return 0;
    return 1;
}
static void spin_ms(unsigned ms) { uint64_t t0 = gptps_now_ms(NULL); while (gptps_now_ms(NULL) - t0 < ms) { } }

static gptps_status task_blk(gptps_ctx *c, void *u)
{
    (void)u;
    put(&blk_running, 1);
    while (!get(&go) && !gptps_is_cancelled(c)) { }
    return GPTPS_OK;
}
static gptps_status task_d(gptps_ctx *c, void *u)
{
    (void)u;
    put(&d_running, 1);
    while (!get(&d_release) && !gptps_is_cancelled(c)) { }
    put(&d_returned, 1);
    return GPTPS_OK;
}
static gptps_status task_flaky(gptps_ctx *c, void *u)
{
    (void)c; (void)u;
    return __atomic_add_fetch(&flaky_calls, 1, __ATOMIC_SEQ_CST) == 1 ? GPTPS_E_TASK : GPTPS_OK;
}
static gptps_status task_self(gptps_ctx *c, void *u)
{
    (void)c; (void)u;
    put(&st_self_cancel, (int)gptps_unregister_task(eng, "self", GPTPS_REMOVE_CANCEL));
    put(&st_self_drain,  (int)gptps_unregister_task(eng, "self", GPTPS_REMOVE_DRAIN));
    put(&self_done, 1);
    return GPTPS_OK;
}
static gptps_status task_nop(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

static void on_retried(void)          /* on the dispatcher, which admits nothing meanwhile */
{
    gptps_handle h;
    /* running */
    put(&st_blk_drain,  (int)gptps_unregister_task(eng, "blk", GPTPS_REMOVE_DRAIN));
    put(&st_blk_cancel, (int)gptps_unregister_task(eng, "blk", GPTPS_REMOVE_CANCEL));
    /* queued only: submitted now, it stays in intake until this callback returns */
    put(&st_q_submit, (int)gptps_submit(eng, "q", NULL, 0, &h));
    put(&st_q_drain,  (int)gptps_unregister_task(eng, "q", GPTPS_REMOVE_DRAIN));
    put(&st_q_cancel, (int)gptps_unregister_task(eng, "q", GPTPS_REMOVE_CANCEL));
    put(&st_q_exists, gptps_task_exists(eng, "q"));
    /* the retried type itself: its own retry is still live */
    put(&st_fl_drain,  (int)gptps_unregister_task(eng, "flaky", GPTPS_REMOVE_DRAIN));
    put(&st_fl_reject, (int)gptps_unregister_task(eng, "flaky", GPTPS_REMOVE_REJECT_IF_BUSY));
    /* nothing to wait for */
    put(&st_idle, (int)gptps_unregister_task(eng, "idle", GPTPS_REMOVE_DRAIN));
    /* finished but not accounted: "d" returns on its worker and lands in `done`, which
     * only this thread drains. The margin lets the worker get there; were it slower,
     * "d" would still be running, and the answer is the same. */
    put(&d_release, 1);
    wait_flag(&d_returned);
    spin_ms(100);
    put(&st_d_drain,  (int)gptps_unregister_task(eng, "d", GPTPS_REMOVE_DRAIN));
    put(&st_d_cancel, (int)gptps_unregister_task(eng, "d", GPTPS_REMOVE_CANCEL));
    put(&cb_done, 1);
}

/* --- on a host thread, inside the callback of a pending attempt it is ending --- */
static gptps_completion p_tok;
static int p_ready, p_arm, p_calls;
static int st_p_cancel, st_p_drain, st_p_other, st_p_idle, p_exists;
static int st_queued_drain, st_other_thread, other_done, other_waited;
static gptps_thread *p_remover;

static gptps_status task_pend(gptps_ctx *c, void *u)
{
    (void)u;
    if (gptps_complete_later(c, &p_tok) != GPTPS_OK) return GPTPS_E_TASK;
    put(&p_ready, 1);
    return GPTPS_PENDING;
}
static void *remover(void *arg)
{
    (void)arg;
    put(&st_other_thread, (int)gptps_unregister_task(eng, "pend", GPTPS_REMOVE_CANCEL));
    put(&other_done, 1);
    return NULL;
}
static void on_pend_end(void)
{
    if (get(&p_arm) == 1) {                      /* remove from in here */
        put(&st_p_cancel, (int)gptps_unregister_task(eng, "pend", GPTPS_REMOVE_CANCEL));
        put(&st_p_drain,  (int)gptps_unregister_task(eng, "pend", GPTPS_REMOVE_DRAIN));
        put(&st_p_other,  (int)gptps_unregister_task(eng, "blk", GPTPS_REMOVE_CANCEL));
        put(&st_p_idle,   (int)gptps_unregister_task(eng, "idle2", GPTPS_REMOVE_CANCEL));
        put(&p_exists, gptps_task_exists(eng, "pend") && gptps_task_exists(eng, "blk"));
    } else {                                     /* hold on while another thread removes it */
        uint64_t t0 = gptps_now_ms(NULL);
        p_remover = gptps_thread_start(remover, NULL);
        while (gptps_task_exists(eng, "pend") && gptps_now_ms(NULL) - t0 < 5000) { }
        spin_ms(50);                             /* a removal that did not wait shows here */
        put(&other_waited, !gptps_task_exists(eng, "pend") && !get(&other_done));
    }
    bump(&p_calls);
}

static void on_event(const gptps_event *ev, void *ud)
{
    (void)ud;
    if (strcmp(ev->task_name, "pend") == 0 && get(&p_arm) &&
        (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_FAILED || ev->kind == GPTPS_EV_SNOOZED))
        on_pend_end();
    if (ev->kind == GPTPS_EV_QUEUED && strcmp(ev->task_name, "drainq") == 0)
        put(&st_queued_drain, (int)gptps_unregister_task(eng, "drainq", GPTPS_REMOVE_DRAIN));
    if (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED &&
        strcmp(ev->task_name, "q") == 0) bump(&q_terminal);
    if (ev->kind == GPTPS_EV_FINISHED && strcmp(ev->task_name, "fin") == 0) {   /* a worker */
        put(&st_fin_cancel, (int)gptps_unregister_task(eng, "fin", GPTPS_REMOVE_CANCEL));
        put(&st_fin_drain,  (int)gptps_unregister_task(eng, "fin", GPTPS_REMOVE_DRAIN));
        put(&fin_done, 1);
    }
    if (ev->kind == GPTPS_EV_RETRIED && strcmp(ev->task_name, "flaky") == 0) on_retried();
}

static void reg(const char *name, gptps_run_fn fn, uint32_t retries)
{
    gptps_task_def d; memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = retries;
    CHECK(gptps_register_task(eng, &d) == GPTPS_OK);
}

/* One "pend" attempt, parked on its token. 1 once a completion of it would be taken:
 * its body has returned, so what ends it does so on the calling thread. */
static int park(gptps_handle *h)
{
    gptps_item_phase ph;
    uint64_t t0 = gptps_now_ms(NULL);
    put(&p_ready, 0);
    if (gptps_submit(eng, "pend", NULL, 0, h) != GPTPS_OK || !wait_flag(&p_ready)) return 0;
    while (gptps_now_ms(NULL) - t0 < 5000)
        if (gptps_item_state(eng, *h, &ph, NULL) == GPTPS_OK && ph == GPTPS_ITEM_PENDING) return 1;
    return 0;
}

/* "blk" is running throughout. how: 0 complete, 1 cancel, 2 preempt. */
static void end_and_remove(int how)
{
    gptps_handle h = 0;
    reg("idle2", task_nop, 0);
    CHECK(park(&h));
    put(&p_calls, 0); put(&p_exists, 0);
    put(&st_p_cancel, -1); put(&st_p_drain, -1); put(&st_p_other, -1); put(&st_p_idle, -1);
    put(&p_arm, 1);
    if (how == 0)      CHECK(gptps_complete(eng, p_tok, GPTPS_OK, NULL, 0) == GPTPS_OK);
    else if (how == 1) CHECK(gptps_cancel(eng, h) == GPTPS_OK);
    else               CHECK(gptps_cancel_ex(eng, h, GPTPS_CANCEL_REQUEUE) == GPTPS_OK);
    put(&p_arm, 0);
    CHECK(get(&p_calls) == 1);                   /* on this thread, before it returned */
    CHECK(get(&st_p_cancel) == GPTPS_E_BUSY && get(&st_p_drain) == GPTPS_E_BUSY);
    CHECK(get(&st_p_other) == GPTPS_E_BUSY);
    CHECK(get(&st_p_idle) == GPTPS_OK && gptps_task_exists(eng, "idle2") == 0);
    CHECK(get(&p_exists) == 1);
    /* out of the callback the same thread may wait, and the refusals left the type whole */
    CHECK(gptps_unregister_task(eng, "pend", GPTPS_REMOVE_CANCEL) == GPTPS_OK);
    reg("pend", task_pend, 0);
}

static void host_thread_cases(void)
{
    gptps_handle h = 0;
    reg("pend", task_pend, 0);
    end_and_remove(0);
    end_and_remove(1);
    end_and_remove(2);

    /* not a callback of an attempt ending: the removal waits for the work, and returns */
    reg("drainq", task_nop, 0);
    CHECK(gptps_submit(eng, "drainq", NULL, 0, &h) == GPTPS_OK);
    CHECK(get(&st_queued_drain) == GPTPS_OK && gptps_task_exists(eng, "drainq") == 0);

    /* an unrelated thread is not refused: it waits for the callback, then succeeds */
    CHECK(park(&h));
    put(&p_calls, 0); put(&st_other_thread, -1); put(&p_arm, 2);
    CHECK(gptps_complete(eng, p_tok, GPTPS_OK, NULL, 0) == GPTPS_OK);
    CHECK(get(&p_calls) == 1 && p_remover != NULL);
    if (p_remover) gptps_thread_join(p_remover);
    CHECK(get(&other_waited) == 1 && get(&st_other_thread) == GPTPS_OK);
    CHECK(gptps_task_exists(eng, "pend") == 0);
    put(&p_arm, 0);
}

int main(void)
{
    gptps_config cfg; gptps_handle h;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.mode = GPTPS_RUN_THREADED;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 3; cfg.limits.max_memory_bytes = 1024;
    CHECK(gptps_open_ex(&cfg, &eng) == GPTPS_OK && eng);
    if (!eng) return 1;
    CHECK(gptps_set_event_cb(eng, on_event, NULL) == GPTPS_OK);
    reg("blk", task_blk, 0);
    reg("d", task_d, 0);
    reg("flaky", task_flaky, 1);
    reg("q", task_nop, 0);
    reg("idle", task_nop, 0);
    reg("self", task_self, 0);
    reg("fin", task_nop, 0);

    /* the dispatcher: "blk" and "d" hold two slots, "flaky" fails in the third */
    CHECK(gptps_submit(eng, "blk", NULL, 0, &h) == GPTPS_OK);
    CHECK(wait_flag(&blk_running));
    CHECK(gptps_submit(eng, "d", NULL, 0, &h) == GPTPS_OK);
    CHECK(wait_flag(&d_running));
    CHECK(gptps_submit(eng, "flaky", NULL, 0, &h) == GPTPS_OK);
    CHECK(wait_flag(&cb_done));
    CHECK(get(&st_blk_drain) == GPTPS_E_BUSY && get(&st_blk_cancel) == GPTPS_E_BUSY);
    CHECK(get(&st_d_drain)   == GPTPS_E_BUSY && get(&st_d_cancel)   == GPTPS_E_BUSY);
    CHECK(get(&st_q_submit)  == GPTPS_OK);
    CHECK(get(&st_q_drain)   == GPTPS_E_BUSY);
    CHECK(get(&st_q_cancel)  == GPTPS_OK);        /* queued-only work is detached, not waited on */
    CHECK(get(&st_q_exists)  == 0);
    CHECK(get(&q_terminal)   == 1);               /* ...and its handle still ends, once */
    CHECK(get(&st_fl_drain)  == GPTPS_E_BUSY && get(&st_fl_reject) == GPTPS_E_BUSY);
    CHECK(get(&st_idle)      == GPTPS_OK);
    CHECK(gptps_task_exists(eng, "blk") == 1 && gptps_task_exists(eng, "d") == 1);
    CHECK(gptps_task_exists(eng, "flaky") == 1 && gptps_task_exists(eng, "idle") == 0);

    /* a worker: a task body, then a FINISHED callback, each removing its own type */
    CHECK(gptps_submit(eng, "self", NULL, 0, &h) == GPTPS_OK);
    CHECK(wait_flag(&self_done));
    CHECK(get(&st_self_cancel) == GPTPS_E_BUSY && get(&st_self_drain) == GPTPS_E_BUSY);
    CHECK(gptps_submit(eng, "fin", NULL, 0, &h) == GPTPS_OK);
    CHECK(wait_flag(&fin_done));
    CHECK(get(&st_fin_cancel) == GPTPS_E_BUSY && get(&st_fin_drain) == GPTPS_E_BUSY);
    CHECK(gptps_task_exists(eng, "self") == 1 && gptps_task_exists(eng, "fin") == 1);

    /* a thread of ours, ending a pending attempt ("blk" is still running) */
    host_thread_cases();

    /* From a thread of our own, every removal goes through. */
    put(&go, 1);
    CHECK(gptps_unregister_task(eng, "blk",   GPTPS_REMOVE_DRAIN) == GPTPS_OK);
    CHECK(gptps_unregister_task(eng, "d",     GPTPS_REMOVE_DRAIN) == GPTPS_OK);
    CHECK(gptps_unregister_task(eng, "flaky", GPTPS_REMOVE_DRAIN) == GPTPS_OK);
    CHECK(gptps_unregister_task(eng, "self",  GPTPS_REMOVE_DRAIN) == GPTPS_OK);
    CHECK(gptps_unregister_task(eng, "fin",   GPTPS_REMOVE_DRAIN) == GPTPS_OK);
    CHECK(gptps_shutdown(eng) == GPTPS_OK);

    if (fails) { printf("%d unregister-reentry check(s) FAILED\n", fails); return 1; }
    printf("all unregister-reentry checks passed\n");
    return 0;
}
