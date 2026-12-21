/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_sched_fair_unit.c - addons/gptps_sched's fair share when its tables are
 * strained: out of memory, and at max_tenants.
 *
 *  1) An item whose tag cannot be remembered is still CHARGED to its tenant. The
 *     scheduler is installed GPTPS_SCHED_STABLE, so the core scores each item once and
 *     never again; when the item table could not grow, the add-on used to skip the
 *     charge, expecting a later pass that never comes. Measured before the fix: the
 *     four 'b' items below all got start tag 0 and ran back to back ("abbbba..."),
 *     and b's finish stayed 0 - four admissions for free.
 *  2) max_tenants is the cap exactly. It used to be max_tenants rounded up to a power
 *     of two (5 took 8 tenants before any overflowed).
 *  3) The tenant table is never more than half full, so a probe always ends at an
 *     empty slot: the structural half of the O(1)-when-full claim (the timing half is
 *     tests/test_sched_tenant_perf.c).
 *
 * The add-on is compiled into this file with calloc redirected, so its allocations
 * can be made to fail while the core's own are untouched; it links the core only.
 * <stdlib.h> comes first, so its own declaration of calloc keeps the real name.
 * MANUAL mode, so the queue is exactly what each case lines up.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static int g_fail_calloc;       /* set: every calloc in the add-on fails */
static void *sched_test_calloc(size_t n, size_t sz);
#define calloc sched_test_calloc
#include "../addons/gptps_sched.c"
#undef calloc
static void *sched_test_calloc(size_t n, size_t sz)
{
    if (g_fail_calloc) return NULL;
    return calloc(n, sz);
}

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define MAXO 128
static char         g_order[MAXO + 1];   /* payload byte of each STARTED, in order */
static int          g_n;
static gptps_handle g_h[MAXO];
static char         g_c[MAXO];
static int          g_nsub;

static void on_ev(const gptps_event *ev, void *ud)
{
    int i;
    (void)ud;
    if (ev->kind != GPTPS_EV_STARTED || g_n >= MAXO) return;
    for (i = 0; i < g_nsub; ++i) if (g_h[i] == ev->handle) { g_order[g_n++] = g_c[i]; break; }
    g_order[g_n] = 0;
}

static gptps_status ok_task(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_OK; }

static uint64_t by_payload(const gptps_sched_input *in, void *ud)
{
    (void)ud;
    return in->payload_len ? (uint64_t)((const unsigned char *)in->payload)[0] : 0u;
}

static gptps *open_manual(void)
{
    gptps_config cfg; gptps *e = NULL; gptps_task_def d;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.limits.max_memory_bytes = 1u << 20;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "t"; d.run = ok_task; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    CHECK(gptps_set_event_cb(e, on_ev, NULL) == GPTPS_OK);
    g_n = 0; g_order[0] = 0; g_nsub = 0;
    return e;
}

static void sub(gptps *e, char c)
{
    gptps_handle h = 0;
    CHECK(gptps_submit(e, "t", &c, 1, &h) == GPTPS_OK);
    if (g_nsub < MAXO) { g_h[g_nsub] = h; g_c[g_nsub] = c; ++g_nsub; }
}

static void drain(gptps *e) { size_t n; while (gptps_step(e, &n) == GPTPS_OK && n) { } }

static void quiet(gptps_log_level lvl, const char *msg, void *ud) { (void)lvl; (void)msg; (void)ud; }

int main(void)
{
    gptps *e;
    gptps_sched *s = NULL;
    int i;

    /* 1) out of memory: charged anyway */
    e = open_manual(); CHECK(e != NULL); if (!e) return 1;
    CHECK(gptps_sched_fair(e, by_payload, NULL, 0, &s) == GPTPS_OK);
    CHECK(s && s->icap == 64);
    for (i = 0; i < 32; ++i) sub(e, 'a');     /* the item table half full: it would grow next */
    CHECK(s->ilen == 32);
    g_fail_calloc = 1;                        /* from here, it cannot */
    for (i = 0; i < 20; ++i) sub(e, 'a');     /* 16 still fit (three quarters full), 4 do not */
    CHECK(s->icap == 64 && s->ilen == 48);
    for (i = 0; i < 4; ++i) sub(e, 'b');      /* none remembered, every one charged */
    CHECK(s->ilen == 48);
    {
        tenant *ta = tenant_slot(s, 'a'), *tb = tenant_slot(s, 'b');
        CHECK(ta && ta->finish == 52u * FAIR_UNIT);   /* was 48: the last four went free */
        CHECK(tb && tb->finish == 4u * FAIR_UNIT);    /* was 0 */
    }
    g_fail_calloc = 0;
    drain(e);
    CHECK(g_n == 56);
    /* a and b alternate while b has work, as equal shares do. Was "abbbbaaaa...". */
    CHECK(strncmp(g_order, "abababab", 8) == 0);
    for (i = 8; i < g_n; ++i) CHECK(g_order[i] == 'a');
    CHECK(s->ilen == 0);                      /* every remembered tag was forgotten */
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_sched_close(s);

    /* 2) max_tenants is the cap exactly: 5 tenants get shares of their own, the 6th
     *    and 7th share the overflow. Every item still runs. */
    gptps_set_log_sink(quiet, NULL);          /* the overflow WARN is expected here */
    e = open_manual(); CHECK(e != NULL); if (!e) return 1;
    CHECK(gptps_sched_fair(e, by_payload, NULL, 5, &s) == GPTPS_OK);
    CHECK(s->max_tenants == 5 && s->tcap >= 10);
    for (i = 0; i < 7; ++i) sub(e, (char)('p' + i));
    CHECK(s->ntused == 5);
    CHECK(gptps_sched_fair_overflow(s) == 2);         /* was 0: 5 rounded up to 8 */
    CHECK(gptps_sched_fair_weight(s, 'p', 2) == GPTPS_OK);        /* p has a share */
    CHECK(gptps_sched_fair_weight(s, 'z', 2) == GPTPS_E_FULL);    /* z would not */
    CHECK(s->ntused == 5);
    drain(e);
    CHECK(g_n == 7);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_sched_close(s);

    /* 2b) one tenant: the smallest table still leaves an empty slot to stop at */
    e = open_manual(); CHECK(e != NULL); if (!e) return 1;
    CHECK(gptps_sched_fair(e, by_payload, NULL, 1, &s) == GPTPS_OK);
    CHECK(s->tcap == 2);
    sub(e, 'x'); sub(e, 'y'); sub(e, 'z'); sub(e, 'x');
    CHECK(s->ntused == 1 && gptps_sched_fair_overflow(s) == 2);
    drain(e);
    CHECK(g_n == 4);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_sched_close(s);
    gptps_set_log_sink(NULL, NULL);

    /* 3) full, and still at most half full: every probe meets an empty slot */
    e = open_manual(); CHECK(e != NULL); if (!e) return 1;
    CHECK(gptps_sched_fair(e, by_payload, NULL, 100, &s) == GPTPS_OK);
    {
        size_t k, empty = 0;
        apx_mutex_lock(&s->mu);
        for (k = 0; k < 1000; ++k) (void)tenant_of(s, 0x10000u + k);
        for (k = 0; k < s->tcap; ++k) if (!s->tenants[k].used) ++empty;
        CHECK(s->ntused == 100);
        CHECK(s->overflowed == 900);
        CHECK(empty * 2 >= s->tcap);
        apx_mutex_unlock(&s->mu);
    }
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_sched_close(s);

    if (fails) { printf("%d fair-share unit check(s) FAILED\n", fails); return 1; }
    printf("all fair-share unit checks passed\n");
    return 0;
}
