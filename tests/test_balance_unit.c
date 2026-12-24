/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_balance_unit.c - addons/gptps_balance's router queue, from the inside.
 *
 *  1) A cancel takes the item out of the heap at once, payload and all. It used to stay
 *     there, marked, until a dispatch popped it - and dispatch stops while every shard
 *     is full, or as soon as no live item is queued, so here, with the only shard busy,
 *     1000 cancelled items (and their 1000 payloads) stayed until close: before the
 *     fix, q.n was still 1000 after the last cancel.
 *  2) The heap and the hash tables shrink as they empty: they used to keep their peak
 *     size for the balancer's life.
 *  3) Cancels from anywhere in the heap keep it a heap: the survivors start in exactly
 *     priority-then-FIFO order, and the heap property holds after every removal.
 *  4) A submit for a disabled type is GPTPS_E_NOTFOUND and for a service GPTPS_E_INVAL
 *     - now judged by one gptps_task_lookup on shard 0.
 *
 *  5) What occupies a shard is counted exactly: items that snooze, pend, fail, are
 *     preempted and are cancelled, in any mix, end once each and leave every count of
 *     every shard at 0; and each count is, all along, what its items add up to.
 *
 * Includes the add-on's source, to read its heap; links gptps_pool and the core.
 * THREADED shards (the balancer needs them), one worker, depth 1, so the router hands
 * out one item at a time and the STARTED order is the router's own order.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "../addons/gptps_balance.c"
#include <stdio.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static int get(int *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static int g_go;
static gptps_status t_block(gptps_ctx *c, void *u)
{
    (void)u;
    while (!get(&g_go) && !gptps_is_cancelled(c)) (void)gptps_now_ms(c);
    return GPTPS_OK;
}
static gptps_status t_ok(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }
static gptps_status t_svc(gptps_ctx *c, void *u)
{ (void)u; while (!gptps_is_cancelled(c)) (void)gptps_now_ms(c); return GPTPS_E_CANCELLED; }

#define MAXH 4096
static int g_terms[MAXH];
static int g_started[MAXH], g_nstarted;
static void on_ev(const gptps_event *ev, void *u)
{
    (void)u;
    if (ev->handle >= MAXH) return;
    if (ev->kind == GPTPS_EV_STARTED) g_started[__atomic_fetch_add(&g_nstarted, 1, __ATOMIC_SEQ_CST)] = (int)ev->handle;
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DROPPED || ev->kind == GPTPS_EV_DEAD_LETTERED ||
        (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED))
        __atomic_add_fetch(&g_terms[ev->handle], 1, __ATOMIC_SEQ_CST);
}
static int terms_total(void) { int i, n = 0; for (i = 0; i < MAXH; ++i) n += get(&g_terms[i]); return n; }
static void wait_terms(int n)
{ uint64_t s = gptps_now_ms(NULL); while (terms_total() < n && gptps_now_ms(NULL) - s < 10000) { } }

static void reg(gptps_pool *p, const char *n, gptps_run_fn f, uint64_t flags)
{
    gptps_task_def d; memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = n; d.run = f; d.exec = GPTPS_EXEC_INPROC; d.flags = flags;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_pool_register_task(p, &d) == GPTPS_OK);
}

/* the heap property, and every item's index matching its slot */
static int heap_ok(gptps_balance *b)
{
    size_t i;
    int ok = 1;
    apx_mutex_lock(&b->mu);
    for (i = 0; i < b->q.n; ++i) {
        if (b->q.a[i]->hi != i) ok = 0;
        if (i > 0 && before(b->q.a[i], b->q.a[(i - 1) / 2])) ok = 0;
    }
    if (b->q.n != b->queued) ok = 0;
    apx_mutex_unlock(&b->mu);
    return ok;
}

#define MIX 400
static gptps_completion g_tok[MIX * 8];
static int g_ntok;
static gptps_status t_mix(gptps_ctx *c, void *u)
{
    uint64_t k = gptps_ctx_tag(c);
    (void)u;
    if (k % 4 == 1 && gptps_ctx_snoozes(c) < 3) return gptps_snooze(c, k % 3);
    if (k % 4 == 2) {
        gptps_completion t;
        int i;
        CHECK(gptps_complete_later(c, &t) == GPTPS_OK);
        i = __atomic_fetch_add(&g_ntok, 1, __ATOMIC_SEQ_CST);
        if (i >= MIX * 8) return GPTPS_OK;
        __atomic_store_n(&g_tok[i].gen, t.gen, __ATOMIC_RELAXED);
        __atomic_store_n(&g_tok[i].handle, t.handle, __ATOMIC_RELEASE);
        return GPTPS_PENDING;
    }
    return k % 4 == 3 ? GPTPS_E_TASK : GPTPS_OK;
}
static int counts_ok(gptps_balance *b)
{
    size_t i, k;
    int ok = 1;
    apx_mutex_lock(&b->mu);
    for (i = 0; i < b->nsh; ++i) {
        bshard *s = &b->sh[i];
        uint32_t n = 0, parked = 0, running = 0;
        for (k = 0; k < s->by_eh.cap; ++k) {
            bitem *it = s->by_eh.tab[k].key ? s->by_eh.tab[k].val : NULL;
            if (it) { ++n; parked += it->parked; running += it->running; if (it->parked && it->running) ok = 0; }
        }
        if (s->load != n || s->parked != parked || s->running != running) ok = 0;
    }
    apx_mutex_unlock(&b->mu);
    return ok;
}
/* 5) */
static void test_mix(void)
{
    gptps_config cfg; gptps_pool *p; gptps_balance *b; gptps_balance_config bc;
    gptps_task_def d;
    static gptps_balance_handle hs[MIX];
    int i, done = 0;
    uint64_t t;

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 2; cfg.limits.max_memory_bytes = 1u << 20;
    p = gptps_pool_open(2, &cfg);
    CHECK(p != NULL); if (!p) return;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "mix"; d.run = t_mix; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = 1;
    CHECK(gptps_pool_register_task(p, &d) == GPTPS_OK);
    memset(&bc, 0, sizeof bc); bc.struct_size = sizeof bc; bc.shard_depth = 3;
    b = gptps_balance_open(p, &bc);
    CHECK(b != NULL); if (!b) { gptps_pool_close(p); return; }
    memset(g_terms, 0, sizeof g_terms);
    gptps_balance_set_event_cb(b, on_ev, NULL);
    for (i = 0; i < MIX; ++i) {
        gptps_submit_ext x;
        memset(&x, 0, sizeof x);
        x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_TAG; x.tag = (uint64_t)i;
        CHECK(gptps_balance_submit_opts(b, "mix", NULL, 0, &x.base, &hs[i]) == GPTPS_OK);
        if (i % 7 == 0) (void)gptps_balance_cancel(b, hs[i / 2]);
        if (i % 16 == 0) CHECK(counts_ok(b));
    }
    /* complete what pends - every fifth is preempted instead, and pends again */
    t = gptps_now_ms(NULL);
    while (terms_total() < MIX && gptps_now_ms(NULL) - t < 20000) {
        gptps_completion k;
        if (done >= get(&g_ntok) || done >= MIX * 8) continue;
        k.handle = __atomic_load_n(&g_tok[done].handle, __ATOMIC_ACQUIRE);
        if (!k.handle) continue;
        k.gen = __atomic_load_n(&g_tok[done].gen, __ATOMIC_RELAXED);
        for (i = 0; i < 2; ++i) {        /* the token does not say which shard it is of */
            if (done % 5 == 4) (void)gptps_cancel_ex(gptps_pool_shard(p, (size_t)i), k.handle, GPTPS_CANCEL_REQUEUE);
            (void)gptps_complete(gptps_pool_shard(p, (size_t)i), k, GPTPS_OK, NULL, 0);
        }
        ++done;
        if (done % 16 == 0) CHECK(counts_ok(b));
    }
    CHECK(terms_total() == MIX);
    for (i = 0; i < MIX; ++i) CHECK(get(&g_terms[hs[i]]) == 1);
    CHECK(counts_ok(b) && gptps_balance_queued(b) == 0);
    for (i = 0; i < 2; ++i)
        CHECK(b->sh[i].load == 0 && b->sh[i].parked == 0 && b->sh[i].running == 0);
    gptps_pool_close(p);
    gptps_balance_close(b);
}

int main(void)
{
    gptps_config cfg; gptps_pool *p; gptps_balance *b;
    gptps_balance_config bc;
    gptps_balance_handle blocker, hs[1000];
    int32_t prio[1000];
    int i, alive = 0, k;
    char buf[256];

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1; cfg.limits.max_memory_bytes = 1u << 20;
    p = gptps_pool_open(1, &cfg);
    CHECK(p != NULL); if (!p) return 1;
    gptps_settings_set(gptps_pool_shard(p, 0), "limits.shutdown_grace_ms", "500");
    reg(p, "block", t_block, 0); reg(p, "ok", t_ok, 0); reg(p, "svc", t_svc, GPTPS_TASK_SERVICE);
    reg(p, "off", t_ok, 0);
    memset(&bc, 0, sizeof bc); bc.struct_size = sizeof bc; bc.shard_depth = 1;
    b = gptps_balance_open(p, &bc);
    CHECK(b != NULL); if (!b) return 1;
    gptps_balance_set_event_cb(b, on_ev, NULL);
    memset(buf, 'x', sizeof buf);

    /* 4) one lookup decides: unknown and disabled are NOTFOUND, a service INVAL */
    CHECK(gptps_set_task_enabled(gptps_pool_shard(p, 0), "off", 0) == GPTPS_OK);
    CHECK(gptps_balance_submit(b, "off", NULL, 0, &blocker) == GPTPS_E_NOTFOUND);
    CHECK(gptps_balance_submit(b, "nope", NULL, 0, &blocker) == GPTPS_E_NOTFOUND);
    CHECK(gptps_balance_submit(b, "svc", NULL, 0, &blocker) == GPTPS_E_INVAL);
    CHECK(blocker == 0);

    /* the only shard busy: everything after this waits in the router */
    CHECK(gptps_balance_submit(b, "block", NULL, 0, &blocker) == GPTPS_OK);
    CHECK(gptps_balance_queued(b) == 0 && gptps_balance_shard_load(b, 0) == 1);
    { uint64_t t = gptps_now_ms(NULL); while (get(&g_nstarted) < 1 && gptps_now_ms(NULL) - t < 10000) { } }
    CHECK(get(&g_nstarted) == 1);                    /* it runs: its STARTED is out of the way */

    /* 1) + 2) 1000 queued with payloads, then every one cancelled */
    for (i = 0; i < 1000; ++i) {
        prio[i] = (int32_t)((i * 7919) % 13) - 6;
        CHECK(gptps_balance_submit_ex(b, "ok", buf, sizeof buf, prio[i], &hs[i]) == GPTPS_OK);
    }
    CHECK(gptps_balance_queued(b) == 1000);
    CHECK(b->q.cap >= 1000 && b->by_bh.cap >= 1024);
    CHECK(heap_ok(b));
    for (i = 0; i < 1000; ++i) {
        CHECK(gptps_balance_cancel(b, hs[i]) == GPTPS_OK);
        if (i % 97 == 0) CHECK(heap_ok(b));
    }
    CHECK(gptps_balance_cancel(b, hs[0]) == GPTPS_E_NOTFOUND);
    CHECK(gptps_balance_queued(b) == 0);
    CHECK(b->q.n == 0);                              /* was 1000: kept, payloads too */
    CHECK(b->q.cap == HEAP_MIN);                     /* shrunk back */
    CHECK(b->by_bh.cap == HM_MIN && b->by_bh.n == 1);  /* only the blocker left */
    for (i = 0; i < 1000; ++i) CHECK(get(&g_terms[hs[i]]) == 1);

    /* 3) 300 more, every third cancelled (from all over the heap), then run: the
     *    survivors start by priority, then FIFO */
    for (i = 0; i < 300; ++i) {
        prio[i] = (int32_t)((i * 31) % 7);
        CHECK(gptps_balance_submit_ex(b, "ok", buf, 8, prio[i], &hs[i]) == GPTPS_OK);
    }
    for (i = 299; i >= 0; i -= 3) { CHECK(gptps_balance_cancel(b, hs[i]) == GPTPS_OK); CHECK(heap_ok(b)); }
    for (i = 0; i < 300; ++i) if (i % 3 != 2) ++alive;
    CHECK((int)gptps_balance_queued(b) == alive);
    __atomic_store_n(&g_nstarted, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_go, 1, __ATOMIC_SEQ_CST);
    wait_terms(1000 + 100 + 1 + alive);
    CHECK(terms_total() == 1000 + 100 + 1 + alive);
    CHECK(get(&g_nstarted) == alive);
    {
        /* expected: priority 6 down to 0, FIFO (handle order) within each */
        int at = 0, pr, ok = 1;
        for (pr = 6; pr >= 0; --pr)
            for (k = 0; k < 300; ++k)
                if (k % 3 != 2 && prio[k] == pr) { if (at >= alive || g_started[at] != (int)hs[k]) ok = 0; ++at; }
        CHECK(ok && at == alive);
    }
    CHECK(gptps_balance_queued(b) == 0 && b->q.n == 0);

    gptps_pool_close(p);
    gptps_balance_close(b);
    test_mix();
    if (fails) { printf("%d balance unit check(s) FAILED\n", fails); return 1; }
    printf("all balance unit checks passed\n");
    return 0;
}
