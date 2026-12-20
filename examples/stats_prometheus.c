/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * stats_prometheus.c - a gptps_stats snapshot as Prometheus text (exposition format
 * 0.0.4): counters, gauges, the oldest wait, and the wait / run histograms with their
 * p50 / p90 / p99.
 *
 * The add-on binds to no wire format on purpose (see gptps_stats.h): exporting is the
 * host's job, and this is all of it. No sockets here either - the text goes to stdout;
 * a real host hands the same string to whatever already answers its /metrics (its
 * HTTP server, a node_exporter textfile, a push gateway client).
 *
 * The histograms: gptps_stats keeps GPTPS_STATS_HIST_BUCKETS log-linear buckets, 4 to
 * a power of two. Prometheus buckets are cumulative ("le": at most this many seconds),
 * so this exporter emits one at each power of two - every one of them a real bucket
 * edge, so the counts are exact - and stops at the first that already holds every
 * sample, before "+Inf". About 30 lines for a row whose samples reach minutes.
 *
 *   example_stats_prometheus        prints one exposition and checks it
 *
 *   cc stats_prometheus.c gptps.c gptps_stats.c -lpthread -ldl
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include "gptps_stats.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the exporter: snapshot -> text. Plain host code; nothing in it is private. ---- */

typedef struct { char *p; size_t n, cap; int oom; } out_buf;

/* printf into o, growing it */
static void put(out_buf *o, const char *fmt, ...)
{
    va_list ap;
    int k;
    for (;;) {
        size_t room = o->cap - o->n;
        va_start(ap, fmt);
        k = vsnprintf(o->p ? o->p + o->n : NULL, o->p ? room : 0, fmt, ap);
        va_end(ap);
        if (k < 0) { o->oom = 1; return; }
        if (o->p && (size_t)k < room) { o->n += (size_t)k; return; }
        {   size_t nc = o->cap ? o->cap * 2 : 4096;
            char *q;
            while (nc - o->n <= (size_t)k) nc *= 2;
            q = (char *)realloc(o->p, nc);
            if (!q) { o->oom = 1; return; }
            o->p = q; o->cap = nc; }
    }
}

/* A label value, escaped as the format asks: backslash, double quote, newline. */
static const char *esc(const char *s, char *b, size_t cap)
{
    size_t n = 0;
    for (; *s && n + 3 < cap; ++s) {
        if (*s == '\\' || *s == '"') { b[n++] = '\\'; b[n++] = *s; }
        else if (*s == '\n') { b[n++] = '\\'; b[n++] = 'n'; }
        else b[n++] = *s;
    }
    b[n] = 0;
    return b;
}

/* ms as seconds, exactly (no floating point: 1500 -> "1.500") */
static const char *secs(uint64_t ms, char *b, size_t cap)
{
    snprintf(b, cap, "%llu.%03llu", (unsigned long long)(ms / 1000u), (unsigned long long)(ms % 1000u));
    return b;
}

/* One histogram family member: cumulative buckets at each power of two, +Inf, sum and
 * count. Only when the row has a histogram that holds every sample (a row past
 * cfg.hist_tables has none: its sum and max are still in the gauges above). */
static void histogram(out_buf *o, const char *fam, const char *lab, const uint64_t *h,
                      uint64_t samples, uint64_t sum_ms)
{
    uint64_t n = 0, c = 0, lo, hi;
    size_t i;
    char s[48];
    for (i = 0; i < GPTPS_STATS_HIST_BUCKETS; ++i) n += h[i];
    if (!n || n != samples) return;
    for (i = 0; i + 1 < GPTPS_STATS_HIST_BUCKETS; ++i) {
        c += h[i];
        (void)gptps_stats_hist_bucket(i, &lo, &hi);
        if ((hi & (hi + 1)) != 0) continue;      /* not the end of a power of two: no edge */
        /* le: integer ms <= hi, as seconds */
        put(o, "%s_bucket{%s,le=\"%s\"} %llu\n", fam, lab, secs(hi, s, sizeof s), (unsigned long long)c);
        if (c == n) break;
    }
    put(o, "%s_bucket{%s,le=\"+Inf\"} %llu\n", fam, lab, (unsigned long long)n);
    put(o, "%s_sum{%s} %s\n", fam, lab, secs(sum_ms, s, sizeof s));
    put(o, "%s_count{%s} %llu\n", fam, lab, (unsigned long long)n);
}

static void quantiles(out_buf *o, const char *fam, const char *lab, const gptps_stats_counters *c, unsigned which)
{
    static const double q[3] = { 0.5, 0.9, 0.99 };
    static const char *const qn[3] = { "0.5", "0.9", "0.99" };
    uint64_t v;
    int i;
    char s[48];
    for (i = 0; i < 3; ++i)
        if (gptps_stats_percentile(c, which, q[i], &v) == GPTPS_OK)
            put(o, "%s{%s,quantile=\"%s\"} %s\n", fam, lab, qn[i], secs(v, s, sizeof s));
}

/* The whole exposition from one snapshot (one lock: the rows add up to the totals). The
 * caller frees *text. */
static int export_prometheus(gptps_stats *st, char **text)
{
    gptps_stats_row *rows = NULL;
    size_t n = 0, need = 0, i, f;
    gptps_status rc;
    out_buf o;
    char lab[300], e[260];
    /* the families, in the order they are written: one pass over the rows each */
    static const char *const CNT[][2] = {
        { "gptps_task_queued_total", "Items queued." },
        { "gptps_task_started_total", "Attempts started." },
        { "gptps_task_finished_total", "Items finished." },
        { "gptps_task_failed_total", "Attempts failed." },
        { "gptps_task_dead_lettered_total", "Items dead-lettered." } };
    memset(&o, 0, sizeof o);
    for (;;) {                                   /* rows can be added between two calls */
        gptps_stats_row *p;
        rc = gptps_stats_snapshot(st, NULL, NULL, rows, sizeof *rows, n, &need);
        if (rc == GPTPS_OK) break;
        if (rc != GPTPS_E_FULL) { free(rows); return 0; }
        p = (gptps_stats_row *)realloc(rows, (need + 4) * sizeof *rows);
        if (!p) { free(rows); return 0; }
        rows = p; n = need + 4;
    }
    n = need;
    for (f = 0; f < sizeof CNT / sizeof CNT[0]; ++f) {
        put(&o, "# HELP %s %s\n# TYPE %s counter\n", CNT[f][0], CNT[f][1], CNT[f][0]);
        for (i = 0; i < n; ++i) {
            const gptps_stats_counters *c = &rows[i].c;
            uint64_t v = f == 0 ? c->queued : f == 1 ? c->started : f == 2 ? c->finished :
                         f == 3 ? c->failed : c->dead_lettered;
            put(&o, "%s{task=\"%s\"} %llu\n", CNT[f][0], esc(rows[i].name, e, sizeof e), (unsigned long long)v);
        }
    }
    put(&o, "# HELP gptps_task_pending Items waiting to start.\n# TYPE gptps_task_pending gauge\n");
    for (i = 0; i < n; ++i)
        put(&o, "gptps_task_pending{task=\"%s\"} %llu\n", esc(rows[i].name, e, sizeof e),
            (unsigned long long)rows[i].c.pending);
    put(&o, "# HELP gptps_task_oldest_pending_seconds How long the longest-waiting item has waited.\n"
            "# TYPE gptps_task_oldest_pending_seconds gauge\n");
    for (i = 0; i < n; ++i) {
        char s[48];
        put(&o, "gptps_task_oldest_pending_seconds{task=\"%s\"} %s\n", esc(rows[i].name, e, sizeof e),
            secs(rows[i].c.oldest_pending_age_ms, s, sizeof s));
    }
    put(&o, "# HELP gptps_task_wait_seconds Queue wait, per attempt.\n# TYPE gptps_task_wait_seconds histogram\n");
    for (i = 0; i < n; ++i) {
        snprintf(lab, sizeof lab, "task=\"%s\"", esc(rows[i].name, e, sizeof e));
        histogram(&o, "gptps_task_wait_seconds", lab, rows[i].c.wait_hist, rows[i].c.wait_samples, rows[i].c.wait_ms_sum);
    }
    put(&o, "# HELP gptps_task_run_seconds Run time, per attempt.\n# TYPE gptps_task_run_seconds histogram\n");
    for (i = 0; i < n; ++i) {
        snprintf(lab, sizeof lab, "task=\"%s\"", esc(rows[i].name, e, sizeof e));
        histogram(&o, "gptps_task_run_seconds", lab, rows[i].c.run_hist, rows[i].c.run_samples, rows[i].c.run_ms_sum);
    }
    /* Quantiles as plain gauges: a histogram family may not carry a "quantile" label,
     * and these are gptps_stats' own (at most 25% over, never under), not a summary's. */
    put(&o, "# HELP gptps_task_run_quantile_seconds Run time quantiles (bucket top, <25%% over).\n"
            "# TYPE gptps_task_run_quantile_seconds gauge\n");
    for (i = 0; i < n; ++i) {
        snprintf(lab, sizeof lab, "task=\"%s\"", esc(rows[i].name, e, sizeof e));
        quantiles(&o, "gptps_task_run_quantile_seconds", lab, &rows[i].c, GPTPS_STATS_LAT_RUN);
    }
    free(rows);
    if (o.oom) { free(o.p); return 0; }
    *text = o.p;
    return 1;
}

/* ---- a small workload to export ---- */

/* Runs for about (a counter's next value % 4) ms, so the run histogram has a spread. */
static unsigned ticks;
static gptps_status work(gptps_ctx *ctx, void *ud)
{
    uint64_t until = gptps_now_ms(ctx) + (ticks++ % 4u);
    (void)ud;
    while (gptps_now_ms(ctx) < until) { }
    return GPTPS_OK;
}
static gptps_status flaky(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_E_TASK; }

static int reg(gptps *e, const char *name, gptps_run_fn fn)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1;
    d.default_policy.struct_size = sizeof d.default_policy;
    return gptps_register_task(e, &d) == GPTPS_OK;
}

int main(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_stats *st;
    char *text = NULL;
    gptps_handle hd;
    size_t ran;
    int i, rc = 0;

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.mode = GPTPS_RUN_MANUAL;                /* this example drives the engine itself */
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) { fprintf(stderr, "cannot open the engine\n"); return 1; }
    st = gptps_stats_install(e);                /* BEFORE submitting work */
    if (!st || !reg(e, "resize", work) || !reg(e, "say \"hi\"", flaky)) { fprintf(stderr, "setup failed\n"); return 1; }
    for (i = 0; i < 24; ++i) (void)gptps_submit(e, "resize", NULL, 0, &hd);
    for (i = 0; i < 3; ++i) (void)gptps_submit(e, "say \"hi\"", NULL, 0, &hd);
    do { gptps_step(e, &ran); } while (ran);
    (void)gptps_submit(e, "resize", NULL, 0, &hd);     /* one left waiting: the oldest-wait gauge */

    if (!export_prometheus(st, &text)) { fprintf(stderr, "export failed\n"); return 1; }
    fputs(text, stdout);

    /* the checks a scraper would make */
    if (!strstr(text, "gptps_task_finished_total{task=\"resize\"} 24\n")) rc = 1;
    if (!strstr(text, "gptps_task_failed_total{task=\"say \\\"hi\\\"\"} 3\n")) rc = 1;     /* escaped */
    if (!strstr(text, "gptps_task_pending{task=\"resize\"} 1\n")) rc = 1;
    if (!strstr(text, "gptps_task_run_seconds_bucket{task=\"resize\",le=\"+Inf\"} 24\n")) rc = 1;
    if (!strstr(text, "gptps_task_run_seconds_count{task=\"resize\"} 24\n")) rc = 1;
    if (!strstr(text, "gptps_task_run_quantile_seconds{task=\"resize\",quantile=\"0.99\"}")) rc = 1;
    if (!strstr(text, "# TYPE gptps_task_wait_seconds histogram\n")) rc = 1;
    free(text);

    gptps_shutdown(e);
    gptps_stats_close(st);                      /* after shutdown */
    printf("# %s\n", rc ? "FAILED" : "ok");
    return rc;
}
