/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_constraint.c - constraint hooks (admit/deny/defer) + observers.
 * Proves the modular admission/observer seams are wired into the dispatcher.
 */
#include "gptps.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static int g_finished, g_dead, g_denied, g_defers, g_primary, g_obs;
static int inc(int *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static int get(int *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static void reset(void) { g_finished=g_dead=g_denied=g_defers=g_primary=g_obs=0; }

static gptps_status noop(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_OK; }

static void cb(const gptps_event *ev, void *ud)
{
    (void)ud;
    inc(&g_primary);
    if (ev->kind == GPTPS_EV_FINISHED) inc(&g_finished);
    else if (ev->kind == GPTPS_EV_DEAD_LETTERED) { inc(&g_dead); if (ev->status == GPTPS_E_DENIED) inc(&g_denied); }
}
static void observer(const gptps_event *ev, void *ud) { (void)ev; (void)ud; inc(&g_obs); }

/* defer the first two admission attempts, then admit */
static gptps_admit_decision defer_then_admit(const gptps_constraint_input *in, uint32_t *ra, void *ud)
{
    (void)in; (void)ud;
    if (inc(&g_defers) <= 2) { *ra = 1; return GPTPS_DEFER; }
    return GPTPS_ADMIT;
}
static gptps_admit_decision always_deny(const gptps_constraint_input *in, uint32_t *ra, void *ud)
{
    (void)in; (void)ra; (void)ud; return GPTPS_DENY;
}

/* per-item dedup keyed on the item's PAYLOAD - impossible before v1.9, when the
 * constraint gained item identity (in->payload / in->handle). Runs only on the
 * single dispatcher thread, so the seen[] set needs no lock. */
static char seen[8][32];
static int  seen_n;
static int  g_saw_handle;   /* the hook observed a populated item handle */
static gptps_admit_decision dedup_gate(const gptps_constraint_input *in, uint32_t *ra, void *ud)
{
    char key[32]; int i;
    (void)ra; (void)ud;
    if (in->handle != 0) g_saw_handle = 1;
    if (!in->payload || in->payload_len == 0) return GPTPS_ADMIT;
    snprintf(key, sizeof key, "%.*s", (int)in->payload_len, (const char *)in->payload);
    for (i = 0; i < seen_n; ++i)
        if (strcmp(seen[i], key) == 0) return GPTPS_DENY;   /* duplicate -> E_DENIED */
    if (seen_n < 8) { snprintf(seen[seen_n], sizeof seen[seen_n], "%s", key); ++seen_n; }
    return GPTPS_ADMIT;
}

/* A hook that names the exact time its answer changes, as a rate limiter's booked
 * token does: each item's first ask is DEFERred for SLOW_RETRY ms counted from
 * that ask's now_ms, and it is admitted when asked at or after that - so an ask
 * before it is the engine bringing the item back early. Each first ask also holds
 * the dispatcher until the clock has moved SLOW_HOLD ms on, standing in for a pass
 * that is slow (a sanitizer, a loaded host, many items deferred in one pass): the
 * next item's hook is asked later than the pass began. */
#define SLOW_N     4
#define SLOW_RETRY 10u
#define SLOW_HOLD  3u
static gptps_handle g_slow_h[SLOW_N];
static uint64_t     g_slow_due[SLOW_N];
static int          g_slow_n, g_slow_early;
static gptps_admit_decision slow_booker(const gptps_constraint_input *in, uint32_t *ra, void *ud)
{
    int i;
    (void)ud;
    for (i = 0; i < g_slow_n; ++i) {
        if (g_slow_h[i] != in->handle) continue;
        if (in->now_ms >= g_slow_due[i]) return GPTPS_ADMIT;
        g_slow_early += 1;                              /* asked back before its time */
        *ra = (uint32_t)(g_slow_due[i] - in->now_ms);
        return GPTPS_DEFER;
    }
    if (g_slow_n >= SLOW_N) return GPTPS_DENY;
    g_slow_h[g_slow_n] = in->handle;
    g_slow_due[g_slow_n] = in->now_ms + SLOW_RETRY;
    g_slow_n += 1;
    while (gptps_now_ms(NULL) < in->now_ms + SLOW_HOLD) { }
    *ra = SLOW_RETRY;
    return GPTPS_DEFER;
}

static void reg_noop(gptps *e)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "noop"; d.run = noop; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1024;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

int main(void)
{
    gptps *e;
    gptps_handle h;
    int i;

    /* 1) DEFER then ADMIT: task is held twice, then runs */
    reset();
    CHECK(gptps_open(NULL, &e) == GPTPS_OK);
    gptps_set_event_cb(e, cb, NULL);
    CHECK(gptps_register_constraint(e, defer_then_admit, NULL) == GPTPS_OK);
    reg_noop(e);
    CHECK(gptps_submit(e, "noop", NULL, 0, &h) == GPTPS_OK);
    gptps_shutdown(e);
    CHECK(get(&g_finished) == 1);
    CHECK(get(&g_defers) == 3);  /* 2 defers + 1 admit */

    /* 2) DENY -> dead-lettered with E_DENIED, never runs */
    reset();
    CHECK(gptps_open(NULL, &e) == GPTPS_OK);
    gptps_set_event_cb(e, cb, NULL);
    CHECK(gptps_register_constraint(e, always_deny, NULL) == GPTPS_OK);
    reg_noop(e);
    CHECK(gptps_submit(e, "noop", NULL, 0, &h) == GPTPS_OK);
    gptps_shutdown(e);
    CHECK(get(&g_dead) == 1);
    CHECK(get(&g_denied) == 1);
    CHECK(get(&g_finished) == 0);

    /* 3) observer receives the same events as the primary callback */
    reset();
    CHECK(gptps_open(NULL, &e) == GPTPS_OK);
    gptps_set_event_cb(e, cb, NULL);
    CHECK(gptps_register_observer(e, observer, NULL) == GPTPS_OK);
    reg_noop(e);
    for (i = 0; i < 3; ++i) CHECK(gptps_submit(e, "noop", NULL, 0, &h) == GPTPS_OK);
    gptps_shutdown(e);
    CHECK(get(&g_obs) == get(&g_primary)); /* observer saw everything the primary did */
    CHECK(get(&g_obs) > 0);

    /* 4) PER-ITEM dedup via item context: duplicate payloads are denied, unique
     *    ones run. Exercises in->payload + in->handle (the v1.9 seam fix). */
    reset(); seen_n = 0; g_saw_handle = 0;
    CHECK(gptps_open(NULL, &e) == GPTPS_OK);
    gptps_set_event_cb(e, cb, NULL);
    CHECK(gptps_register_constraint(e, dedup_gate, NULL) == GPTPS_OK);
    reg_noop(e);
    CHECK(gptps_submit(e, "noop", "A", 1, &h) == GPTPS_OK);
    CHECK(gptps_submit(e, "noop", "A", 1, &h) == GPTPS_OK);  /* duplicate payload */
    CHECK(gptps_submit(e, "noop", "B", 1, &h) == GPTPS_OK);
    gptps_shutdown(e);
    CHECK(get(&g_finished) == 2);   /* unique "A" and "B" ran */
    CHECK(get(&g_denied) == 1);     /* the duplicate "A" was denied */
    CHECK(g_saw_handle == 1);       /* the hook actually saw a populated handle */

    /* 5) unregister (quiescent): a removed deny-constraint stops blocking and a
     *    removed observer stops receiving. All mutations happen before submit. */
    reset();
    CHECK(gptps_open(NULL, &e) == GPTPS_OK);
    gptps_set_event_cb(e, cb, NULL);
    reg_noop(e);
    CHECK(gptps_register_observer(e, observer, NULL) == GPTPS_OK);
    CHECK(gptps_register_constraint(e, always_deny, NULL) == GPTPS_OK);
    CHECK(gptps_unregister_constraint(e, always_deny, NULL) == GPTPS_OK);
    CHECK(gptps_unregister_constraint(e, always_deny, NULL) == GPTPS_E_NOTFOUND); /* already gone */
    CHECK(gptps_unregister_observer(e, observer, NULL) == GPTPS_OK);
    CHECK(gptps_unregister_observer(e, observer, NULL) == GPTPS_E_NOTFOUND);
    CHECK(gptps_submit(e, "noop", NULL, 0, &h) == GPTPS_OK);
    gptps_shutdown(e);
    CHECK(get(&g_finished) == 1);   /* ran: the deny-constraint was removed */
    CHECK(get(&g_dead) == 0);       /* not denied */
    CHECK(get(&g_obs) == 0);        /* the removed observer never fired */

    /* 6) retry_after_ms counts from the ask's now_ms, not from when the pass began:
     *    SLOW_N items deferred in one slow pass each come back at their own time,
     *    none early (counted from the pass's start, the later ones came back up to
     *    (SLOW_N-1)*SLOW_HOLD ms early and were deferred again). MANUAL, so the one
     *    pass that defers them all is this thread's gptps_step. */
    reset(); g_slow_n = 0; g_slow_early = 0;
    {
        gptps_config cfg;
        uint64_t until;
        memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
        cfg.mode = GPTPS_RUN_MANUAL;
        e = NULL;
        CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK && e);
        if (e) {
            gptps_set_event_cb(e, cb, NULL);
            CHECK(gptps_register_constraint(e, slow_booker, NULL) == GPTPS_OK);
            reg_noop(e);
            for (i = 0; i < SLOW_N; ++i) CHECK(gptps_submit(e, "noop", NULL, 0, &h) == GPTPS_OK);
            until = gptps_now_ms(NULL) + 10000u;
            while (get(&g_finished) < SLOW_N && gptps_now_ms(NULL) < until) gptps_step(e, NULL);
            CHECK(get(&g_finished) == SLOW_N);
            CHECK(g_slow_n == SLOW_N);
            CHECK(g_slow_early == 0);
            gptps_shutdown(e);
        }
    }

    if (fails) { printf("%d constraint check(s) FAILED\n", fails); return 1; }
    printf("all constraint/observer checks passed\n");
    return 0;
}
