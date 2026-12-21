/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * demo_freestanding.c - proof that the GPTPS C99 core runs "on any hardware".
 *
 * Built with -ffreestanding -fno-builtin against the stub HAL (hal_stub.c) and
 * linked with NO -lpthread / -ldl: the engine runs a task in MANUAL mode
 * (gptps_step, no worker threads), with a static memory pool (no libc heap) and
 * a silent diagnostic sink (no stdio output). Exit code 0 means the engine
 * registered, submitted, ran, and delivered a correct result through nothing but
 * the HAL seam. This is the concrete form of the "embeddable / bare-metal" claim.
 *
 * The second half is a TICKLESS host: one that does not step on a periodic tick but
 * asks gptps_next_wake_ms when the engine next has something to do, and sleeps until
 * then - on real hardware, a timer programmed for that long and a WFI. Here the stub
 * clock counts reads, so "sleeping" is reading the clock that many times; the point
 * is the shape of the loop and that it steps only when there is work.
 *
 * With GPTPS_DEMO_RING (freestanding/build.sh sets it) a third part feeds the engine
 * from an "interrupt handler" through addons/gptps_ring: records pushed wait-free into
 * a ring laid out in a static array, drained into gptps_submit before the steps. The
 * other builds of this file (the CMake port and the amalgamation in CI) leave it out,
 * as they do not compile the add-on.
 */
#include "gptps.h"
#ifdef GPTPS_DEMO_RING
#include "gptps_ring.h"
#endif
#include <string.h>   /* memset/memcpy: pure libc, available even under -ffreestanding on a hosted toolchain */

/* --- static memory pool: prove the core needs no libc heap ---------------- */
static union { unsigned char b[256 * 1024]; long double align_; } g_pool;
static size_t g_used = 0;

static void *pool_malloc(size_t n, void *u)
{
    unsigned char *p; size_t need;
    (void)u;
    need = ((n + 15u) & ~(size_t)15u) + 16u;          /* 16-byte size header + padded body */
    if (g_used + need > sizeof g_pool.b) return 0;     /* pool exhausted */
    p = &g_pool.b[g_used]; g_used += need;
    memcpy(p, &n, sizeof n);                            /* stash the request size for realloc */
    return p + 16;
}
static void *pool_realloc(void *ptr, size_t n, void *u)
{
    size_t old; void *np;
    if (!ptr) return pool_malloc(n, u);
    memcpy(&old, (unsigned char *)ptr - 16, sizeof old);
    np = pool_malloc(n, u);
    if (np) memcpy(np, ptr, old < n ? old : n);
    return np;
}
static void pool_free(void *ptr, void *u) { (void)ptr; (void)u; }  /* bump arena: freed at process exit */

/* --- a task and a silent diagnostic sink ---------------------------------- */
static unsigned long g_result;
static int           g_got;

static void on_event(const gptps_event *ev, void *u)
{
    (void)u;
    if (ev->kind == GPTPS_EV_FINISHED && ev->result && ev->result_len == sizeof(unsigned long)) {
        memcpy(&g_result, ev->result, sizeof g_result);
        g_got = 1;
    }
}
static void silent_log(gptps_log_level lvl, const char *msg, void *u) { (void)lvl; (void)msg; (void)u; }

static gptps_status sum(gptps_ctx *ctx, void *u)
{
    size_t n, i; const unsigned char *p = (const unsigned char *)gptps_payload(ctx, &n);
    unsigned long s = 0; (void)u;
    for (i = 0; i < n; ++i) s += p[i];
    return gptps_result_set(ctx, &s, sizeof s);
}

int main(void)
{
    gptps *e = NULL;
    gptps_config cfg;
    gptps_allocator al;
    gptps_task_def d;
    gptps_handle h;
    size_t ran;
    int guard;
    static const char payload[5] = { 'h', 'e', 'l', 'l', 'o' };  /* no NUL: 5 bytes */       /* 104+101+108+108+111 = 532 */
    unsigned long expected = 0;
    int i;
    for (i = 0; i < 5; ++i) expected += (unsigned char)payload[i];

    /* no libc heap, no stdio diagnostics */
    memset(&al, 0, sizeof al); al.struct_size = sizeof al;
    al.malloc_fn = pool_malloc; al.realloc_fn = pool_realloc; al.free_fn = pool_free;
    if (gptps_set_allocator(&al) != GPTPS_OK) return 2;
    gptps_set_log_sink(silent_log, 0);

    /* MANUAL mode: no worker threads; the caller drives the engine */
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK || !e) return 3;
    gptps_set_event_cb(e, on_event, 0);

    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "sum"; d.run = sum; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(e, &d) != GPTPS_OK) return 4;

    if (gptps_submit(e, "sum", payload, 5, &h) != GPTPS_OK) return 5;

    /* pump the engine to completion on this thread (no workers exist) */
    guard = 0;
    do { if (gptps_step(e, &ran) != GPTPS_OK) return 6; } while ((ran || !g_got) && ++guard < 1000);

    if (!g_got || g_result != expected) return 7;

    /* tickless: work due 40 ms (here: 40 clock reads) after its submit */
    {
        gptps_submit_ext x;
        uint64_t wake, t;
        size_t steps = 0;
        memset(&x, 0, sizeof x);
        x.base.struct_size = sizeof x;
        x.base.flags = GPTPS_SUBMIT_NOT_BEFORE;
        x.not_before_in_ms = 40;
        g_got = 0;
        if (gptps_submit_ex(e, "sum", payload, 5, &x.base, &h) != GPTPS_OK) return 8;
        for (;;) {
            if (gptps_next_wake_ms(e, &wake) != GPTPS_OK) return 9;
            if (wake == GPTPS_WAKE_NONE) break;          /* idle: sleep until the host submits */
            for (t = 0; t < wake; ++t) (void)gptps_now_ms(NULL);  /* "sleep" for `wake` */
            if (gptps_step(e, &ran) != GPTPS_OK) return 10;
            if (++steps > 4) return 11;                 /* one step to park it, one when due */
        }
        if (!g_got || g_result != expected) return 12;
    }

#ifdef GPTPS_DEMO_RING
    /* interrupt-fed: the "ISR" pushes, the main loop drains, then steps */
    {
        static const char *const tasks[] = { "sum" };
        static union { unsigned char b[2048]; unsigned long long align_; } mem;
        gptps_ring_config rc;
        gptps_ring_stats rs;
        gptps_ring *r = 0;
        size_t got;
        unsigned char v;
        memset(&rc, 0, sizeof rc); rc.struct_size = sizeof rc;
        rc.lanes = 1; rc.capacity = 4;
        rc.tasks = tasks; rc.task_count = 1;
        if (gptps_ring_init(mem.b, sizeof mem.b, &rc, &r) != GPTPS_OK) return 13;
        for (i = 0; i < 6; ++i) {                    /* six "interrupts" into a lane of 4 */
            v = (unsigned char)(i + 1);
            (void)gptps_ring_push(r, 0, 0, &v, 1);
        }
        g_got = 0;
        if (gptps_ring_drain(r, e, 0, &got) != GPTPS_OK || got != 4) return 14;
        guard = 0;
        do { if (gptps_step(e, &ran) != GPTPS_OK) return 15; } while (ran && ++guard < 1000);
        rs.struct_size = sizeof rs;
        if (gptps_ring_get_stats(r, &rs) != GPTPS_OK) return 16;
        if (!g_got || rs.submitted != 4 || rs.dropped != 2 || rs.queued != 0) return 17;
    }
#endif

    gptps_shutdown(e);
    return 0;   /* the core ran a task through only the HAL seam: no threads, dlopen, fork, or heap */
}
