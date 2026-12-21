/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_stats_hist.c - gptps_stats' latency histograms, percentiles and oldest wait
 * (with ABI 2.12), with the add-on compiled in (its statics in reach), its allocator
 * counted and its clock (ST_NOW_MS) set by hand, so every figure is deterministic:
 *    1) the shared layout (addons/addon_hist.h): exact below 8 ms, every bucket within
 *       25% of its top, contiguous, monotone, open at the end; sub-bits 0 is exactly the
 *       dashboard's old log2 bucketing
 *    2) percentiles against the exact quantiles of known samples: never under, < 25%
 *       over, q = 1 the max; the argument checks
 *    3) the histograms add up: each row's counts = its samples, the engine's = the rows',
 *       gptps_stats_merge of the rows = the engine's; the snapshot copies them
 *    4) fixed memory, O(1) per event: a million samples allocate nothing and keep
 *       memory_bytes; the hist_tables pool (a row past it keeps none, counted once,
 *       WARNed); GPTPS_STATS_NO_HISTOGRAMS; reset
 *    5) the oldest wait per row and for the engine: QUEUED, STARTED, RETRIED and
 *       SNOOZED move it; cancels and dead letters end it; checked against a brute-force
 *       scan through random lives, backward-shift deletes and rehashes (reserve)
 *    6) struct_size: a 1.7-sized caller is not written past its size
 *    7) on a real MANUAL engine
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>

static int t_allocs;
static uint64_t t_now = 1;
static void *t_calloc(size_t n, size_t s) { ++t_allocs; return calloc(n, s); }
static void *t_malloc(size_t n) { ++t_allocs; return malloc(n); }

#include "addon_compat.h"
#define calloc(n, s) t_calloc((n), (s))
#define malloc(n) t_malloc((n))
#define ST_NOW_MS() (t_now)
#include "../addons/gptps_stats.c"
#undef calloc
#undef malloc

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static int nwarn;
static char lastwarn[1024];
static void cap_sink(gptps_log_level lvl, const char *msg, void *ud)
{
    (void)ud;
    if (lvl >= GPTPS_LOG_WARN) { ++nwarn; snprintf(lastwarn, sizeof lastwarn, "%s", msg); }
}

static void emit_a(gptps_stats *s, gptps_event_kind k, const char *task, gptps_handle h,
                   gptps_status st, uint64_t ts, uint32_t attempt)
{
    gptps_event ev;
    memset(&ev, 0, sizeof ev);
    ev.struct_size = sizeof ev; ev.kind = k; ev.handle = h; ev.task_name = task;
    ev.ts_ms = ts; ev.status = st; ev.attempt = attempt;
    stats_observe(&ev, s);
}
static void emit(gptps_stats *s, gptps_event_kind k, const char *task, gptps_handle h, uint64_t ts)
{
    emit_a(s, k, task, h, GPTPS_OK, ts, k == GPTPS_EV_QUEUED ? 0 : 1);
}
/* one life: waits `wait` ms, runs `run` ms */
static void life(gptps_stats *s, const char *task, gptps_handle h, uint64_t ts, uint64_t wait, uint64_t run)
{
    emit(s, GPTPS_EV_QUEUED, task, h, ts);
    emit(s, GPTPS_EV_STARTED, task, h, ts + wait);
    emit(s, GPTPS_EV_FINISHED, task, h, ts + wait + run);
}
static gptps_stats *mk(uint32_t handles, uint32_t hist_tables, uint32_t flags)
{
    gptps_stats_config c;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.handles = handles; c.hist_tables = hist_tables; c.flags = flags;
    return st_new(&c, ST_DEF_MTABS);
}
static gptps_stats_counters row(gptps_stats *s, const char *task)
{
    gptps_stats_counters c;
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    if (task) CHECK(gptps_stats_task(s, task, &c) == GPTPS_OK);
    else CHECK(gptps_stats_total(s, &c) == GPTPS_OK);
    return c;
}
static uint64_t hsum(const uint64_t *h) { uint64_t n = 0; size_t i; for (i = 0; i < ST_HB; ++i) n += h[i]; return n; }
static uint64_t pct(const gptps_stats_counters *c, unsigned which, double q)
{
    uint64_t v = 0;
    CHECK(gptps_stats_percentile(c, which, q, &v) == GPTPS_OK);
    return v;
}

/* 1) the layout */
static int old_log2(uint64_t l)          /* gptps_tui's bucketing before it shared the header */
{
    int b = 0;
    while (l && b < 31) { ++b; l >>= 1; }
    return b;
}
static void test_layout(void)
{
    uint64_t v, lo, hi;
    size_t i, prev = 0;
    int bad = 0, k;
    for (v = 0; v < (1u << 20); ++v) {
        size_t b = ahist_index(v, ST_HSB, ST_HB);
        if (b < prev || ahist_lo(b, ST_HSB) > v || ahist_hi(b, ST_HSB, ST_HB) < v) ++bad;
        if (v < 8 && b != v) ++bad;
        /* the bound: a value is never more than 25% under its bucket's top */
        if (v >= 8 && (double)ahist_hi(b, ST_HSB, ST_HB) >= 1.25 * (double)v) ++bad;
        prev = b;
    }
    CHECK(bad == 0);
    for (i = 0; i + 1 < ST_HB; ++i) {
        CHECK(gptps_stats_hist_bucket(i, &lo, &hi) == GPTPS_OK && lo <= hi);
        CHECK(ahist_lo(i + 1, ST_HSB) == hi + 1);                      /* contiguous */
    }
    CHECK(gptps_stats_hist_bucket(ST_HB - 1, &lo, &hi) == GPTPS_OK && hi == UINT64_MAX && lo == ((uint64_t)7 << 30));
    CHECK(gptps_stats_hist_bucket(ST_HB, &lo, &hi) == GPTPS_E_INVAL);
    CHECK(gptps_stats_hist_bucket(0, NULL, NULL) == GPTPS_OK);
    CHECK(ahist_index((uint64_t)1 << 33, ST_HSB, ST_HB) == ST_HB - 1 && ahist_index(UINT64_MAX, ST_HSB, ST_HB) == ST_HB - 1);
    CHECK(ahist_index(((uint64_t)1 << 33) - 1, ST_HSB, ST_HB) == ST_HB - 1);
    CHECK(ahist_index(((uint64_t)7 << 30) - 1, ST_HSB, ST_HB) == ST_HB - 2);
    /* sub-bits 0 is the plain log2 histogram the dashboard always had */
    for (v = 0; v < 70000; ++v) if ((int)ahist_index(v, 0, 32) != old_log2(v)) ++bad;
    for (k = 0; k < 64; ++k) {
        v = (uint64_t)1 << k;
        if ((int)ahist_index(v, 0, 32) != old_log2(v) || (int)ahist_index(v - 1, 0, 32) != old_log2(v - 1)) ++bad;
    }
    CHECK(bad == 0);
    for (i = 1; i < 31; ++i) CHECK(ahist_hi(i, 0, 32) + 1 == (uint64_t)1 << i);   /* the "<2^b" labels */
}

/* 2) percentiles against the exact quantiles */
static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static void test_percentiles(void)
{
    enum { N = 5000 };
    static uint64_t run[N], wait[N];
    static const double Q[] = { 0.0, 0.01, 0.25, 0.5, 0.9, 0.99, 0.999, 1.0 };
    gptps_stats *s = mk(0, 0, 0);
    gptps_stats_counters c, bad;
    uint64_t seed = 12345, v;
    size_t i, j;
    CHECK(s != NULL); if (!s) return;
    for (i = 0; i < N; ++i) {
        /* heavy-tailed: mostly small, some huge */
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        run[i] = (seed >> 33) % 50 + ((seed >> 20) % 10 == 0 ? (seed >> 40) % 200000 : 0);
        wait[i] = (seed >> 13) % 7;                       /* all exact (< 8 ms) */
        life(s, "t", (gptps_handle)(i + 1), 1000 + i * 10, wait[i], run[i]);
    }
    c = row(s, "t");
    CHECK(hsum(c.run_hist) == N && hsum(c.wait_hist) == N && c.run_samples == N);
    qsort(run, N, sizeof run[0], cmp_u64);
    qsort(wait, N, sizeof wait[0], cmp_u64);
    for (j = 0; j < sizeof Q / sizeof Q[0]; ++j) {
        double x = Q[j] * N;
        size_t r = (size_t)x;
        uint64_t exact, got;
        if ((double)r < x) ++r;
        if (r < 1) r = 1;
        exact = run[r - 1];
        got = pct(&c, GPTPS_STATS_LAT_RUN, Q[j]);
        CHECK(got >= exact);                                          /* never under */
        CHECK(exact < 8 ? got == exact : (double)got < 1.25 * (double)exact);   /* < 25% over */
        CHECK(pct(&c, GPTPS_STATS_LAT_WAIT, Q[j]) == wait[r - 1]);    /* below 8 ms: exact */
    }
    CHECK(pct(&c, GPTPS_STATS_LAT_RUN, 1.0) == run[N - 1] && run[N - 1] == c.run_ms_max);
    /* the checks */
    CHECK(gptps_stats_percentile(NULL, 0, 0.5, &v) == GPTPS_E_INVAL);
    CHECK(gptps_stats_percentile(&c, 0, 0.5, NULL) == GPTPS_E_INVAL);
    CHECK(gptps_stats_percentile(&c, 2, 0.5, &v) == GPTPS_E_INVAL);
    CHECK(gptps_stats_percentile(&c, 0, -0.1, &v) == GPTPS_E_INVAL);
    CHECK(gptps_stats_percentile(&c, 0, 1.5, &v) == GPTPS_E_INVAL);
    {   volatile double z = 0.0;
        CHECK(gptps_stats_percentile(&c, 0, z / z, &v) == GPTPS_E_INVAL); }        /* NaN */
    bad = c; bad.struct_size = ST_CNT_FLOOR;
    CHECK(gptps_stats_percentile(&bad, 0, 0.5, &v) == GPTPS_E_INVAL);
    memset(&bad, 0, sizeof bad); bad.struct_size = sizeof bad;
    CHECK(gptps_stats_percentile(&bad, GPTPS_STATS_LAT_RUN, 0.5, &v) == GPTPS_E_NOTFOUND);
    /* one huge sample: the open last bucket answers with the max */
    gptps_stats_reset(s);
    life(s, "t", 999999, 10, 0, (uint64_t)1 << 40);
    c = row(s, "t");
    CHECK(c.run_hist[ST_HB - 1] == 1 && pct(&c, GPTPS_STATS_LAT_RUN, 0.5) == (uint64_t)1 << 40);
    gptps_stats_close(s);
}

/* 3) the histograms add up, and the snapshot copies them */
static void test_sums(void)
{
    gptps_stats *s = mk(0, 0, 0);
    gptps_stats_counters a, b, t, m;
    gptps_stats_row rows[4];
    size_t need = 0, i;
    int same = 1;
    CHECK(s != NULL); if (!s) return;
    for (i = 0; i < 300; ++i) life(s, (i % 3) ? "a" : "b", (gptps_handle)(i + 1), i * 5, i % 17, (i * 7) % 900);
    a = row(s, "a"); b = row(s, "b"); t = row(s, NULL);
    CHECK(hsum(a.run_hist) == a.run_samples && hsum(b.run_hist) == b.run_samples && a.run_samples == 200);
    CHECK(hsum(t.wait_hist) == 300 && hsum(t.run_hist) == 300);
    memset(&m, 0, sizeof m); m.struct_size = sizeof m;
    gptps_stats_merge(&m, &a); gptps_stats_merge(&m, &b);
    for (i = 0; i < ST_HB; ++i) if (m.wait_hist[i] != t.wait_hist[i] || m.run_hist[i] != t.run_hist[i]) same = 0;
    CHECK(same && m.run_ms_max == t.run_ms_max);
    CHECK(pct(&m, GPTPS_STATS_LAT_RUN, 0.9) == pct(&t, GPTPS_STATS_LAT_RUN, 0.9));
    CHECK(gptps_stats_snapshot(s, NULL, NULL, rows, sizeof rows[0], 4, &need) == GPTPS_OK && need == 2);
    CHECK(strcmp(rows[0].name, "b") == 0 && strcmp(rows[1].name, "a") == 0);   /* first seen first */
    CHECK(rows[0].c.struct_size == sizeof rows[0].c && memcmp(rows[0].c.run_hist, b.run_hist, sizeof b.run_hist) == 0);
    CHECK(memcmp(rows[1].c.wait_hist, a.wait_hist, sizeof a.wait_hist) == 0);
    /* a src without the histograms adds none, a dst without them gets none */
    {   gptps_stats_counters old = a;
        old.struct_size = ST_CNT_FLOOR;
        gptps_stats_merge(&m, &old);
        CHECK(hsum(m.run_hist) == 300 && m.run_samples == 500); }
    gptps_stats_close(s);
}

/* 4) fixed memory, O(1) per event; the pool; the flag; reset */
static void test_memory(void)
{
    gptps_stats *s = mk(64, 2, 0);
    gptps_stats_health_info h0, h1;
    gptps_stats_counters c;
    int a0;
    size_t i;
    CHECK(s != NULL); if (!s) return;
    memset(&h0, 0, sizeof h0); h0.struct_size = sizeof h0;
    CHECK(gptps_stats_health(s, &h0) == GPTPS_OK && h0.hist_tables_cap == 2 && h0.hist_tables_used == 0);
    gptps_set_log_sink(cap_sink, NULL); nwarn = 0;
    a0 = t_allocs;
    for (i = 0; i < 1000000; ++i)                       /* 1M lives, 3M events, up to 2^20 ms */
        life(s, (i % 3 == 0) ? "a" : (i % 3 == 1) ? "b" : "c", (gptps_handle)(i + 1), i, i % 1000, i);
    CHECK(t_allocs == a0);                               /* the event path allocates nothing */
    memset(&h1, 0, sizeof h1); h1.struct_size = sizeof h1;
    CHECK(gptps_stats_health(s, &h1) == GPTPS_OK);
    CHECK(h1.memory_bytes == h0.memory_bytes);           /* fixed memory, whatever the samples */
    CHECK(h1.hist_tables_used == 2 && h1.hist_tables_refused == 1);
    CHECK(nwarn == 1 && strstr(lastwarn, "'c'") && strstr(lastwarn, "hist_tables"));
    c = row(s, "c");                                     /* the row past the pool: sums, no histogram */
    CHECK(c.run_samples > 0 && hsum(c.run_hist) == 0 && hsum(c.wait_hist) == 0);
    {   uint64_t v;
        CHECK(gptps_stats_percentile(&c, GPTPS_STATS_LAT_RUN, 0.5, &v) == GPTPS_E_NOTFOUND); }
    c = row(s, NULL);                                    /* the engine's has every sample */
    CHECK(hsum(c.run_hist) == 1000000 && c.run_samples == 1000000);
    gptps_stats_reset(s);                                /* reset: counts gone, tables kept */
    c = row(s, "a");
    CHECK(hsum(c.run_hist) == 0 && c.run_samples == 0);
    life(s, "a", 5000001, 1, 2, 3);
    c = row(s, "a");
    CHECK(hsum(c.run_hist) == 1 && pct(&c, GPTPS_STATS_LAT_RUN, 0.5) == 3);
    gptps_set_log_sink(NULL, NULL);
    gptps_stats_close(s);

    /* the flag: nothing kept, nothing allocated for them */
    s = mk(64, 0, GPTPS_STATS_NO_HISTOGRAMS);
    CHECK(s != NULL); if (!s) return;
    life(s, "a", 1, 1, 2, 3);
    c = row(s, NULL);
    CHECK(c.run_samples == 1 && hsum(c.run_hist) == 0);
    memset(&h1, 0, sizeof h1); h1.struct_size = sizeof h1;
    CHECK(gptps_stats_health(s, &h1) == GPTPS_OK && h1.hist_tables_cap == 0 && h1.hist_tables_refused == 0);
    CHECK(h1.memory_bytes + 3u * 2u * ST_HB * sizeof(uint64_t) == h0.memory_bytes);   /* 2 tables + the engine's */
    gptps_stats_close(s);
    /* out of range */
    {   gptps_stats_config cfg;
        memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg; cfg.hist_tables = ST_MAX_HTABS + 1;
        gptps_set_log_sink(cap_sink, NULL);
        CHECK(st_new(&cfg, ST_DEF_MTABS) == NULL);
        gptps_set_log_sink(NULL, NULL); }
}

/* 5) the oldest wait. Brute force: the oldest queued_ms among a row's PENDING slots,
 * and the list's length against their number. */
static int check_lists(gptps_stats *s)
{
    size_t r, i;
    for (r = 0; r <= s->ntasks; ++r) {
        stats_task *k = &s->rows[r < s->ntasks ? r : s->max_tasks];
        uint64_t best = UINT64_MAX, n = 0, len = 0;
        uint32_t at, prev = 0;
        for (i = 0; i < s->tabcap; ++i) {
            stats_slot *sl = &s->tab[i];
            if (sl->handle && sl->state == ST_PENDING && &s->rows[sl->task] == k) {
                ++n; if (sl->queued_ms < best) best = sl->queued_ms;
            }
        }
        for (at = k->pq_head; at; at = s->tab[at - 1].pnext) {
            if (s->tab[at - 1].pprev != prev || s->tab[at - 1].state != ST_PENDING) return 0;
            prev = at;
            if (++len > s->tabcap) return 0;
        }
        if (prev != k->pq_tail || len != n || len != k->c.pending) return 0;
        if (n && s->tab[k->pq_head - 1].queued_ms != best) return 0;
    }
    return 1;
}
static void test_oldest(void)
{
    gptps_stats *s = mk(16, 0, 0);
    gptps_stats_counters c;
    gptps_stats_row rows[3];
    size_t need;
    uint64_t seed = 99, ts = 1000;
    int i, ok = 1;
    CHECK(s != NULL); if (!s) return;
    t_now = 1000;
    CHECK(row(s, NULL).oldest_pending_age_ms == 0);
    emit(s, GPTPS_EV_QUEUED, "a", 1, 100);
    emit(s, GPTPS_EV_QUEUED, "a", 2, 150);
    emit(s, GPTPS_EV_QUEUED, "b", 3, 120);
    CHECK(row(s, "a").oldest_pending_age_ms == 900 && row(s, "b").oldest_pending_age_ms == 880);
    CHECK(row(s, NULL).oldest_pending_age_ms == 900);
    emit(s, GPTPS_EV_STARTED, "a", 1, 200);              /* the oldest starts: the next one */
    CHECK(row(s, "a").oldest_pending_age_ms == 850 && row(s, NULL).oldest_pending_age_ms == 880);
    emit(s, GPTPS_EV_STARTED, "a", 2, 210);
    CHECK(row(s, "a").oldest_pending_age_ms == 0);
    emit_a(s, GPTPS_EV_FAILED, "a", 2, GPTPS_E_TASK, 300, 1);
    emit_a(s, GPTPS_EV_RETRIED, "a", 2, GPTPS_OK, 400, 2);          /* waits again, from 400 */
    CHECK(row(s, "a").oldest_pending_age_ms == 600);
    emit_a(s, GPTPS_EV_SNOOZED, "a", 1, GPTPS_SNOOZE, 700, 1);      /* set aside: waits from 700 */
    CHECK(row(s, "a").oldest_pending_age_ms == 600 && row(s, "a").pending == 2);
    emit_a(s, GPTPS_EV_FAILED, "a", 2, GPTPS_E_CANCELLED, 800, 2);  /* cancelled in queue */
    CHECK(row(s, "a").oldest_pending_age_ms == 300);
    emit(s, GPTPS_EV_DEAD_LETTERED, "b", 3, 900);
    CHECK(row(s, "b").oldest_pending_age_ms == 0 && row(s, NULL).oldest_pending_age_ms == 300);
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    CHECK(gptps_stats_snapshot(s, &c, NULL, rows, sizeof rows[0], 3, &need) == GPTPS_OK && need == 2);
    CHECK(rows[0].c.oldest_pending_age_ms == 300 && rows[1].c.oldest_pending_age_ms == 0);
    CHECK(c.oldest_pending_age_ms == 300);
    t_now = 600;                                          /* a clock behind the stamp: 0, never a wrap */
    CHECK(row(s, "a").oldest_pending_age_ms == 0);
    CHECK(check_lists(s));
    /* a RETRIED that finds its handle still pending (its attempt's STARTED and FAILED
     * still on their way): it waits from the RETRIED now, behind a later one */
    t_now = 2000;
    emit(s, GPTPS_EV_QUEUED, "c", 10, 1100);
    emit(s, GPTPS_EV_QUEUED, "c", 11, 1200);
    emit_a(s, GPTPS_EV_RETRIED, "c", 10, GPTPS_OK, 1300, 2);
    CHECK(row(s, "c").oldest_pending_age_ms == 800 && row(s, "c").pending == 2 && check_lists(s));
    gptps_stats_close(s);

    /* random lives against the brute force: queue, start, fail and retry, snooze, end,
     * cancel in queue - through backward-shift deletes in a small table and rehashes */
    s = mk(64, 0, 0);                                    /* room for every live handle, in a small table */
    CHECK(s != NULL); if (!s) return;
    {   enum { H = 64 };
        int stt[H];                                      /* 0 none, 1 pending, 2 running, 3 failed (limbo) */
        uint32_t att[H];
        gptps_handle hid[H];
        gptps_handle next = 1;
        static const char *const T[3] = { "x", "y", "z" };
        for (i = 0; i < H; ++i) { stt[i] = 0; hid[i] = 0; att[i] = 0; }
        for (i = 0; i < 200000 && ok; ++i) {
            int j;
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            j = (int)((seed >> 33) % H);
            ts += (seed >> 50) % 3;
            switch (stt[j]) {
            case 0: hid[j] = next++; att[j] = 1;
                    emit(s, GPTPS_EV_QUEUED, T[j % 3], hid[j], ts); stt[j] = 1; break;
            case 1: if ((seed >> 20) % 8 == 0) { emit_a(s, GPTPS_EV_FAILED, T[j % 3], hid[j], GPTPS_E_CANCELLED, ts, att[j]); stt[j] = 0; }
                    else { emit_a(s, GPTPS_EV_STARTED, T[j % 3], hid[j], GPTPS_OK, ts, att[j]); stt[j] = 2; }
                    break;
            case 2: switch ((seed >> 24) % 4) {
                    case 0: emit_a(s, GPTPS_EV_FAILED, T[j % 3], hid[j], GPTPS_E_TASK, ts, att[j]); stt[j] = 3; break;
                    case 1: emit_a(s, GPTPS_EV_SNOOZED, T[j % 3], hid[j], GPTPS_SNOOZE, ts, att[j]); stt[j] = 1; break;
                    default: emit_a(s, GPTPS_EV_FINISHED, T[j % 3], hid[j], GPTPS_OK, ts, att[j]); stt[j] = 0; break;
                    }
                    break;
            default: if ((seed >> 26) % 2) { ++att[j]; emit_a(s, GPTPS_EV_RETRIED, T[j % 3], hid[j], GPTPS_OK, ts, att[j]); stt[j] = 1; }
                     else { emit_a(s, GPTPS_EV_DEAD_LETTERED, T[j % 3], hid[j], GPTPS_E_TASK, ts, att[j]); stt[j] = 0; }
                     break;
            }
            if (i % 997 == 0) ok = check_lists(s);
            if (i == 50000) CHECK(gptps_stats_reserve(s, 128) == GPTPS_OK);   /* a rehash mid-run */
            if (i == 120000) CHECK(gptps_stats_reserve(s, 1024) == GPTPS_OK);
        }
        CHECK(ok && check_lists(s) && s->grows >= 2);
        {   gptps_stats_health_info h;
            memset(&h, 0, sizeof h); h.struct_size = sizeof h;
            CHECK(gptps_stats_health(s, &h) == GPTPS_OK && h.handles_untracked == 0); }
        /* switched off and on: the lists go with the table */
        gptps_set_log_sink(cap_sink, NULL);
        CHECK(gptps_stats_set_enabled(s, 0) == GPTPS_OK);
        CHECK(gptps_stats_set_enabled(s, 1) == GPTPS_OK);
        gptps_set_log_sink(NULL, NULL);
        CHECK(check_lists(s) && row(s, NULL).oldest_pending_age_ms == 0);
    }
    gptps_stats_close(s);
}

/* 6) a 1.7-sized caller */
static void test_sizes(void)
{
    gptps_stats *s = mk(0, 0, 0);
    unsigned char buf[sizeof(gptps_stats_counters)];
    gptps_stats_counters *c = (gptps_stats_counters *)(void *)buf;
    size_t i;
    CHECK(s != NULL); if (!s) return;
    life(s, "a", 1, 1, 2, 3);
    emit(s, GPTPS_EV_QUEUED, "a", 2, 5);
    memset(buf, 0xAB, sizeof buf);
    c->struct_size = ST_CNT_FLOOR;
    CHECK(gptps_stats_task(s, "a", c) == GPTPS_OK && c->struct_size == ST_CNT_FLOOR && c->run_samples == 1);
    for (i = ST_CNT_FLOOR; i < sizeof buf; ++i) if (buf[i] != 0xAB) break;
    CHECK(i == sizeof buf);
    c->struct_size = sizeof buf;
    CHECK(gptps_stats_task(s, "a", c) == GPTPS_OK && c->struct_size == sizeof buf && hsum(c->run_hist) == 1);
    /* a 1.12-sized snapshot row is still accepted, and filled only that far */
    {   gptps_stats_row r[1];
        const unsigned char *rb = (const unsigned char *)r;
        size_t rs = offsetof(gptps_stats_row, c) + ST_CNT_FLOOR, need = 0;
        memset(r, 0xAB, sizeof r);
        CHECK(gptps_stats_snapshot(s, NULL, NULL, r, rs, 1, &need) == GPTPS_OK && need == 1);
        CHECK(r->struct_size == rs && r->c.struct_size == ST_CNT_FLOOR && r->c.queued == 2);
        for (i = rs; i < sizeof r; ++i) if (rb[i] != 0xAB) break;
        CHECK(i == sizeof r); }
    gptps_stats_close(s);
}

/* 7) a real MANUAL engine */
static gptps_status t_ok(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }
static void test_engine(void)
{
    gptps_config cfg;
    gptps_task_def d;
    gptps *e = NULL;
    gptps_stats *s;
    gptps_stats_counters c;
    int i;
    uint64_t v;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.mode = GPTPS_RUN_MANUAL; cfg.limits.max_concurrent_tasks = 2;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK && e);
    if (!e) return;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "job"; d.run = t_ok; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    s = gptps_stats_install(e);
    CHECK(s != NULL);
    for (i = 0; i < 20; ++i) CHECK(gptps_submit(e, "job", NULL, 0, NULL) == GPTPS_OK);
    t_now = gptps_now_ms(NULL) + 5;
    c = row(s, "job");
    CHECK(c.pending == 20 && c.oldest_pending_age_ms >= 5);
    for (i = 0; i < 100 && row(s, NULL).terminal < 20; ++i) (void)gptps_step(e, NULL);   /* 2 a step */
    c = row(s, "job");
    CHECK(c.terminal == 20 && c.pending == 0 && c.oldest_pending_age_ms == 0);
    CHECK(hsum(c.run_hist) == 20 && hsum(c.wait_hist) == 20);
    CHECK(gptps_stats_percentile(&c, GPTPS_STATS_LAT_WAIT, 0.99, &v) == GPTPS_OK && v <= c.wait_ms_max);
    gptps_shutdown(e);
    gptps_stats_close(s);
}

int main(void)
{
    test_layout();
    test_percentiles();
    test_sums();
    test_memory();
    test_oldest();
    test_sizes();
    test_engine();
    if (fails) { printf("%d stats histogram check(s) FAILED\n", fails); return 1; }
    printf("stats histograms: all checks passed\n");
    return 0;
}
