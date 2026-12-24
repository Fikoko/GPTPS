/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_balance.c - the late-binding router above gptps_pool. Proves:
 *   - distribution: with one long item and many short ones, the short ones all land
 *     on the shard that is free, and the total time is the long item's, not a queue
 *     stuck behind it (round-robin would put half the short ones behind the long one)
 *   - ordering in the router: priority first, then FIFO
 *   - one terminal event per balance handle, including for cancelled-while-queued,
 *     cancelled-while-dispatched, unknown-at-dispatch and still-queued-at-close items
 *   - gauges: queued / shard_load rise and fall as work moves
 *   - depth: a shard is never handed more than shard_depth at once
 *   - a tag (GPTPS_SUBMIT_TAG, ABI 2.12) reaches the shard's item and its body, and
 *     is on every event of the item - the router's own QUEUED and cancel as well
 *     as the shard's forwarded ones
 *   - an item that snoozes, waits out a retry's or a requeue's backoff, or whose attempt
 *     is pending, gives its place in the shard
 *     up: other work goes to the idle shard at once, not when the snooze is over; short
 *     snoozes do not let the backlog pile up in the shard; a shard full of sleepers
 *     sends an item back to the router, not to the dead letters
 * Headless / portable.
 */
#include "gptps_balance.h"
#include "gptps_stats.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static int get(int *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static void spin_ms(gptps_ctx *c, unsigned ms)
{ uint64_t s = gptps_now_ms(c); while (gptps_now_ms(c) - s < ms) { if (gptps_is_cancelled(c)) return; } }
static gptps_status t_long(gptps_ctx *c, void *u)  { (void)u; spin_ms(c, 200); return GPTPS_OK; }
static gptps_status t_short(gptps_ctx *c, void *u) { (void)u; spin_ms(c, 10);  return GPTPS_OK; }
static gptps_status t_block(gptps_ctx *c, void *u)
{ int *go = (int *)u; while (!get(go) && !gptps_is_cancelled(c)) { } return GPTPS_OK; }

/* event log from the balancer: terminal counts per handle, and the STARTED order */
#define MAXH 64
static int  terminals[MAXH];
static int  started_order[MAXH], nstarted;
static int  dead_shutdown, dropped_shutdown, cancelled, shutdown_flagged;
static void on_ev(const gptps_event *ev, void *u)
{
    (void)u;
    if (ev->handle < MAXH) {
        if (ev->kind == GPTPS_EV_STARTED) {          /* a poller starts more often than that */
            int at = __atomic_fetch_add(&nstarted, 1, __ATOMIC_SEQ_CST);
            if (at < MAXH) started_order[at] = (int)ev->handle;
        }
        if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DROPPED || ev->kind == GPTPS_EV_DEAD_LETTERED ||
            (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED))
            __atomic_add_fetch(&terminals[ev->handle], 1, __ATOMIC_SEQ_CST);
    }
    if (ev->kind == GPTPS_EV_DEAD_LETTERED && ev->status == GPTPS_E_SHUTDOWN) __atomic_add_fetch(&dead_shutdown, 1, __ATOMIC_SEQ_CST);
    if (ev->kind == GPTPS_EV_DROPPED && ev->status == GPTPS_E_SHUTDOWN) __atomic_add_fetch(&dropped_shutdown, 1, __ATOMIC_SEQ_CST);
    if (ev->flags & GPTPS_EV_FLAG_SHUTDOWN) __atomic_add_fetch(&shutdown_flagged, 1, __ATOMIC_SEQ_CST);
    if (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED) __atomic_add_fetch(&cancelled, 1, __ATOMIC_SEQ_CST);
}
static void reset_log(void) { memset(terminals, 0, sizeof terminals); nstarted = 0; dead_shutdown = dropped_shutdown = cancelled = shutdown_flagged = 0; }
static int terminal_total(void) { int i, n = 0; for (i = 0; i < MAXH; ++i) n += get(&terminals[i]); return n; }
static void wait_terminals(int n)
{ uint64_t s = gptps_now_ms(NULL); while (terminal_total() < n && gptps_now_ms(NULL) - s < 5000) { } }

static void reg(gptps_pool *p, const char *n, gptps_run_fn f, void *ud)
{
    gptps_task_def d; memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = n; d.run = f; d.exec = GPTPS_EXEC_INPROC; d.user_data = ud;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_pool_register_task(p, &d) == GPTPS_OK);
}
/* a service body: loops until stopped, like every supervised instance must */
static gptps_status t_svc(gptps_ctx *c, void *u)
{ (void)u; while (!gptps_is_cancelled(c)) { } return GPTPS_E_CANCELLED; }

static void reg_service(gptps_pool *p, const char *n, gptps_run_fn f)
{
    gptps_task_def d; memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = n; d.run = f; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.flags = GPTPS_TASK_SERVICE;           /* legal on a pool; NOT through a balancer */
    CHECK(gptps_pool_register_task(p, &d) == GPTPS_OK);
}

static gptps_pool *open_pool(size_t nshards)
{
    gptps_config cfg; gptps_pool *p; size_t i;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1; cfg.limits.max_memory_bytes = 1024;
    p = gptps_pool_open(nshards, &cfg);
    CHECK(p != NULL);
    for (i = 0; i < nshards; ++i) gptps_settings_set(gptps_pool_shard(p, i), "limits.shutdown_grace_ms", "500");
    return p;
}

/* 1) distribution + time: 2 shards x 1 worker, depth 1 (no prefetch). One long
 *    (200ms) then 6 short (10ms). Balanced: every short goes to the free shard;
 *    total ~200ms. Round-robin would queue 3 shorts behind the long one. */
static void test_distribution(void)
{
    gptps_pool *p = open_pool(2); gptps_balance *b; gptps_balance_handle h;
    gptps_stats *st0, *st1; gptps_stats_counters c0, c1; int i; uint64_t t0;
    gptps_balance_config bc; memset(&bc, 0, sizeof bc); bc.struct_size = sizeof bc; bc.shard_depth = 1;
    reset_log();
    reg(p, "long", t_long, NULL); reg(p, "short", t_short, NULL);
    st0 = gptps_stats_install(gptps_pool_shard(p, 0)); st1 = gptps_stats_install(gptps_pool_shard(p, 1));
    b = gptps_balance_open(p, &bc);
    CHECK(b != NULL);
    gptps_balance_set_event_cb(b, on_ev, NULL);

    t0 = gptps_now_ms(NULL);
    CHECK(gptps_balance_submit(b, "long", NULL, 0, &h) == GPTPS_OK);
    for (i = 0; i < 6; ++i) CHECK(gptps_balance_submit(b, "short", NULL, 0, &h) == GPTPS_OK);
    wait_terminals(7);
    CHECK(gptps_now_ms(NULL) - t0 < 500);            /* the long item's time (200ms), not a queue behind it */
    CHECK(terminal_total() == 7);
    gptps_stats_total(st0, &c0); gptps_stats_total(st1, &c1);
    /* whichever shard took the long item started exactly 1; the other took all 6.
     * (`started`, not `finished`: the balancer's terminal event may be observed a
     * moment before the stats observer sees the same FINISHED - two observers on one
     * event - but every EARLIER event on an engine is fully delivered first.) */
    CHECK((c0.started == 1 && c1.started == 6) || (c0.started == 6 && c1.started == 1));
    CHECK(gptps_balance_queued(b) == 0);
    CHECK(gptps_balance_shard_load(b, 0) == 0 && gptps_balance_shard_load(b, 1) == 0);

    gptps_pool_close(p);
    gptps_balance_close(b);
    gptps_stats_close(st0); gptps_stats_close(st1);
}

/* 2) router ordering (priority, then FIFO), gauges, depth, cancel-while-queued */
static void test_order_and_cancel(void)
{
    gptps_pool *p = open_pool(1); gptps_balance *b; gptps_balance_handle hb, ha, hp, hc, hz; int go = 0;
    gptps_balance_config bc; memset(&bc, 0, sizeof bc); bc.struct_size = sizeof bc; bc.shard_depth = 1;
    reset_log();
    reg(p, "block", t_block, &go); reg(p, "short", t_short, NULL);
    b = gptps_balance_open(p, &bc);
    gptps_balance_set_event_cb(b, on_ev, NULL);

    CHECK(gptps_balance_submit(b, "nope", NULL, 0, &hz) == GPTPS_E_NOTFOUND);
    CHECK(gptps_balance_submit(b, "block", NULL, 0, &hb) == GPTPS_OK);          /* dispatched: occupies the shard */
    CHECK(gptps_balance_submit_ex(b, "short", NULL, 0, 0, &ha) == GPTPS_OK);    /* queued here, prio 0 */
    CHECK(gptps_balance_submit_ex(b, "short", NULL, 0, 5, &hp) == GPTPS_OK);    /* queued here, prio 5 */
    CHECK(gptps_balance_submit_ex(b, "short", NULL, 0, 0, &hc) == GPTPS_OK);    /* queued here, prio 0, to cancel */
    CHECK(gptps_balance_queued(b) == 3);
    CHECK(gptps_balance_shard_load(b, 0) == 1);                                  /* depth 1: only block handed over */

    CHECK(gptps_balance_cancel(b, hc) == GPTPS_OK);
    CHECK(get(&cancelled) == 1 && get(&terminals[hc]) == 1);                    /* one terminal, right away */
    CHECK(gptps_balance_cancel(b, hc) == GPTPS_E_NOTFOUND);
    CHECK(gptps_balance_queued(b) == 2);

    __atomic_store_n(&go, 1, __ATOMIC_SEQ_CST);
    wait_terminals(4);
    CHECK(terminal_total() == 4);
    CHECK(get(&nstarted) == 3);
    CHECK(started_order[0] == (int)hb && started_order[1] == (int)hp && started_order[2] == (int)ha);   /* block, then prio 5, then prio 0 */
    CHECK(gptps_balance_cancel(b, ha) == GPTPS_E_NOTFOUND);                     /* finished: gone */

    gptps_pool_close(p);
    gptps_balance_close(b);
}

/* 3) cancel-while-dispatched forwards to the shard; close with work still queued
 *    gives every remaining handle exactly one terminal event */
static void test_dispatched_cancel_and_close(void)
{
    gptps_pool *p = open_pool(1); gptps_balance *b; gptps_balance_handle hb, h, hs[4]; int go = 0, i;
    gptps_balance_config bc; memset(&bc, 0, sizeof bc); bc.struct_size = sizeof bc; bc.shard_depth = 1;
    reset_log();
    reg(p, "block", t_block, &go); reg(p, "short", t_short, NULL);
    b = gptps_balance_open(p, &bc);
    gptps_balance_set_event_cb(b, on_ev, NULL);

    CHECK(gptps_balance_submit(b, "block", NULL, 0, &hb) == GPTPS_OK);
    for (i = 0; i < 5; ++i) CHECK(gptps_balance_submit(b, "short", NULL, 0, &h) == GPTPS_OK);
    CHECK(gptps_balance_queued(b) == 5);

    CHECK(gptps_balance_cancel(b, hb) == GPTPS_OK);   /* dispatched: gptps_cancel on the shard */
    wait_terminals(1);
    CHECK(get(&terminals[hb]) == 1);
    /* the shard is now free, so the router drains the 5 shorts normally */
    wait_terminals(6);
    CHECK(terminal_total() == 6);

    /* now: block the shard again and leave work queued in the router across close */
    __atomic_store_n(&go, 0, __ATOMIC_SEQ_CST);
    reset_log();
    CHECK(gptps_balance_submit(b, "block", NULL, 0, &hb) == GPTPS_OK);
    for (i = 0; i < 4; ++i) CHECK(gptps_balance_submit(b, "short", NULL, 0, &hs[i]) == GPTPS_OK);
    CHECK(gptps_balance_queued(b) == 4);
    gptps_pool_close(p);       /* grace 500ms cancels block -> its terminal frees room, but the
                                * pool is closing, so the router hands nothing over: all four
                                * are DROPPED/E_SHUTDOWN at balance_close */
    gptps_balance_close(b);
    CHECK(terminal_total() == 5);
    CHECK(get(&dead_shutdown) + get(&dropped_shutdown) == 4);
    CHECK(get(&shutdown_flagged) == 4);   /* this module's own: each refused dispatch */
    CHECK(get(&terminals[hb]) == 1);                             /* exactly one each */
    for (i = 0; i < 4; ++i) CHECK(get(&terminals[hs[i]]) == 1);
}

/* 4) a service is refused at the boundary. Routed through here it would corrupt the
 *    router's own load accounting, and nothing in the event stream would show it: a
 *    service's FIRST run ends with its own terminal event, which this module takes
 *    for the item finishing - it drops the shard mapping, decrements that shard's
 *    load and frees the item, while the instance is still on the shard and about to
 *    restart. The router then believes in a free slot that does not exist, for good.
 *    Measured before the check: shard loads [0,0] with the instance still running.
 *
 *    Worse, losing the item loses the only handle close() had on it. Without the
 *    refusal this very test does not merely fail, it CRASHES: gptps_balance_close
 *    frees the balancer while the instance is still running with this module's
 *    observer registered, and ASan reports a heap-use-after-free in observe() on a
 *    worker thread. Forwarding was never the problem (a later terminal event for the
 *    same shard handle finds no mapping, so a balance handle still reaches exactly
 *    one) - which is why this had to be refused at the boundary, not detected. */
static void test_service_is_refused(void)
{
    gptps_pool *p = open_pool(2); gptps_balance *b; gptps_balance_handle h = 12345;
    gptps_balance_config bc; memset(&bc, 0, sizeof bc);
    bc.struct_size = sizeof bc; bc.shard_depth = 2;
    reset_log();
    reg(p, "plain", t_short, NULL);
    reg_service(p, "svc", t_svc);
    b = gptps_balance_open(p, &bc);
    CHECK(b != NULL);
    if (!b) { gptps_pool_close(p); return; }
    gptps_balance_set_event_cb(b, on_ev, NULL);

    CHECK(gptps_balance_submit(b, "svc", NULL, 0, &h) == GPTPS_E_INVAL);
    CHECK(h == 0);                                   /* refused: no handle issued */
    CHECK(gptps_balance_queued(b) == 0);
    CHECK(gptps_balance_shard_load(b, 0) == 0 && gptps_balance_shard_load(b, 1) == 0);
    CHECK(terminal_total() == 0);                    /* and no phantom terminal event */

    /* an ordinary type on the same pool is untouched by the check */
    CHECK(gptps_balance_submit(b, "plain", NULL, 0, &h) == GPTPS_OK);
    wait_terminals(1);
    CHECK(terminal_total() == 1);

    gptps_balance_close(b); gptps_pool_close(p);
}

/* 5) the service check reads nothing another thread can free. It walked
 *    gptps_task_get_info and strcmp'd the returned `name`, which is borrowed only
 *    until the registry next changes: an unregister on another thread (reg_destroy
 *    runs after the engine lock is dropped) freed it mid-compare. Types registered
 *    later are walked FIRST, so churning 16 of them on shard 0 while submitting a type
 *    registered before them puts every compare before the match on a name that may
 *    be going away. The churn registers at runtime, which the header calls setup-time
 *    work; the engine's locks support it, and nothing else keeps the frees coming.
 *    ASan/TSan only - a plain build reads the freed bytes without noticing. Before the
 *    fix: heap-use-after-free in task_is_service in every run. The churn runs on a
 *    worker of a separate engine, so the test needs no raw threads. */
static int churn_stop;
static gptps_status t_nop(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }
static gptps_status t_churn(gptps_ctx *c, void *u)
{
    gptps *e0 = (gptps *)u; char names[16][40]; int i;
    for (i = 0; i < 16; ++i) snprintf(names[i], sizeof names[i], "churn%02d_abcdefghijklmnop", i);
    while (!get(&churn_stop) && !gptps_is_cancelled(c)) {
        gptps_task_def d;
        for (i = 0; i < 16; ++i) {
            memset(&d, 0, sizeof d);
            d.struct_size = sizeof d; d.name = names[i]; d.run = t_nop; d.exec = GPTPS_EXEC_INPROC;
            d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1;
            d.default_policy.struct_size = sizeof d.default_policy;
            gptps_register_task(e0, &d);
        }
        for (i = 0; i < 16; ++i) gptps_unregister_task(e0, names[i], GPTPS_REMOVE_CANCEL);
    }
    return GPTPS_OK;
}
static void test_service_check_vs_unregister(void)
{
    gptps_pool *p = open_pool(1); gptps_balance *b; gptps *ec = NULL; gptps_task_def d;
    gptps_balance_handle h; uint64_t t0; unsigned long n = 0;
    reset_log();
    reg(p, "plain", t_nop, NULL);                   /* registered first: walked last */
    b = gptps_balance_open(p, NULL);
    CHECK(b != NULL);
    CHECK(gptps_open(NULL, &ec) == GPTPS_OK);
    if (!b || !ec) { if (ec) gptps_shutdown(ec); gptps_pool_close(p); gptps_balance_close(b); return; }
    gptps_balance_set_event_cb(b, on_ev, NULL);
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "churn"; d.run = t_churn; d.user_data = gptps_pool_shard(p, 0);
    d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(ec, &d) == GPTPS_OK);
    __atomic_store_n(&churn_stop, 0, __ATOMIC_SEQ_CST);
    CHECK(gptps_submit(ec, "churn", NULL, 0, NULL) == GPTPS_OK);

    t0 = gptps_now_ms(NULL);
    while (gptps_now_ms(NULL) - t0 < 1000) {
        if (gptps_balance_queued(b) > 1000) continue;   /* keep the router queue bounded */
        CHECK(gptps_balance_submit(b, "plain", NULL, 0, &h) == GPTPS_OK);
        ++n;
    }
    __atomic_store_n(&churn_stop, 1, __ATOMIC_SEQ_CST);
    gptps_shutdown(ec);
    CHECK(n > 0);
    gptps_pool_close(p); gptps_balance_close(b);    /* the documented order */
}

/* 6) submit and cancel read nothing after the lock that another thread may free.
 *    Once b->mu drops, a queued item is reachable from the heap: a shard worker
 *    finishing earlier work runs dispatch_locked, which can pop it and - once it ends,
 *    or at once if it was cancelled - free it. submit_ex then read the item for the
 *    caller's handle and the QUEUED event, and cancel read it for the FAILED /
 *    CANCELLED one. Here the main thread submits and cancels top-priority items
 *    while the shard's own worker keeps dispatching filler work. ASan/TSan only.
 *    Before the fix: heap-use-after-free in gptps_balance_cancel or submit_ex. */
static void test_submit_and_cancel_read_nothing_freed(void)
{
    gptps_pool *p = open_pool(1); gptps_balance *b; gptps_balance_handle h;
    uint64_t t0; unsigned long cancelled_q = 0;
    reset_log();
    reg(p, "t", t_nop, NULL);
    b = gptps_balance_open(p, NULL);
    CHECK(b != NULL);
    if (!b) { gptps_pool_close(p); return; }
    gptps_balance_set_event_cb(b, on_ev, NULL);
    t0 = gptps_now_ms(NULL);
    while (gptps_now_ms(NULL) - t0 < 1000) {
        if (gptps_balance_queued(b) < 64)
            CHECK(gptps_balance_submit(b, "t", NULL, 0, &h) == GPTPS_OK);   /* filler */
        h = 0;
        if (gptps_balance_submit_ex(b, "t", NULL, 0, 100, &h) == GPTPS_OK && h &&
            gptps_balance_cancel(b, h) == GPTPS_OK) ++cancelled_q;
    }
    CHECK(cancelled_q > 0);
    gptps_pool_close(p); gptps_balance_close(b);    /* the documented order */
}

/* 7) close hands out no more backlog. Shard 0 holds work only a cancel ends; shard 1
 *    holds a 150 ms item; three more wait in the router. Shards close one after
 *    another, so shard 1 finishes its item while shard 0 is still in its grace - and
 *    the router used to hand the backlog to shard 1, still open, which STARTED it
 *    after close had been asked for (whether an item ran or was dead-lettered
 *    depended on which shard was least loaded). Now none starts: all three are
 *    DROPPED with GPTPS_E_SHUTDOWN at balance_close. */
static int started_after_close;
static int closing_flag;
static void on_ev_close(const gptps_event *ev, void *u)
{
    on_ev(ev, u);
    if (ev->kind == GPTPS_EV_STARTED && get(&closing_flag) && ev->task_name && strcmp(ev->task_name, "short") == 0)
        __atomic_add_fetch(&started_after_close, 1, __ATOMIC_SEQ_CST);
}
static gptps_status t_150(gptps_ctx *c, void *u) { (void)u; spin_ms(c, 150); return GPTPS_OK; }
static void test_close_hands_out_nothing(void)
{
    gptps_pool *p = open_pool(2); gptps_balance *b; gptps_balance_handle h; int go = 0, i;
    gptps_balance_config bc; memset(&bc, 0, sizeof bc); bc.struct_size = sizeof bc; bc.shard_depth = 1;
    reset_log();
    reg(p, "block", t_block, &go); reg(p, "brief", t_150, NULL); reg(p, "short", t_short, NULL);
    b = gptps_balance_open(p, &bc);
    CHECK(b != NULL);
    if (!b) { gptps_pool_close(p); return; }
    gptps_balance_set_event_cb(b, on_ev_close, NULL);
    CHECK(gptps_balance_submit(b, "block", NULL, 0, &h) == GPTPS_OK);   /* shard 0 (ties: lowest) */
    CHECK(gptps_balance_submit(b, "brief", NULL, 0, &h) == GPTPS_OK);   /* shard 1 */
    for (i = 0; i < 3; ++i) CHECK(gptps_balance_submit(b, "short", NULL, 0, &h) == GPTPS_OK);
    CHECK(gptps_balance_queued(b) == 3);
    __atomic_store_n(&closing_flag, 1, __ATOMIC_SEQ_CST);
    gptps_pool_close(p);
    gptps_balance_close(b);
    __atomic_store_n(&closing_flag, 0, __ATOMIC_SEQ_CST);
    CHECK(get(&started_after_close) == 0);      /* was 1 or more */
    CHECK(get(&dropped_shutdown) == 3);
    CHECK(terminal_total() == 5);
}

/* 8) the tag: one shard, depth 1, held by a blocker, so tagged work waits in the router */
#define TEV_MAX 64
static gptps_balance_handle t_h[TEV_MAX];
static gptps_event_kind     t_kind[TEV_MAX];
static uint64_t             t_tag[TEV_MAX];
static int                  t_n, t_lock;
static uint64_t             t_body_tag;
static void tag_ev(const gptps_event *ev, void *u)
{
    (void)u;
    while (__atomic_exchange_n(&t_lock, 1, __ATOMIC_SEQ_CST)) { }
    if (t_n < TEV_MAX) { t_h[t_n] = ev->handle; t_kind[t_n] = ev->kind; t_tag[t_n] = ev->tag; ++t_n; }
    __atomic_store_n(&t_lock, 0, __ATOMIC_SEQ_CST);
    on_ev(ev, u);
}
static gptps_status t_tagged(gptps_ctx *c, void *u) { (void)u; t_body_tag = gptps_ctx_tag(c); return GPTPS_OK; }
static int tag_count(gptps_balance_handle h, gptps_event_kind k, uint64_t tag)
{
    int i, n = 0;
    for (i = 0; i < t_n; ++i) if (t_h[i] == h && t_kind[i] == k && t_tag[i] == tag) ++n;
    return n;
}
static void test_tag(void)
{
    gptps_pool *p = open_pool(1); gptps_balance *b; gptps_balance_handle hb, ha, hc; int go = 0;
    gptps_submit_ext x;
    gptps_balance_config bc; memset(&bc, 0, sizeof bc); bc.struct_size = sizeof bc; bc.shard_depth = 1;
    reset_log(); t_n = 0; t_body_tag = 0;
    reg(p, "block", t_block, &go); reg(p, "tagged", t_tagged, NULL);
    b = gptps_balance_open(p, &bc);
    CHECK(b != NULL); if (!b) { gptps_pool_close(p); return; }
    gptps_balance_set_event_cb(b, tag_ev, NULL);
    CHECK(gptps_balance_submit(b, "block", NULL, 0, &hb) == GPTPS_OK);
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_TAG; x.tag = 0xBA1A;
    CHECK(gptps_balance_submit_opts(b, "tagged", NULL, 0, &x.base, &ha) == GPTPS_OK);
    x.tag = 0xCC;
    CHECK(gptps_balance_submit_opts(b, "tagged", NULL, 0, &x.base, &hc) == GPTPS_OK);
    CHECK(gptps_balance_queued(b) == 2);
    CHECK(gptps_balance_cancel(b, hc) == GPTPS_OK);                 /* still in the router */
    __atomic_store_n(&go, 1, __ATOMIC_SEQ_CST);
    wait_terminals(3);
    gptps_pool_close(p);
    gptps_balance_close(b);
    CHECK(tag_count(ha, GPTPS_EV_QUEUED, 0xBA1A) == 1);             /* the router's own */
    CHECK(tag_count(ha, GPTPS_EV_STARTED, 0xBA1A) == 1);            /* the shard's, forwarded */
    CHECK(tag_count(ha, GPTPS_EV_FINISHED, 0xBA1A) == 1);
    CHECK(tag_count(hc, GPTPS_EV_QUEUED, 0xCC) == 1);
    CHECK(tag_count(hc, GPTPS_EV_FAILED, 0xCC) == 1);               /* the router's cancel */
    CHECK(tag_count(hb, GPTPS_EV_FINISHED, 0) == 1);                /* untagged stays 0 */
    CHECK(t_body_tag == 0xBA1A);
}

/* 9) snoozed and pending items do not occupy a shard. `hour` sleeps an hour, `pend` waits
 *    for a gptps_complete, `poll` snoozes for 0 ms until told to stop. */
static gptps_completion g_tok[4];
static int g_ntok, g_polls, g_stop;
static gptps_status t_hour(gptps_ctx *c, void *u) { (void)u; return gptps_snooze(c, 3600000u); }
static gptps_status t_fail(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_E_TASK; }
static gptps_status t_pend(gptps_ctx *c, void *u)
{
    int i = get(&g_ntok);
    (void)u;
    if (i >= 4) return GPTPS_E_TASK;
    CHECK(gptps_complete_later(c, &g_tok[i]) == GPTPS_OK);      /* one worker: one at a time */
    __atomic_add_fetch(&g_ntok, 1, __ATOMIC_SEQ_CST);
    return GPTPS_PENDING;
}
static gptps_status t_poll(gptps_ctx *c, void *u)
{
    (void)u;
    __atomic_add_fetch(&g_polls, 1, __ATOMIC_SEQ_CST);
    return get(&g_stop) ? GPTPS_OK : gptps_snooze(c, 0);
}
static gptps_status t_none(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }
static gptps_engine_totals totals(gptps_pool *p)
{
    gptps_engine_totals t; memset(&t, 0, sizeof t); t.struct_size = sizeof t;
    CHECK(gptps_engine_counts(gptps_pool_shard(p, 0), &t) == GPTPS_OK);
    return t;
}
static void open_parking(gptps_pool **p, gptps_balance **b, uint32_t depth)
{
    gptps_balance_config bc; memset(&bc, 0, sizeof bc); bc.struct_size = sizeof bc; bc.shard_depth = depth;
    reset_log(); g_ntok = g_polls = g_stop = 0;
    *p = open_pool(1);
    reg(*p, "hour", t_hour, NULL); reg(*p, "pend", t_pend, NULL);
    reg(*p, "poll", t_poll, NULL); reg(*p, "none", t_none, NULL);
    *b = gptps_balance_open(*p, &bc);
    CHECK(*b != NULL);
    gptps_balance_set_event_cb(*b, on_ev, NULL);
}
static void test_parked(void)
{
    gptps_pool *p; gptps_balance *b; gptps_balance_handle s[2], f[4]; int i, d;

    for (d = 0; d < 2; ++d) {                         /* default depth, then no prefetch */
        open_parking(&p, &b, d ? 1u : 0u);
        for (i = 0; i < 2; ++i) CHECK(gptps_balance_submit(b, "hour", NULL, 0, &s[i]) == GPTPS_OK);
        for (i = 0; i < 4; ++i) CHECK(gptps_balance_submit(b, "none", NULL, 0, &f[i]) == GPTPS_OK);
        wait_terminals(4);
        for (i = 0; i < 4; ++i) CHECK(get(&terminals[f[i]]) == 1);   /* were 0 for the hour */
        CHECK(gptps_balance_queued(b) == 0);
        CHECK(gptps_balance_shard_load(b, 0) == 2);                  /* still held, asleep */
        for (i = 0; i < 2; ++i) CHECK(gptps_balance_cancel(b, s[i]) == GPTPS_OK);
        wait_terminals(6);
        CHECK(terminal_total() == 6 && get(&cancelled) == 2);
        CHECK(gptps_balance_shard_load(b, 0) == 0);
        gptps_pool_close(p); gptps_balance_close(b);
    }
}
/* as test_parked, but each item failed and waits out an hour's backoff */
static void test_backoff(void)
{
    gptps_pool *p; gptps_balance *b; gptps_balance_handle s[2], f[4]; gptps_task_def d; int i;

    open_parking(&p, &b, 0);
    for (i = 0; i < 2; ++i) {                         /* a retry's, then a requeue cycle's */
        memset(&d, 0, sizeof d);
        d.struct_size = sizeof d; d.name = i ? "requeue" : "retry"; d.run = t_fail; d.exec = GPTPS_EXEC_INPROC;
        d.default_cost.struct_size = sizeof d.default_cost;
        d.default_policy.struct_size = sizeof d.default_policy;
        d.default_policy.max_retries = i ? 0 : 1; d.default_policy.retry_backoff_seconds = 3600;
        d.default_policy.on_failure = i ? GPTPS_ON_FAILURE_REQUEUE : GPTPS_ON_FAILURE_DEAD_LETTER;
        CHECK(gptps_pool_register_task(p, &d) == GPTPS_OK);
    }
    CHECK(gptps_balance_submit(b, "retry", NULL, 0, &s[0]) == GPTPS_OK);
    CHECK(gptps_balance_submit(b, "requeue", NULL, 0, &s[1]) == GPTPS_OK);
    for (i = 0; i < 4; ++i) CHECK(gptps_balance_submit(b, "none", NULL, 0, &f[i]) == GPTPS_OK);
    wait_terminals(4);
    for (i = 0; i < 4; ++i) CHECK(get(&terminals[f[i]]) == 1);   /* were 0 for the hour */
    CHECK(gptps_balance_queued(b) == 0 && gptps_balance_shard_load(b, 0) == 2);
    for (i = 0; i < 2; ++i) CHECK(gptps_balance_cancel(b, s[i]) == GPTPS_OK);
    wait_terminals(6);
    CHECK(terminal_total() == 6 && get(&cancelled) == 2 && gptps_balance_shard_load(b, 0) == 0);
    gptps_pool_close(p); gptps_balance_close(b);
}
/* No backoff, the default: a failed item is due again at once and keeps its place, so a
 * shard whose attempts all fail never holds more than its depth. */
static int g_max_load;
static gptps_status t_fail_look(gptps_ctx *c, void *u)
{
    int n = (int)gptps_balance_shard_load((gptps_balance *)*(void **)u, 0);
    (void)c;
    {
        int m = get(&g_max_load);
        while (n > m && !__atomic_compare_exchange_n(&g_max_load, &m, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { }
    }
    return GPTPS_E_TASK;
}
static void test_no_backoff_keeps_place(void)
{
    static void *bp;
    gptps_pool *p; gptps_balance *b; gptps_task_def d; int i;
    g_max_load = 0;
    open_parking(&p, &b, 2);
    bp = b;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "flaky"; d.run = t_fail_look; d.user_data = &bp;
    d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = 20;
    CHECK(gptps_pool_register_task(p, &d) == GPTPS_OK);
    for (i = 0; i < 40; ++i) CHECK(gptps_balance_submit(b, "flaky", NULL, 0, NULL) == GPTPS_OK);
    wait_terminals(40);
    CHECK(terminal_total() == 40 && gptps_balance_shard_load(b, 0) == 0);
    CHECK(get(&g_max_load) >= 1 && get(&g_max_load) <= 2);   /* reached 4 to 6 */
    gptps_pool_close(p); gptps_balance_close(b);
}
static void test_pending(void)
{
    gptps_pool *p; gptps_balance *b; gptps_balance_handle s[2], f[4]; int i;
    gptps *e;
    open_parking(&p, &b, 0);
    e = gptps_pool_shard(p, 0);
    for (i = 0; i < 2; ++i) CHECK(gptps_balance_submit(b, "pend", NULL, 0, &s[i]) == GPTPS_OK);
    for (i = 0; i < 4; ++i) CHECK(gptps_balance_submit(b, "none", NULL, 0, &f[i]) == GPTPS_OK);
    wait_terminals(4);
    for (i = 0; i < 4; ++i) CHECK(get(&terminals[f[i]]) == 1);
    CHECK(get(&g_ntok) == 2 && gptps_balance_shard_load(b, 0) == 2);
    if (get(&g_ntok) == 2) {
        CHECK(gptps_complete(e, g_tok[0], GPTPS_OK, NULL, 0) == GPTPS_OK);
        /* preempted: the same item starts again, and pends again */
        CHECK(gptps_cancel_ex(e, g_tok[1].handle, GPTPS_CANCEL_REQUEUE) == GPTPS_OK);
        { uint64_t t = gptps_now_ms(NULL); while (get(&g_ntok) < 3 && gptps_now_ms(NULL) - t < 5000) { } }
        CHECK(get(&g_ntok) == 3);
        CHECK(gptps_balance_submit(b, "none", NULL, 0, &f[0]) == GPTPS_OK);
        wait_terminals(6);
        CHECK(get(&terminals[f[0]]) == 1);
        { uint64_t t = gptps_now_ms(NULL); while (totals(p).pending < 1 && gptps_now_ms(NULL) - t < 5000) { } }
        CHECK(gptps_complete(e, g_tok[2], GPTPS_OK, NULL, 0) == GPTPS_OK);
        wait_terminals(7);
        CHECK(terminal_total() == 7);
        for (i = 0; i < 2; ++i) CHECK(get(&terminals[s[i]]) == 1);
        CHECK(gptps_balance_shard_load(b, 0) == 0);
    }
    gptps_pool_close(p); gptps_balance_close(b);
}
/* Two pollers wake at once every time, so there is always a snooze to hand work over on.
 * The type the backlog is of is held in the shard, so nothing handed over leaves: what
 * the shard then has is all that was handed over. */
static void test_short_snoozes_are_bounded(void)
{
    gptps_pool *p; gptps_balance *b; gptps_balance_handle h; int i; uint64_t t; size_t load;
    open_parking(&p, &b, 2);
    CHECK(gptps_set_task_dispatch_paused(gptps_pool_shard(p, 0), "none", 1) == GPTPS_OK);
    for (i = 0; i < 2; ++i)  CHECK(gptps_balance_submit(b, "poll", NULL, 0, &h) == GPTPS_OK);
    for (i = 0; i < 40; ++i) CHECK(gptps_balance_submit(b, "none", NULL, 0, &h) == GPTPS_OK);
    t = gptps_now_ms(NULL);
    while (get(&g_polls) < 500 && gptps_now_ms(NULL) - t < 5000) { }
    CHECK(get(&g_polls) >= 500);
    load = gptps_balance_shard_load(b, 0);
    CHECK(load <= 5);                 /* the pollers, a depth of 2, and one for a waking poller */
    CHECK(gptps_balance_queued(b) + load == 42);
    __atomic_store_n(&g_stop, 1, __ATOMIC_SEQ_CST);
    CHECK(gptps_set_task_dispatch_paused(gptps_pool_shard(p, 0), "none", 0) == GPTPS_OK);
    wait_terminals(42);
    CHECK(terminal_total() == 42 && gptps_balance_shard_load(b, 0) == 0);
    gptps_pool_close(p); gptps_balance_close(b);
}
static void test_full_of_sleepers(void)
{
    gptps_pool *p; gptps_balance *b; gptps_balance_handle s[3]; uint64_t t; int i;
    open_parking(&p, &b, 2);
    CHECK(gptps_settings_set(gptps_pool_shard(p, 0), "tasks.hour.max_queued", "2") == GPTPS_OK);
    for (i = 0; i < 2; ++i) CHECK(gptps_balance_submit(b, "hour", NULL, 0, &s[i]) == GPTPS_OK);
    t = gptps_now_ms(NULL);
    while (totals(p).delayed < 2 && gptps_now_ms(NULL) - t < 5000) { }
    CHECK(totals(p).delayed == 2);                    /* as many as the type may have waiting */
    CHECK(gptps_balance_submit(b, "hour", NULL, 0, &s[2]) == GPTPS_OK);
    CHECK(gptps_balance_queued(b) == 1 && terminal_total() == 0);   /* refused, not dead */
    CHECK(gptps_balance_cancel(b, s[0]) == GPTPS_OK); /* room again: it goes */
    CHECK(gptps_balance_queued(b) == 0 && gptps_balance_shard_load(b, 0) == 2);
    t = gptps_now_ms(NULL);
    while (get(&nstarted) < 3 && gptps_now_ms(NULL) - t < 5000) { }
    CHECK(get(&nstarted) == 3);
    for (i = 1; i < 3; ++i) CHECK(gptps_balance_cancel(b, s[i]) == GPTPS_OK);
    wait_terminals(3);
    CHECK(terminal_total() == 3 && get(&cancelled) == 3 && gptps_balance_shard_load(b, 0) == 0);
    gptps_pool_close(p); gptps_balance_close(b);
}

int main(void)
{
    test_distribution();
    test_order_and_cancel();
    test_dispatched_cancel_and_close();
    test_service_is_refused();
    test_service_check_vs_unregister();
    test_submit_and_cancel_read_nothing_freed();
    test_close_hands_out_nothing();
    test_tag();
    test_parked();
    test_backoff();
    test_no_backoff_keeps_place();
    test_pending();
    test_short_snoozes_are_bounded();
    test_full_of_sleepers();
    if (fails) { printf("%d balance check(s) FAILED\n", fails); return 1; }
    printf("all balance checks passed\n");
    return 0;
}
