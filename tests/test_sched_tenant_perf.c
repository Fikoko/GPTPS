/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_sched_tenant_perf.c - complexity gate: a FULL fair-share tenant table costs
 * O(1) per lookup, not O(table).
 *
 * gptps_sched_fair looks an item's tenant up inside the scheduler hook, with the
 * engine lock held. Its table used to have exactly next_pow2(max_tenants) slots and
 * fill every one, so once full, each item of a tenant past the cap scanned the whole
 * table before reaching the overflow share: Theta(T) per item, T up to 2^20. Now the
 * table is at most half full, so a miss ends at the first empty slot.
 *
 * The gate times the same number of lookups - half hits, half tenants past the cap -
 * on a full table of 64 tenants and of 65536, and asserts the SHAPE: 1024x the
 * tenants may not cost anywhere near 1024x the time. Before the fix the ratio was in
 * the hundreds; after it, cache misses on the bigger table are the whole difference.
 * CPU time (clock), best of three, so a loaded runner moves both sides alike.
 *
 * Includes the add-on's source to call its lookup directly; links the core only.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "../addons/gptps_sched.c"
#include <stdio.h>
#include <time.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define LOOKUPS 400000u

static volatile uint64_t g_sink;

static void quiet(gptps_log_level lvl, const char *msg, void *ud) { (void)lvl; (void)msg; (void)ud; }

static double time_full(size_t tenants)
{
    gptps_config cfg; gptps *e = NULL; gptps_sched *s = NULL;
    double best = 1e30;
    int round;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return 0;
    CHECK(gptps_sched_fair(e, NULL, NULL, tenants, &s) == GPTPS_OK);
    if (!s) { gptps_shutdown(e); return 0; }
    apx_mutex_lock(&s->mu);
    {
        size_t k;
        for (k = 0; k < tenants; ++k) (void)tenant_of(s, 1000003u * (uint64_t)k + 1u);   /* fill it */
        CHECK(s->ntused == tenants);
    }
    for (round = 0; round < 3; ++round) {
        clock_t t0 = clock();
        uint32_t k;
        uint64_t acc = 0;
        double dt;
        for (k = 0; k < LOOKUPS; ++k) {
            /* even: a tenant in the table; odd: one past the cap (overflow) */
            uint64_t id = (k & 1u) ? (((uint64_t)1 << 40) + k)
                                   : 1000003u * (uint64_t)((k >> 1) % tenants) + 1u;
            acc += tenant_of(s, id)->weight;
        }
        dt = (double)(clock() - t0) / CLOCKS_PER_SEC;
        g_sink += acc;
        if (dt < best) best = dt;
    }
    apx_mutex_unlock(&s->mu);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_sched_close(s);
    return best;
}

int main(void)
{
    double small, big, ratio;
    gptps_set_log_sink(quiet, NULL);          /* the overflow WARN is the point here */
    small = time_full(64);
    big   = time_full(65536);
    gptps_set_log_sink(NULL, NULL);
    if (small < 1e-4) small = 1e-4;            /* below clock()'s resolution: floor it */
    ratio = big / small;
    printf("full tenant table, %u lookups: 64 tenants %.4fs, 65536 tenants %.4fs, ratio %.1f\n",
           LOOKUPS, small, big, ratio);
    CHECK(ratio < 16.0);                       /* was hundreds: Theta(T) per overflow */
    if (fails) { printf("%d tenant-table perf check(s) FAILED\n", fails); return 1; }
    printf("tenant table: O(1) when full\n");
    return 0;
}
