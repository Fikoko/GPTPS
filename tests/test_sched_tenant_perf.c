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
 * The gate times the same lookups - half hits, half tenants past the cap - over
 * TENANTS tenants held two ways: in one full table, and dealt round-robin over PARTS
 * full tables of TENANTS/PARTS each, the lookups going to the table that holds (or
 * would hold) their tenant. O(1) a lookup reads ~1.0 (the same work, split); the old
 * scan of a full table reads ~PARTS on its overflow half. The bar sits between.
 *
 * Why the same tenants split two ways and not 64 tenants against 65,536: what a
 * lookup costs depends on where the table lives as well as on the code. A table of 64
 * stays in the L1 cache; one of 65,536 (3 MB of slots) does not fit a core's L2, and
 * every lookup in it is a cache miss - 1.9-3.2 here with the code O(1), and more on a
 * runner whose last-level cache other jobs are thrashing. Split PARTS ways the same
 * tenants take the same memory and are read in the same order, so a cache costs both
 * runs alike and the ratio is left with what the code does with the size of a table.
 *
 * Timed in this thread's CPU time on a fine clock (now_ms), the lookups grown until
 * the split run takes 50 ms. The 400,000 lookups it used to time took 3.4 ms in an
 * optimised build here, a few ticks of clock() (whole milliseconds on Windows, where
 * it is also wall time, so a neighbour job's preemption landed on one side); a run
 * under one tick read 0, floored to 0.1 ms, and against a bigger table's 9 that is a
 * ratio of 90 from a correct table. A run of the one table is cut off once it is far over the bar, so a
 * table gone linear fails in seconds instead of minutes.
 *
 * Includes the add-on's source to call its lookup directly; links the core only.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "../addons/gptps_sched.c"
#include <stdio.h>
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <time.h>
#endif

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define TENANTS   65536u
/* 4096 tenants a table in the split run. Not many more tables: the timed loop holds
 * every table's lock, and ThreadSanitizer aborts past 64 locks held at once (256
 * tables hung the tsan job's run). */
#define PARTS     16u
#define MAX_RATIO 3.0      /* O(1) ~1.0; the old scan of a full table ~PARTS */

/* This thread's CPU time in ms, on a fine clock. Wall time counts every preemption
 * on a loaded runner, and the two runs a ratio compares meet different ones (with 8
 * jobs on 2 cores, test_retry_perf's 3 ms runs read 40-49 ms on one side, and
 * test_delayed_perf's on the other). CPU time leaves the wait out and counts what the
 * code did. Windows has no fine thread CPU clock (GetThreadTimes moves in ~15.6 ms
 * ticks): the performance counter there. */
static double now_ms(void)
{
#if defined(_WIN32)
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec t;
#  if defined(CLOCK_THREAD_CPUTIME_ID)
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0)
        return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#  endif
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}

static volatile uint64_t g_sink;

static void quiet(gptps_log_level lvl, const char *msg, void *ud) { (void)lvl; (void)msg; (void)ud; }

/* `parts` engines with a fair-share table each, max_tenants TENANTS/parts, filled */
typedef struct { gptps *e[PARTS]; gptps_sched *s[PARTS]; unsigned parts; } tables;

static uint64_t tenant_id(uint32_t j) { return 1000003u * (uint64_t)j + 1u; }

static int open_tables(tables *t, unsigned parts)
{
    gptps_config cfg;
    unsigned p;
    uint32_t j;
    memset(t, 0, sizeof *t);
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = GPTPS_RUN_MANUAL;
    for (p = 0; p < parts; ++p) {
        if (gptps_open_ex(&cfg, &t->e[p]) != GPTPS_OK || !t->e[p]) { t->e[p] = NULL; break; }
        t->parts = p + 1;
        if (gptps_sched_fair(t->e[p], NULL, NULL, TENANTS / parts, &t->s[p]) != GPTPS_OK) { t->s[p] = NULL; break; }
    }
    if (p < parts) { ++fails; return 0; }
    /* fill every table: tenant j lives in table j % parts, as in the lookups */
    for (j = 0; j < TENANTS; ++j) {
        gptps_sched *s = t->s[j % parts];
        apx_mutex_lock(&s->mu);
        (void)tenant_of(s, tenant_id(j));
        apx_mutex_unlock(&s->mu);
    }
    for (p = 0; p < parts; ++p) {
        CHECK(t->s[p]->ntused == TENANTS / parts);
        CHECK(t->s[p]->overflowed == 0);           /* the fill fits exactly */
    }
    return !fails;
}

static void close_tables(tables *t)
{
    unsigned p;
    for (p = 0; p < t->parts; ++p) {
        if (t->e[p]) CHECK(gptps_shutdown(t->e[p]) == GPTPS_OK);
        if (t->s[p]) gptps_sched_close(t->s[p]);
    }
}

/* ms for `lookups` lookups, even ones a tenant in the table, odd ones a tenant past the
 * cap (the overflow share). A run that passes `limit` ms (0: none) stops there, and
 * what it did is scaled up to the whole: it is far over the bar either way. */
static double time_lookups(tables *t, uint32_t lookups, double limit)
{
    unsigned p, parts = t->parts;
    uint32_t k;
    uint64_t acc = 0, ovf0 = 0, ovf1 = 0;
    double t0, dt;
    for (p = 0; p < parts; ++p) { apx_mutex_lock(&t->s[p]->mu); ovf0 += t->s[p]->overflowed; }
    t0 = now_ms();
    for (k = 0; k < lookups; ++k) {
        uint32_t j = (k >> 1) % TENANTS;
        if (k & 1u) acc += tenant_of(t->s[j % parts], ((uint64_t)1 << 40) + k)->weight;
        else        acc += tenant_of(t->s[j % parts], tenant_id(j))->weight;
        if (limit > 0.0 && (k & 4095u) == 4095u && now_ms() - t0 > limit) {
            dt = (now_ms() - t0) * ((double)lookups / (double)(k + 1u));
            for (p = 0; p < parts; ++p) apx_mutex_unlock(&t->s[p]->mu);
            g_sink += acc;
            return dt;
        }
    }
    dt = now_ms() - t0;
    for (p = 0; p < parts; ++p) { ovf1 += t->s[p]->overflowed; apx_mutex_unlock(&t->s[p]->mu); }
    g_sink += acc;
    /* every lookup found its tenant or the overflow share, and no table grew */
    CHECK(acc == lookups);
    CHECK(ovf1 - ovf0 == lookups / 2);
    for (p = 0; p < parts; ++p) CHECK(t->s[p]->ntused == TENANTS / parts);
    return dt;
}

int main(void)
{
    static tables split, one;
    uint32_t lookups = 16384u;    /* from few: a scan stops the growth early */
    double a, b, ratio;
    int i;
    gptps_set_log_sink(quiet, NULL);          /* the overflow WARN is the point here */
    if (!open_tables(&split, PARTS) || !open_tables(&one, 1)) {
        close_tables(&split); close_tables(&one);
        printf("tenant-table perf: FAILED (setup)\n");
        return 1;
    }
    /* grow until the split run takes 50 ms: the clock does not decide the ratio */
    for (;;) {
        a = time_lookups(&split, lookups, 0.0);
        if (fails || a >= 50.0 || lookups >= (1u << 28)) break;
        lookups *= 2u;
    }
    /* The one table, cut off at twice the bar - three probes there, and it fails now:
     * one can meet a stall on a shared runner, three in a row do not. */
    b = 0.0;
    for (i = 0; i < 3 && !fails; ++i) {
        double b2 = time_lookups(&one, lookups, 2.0 * MAX_RATIO * a);
        if (i == 0 || b2 < b) b = b2;
        if (b < 2.0 * MAX_RATIO * a) break;
    }
    /* best of three each, then up to four more pairs while over the bar: a stall does
     * not repeat, a scan of the table is slow in every run */
    for (i = 0; i < 6 && !fails && b < 2.0 * MAX_RATIO * a; ++i) {
        double a2, b2;
        ratio = b / a;
        if (i >= 2 && ratio < MAX_RATIO) break;
        if (i >= 2) { printf("  over the bar (%.2f): measuring again\n", ratio); fflush(stdout); }
        a2 = time_lookups(&split, lookups, 0.0);
        b2 = time_lookups(&one, lookups, 2.0 * MAX_RATIO * a);
        if (a2 < a) a = a2;
        if (b2 < b) b = b2;
    }
    close_tables(&split);
    close_tables(&one);
    gptps_set_log_sink(NULL, NULL);
    if (fails) { printf("%d tenant-table perf check(s) FAILED\n", fails); return 1; }
    ratio = (a > 0.0) ? b / a : 0.0;
    printf("full tenant tables, %u lookups over %u tenants: %u tables %.1fms | one %.1fms | ratio %.2f"
           " (O(1) ~1.0, a scan ~%u)\n", (unsigned)lookups, TENANTS, PARTS, a, b, ratio, PARTS);
    CHECK(a > 0.0 && ratio < MAX_RATIO);
    if (fails) {
        printf("       a lookup looks linear in a full table - see tenant_slot in addons/gptps_sched.c\n");
        printf("%d tenant-table perf check(s) FAILED\n", fails);
        return 1;
    }
    printf("tenant table: O(1) when full\n");
    return 0;
}
