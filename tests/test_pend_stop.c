/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_pend_stop.c - a stop that lands between a body's GPTPS_PENDING return and the
 * moment execute() parks the attempt in `pending` (ABI 2.12, external completion).
 *
 * execute() reads the cancel word once the body returns, with e->m released, and only
 * then takes e->m to park the attempt. A gptps_cancel, a GPTPS_CANCEL_RUNNING or a
 * preempt that comes in between finds the item still in running_items, raises the
 * flag there and returns GPTPS_OK. If the park trusted the first read, the stop was
 * lost: nothing in `pending` looks at the flag, so the item waited for a completion
 * that might never come (and a REMOVE_CANCEL waiting for the type's last item hung).
 *
 * That window is two statements wide, so this test makes it deterministic: it includes
 * engine.c with gptps_mutex_lock renamed to a hook, and the hook, armed by the body just
 * before it returns, makes the stop on the very next lock - the one execute() takes to
 * park. MANUAL, so nothing else runs. For each stop:
 *
 *  1) gptps_cancel: one FAILED / GPTPS_E_CANCELLED, the token stale, the item gone;
 *  2) gptps_cancel_task_items(GPTPS_CANCEL_RUNNING): the same, counted once;
 *  3) gptps_cancel_ex(GPTPS_CANCEL_REQUEUE): a GPTPS_EV_SNOOZED with
 *     GPTPS_EV_FLAG_PREEMPTED, and the next step runs it again on the same handle.
 *
 * It includes engine.c directly and links the rest of the core beside it, as
 * tests/test_hidx.c does.
 */
#define gptps_mutex_lock pend_stop_hook_lock
#include "../src/engine.c"
#undef gptps_mutex_lock
#include <stdio.h>
#include <string.h>

void gptps_mutex_lock(gptps_mutex *m);   /* the HAL's: gptps_hal.h was read renamed */

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define STOP_CANCEL  0
#define STOP_RUNNING 1
#define STOP_PREEMPT 2

static gptps            *g_e;
static gptps_handle      g_h;
static int               g_arm, g_stop;
static gptps_status      g_rc;
static gptps_completion  g_tok;
static int               g_runs, g_finished, g_failed, g_cancelled, g_snoozed, g_preempted, g_term;

/* The stop, made on the lock after the body's return - inside execute()'s window. */
void pend_stop_hook_lock(gptps_mutex *m)
{
    if (g_arm) {
        size_t n = 0;
        g_arm = 0;
        switch (g_stop) {
        case STOP_CANCEL:  g_rc = gptps_cancel(g_e, g_h); break;
        case STOP_RUNNING:
            g_rc = gptps_cancel_task_items(g_e, "p", GPTPS_CANCEL_RUNNING, &n);
            if (g_rc == GPTPS_OK && n != 1) g_rc = GPTPS_E_TASK;
            break;
        default:           g_rc = gptps_cancel_ex(g_e, g_h, GPTPS_CANCEL_REQUEUE); break;
        }
    }
    gptps_mutex_lock(m);
}

static gptps_status body(gptps_ctx *c, void *u)
{
    (void)u;
    if (++g_runs > 1) return GPTPS_OK;
    if (gptps_complete_later(c, &g_tok) != GPTPS_OK) return GPTPS_E_TASK;
    g_arm = 1;
    return GPTPS_PENDING;
}

static void on_event(const gptps_event *ev, void *ud)
{
    (void)ud;
    if (ev->handle != g_h) return;
    switch (ev->kind) {
    case GPTPS_EV_FINISHED: ++g_finished; ++g_term; break;
    case GPTPS_EV_FAILED:
        ++g_failed;
        if (ev->status == GPTPS_E_CANCELLED) { ++g_cancelled; ++g_term; }
        break;
    case GPTPS_EV_SNOOZED:
        ++g_snoozed;
        if (ev->flags & GPTPS_EV_FLAG_PREEMPTED) ++g_preempted;
        break;
    case GPTPS_EV_DROPPED: case GPTPS_EV_DEAD_LETTERED: ++g_term; break;
    default: break;
    }
}

static void run_case(int stop)
{
    gptps_config cfg;
    gptps_task_def d;
    gptps *e = NULL;
    gptps_item_phase ph; gptps_wait_reason why;
    size_t n;
    int k;

    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK && e != NULL); if (!e) return;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "p"; d.exec = GPTPS_EXEC_INPROC; d.run = body;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;   /* no timeout: no deadline ends it */
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    gptps_set_event_cb(e, on_event, NULL);
    g_e = e; g_arm = 0; g_stop = stop; g_rc = GPTPS_E_TASK;
    g_runs = g_finished = g_failed = g_cancelled = g_snoozed = g_preempted = g_term = 0;
    memset(&g_tok, 0, sizeof g_tok);

    CHECK(gptps_submit(e, "p", NULL, 0, &g_h) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK && n == 1);
    CHECK(g_arm == 0 && g_rc == GPTPS_OK);            /* the stop was made, and accepted */
    if (stop == STOP_PREEMPT) {
        CHECK(g_snoozed == 1 && g_preempted == 1 && g_term == 0);
        CHECK(gptps_complete(e, g_tok, GPTPS_OK, NULL, 0) == GPTPS_E_NOTFOUND);
        for (k = 0; k < 5 && g_term == 0; ++k) CHECK(gptps_step(e, &n) == GPTPS_OK);
        CHECK(g_runs == 2 && g_finished == 1 && g_term == 1);
    } else {
        for (k = 0; k < 5; ++k) CHECK(gptps_step(e, &n) == GPTPS_OK);
        CHECK(g_cancelled == 1 && g_term == 1 && g_finished == 0);
        CHECK(gptps_complete(e, g_tok, GPTPS_OK, NULL, 0) == GPTPS_E_NOTFOUND);
        CHECK(g_term == 1 && g_runs == 1);
    }
    CHECK(gptps_item_state(e, g_h, &ph, &why) == GPTPS_E_NOTFOUND && ph == GPTPS_ITEM_GONE);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(g_term == 1);                               /* exactly one terminal event */
}

int main(void)
{
    run_case(STOP_CANCEL);
    run_case(STOP_RUNNING);
    run_case(STOP_PREEMPT);
    if (fails) { printf("%d pend_stop check(s) FAILED\n", fails); return 1; }
    printf("all pend_stop checks passed\n");
    return 0;
}
