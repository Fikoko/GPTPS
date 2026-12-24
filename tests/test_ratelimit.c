/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_ratelimit.c - addons/gptps_ratelimit in a real engine (its arithmetic, on a
 * clock of its own, is test_ratelimit_unit).
 *
 *  1) MANUAL, per task type: a rule of 1 an hour, bursts of 2, lets two of four
 *     items start and DEFERs the rest - DELAYED / GPTPS_WAIT_DEFERRED, holding no
 *     slot, the next wake about an hour away - while a type with no rule runs freely.
 *     The rule is the task's settings; writing them works live (an unlimited rate
 *     lets the next item start at once), a bad rate is refused, the default rule is
 *     a setting too. Shutdown ends the deferred items once each.
 *  2) A token is not wasted by another constraint: one consulted after this add-on
 *     DENYs an item (dead-lettered: its token comes back) and DEFERs another (it
 *     comes back on the token it already holds, not deferred an hour for a second).
 *  3) THREADED, per tag (ABI 2.12's GPTPS_SUBMIT_TAG): three tenants start one each,
 *     a tenant's second and third wait; every handle reaches exactly one terminal
 *     event and shutdown does not wait out the hour.
 *  4) COST, a shape gate: d items waiting on one key cost O(d) constraint answers
 *     per token without GPTPS_RATELIMIT_BOOK (each token wakes every waiter) and O(1)
 *     with it - counted, not timed.
 *  5) HELD BACK, on actual STARTED times: another constraint shuts for 150 ms in front
 *     of 20 items at 1 per 10 ms (registered before the limiter, and after it), and
 *     with GPTPS_RATELIMIT_BOOK the engine is busy past most of the booked times. When
 *     that ends every start still keeps the rule (tokens used to pile up over the wait
 *     and be spent together), and every item runs.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include "gptps_ratelimit.h"
#include "addon_compat.h"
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

static apx_mutex g_mu;
static int g_ran, g_terminal, g_dead, g_shutdown_dl;

static gptps_status job(gptps_ctx *c, void *u)
{
    (void)c; (void)u;
    apx_mutex_lock(&g_mu); g_ran += 1; apx_mutex_unlock(&g_mu);
    return GPTPS_OK;
}

static void on_event(const gptps_event *ev, void *ud)
{
    (void)ud;
    apx_mutex_lock(&g_mu);
    switch (ev->kind) {
    case GPTPS_EV_FINISHED: case GPTPS_EV_DROPPED: g_terminal += 1; break;
    case GPTPS_EV_DEAD_LETTERED:
        g_terminal += 1; g_dead += 1;
        if (ev->status == GPTPS_E_SHUTDOWN) g_shutdown_dl += 1;
        break;
    case GPTPS_EV_FAILED: if (ev->status == GPTPS_E_CANCELLED) g_terminal += 1; break;
    default: break;
    }
    apx_mutex_unlock(&g_mu);
}

static int get(int *v) { int n; apx_mutex_lock(&g_mu); n = *v; apx_mutex_unlock(&g_mu); return n; }

static void reset(void)
{
    apx_mutex_lock(&g_mu);
    g_ran = g_terminal = g_dead = g_shutdown_dl = 0;
    apx_mutex_unlock(&g_mu);
}

static gptps *open_engine(int manual, uint32_t slots)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_task_def d;
    const char *names[2] = { "t", "u" };
    int i;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = slots;
    cfg.mode = manual ? GPTPS_RUN_MANUAL : GPTPS_RUN_THREADED;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK || !e) return NULL;
    for (i = 0; i < 2; ++i) {
        memset(&d, 0, sizeof d); d.struct_size = sizeof d;
        d.name = names[i]; d.run = job; d.exec = GPTPS_EXEC_INPROC;
        d.default_cost.struct_size = sizeof d.default_cost;
        d.default_policy.struct_size = sizeof d.default_policy;
        if (gptps_register_task(e, &d) != GPTPS_OK) { gptps_shutdown(e); return NULL; }
    }
    gptps_set_event_cb(e, on_event, NULL);
    reset();
    return e;
}

static void step_n(gptps *e, int n) { while (n-- > 0) gptps_step(e, NULL); }

static gptps_status submit_tag(gptps *e, const char *task, uint64_t tag, gptps_handle *h)
{
    gptps_submit_ext x;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x;
    x.base.flags = GPTPS_SUBMIT_TAG;
    x.tag = tag;
    return gptps_submit_ex(e, task, NULL, 0, &x.base, h);
}

static void case_manual_task(void)
{
    gptps *e = open_engine(1, 4);
    gptps_ratelimit *rl = NULL;
    gptps_handle h[6];
    gptps_item_phase ph;
    gptps_wait_reason why;
    uint64_t wake = 0;
    char v[GPTPS_SETTINGS_VALUE_MAX];
    int i;
    CHECK(e != NULL);
    if (!e) return;
    CHECK(gptps_ratelimit_install(e, NULL, &rl) == GPTPS_OK && rl);
    CHECK(gptps_ratelimit_set(rl, "t", 1, 3600000, 2) == GPTPS_OK);
    CHECK(gptps_ratelimit_set(rl, "t", 1, 3600000, 2) == GPTPS_OK);   /* again: replaced, settings kept */
    CHECK(gptps_settings_get(e, "tasks.t.ratelimit.rate", v, sizeof v) == GPTPS_OK && strcmp(v, "1/h") == 0);
    CHECK(gptps_settings_get(e, "tasks.t.ratelimit.burst", v, sizeof v) == GPTPS_OK && strcmp(v, "2") == 0);
    CHECK(gptps_settings_get(e, "ratelimit.rate", v, sizeof v) == GPTPS_OK && strcmp(v, "0") == 0);

    for (i = 0; i < 4; ++i) CHECK(gptps_submit(e, "t", NULL, 0, &h[i]) == GPTPS_OK);
    CHECK(gptps_submit(e, "u", NULL, 0, &h[4]) == GPTPS_OK);
    CHECK(gptps_submit(e, "u", NULL, 0, &h[5]) == GPTPS_OK);
    step_n(e, 4);
    CHECK(get(&g_ran) == 4);                                   /* two of "t", both of "u" */
    for (i = 2; i < 4; ++i) {
        CHECK(gptps_item_state(e, h[i], &ph, &why) == GPTPS_OK);
        CHECK(ph == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_DEFERRED);
    }
    CHECK(gptps_next_wake_ms(e, &wake) == GPTPS_OK);
    CHECK(wake > 3500000 && wake <= 3600000);                  /* the next token, not a poll */

    CHECK(gptps_settings_set(e, "tasks.t.ratelimit.rate", "fast") == GPTPS_E_CONFIG);
    CHECK(gptps_settings_set(e, "ratelimit.rate", "5/250ms") == GPTPS_OK);
    CHECK(gptps_settings_get(e, "ratelimit.rate", v, sizeof v) == GPTPS_OK && strcmp(v, "5/250ms") == 0);
    CHECK(gptps_settings_set(e, "ratelimit.burst", "3") == GPTPS_OK);
    CHECK(gptps_settings_get(e, "ratelimit.burst", v, sizeof v) == GPTPS_OK && strcmp(v, "3") == 0);
    CHECK(gptps_settings_set(e, "ratelimit.rate", "0") == GPTPS_OK);
    CHECK(gptps_settings_set(e, "tasks.t.ratelimit.rate", "off") == GPTPS_OK);   /* live */
    CHECK(gptps_submit(e, "t", NULL, 0, &h[0]) == GPTPS_OK);
    step_n(e, 2);
    CHECK(get(&g_ran) == 5);                                   /* unlimited now: at once */

    CHECK(gptps_shutdown(e) == GPTPS_OK);                      /* the two deferred: once each */
    CHECK(get(&g_terminal) == 7 && get(&g_shutdown_dl) == 2);
    gptps_ratelimit_close(rl);
}

/* consulted AFTER the rate limiter (registered before it): denies tag 7, and defers
 * each other item's first admission by 20 ms. It notes when it deferred and when it
 * was asked again: the engine promises no ask before in->now_ms + 20, and nothing more
 * - two steps can be 20 ms apart on a stalled runner (hal_chaos's clock moves 16 ms at
 * a time), so whether the item has run after the next step or two is not promised. */
static gptps_handle g_seen[16];
static uint64_t g_seen_at[16];
static int g_nseen, g_reasked, g_early;
static gptps_admit_decision picky(const gptps_constraint_input *in, uint32_t *after, void *ud)
{
    int i;
    (void)ud;
    if (in->tag == 7) return GPTPS_DENY;
    for (i = 0; i < g_nseen; ++i) if (g_seen[i] == in->handle) {
        ++g_reasked;
        if (in->now_ms < g_seen_at[i] + 20) ++g_early;
        return GPTPS_ADMIT;
    }
    if (g_nseen < 16) { g_seen_at[g_nseen] = in->now_ms; g_seen[g_nseen++] = in->handle; }
    *after = 20;
    return GPTPS_DEFER;
}

static void case_other_constraint(void)
{
    gptps *e = open_engine(1, 4);
    gptps_ratelimit *rl = NULL;
    gptps_ratelimit_config c;
    gptps_ratelimit_stats s;
    gptps_handle hx, ha, hb;
    gptps_item_phase ph;
    gptps_wait_reason why;
    uint64_t t0;
    CHECK(e != NULL);
    if (!e) return;
    g_nseen = g_reasked = g_early = 0;
    CHECK(gptps_register_constraint(e, picky, NULL) == GPTPS_OK);
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.key = GPTPS_RATELIMIT_KEY_GLOBAL;
    c.count = 1; c.period_ms = 3600000; c.burst = 1;
    CHECK(gptps_ratelimit_install(e, &c, &rl) == GPTPS_OK && rl);

    CHECK(submit_tag(e, "t", 7, &hx) == GPTPS_OK);
    step_n(e, 2);
    CHECK(get(&g_dead) == 1);                                  /* denied after taking a token */
    CHECK(gptps_submit(e, "t", NULL, 0, &ha) == GPTPS_OK);
    step_n(e, 2);
    CHECK(g_nseen == 1);                                       /* the other constraint held it */
    t0 = gptps_now_ms(NULL);
    while (get(&g_ran) < 1 && gptps_now_ms(NULL) - t0 < 10000) { sleep_ms(5); gptps_step(e, NULL); }
    CHECK(get(&g_ran) == 1);                                   /* back on its own token */
    CHECK(g_reasked == 1 && g_early == 0);                     /* and not before its 20 ms */
    CHECK(gptps_submit(e, "t", NULL, 0, &hb) == GPTPS_OK);
    step_n(e, 2);
    CHECK(gptps_item_state(e, hb, &ph, &why) == GPTPS_OK && why == GPTPS_WAIT_DEFERRED);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_ratelimit_get_stats(rl, &s) == GPTPS_OK);
    CHECK(s.admitted == 2 && s.refunded == 1 && s.charges == 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_ratelimit_close(rl);
}

static void case_threaded_tag(void)
{
    gptps *e = open_engine(0, 4);
    gptps_ratelimit *rl = NULL;
    gptps_ratelimit_config c;
    gptps_ratelimit_stats s;
    gptps_handle h[5];
    gptps_item_phase ph;
    gptps_wait_reason why;
    uint64_t tags[5] = { 1, 2, 3, 1, 1 }, t0;
    int i, waiting = 0;
    CHECK(e != NULL);
    if (!e) return;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.key = GPTPS_RATELIMIT_KEY_TAG;
    c.count = 1; c.period_ms = 3600000;
    CHECK(gptps_ratelimit_install(e, &c, &rl) == GPTPS_OK && rl);
    for (i = 0; i < 5; ++i) CHECK(submit_tag(e, "t", tags[i], &h[i]) == GPTPS_OK);
    /* Until the three have ended AND the dispatcher has asked the two others: the three
     * can end before the fourth is even submitted, and nothing promises the pass that
     * asks the last two comes within the 30 ms below (a loaded runner stalls the
     * dispatcher that long) - s.deferred would read 0 or 1. Elapsed time bounds it. */
    t0 = gptps_now_ms(NULL);
    while (gptps_now_ms(NULL) - t0 < 10000) {
        waiting = 0;
        for (i = 3; i < 5; ++i)
            waiting += gptps_item_state(e, h[i], &ph, &why) == GPTPS_OK &&
                       ph == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_DEFERRED;
        if (waiting == 2 && get(&g_terminal) >= 3) break;
        sleep_ms(2);
    }
    CHECK(waiting == 2);
    sleep_ms(30);                                              /* time for a wrong fourth start */
    CHECK(get(&g_ran) == 3 && get(&g_terminal) == 3);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_ratelimit_get_stats(rl, &s) == GPTPS_OK);
    CHECK(s.admitted == 3 && s.deferred >= 2 && s.keys == 3);
    CHECK(gptps_shutdown(e) == GPTPS_OK);                      /* returns now, not in an hour */
    CHECK(get(&g_terminal) == 5 && get(&g_shutdown_dl) == 2);
    gptps_ratelimit_close(rl);
}

/* d items on one key, one token every `per` ms; returns how many DEFER answers it
 * took, and how many of them booked a token (*booked) */
static uint64_t drain(unsigned flags, int d, uint32_t per, uint64_t *booked)
{
    gptps *e = open_engine(1, 4);
    gptps_ratelimit *rl = NULL;
    gptps_ratelimit_config c;
    gptps_ratelimit_stats s;
    gptps_handle h;
    int i, k;
    *booked = 0;
    if (!e) { CHECK(e != NULL); return 0; }
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.key = GPTPS_RATELIMIT_KEY_GLOBAL; c.flags = flags;
    c.count = 1; c.period_ms = per; c.burst = 1;
    CHECK(gptps_ratelimit_install(e, &c, &rl) == GPTPS_OK && rl);
    for (i = 0; i < d; ++i) CHECK(gptps_submit(e, "t", NULL, 0, &h) == GPTPS_OK);
    for (k = 0; k < 20000 && get(&g_ran) < d; ++k) {
        uint64_t w = 0;
        gptps_step(e, NULL);
        if (gptps_next_wake_ms(e, &w) == GPTPS_OK && w > 0) sleep_ms(w > 50 ? 50u : (unsigned)w);
    }
    CHECK(get(&g_ran) == d);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_ratelimit_get_stats(rl, &s) == GPTPS_OK);
    CHECK(s.admitted == (uint64_t)d);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_ratelimit_close(rl);
    *booked = s.booked;
    return s.deferred;
}

/* Booking tells each waiter when its token is due, and the engine asks a DEFERred
 * item again no sooner than retry_after_ms after the ask that deferred it; so a
 * booked item is never asked before its time, and each waiter is DEFERred exactly
 * once (the one answer that booked it), however late the host runs the steps. Every
 * DEFER beyond the bookings is a booked item brought back early and told to wait
 * again - which the engine did when it counted a retry from the start of a slow pass
 * rather than from the ask (40 waiters: 64 answers on a TSan run). */
static void case_book_shape(void)
{
    const int d = 40;
    uint64_t hb, bb;
    uint64_t herd = drain(0, d, 4, &hb);
    uint64_t book = drain(GPTPS_RATELIMIT_BOOK, d, 4, &bb);
    printf("ratelimit: %d waiters, DEFER answers: %llu without booking, %llu with (%llu booked)\n",
           d, (unsigned long long)herd, (unsigned long long)book, (unsigned long long)bb);
    CHECK(herd >= (uint64_t)(4 * d));                          /* about d*d/2: every token wakes all */
    CHECK(hb == 0);
    CHECK(bb < (uint64_t)d);                                   /* the first starts at once */
    CHECK(book == bb);                                         /* each waiter told once, never re-asked early */
}

/* 5) */
static int g_shut, g_over, g_starts;
static uint64_t g_tat;
static gptps_admit_decision gate(const gptps_constraint_input *in, uint32_t *after, void *ud)
{
    (void)in; (void)ud;
    *after = 2;
    return g_shut ? GPTPS_DEFER : GPTPS_ADMIT;
}

/* 1 per 10 ms, burst 1, replayed on the starts: each at least 10 ms after the last */
static void on_start(const gptps_event *ev, void *ud)
{
    (void)ud;
    if (ev->kind != GPTPS_EV_STARTED) return;
    if (ev->ts_ms < g_tat) ++g_over;
    g_tat = ev->ts_ms + 10;
    ++g_starts;
}

static void case_held_back(int gate_first, unsigned flags)
{
    enum { N = 20 };
    gptps *e = open_engine(1, 64);
    gptps_ratelimit *rl = NULL;
    gptps_ratelimit_config c;
    uint64_t t0;
    int i;
    CHECK(e != NULL);
    if (!e) return;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.key = GPTPS_RATELIMIT_KEY_GLOBAL; c.flags = flags;
    c.count = 1; c.period_ms = 10; c.burst = 1;
    if (gate_first) CHECK(gptps_register_constraint(e, gate, NULL) == GPTPS_OK);
    CHECK(gptps_ratelimit_install(e, &c, &rl) == GPTPS_OK && rl);
    if (!gate_first) CHECK(gptps_register_constraint(e, gate, NULL) == GPTPS_OK);
    CHECK(gptps_register_observer(e, on_start, NULL) == GPTPS_OK);
    g_over = g_starts = 0; g_tat = 0;
    g_shut = (flags & GPTPS_RATELIMIT_BOOK) == 0;
    for (i = 0; i < N; ++i) CHECK(gptps_submit(e, "t", NULL, 0, NULL) == GPTPS_OK);
    gptps_step(e, NULL);
    t0 = gptps_now_ms(NULL);
    while (gptps_now_ms(NULL) - t0 < 150) {          /* shut, or (BOOK) not stepped at all */
        sleep_ms(1);
        if (g_shut) gptps_step(e, NULL);
    }
    CHECK(g_starts <= 1 && (!g_shut || g_starts == 0));
    g_shut = 0;
    t0 = gptps_now_ms(NULL);
    while (get(&g_ran) < N && gptps_now_ms(NULL) - t0 < 20000) { gptps_step(e, NULL); sleep_ms(1); }
    CHECK(get(&g_ran) == N && g_starts == N);
    CHECK(g_over == 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_ratelimit_close(rl);
}

int main(void)
{
    apx_mutex_init(&g_mu);
    case_manual_task();
    case_other_constraint();
    case_threaded_tag();
    case_book_shape();
    case_held_back(0, 0);
    case_held_back(1, 0);
    case_held_back(0, GPTPS_RATELIMIT_BOOK);
    apx_mutex_destroy(&g_mu);
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("ratelimit: ok\n");
    return 0;
}
