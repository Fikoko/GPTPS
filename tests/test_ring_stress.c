/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_ring_stress.c - addons/gptps_ring with real producer threads and a consumer
 * running at the same time. Built for ThreadSanitizer as much as for the plain run:
 * the ring's only synchronization is its acquire loads and release stores, and TSan
 * reports a slot read that is not ordered after the slot's write. So the CI TSan leg
 * checks the orderings themselves, not only that the numbers came out right.
 *
 *  1) Lossless: two producers, one lane each, retry each push until it is stored.
 *     The consumer must see every record of a lane exactly once, in push order, with
 *     an intact payload (the sequence number written twice and a checksum byte).
 *  2) Lossy: the producers never retry. Every push is either stored or counted as
 *     dropped; what the consumer sees of a lane is strictly increasing; and
 *     received + dropped == attempted, per producer and in the ring's own counters.
 *  3) End to end: producers push while a host thread drains into a THREADED engine;
 *     every stored record runs exactly once, and its tag comes back on the event.
 *
 * Every wait in a loop calls gptps_now_ms(NULL), which the simulation HAL
 * (tests/hal_sim.c) sees, so this test also runs under it: a thread that spins
 * there must yield the baton or the run stalls.
 */
#define _POSIX_C_SOURCE 200809L
#include "gptps_ring.h"
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define LANES    2u
#define N_LOSSLESS 100000u
#define N_LOSSY    100000u
#define N_E2E      20000u

static const char *const TASKS[] = { "work" };

typedef struct {
    gptps_ring *r;
    uint32_t    lane;
    uint32_t    n;
    int         retry;
    uint32_t    stored;     /* read by main after join */
    uint32_t    dropped;    /* records given up on */
    uint32_t    refused;    /* pushes refused with GPTPS_E_FULL, retried or not */
} producer;

/* Producers that have made their last push: release-stored by each when it ends, so
 * a consumer that acquire-loads the final count also sees every record they stored. */
static int g_done;

static void encode(unsigned char *b, uint32_t seq, uint32_t lane)
{
    unsigned char sum = 0;
    size_t i;
    memcpy(b, &seq, 4);
    memcpy(b + 4, &seq, 4);
    b[8] = (unsigned char)lane;
    for (i = 0; i < 9; ++i) sum = (unsigned char)(sum + b[i]);
    b[9] = (unsigned char)~sum;
}

static int decode(const unsigned char *b, size_t len, uint32_t *seq, uint32_t *lane)
{
    unsigned char sum = 0;
    uint32_t a, c;
    size_t i;
    if (len != 10) return 0;
    for (i = 0; i < 9; ++i) sum = (unsigned char)(sum + b[i]);
    if (b[9] != (unsigned char)~sum) return 0;
    memcpy(&a, b, 4); memcpy(&c, b + 4, 4);
    if (a != c) return 0;
    *seq = a; *lane = b[8];
    return 1;
}

static void *produce(void *arg)
{
    producer *p = (producer *)arg;
    unsigned char b[10];
    uint32_t seq = 0;
    while (seq < p->n) {
        gptps_status st;
        encode(b, seq, p->lane);
        st = gptps_ring_push_ex(p->r, p->lane, 0, b, sizeof b, GPTPS_RING_TAG, 0,
                                ((uint64_t)p->lane << 32) | seq);
        if (st == GPTPS_OK) { ++p->stored; ++seq; continue; }
        if (st != GPTPS_E_FULL) { printf("FAIL push returned %d\n", (int)st); break; }
        ++p->refused;   /* the ring counts every refused push, a retried one too */
        if (p->retry) { (void)gptps_now_ms(NULL); continue; }   /* a yield point under hal_sim */
        ++p->dropped; ++seq;
    }
    __atomic_add_fetch(&g_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* consumer-side check of what came out of the ring */
typedef struct {
    uint32_t next[LANES];   /* lossless: the exact next seq; lossy: one past the last */
    uint32_t got[LANES];
    int      exact;
    int      bad;
} checker;

static gptps_status check_sink(void *u, const gptps_ring_msg *m)
{
    checker *k = (checker *)u;
    uint32_t seq, lane;
    if (!decode((const unsigned char *)m->payload, m->len, &seq, &lane) || lane != m->lane
        || lane >= LANES || m->tag != (((uint64_t)lane << 32) | seq)) { ++k->bad; return GPTPS_OK; }
    if (k->exact ? seq != k->next[lane] : (k->got[lane] && seq < k->next[lane])) ++k->bad;
    k->next[lane] = seq + 1u;
    ++k->got[lane];
    return GPTPS_OK;
}

static gptps_ring *make_ring(uint32_t cap)
{
    gptps_ring_config c;
    gptps_ring *r = NULL;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c;
    c.lanes = LANES; c.capacity = cap;
    c.tasks = TASKS; c.task_count = 1;
    if (gptps_ring_create(&c, &r) != GPTPS_OK) return NULL;
    return r;
}

static void run_pass(int lossless)
{
    gptps_ring *r = make_ring(lossless ? 64u : 16u);
    producer p[LANES];
    pthread_t th[LANES];
    checker k;
    gptps_ring_stats s;
    uint32_t i, n = lossless ? N_LOSSLESS : N_LOSSY;
    size_t got;
    CHECK(r != NULL); if (!r) return;
    memset(&k, 0, sizeof k); k.exact = lossless;
    memset(p, 0, sizeof p);
    __atomic_store_n(&g_done, 0, __ATOMIC_RELAXED);
    for (i = 0; i < LANES; ++i) {
        p[i].r = r; p[i].lane = i; p[i].n = n; p[i].retry = lossless;
        CHECK(pthread_create(&th[i], NULL, produce, &p[i]) == 0);
    }
    /* Drain until every producer is done and the ring is empty. */
    for (;;) {
        int done = __atomic_load_n(&g_done, __ATOMIC_ACQUIRE);
        CHECK(gptps_ring_consume(r, check_sink, &k, 0, &got) == GPTPS_OK);
        if (done == (int)LANES && !gptps_ring_pending(r)) break;
        if (!got) (void)gptps_now_ms(NULL);   /* a yield point under hal_sim */
    }
    for (i = 0; i < LANES; ++i) pthread_join(th[i], NULL);
    CHECK(gptps_ring_consume(r, check_sink, &k, 0, &got) == GPTPS_OK && got == 0);
    CHECK(k.bad == 0);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_ring_get_stats(r, &s) == GPTPS_OK);
    for (i = 0; i < LANES; ++i) {
        CHECK(p[i].stored + p[i].dropped == n);
        CHECK(k.got[i] == p[i].stored);
        if (lossless) CHECK(k.got[i] == n && p[i].dropped == 0);
    }
    CHECK(s.pushed == (uint64_t)p[0].stored + p[1].stored);
    CHECK(s.dropped == (uint64_t)p[0].refused + p[1].refused);
    CHECK(s.submitted == s.pushed && s.queued == 0 && s.invalid == 0 && s.rejected == 0);
    printf("%s: stored %u+%u dropped %u+%u\n", lossless ? "lossless" : "lossy",
           (unsigned)p[0].stored, (unsigned)p[1].stored, (unsigned)p[0].dropped, (unsigned)p[1].dropped);
    gptps_ring_destroy(r);
}

/* --- 3) end to end into a THREADED engine --------------------------------- */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned char  *g_ran[LANES];    /* per lane, per seq: how many times it ran */
static uint32_t        g_finished;
static int             g_e2e_bad;

static gptps_status work(gptps_ctx *ctx, void *u)
{
    size_t n;
    const unsigned char *b = (const unsigned char *)gptps_payload(ctx, &n);
    uint32_t seq, lane;
    (void)u;
    pthread_mutex_lock(&g_mu);
    if (!decode(b, n, &seq, &lane) || lane >= LANES || seq >= N_E2E
        || gptps_ctx_tag(ctx) != (((uint64_t)lane << 32) | seq)) ++g_e2e_bad;
    else ++g_ran[lane][seq];
    pthread_mutex_unlock(&g_mu);
    return GPTPS_OK;
}

static void on_event(const gptps_event *ev, void *u)
{
    (void)u;
    if (ev->kind != GPTPS_EV_FINISHED) return;
    pthread_mutex_lock(&g_mu);
    if (ev->tag >> 32 >= LANES) ++g_e2e_bad;
    ++g_finished;
    pthread_mutex_unlock(&g_mu);
}

static void nap(void)
{
    struct timespec ts;
    ts.tv_sec = 0; ts.tv_nsec = 1000000L;
    nanosleep(&ts, NULL);
}

static uint32_t finished(void)
{
    uint32_t v;
    pthread_mutex_lock(&g_mu); v = g_finished; pthread_mutex_unlock(&g_mu);
    return v;
}

static void run_e2e(void)
{
    gptps_ring *r = make_ring(1024u);
    gptps_config cfg;
    gptps_task_def d;
    gptps *e = NULL;
    producer p[LANES];
    pthread_t th[LANES];
    gptps_ring_stats s;
    uint32_t i, j, total;
    uint64_t t0;
    CHECK(r != NULL); if (!r) return;
    for (i = 0; i < LANES; ++i) { g_ran[i] = (unsigned char *)calloc(N_E2E, 1); CHECK(g_ran[i] != NULL); if (!g_ran[i]) return; }

    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 4;
    cfg.mode = GPTPS_RUN_THREADED;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK && e); if (!e) return;
    gptps_set_event_cb(e, on_event, NULL);
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "work"; d.run = work; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);

    memset(p, 0, sizeof p);
    __atomic_store_n(&g_done, 0, __ATOMIC_RELAXED);
    for (i = 0; i < LANES; ++i) {
        p[i].r = r; p[i].lane = i; p[i].n = N_E2E; p[i].retry = 0;   /* drops allowed */
        CHECK(pthread_create(&th[i], NULL, produce, &p[i]) == 0);
    }
    /* The host thread: drain while the producers run, until they are done and the
     * ring is empty. max_intake_depth is unlimited, so a refusal is a bug. */
    for (;;) {
        int done = __atomic_load_n(&g_done, __ATOMIC_ACQUIRE);
        size_t got = 0;
        CHECK(gptps_ring_drain(r, e, 0, &got) == GPTPS_OK);
        if (done == (int)LANES && !gptps_ring_pending(r)) break;
        if (!got) (void)gptps_now_ms(NULL);
    }
    for (i = 0; i < LANES; ++i) pthread_join(th[i], NULL);
    total = p[0].stored + p[1].stored;
    t0 = gptps_now_ms(NULL);
    while (finished() < total && gptps_now_ms(NULL) - t0 < 60000u) nap();
    gptps_shutdown(e);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_ring_get_stats(r, &s) == GPTPS_OK);
    CHECK(finished() == total);
    CHECK(s.submitted == total && s.pushed == total && s.queued == 0);
    CHECK(s.dropped == (uint64_t)p[0].refused + p[1].refused);
    CHECK(g_e2e_bad == 0);
    for (i = 0; i < LANES; ++i) {
        uint32_t ran = 0;
        for (j = 0; j < N_E2E; ++j) { CHECK(g_ran[i][j] <= 1); ran += g_ran[i][j]; }
        CHECK(ran == p[i].stored);
        free(g_ran[i]);
    }
    printf("e2e: ran %u, dropped %u\n", (unsigned)total, (unsigned)(p[0].dropped + p[1].dropped));
    gptps_ring_destroy(r);
}

int main(void)
{
    run_pass(1);
    run_pass(0);
    run_e2e();
    if (fails) { printf("%d failure(s)\n", fails); return 1; }
    printf("ring_stress: all checks passed\n");
    return 0;
}
