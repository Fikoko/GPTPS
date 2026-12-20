/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_ring.c - addons/gptps_ring on one thread, against a MANUAL engine, so every
 * state is exactly what the test set up.
 *
 * It includes the add-on's source, so it can start a lane's indices just short of
 * the 32-bit wrap instead of pushing four billion records to get there.
 *
 *  1) Sizing and init: a bad config sizes to 0; init refuses too little memory, a
 *     misaligned block and a NULL out; capacity rounds up to a power of two.
 *  2) Push / drain: records reach gptps_submit_ex with their task, payload, tag and
 *     priority (the higher priority runs first on one slot); a lane is FIFO.
 *  3) Overflow: a full lane drops the newest push, returns GPTPS_E_FULL and counts
 *     it; draining makes room again.
 *  4) Bad pushes: task index, length, NULL payload and unknown flags are refused and
 *     counted as invalid; a bad lane is refused.
 *  5) Refusals: a record for an unregistered task is consumed, counted as rejected
 *     and handed to on_reject; a transient refusal (max_intake_depth) leaves the
 *     record at the head of its lane, and the next drain submits it.
 *  6) Lanes: the drain serves lanes round-robin from a rotating start, and `max`
 *     bounds a call.
 *  7) Wrap: indices that cross 2^32 keep FIFO order, the full test and the counters.
 *  8) A sink that is not the engine: gptps_ring_consume.
 *  9) notify runs once per stored record, and not for a dropped one.
 */
#include "../addons/gptps_ring.c"
#include <stdio.h>
#include <stdlib.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static const char *const TASKS[] = { "echo", "missing" };
enum { T_ECHO = 0, T_MISSING = 1 };

/* What the engine ran, in order. */
#define LOG_MAX 64
static unsigned char g_log[LOG_MAX];
static uint64_t      g_tags[LOG_MAX];
static size_t        g_nlog;

static gptps_status echo(gptps_ctx *ctx, void *u)
{
    size_t n;
    const unsigned char *p = (const unsigned char *)gptps_payload(ctx, &n);
    (void)u;
    if (g_nlog < LOG_MAX) {
        g_log[g_nlog]  = n ? p[0] : 0xFFu;
        g_tags[g_nlog] = gptps_ctx_tag(ctx);
        ++g_nlog;
    }
    return GPTPS_OK;
}

static gptps *open_engine(uint32_t intake_depth)
{
    gptps_config cfg;
    gptps_task_def d;
    gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;     /* one slot: priority decides the order */
    cfg.limits.max_intake_depth = intake_depth;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "echo"; d.run = echo; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(e, &d) != GPTPS_OK) { gptps_shutdown(e); return NULL; }
    return e;
}

static void run_all(gptps *e)
{
    size_t ran;
    int guard = 0;
    do { if (gptps_step(e, &ran) != GPTPS_OK) break; } while (ran && ++guard < 1000);
}

static void base_cfg(gptps_ring_config *c, uint32_t lanes, uint32_t cap)
{
    memset(c, 0, sizeof *c);
    c->struct_size = sizeof *c;
    c->lanes = lanes; c->capacity = cap;
    c->tasks = TASKS; c->task_count = 2;
}

static int g_rejects;
static gptps_status g_reject_why;
static uint64_t g_reject_tag;
static void on_reject(void *u, const gptps_ring_msg *m, gptps_status why)
{
    (void)u; ++g_rejects; g_reject_why = why; g_reject_tag = m->tag;
}

static unsigned g_notified[4];
static void on_notify(void *u, uint32_t lane) { (void)u; if (lane < 4) ++g_notified[lane]; }

static unsigned char g_seen[256];
static size_t g_nseen;
static gptps_status sink_take(void *u, const gptps_ring_msg *m)
{
    (void)u;
    if (g_nseen < sizeof g_seen) g_seen[g_nseen++] = m->len ? ((const unsigned char *)m->payload)[0] : 0xFFu;
    return GPTPS_OK;
}
/* Refuse transiently once value 3 comes up, until told otherwise. */
static int g_block3 = 1;
static gptps_status sink_block3(void *u, const gptps_ring_msg *m)
{
    if (g_block3 && m->len && ((const unsigned char *)m->payload)[0] == 3) return GPTPS_E_FULL;
    return sink_take(u, m);
}

static int g_calls;
static gptps_status sink_shutdown(void *u, const gptps_ring_msg *m)
{ (void)u; (void)m; ++g_calls; return GPTPS_E_SHUTDOWN; }

static gptps_ring_stats stats(gptps_ring *r)
{
    gptps_ring_stats s;
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_ring_get_stats(r, &s) == GPTPS_OK);
    return s;
}

/* union: memory aligned for anything the ring stores */
static union { unsigned char b[64 * 1024]; uint64_t align_; } g_mem;

int main(void)
{
    gptps_ring_config c;
    gptps_ring *r = NULL;
    gptps *e;
    gptps_ring_stats s;
    unsigned char v;
    size_t n, i;
    gptps_status st;

    /* 1) sizing and init */
    base_cfg(&c, 1, 5);
    CHECK(gptps_ring_bytes(&c) > 0 && gptps_ring_bytes(&c) <= sizeof g_mem.b);
    CHECK(gptps_ring_bytes(NULL) == 0);
    c.struct_size = sizeof c - 1;          CHECK(gptps_ring_bytes(&c) == 0); c.struct_size = sizeof c;
    c.task_count = 0;                      CHECK(gptps_ring_bytes(&c) == 0); c.task_count = 2;
    c.capacity = RING_MAX_CAP + 1u;        CHECK(gptps_ring_bytes(&c) == 0); c.capacity = 5;
    {
        static const char *const holes[] = { "echo", NULL };
        c.tasks = holes;                   CHECK(gptps_ring_bytes(&c) == 0); c.tasks = TASKS;
    }
    CHECK(gptps_ring_init(g_mem.b, gptps_ring_bytes(&c) - 1, &c, &r) == GPTPS_E_INVAL && r == NULL);
    CHECK(gptps_ring_init(g_mem.b + 4, sizeof g_mem.b - 4, &c, &r) == GPTPS_E_INVAL && r == NULL);
    CHECK(gptps_ring_init(g_mem.b, sizeof g_mem.b, &c, NULL) == GPTPS_E_INVAL);
    CHECK(gptps_ring_init(g_mem.b, sizeof g_mem.b, &c, &r) == GPTPS_OK && r != NULL);
    CHECK(r->cap == 8 && r->mask == 7 && r->lanes == 1);
    /* the producer's and the consumer's index never share a cache line */
    CHECK(r->cons_off >= sizeof(ring_prod) + GPTPS_RING_CACHELINE);
    CHECK(r->slots_off >= r->cons_off + sizeof(ring_cons) + GPTPS_RING_CACHELINE);
    base_cfg(&c, 0, 0);
    CHECK(gptps_ring_init(g_mem.b, sizeof g_mem.b, &c, &r) == GPTPS_OK && r->cap == 64 && r->lanes == 1);
    /* a size that does not fit a size_t is refused, not wrapped */
    base_cfg(&c, 0xFFFFFFFFu, RING_MAX_CAP);
    CHECK(gptps_ring_bytes(&c) == 0);
    {
        gptps_ring_stats bad;
        memset(&bad, 0, sizeof bad); bad.struct_size = sizeof bad;
        CHECK(gptps_ring_get_stats(NULL, &bad) == GPTPS_E_INVAL);
        CHECK(gptps_ring_get_stats(r, NULL) == GPTPS_E_INVAL);
        bad.struct_size = sizeof bad - 1;
        CHECK(gptps_ring_get_stats(r, &bad) == GPTPS_E_INVAL);
    }

    /* 2) push / drain: task, payload, tag, priority, FIFO */
    e = open_engine(0); CHECK(e != NULL); if (!e) return 1;
    base_cfg(&c, 1, 8);
    CHECK(gptps_ring_init(g_mem.b, sizeof g_mem.b, &c, &r) == GPTPS_OK);
    v = 1; CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_OK);
    v = 2; CHECK(gptps_ring_push_ex(r, 0, T_ECHO, &v, 1, GPTPS_RING_TAG, 0, 0xABCDu) == GPTPS_OK);
    v = 3; CHECK(gptps_ring_push_ex(r, 0, T_ECHO, &v, 1, GPTPS_RING_PRIORITY | GPTPS_RING_TAG, 9, 7u) == GPTPS_OK);
    CHECK(gptps_ring_pending(r) == 3);
    CHECK(gptps_ring_drain(r, e, 0, &n) == GPTPS_OK && n == 3);
    CHECK(gptps_ring_pending(r) == 0);
    g_nlog = 0; run_all(e);
    /* priority 9 first, then the two default-priority ones in push order */
    CHECK(g_nlog == 3);
    CHECK(g_log[0] == 3 && g_tags[0] == 7u);
    CHECK(g_log[1] == 1 && g_tags[1] == 0u);
    CHECK(g_log[2] == 2 && g_tags[2] == 0xABCDu);
    s = stats(r);
    CHECK(s.pushed == 3 && s.submitted == 3 && s.dropped == 0 && s.invalid == 0 && s.rejected == 0 && s.queued == 0);
    /* an empty payload is a record too */
    CHECK(gptps_ring_push(r, 0, T_ECHO, NULL, 0) == GPTPS_OK);
    CHECK(gptps_ring_drain(r, e, 0, &n) == GPTPS_OK && n == 1);
    g_nlog = 0; run_all(e); CHECK(g_nlog == 1 && g_log[0] == 0xFFu);

    /* 3) overflow: drop + counter, then room again */
    for (i = 0; i < 8; ++i) { v = (unsigned char)i; CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_OK); }
    v = 99; CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_E_FULL);
    v = 98; CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_E_FULL);
    s = stats(r);
    CHECK(s.dropped == 2 && s.queued == 8 && s.pushed == 12);
    CHECK(gptps_ring_drain(r, e, 0, &n) == GPTPS_OK && n == 8);
    g_nlog = 0; run_all(e);
    CHECK(g_nlog == 8);
    for (i = 0; i < g_nlog && i < 8; ++i) CHECK(g_log[i] == i);   /* the dropped newest never ran */
    v = 10; CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_OK);
    CHECK(gptps_ring_drain(r, e, 0, &n) == GPTPS_OK && n == 1);
    run_all(e);

    /* 4) bad pushes */
    {
        unsigned char big[GPTPS_RING_PAYLOAD + 1];
        memset(big, 0, sizeof big);
        CHECK(gptps_ring_push(r, 0, 2, &v, 1) == GPTPS_E_INVAL);                     /* task index */
        CHECK(gptps_ring_push(r, 0, T_ECHO, big, sizeof big) == GPTPS_E_INVAL);      /* too long */
        CHECK(gptps_ring_push(r, 0, T_ECHO, big, GPTPS_RING_PAYLOAD) == GPTPS_OK);   /* the most it takes */
        CHECK(gptps_ring_push(r, 0, T_ECHO, NULL, 1) == GPTPS_E_INVAL);              /* NULL payload */
        CHECK(gptps_ring_push_ex(r, 0, T_ECHO, &v, 1, 0x80u, 0, 0) == GPTPS_E_INVAL); /* unknown flag */
        CHECK(gptps_ring_push(r, 1, T_ECHO, &v, 1) == GPTPS_E_INVAL);                /* lane: not counted */
        CHECK(gptps_ring_push(NULL, 0, T_ECHO, &v, 1) == GPTPS_E_INVAL);
        s = stats(r);
        CHECK(s.invalid == 4 && s.queued == 1);
        CHECK(gptps_ring_drain(r, e, 0, &n) == GPTPS_OK && n == 1);
        run_all(e);
    }
    CHECK(gptps_ring_drain(NULL, e, 0, &n) == GPTPS_E_INVAL);
    CHECK(gptps_ring_drain(r, NULL, 0, &n) == GPTPS_E_INVAL);
    CHECK(gptps_ring_consume(r, NULL, NULL, 0, &n) == GPTPS_E_INVAL);
    CHECK(gptps_ring_pending(NULL) == 0);
    gptps_shutdown(e);

    /* 5) refusals: for good (consumed, on_reject) and transient (kept, retried) */
    e = open_engine(1); CHECK(e != NULL); if (!e) return 1;
    base_cfg(&c, 1, 8);
    c.on_reject = on_reject;
    CHECK(gptps_ring_init(g_mem.b, sizeof g_mem.b, &c, &r) == GPTPS_OK);
    v = 1; CHECK(gptps_ring_push_ex(r, 0, T_MISSING, &v, 1, GPTPS_RING_TAG, 0, 55u) == GPTPS_OK);
    v = 2; CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_OK);
    v = 3; CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_OK);
    g_rejects = 0;
    st = gptps_ring_drain(r, e, 0, &n);
    /* "missing" rejected for good; 2 taken; 3 refused by max_intake_depth = 1 */
    CHECK(st == GPTPS_E_FULL && n == 1);
    CHECK(g_rejects == 1 && g_reject_why == GPTPS_E_NOTFOUND && g_reject_tag == 55u);
    s = stats(r);
    CHECK(s.rejected == 1 && s.submitted == 1 && s.queued == 1);
    g_nlog = 0; run_all(e); CHECK(g_nlog == 1 && g_log[0] == 2);
    CHECK(gptps_ring_drain(r, e, 0, &n) == GPTPS_OK && n == 1);   /* the kept record goes now */
    g_nlog = 0; run_all(e); CHECK(g_nlog == 1 && g_log[0] == 3);
    gptps_shutdown(e);

    /* 6) lanes: rotating start, `max`. The memory past the ring is garbage, so a
     * walk that strays one lane too far finds a "lane" that is not empty. */
    for (i = 0; i < sizeof g_mem.b; ++i) g_mem.b[i] = (unsigned char)(i * 7u + 1u);
    base_cfg(&c, 3, 4);
    CHECK(gptps_ring_init(g_mem.b, sizeof g_mem.b, &c, &r) == GPTPS_OK);
    for (i = 0; i < 3; ++i) {
        v = (unsigned char)(10 * i + 1); CHECK(gptps_ring_push(r, (uint32_t)i, T_ECHO, &v, 1) == GPTPS_OK);
        v = (unsigned char)(10 * i + 2); CHECK(gptps_ring_push(r, (uint32_t)i, T_ECHO, &v, 1) == GPTPS_OK);
    }
    g_nseen = 0;
    CHECK(gptps_ring_consume(r, sink_take, NULL, 3, &n) == GPTPS_OK && n == 3);
    CHECK(g_nseen == 3 && g_seen[0] == 1 && g_seen[1] == 2 && g_seen[2] == 11);
    CHECK(gptps_ring_consume(r, sink_take, NULL, 0, &n) == GPTPS_OK && n == 3);
    /* the second call started at lane 1: lane 1's rest, then lane 2, then lane 0 (empty) */
    CHECK(g_nseen == 6 && g_seen[3] == 12 && g_seen[4] == 21 && g_seen[5] == 22);
    CHECK(gptps_ring_pending(r) == 0);

    /* a transient refusal holds up its own lane only */
    for (i = 0; i < 3; ++i) { v = (unsigned char)(3 + 10 * i); CHECK(gptps_ring_push(r, (uint32_t)i, T_ECHO, &v, 1) == GPTPS_OK); }
    v = 4; CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_OK);
    g_nseen = 0; g_block3 = 1;
    CHECK(gptps_ring_consume(r, sink_block3, NULL, 0, &n) == GPTPS_E_FULL && n == 2);
    CHECK(gptps_ring_pending(r) == 2);           /* lane 0's 3 and the 4 behind it */
    g_block3 = 0; g_nseen = 0;
    CHECK(gptps_ring_consume(r, sink_block3, NULL, 0, &n) == GPTPS_OK && n == 2);
    CHECK(g_nseen == 2 && g_seen[0] == 3 && g_seen[1] == 4);

    /* a stopping engine refuses every lane alike: the drain stops at the first */
    for (i = 0; i < 3; ++i) { v = 5; CHECK(gptps_ring_push(r, (uint32_t)i, T_ECHO, &v, 1) == GPTPS_OK); }
    g_calls = 0;
    CHECK(gptps_ring_consume(r, sink_shutdown, NULL, 0, &n) == GPTPS_E_SHUTDOWN && n == 0);
    CHECK(g_calls == 1 && gptps_ring_pending(r) == 3);
    CHECK(gptps_ring_consume(r, sink_take, NULL, 0, &n) == GPTPS_OK && n == 3);

    /* 7) wrap: start both indices 3 short of 2^32 */
    base_cfg(&c, 1, 4);
    CHECK(gptps_ring_init(g_mem.b, sizeof g_mem.b, &c, &r) == GPTPS_OK);
    {
        ring_prod *p = lane_prod(r, 0);
        ring_cons *k = lane_cons(r, 0);
        p->tail = k->head = k->seen_tail = 0xFFFFFFFDu;
        p->dropped = k->seen_drop = 0xFFFFFFFFu;
    }
    for (i = 0; i < 4; ++i) { v = (unsigned char)(40 + i); CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_OK); }
    v = 99; CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_E_FULL);   /* full across the wrap */
    CHECK(gptps_ring_pending(r) == 4);
    s = stats(r);
    CHECK(s.pushed == 4 && s.dropped == 1 && s.queued == 4);                /* counters across the wrap */
    g_nseen = 0;
    CHECK(gptps_ring_consume(r, sink_take, NULL, 0, &n) == GPTPS_OK && n == 4);
    CHECK(g_nseen == 4 && g_seen[0] == 40 && g_seen[1] == 41 && g_seen[2] == 42 && g_seen[3] == 43);
    CHECK(lane_prod(r, 0)->tail == 1u && lane_cons(r, 0)->head == 1u);

    /* 8) + 9) notify per stored record; a heap ring */
#ifndef GPTPS_RING_NO_HEAP
    base_cfg(&c, 2, 2);
    c.notify = on_notify;
    CHECK(gptps_ring_create(&c, &r) == GPTPS_OK && r != NULL);
    if (r) {
        memset(g_notified, 0, sizeof g_notified);
        v = 1;
        CHECK(gptps_ring_push(r, 1, T_ECHO, &v, 1) == GPTPS_OK);
        CHECK(gptps_ring_push(r, 1, T_ECHO, &v, 1) == GPTPS_OK);
        CHECK(gptps_ring_push(r, 1, T_ECHO, &v, 1) == GPTPS_E_FULL);
        CHECK(gptps_ring_push(r, 0, T_ECHO, &v, 1) == GPTPS_OK);
        CHECK(g_notified[0] == 1 && g_notified[1] == 2);
        gptps_ring_destroy(r);
    }
    base_cfg(&c, 1, 0); c.task_count = 0;
    CHECK(gptps_ring_create(&c, &r) == GPTPS_E_INVAL && r == NULL);
    base_cfg(&c, 1, 4);
    CHECK(gptps_ring_create(&c, NULL) == GPTPS_E_INVAL);
    gptps_ring_destroy(NULL);
#endif

    if (fails) { printf("%d failure(s)\n", fails); return 1; }
    printf("ring: all checks passed\n");
    return 0;
}
