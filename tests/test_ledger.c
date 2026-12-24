/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_ledger.c - addons/gptps_ledger: a bounded handle -> state table.
 *
 * MANUAL mode for everything that is about order, so each state is exactly what the
 * steps made it:
 *   1) a row's life: QUEUED (tag, task, queue time), FINISHED (attempt, runs, end).
 *   2) a retry: a failed attempt is WAITING, not ended; the retry then FINISHES.
 *      A dead letter and a cancel end the row with their own state and status.
 *      A requeued item's row counts the attempts of the cycle it is in: back to 1 with
 *      the next cycle's first run.
 *   3) predicate search (oldest first, total beyond max) and bulk cancel by predicate:
 *      exactly the selected live rows end CANCELLED, the rest run.
 *   4) eviction: ended rows go first, oldest ended first; live rows only when nothing
 *      has ended, and that is counted.
 *   5) late events: an end that outruns its QUEUED makes the row; the late QUEUED of a
 *      row already dropped makes none (the tombs); a RETRIED delivered after the cancel
 *      that ended the item neither reopens the row nor, once dropped, remakes it.
 *   6) THREADED: a SERVICE handle runs again after each FINISHED and ends on its stop;
 *      in its restart backoff the row is live, so cancel_where reaches it, and a direct
 *      cancel there is recorded; one with RETIRE_ON_OK does end FINISHED.
 *   7) THREADED: many short items on several workers - STARTED and the end routinely
 *      outrun QUEUED - and every row ends FINISHED, none live, nothing evicted.
 */
#include "gptps_ledger.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static int g_fail_left;      /* the next this many runs of "flaky" fail */
static int g_svc_runs;

static gptps_status ok_body(gptps_ctx *c, void *u)    { (void)c; (void)u; return GPTPS_OK; }
static gptps_status bad_body(gptps_ctx *c, void *u)   { (void)c; (void)u; return GPTPS_E_TASK; }
static gptps_status flaky_body(gptps_ctx *c, void *u)
{
    (void)c; (void)u;
    if (g_fail_left > 0) { --g_fail_left; return GPTPS_E_TASK; }
    return GPTPS_OK;
}
/* runs 1 and 2 end OK (the service restarts), run 3 stops itself */
static gptps_status svc_body(gptps_ctx *c, void *u)
{
    (void)c; (void)u;
    return __atomic_add_fetch(&g_svc_runs, 1, __ATOMIC_SEQ_CST) < 3 ? GPTPS_OK : GPTPS_E_CANCELLED;
}

static void reg(gptps *e, const char *n, gptps_run_fn f, uint32_t retries, uint32_t flags)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = n; d.run = f; d.flags = flags;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = retries;
    d.default_policy.on_failure = GPTPS_ON_FAILURE_DEAD_LETTER;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

/* a service whose runs end OK at once and restart an hour later */
static void reg_backoff(gptps *e, const char *n, uint64_t flags)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = n; d.run = ok_body; d.flags = flags;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.retry_backoff_seconds = 3600;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static gptps *open_engine(gptps_run_mode mode, unsigned conc)
{
    gptps_config cfg; gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc; cfg.limits.max_memory_bytes = 1u << 20;
    cfg.mode = mode;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return NULL;
    reg(e, "ok", ok_body, 0, 0);
    reg(e, "bad", bad_body, 0, 0);
    reg(e, "flaky", flaky_body, 1, 0);
    return e;
}

static void drain(gptps *e)
{
    size_t n;
    int idle = 0;
    uint64_t t0 = gptps_now_ms(NULL);
    /* a retry or a service restart may wait a moment in `delayed`: keep stepping
     * until a few passes in a row find nothing, with a hard stop */
    while (idle < 50 && gptps_now_ms(NULL) - t0 < 5000) {
        if (gptps_step(e, &n) == GPTPS_OK && n) idle = 0; else ++idle;
    }
}

static gptps_handle submit_tag(gptps *e, const char *task, uint64_t tag)
{
    gptps_submit_ext x;
    gptps_handle h = 0;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x;
    x.base.flags = GPTPS_SUBMIT_TAG;
    x.tag = tag;
    CHECK(gptps_submit_ex(e, task, NULL, 0, &x.base, &h) == GPTPS_OK);
    return h;
}

static int even_tag(const gptps_ledger_entry *r, void *u) { (void)u; return r->tag >= 1000 && (r->tag & 1u) == 0; }
static int tag_is(const gptps_ledger_entry *r, void *u)   { return r->tag == *(const uint64_t *)u; }

/* --- 5) the observer that makes events arrive out of order ----------------- */
/* Registered AFTER the ledger: observers are called newest first, so this one reacts
 * to an event before the ledger sees it. */
static gptps        *g_e;
static gptps_handle  g_victim, g_filler;
static int           g_mode;   /* 1: cancel on QUEUED; 2: cancel on RETRIED */
static void evil(const gptps_event *ev, void *u)
{
    (void)u;
    if (ev->handle != g_victim || !g_victim) return;
    if ((g_mode == 1 && ev->kind == GPTPS_EV_QUEUED) || (g_mode == 2 && ev->kind == GPTPS_EV_RETRIED)) {
        g_victim = 0;                                 /* once */
        CHECK(gptps_cancel(g_e, ev->handle) == GPTPS_OK);  /* its end reaches the ledger first */
        /* and a new handle takes the only row, dropping the ended one */
        CHECK(gptps_submit(g_e, "ok", NULL, 0, &g_filler) == GPTPS_OK);
    }
}

static int g_seen_victim_queued;
static gptps_handle g_watch;
static void spy(const gptps_event *ev, void *u)
{
    (void)u;
    if (ev->handle == g_watch && ev->kind == GPTPS_EV_QUEUED) g_seen_victim_queued = 1;
}

/* 2) what the row says as each run starts */
static uint32_t g_at[4];
static int      g_nat;
static void attempt_at_start(const gptps_event *ev, void *u)
{
    gptps_ledger_entry r;
    if (ev->kind != GPTPS_EV_STARTED || g_nat >= 4) return;
    CHECK(gptps_ledger_get(*(gptps_ledger **)u, ev->handle, &r) == GPTPS_OK);
    CHECK(r.attempt == ev->attempt);
    g_at[g_nat++] = r.attempt;
}

int main(void)
{
    gptps *e;
    gptps_ledger *lg;
    gptps_ledger_entry row, rows[8];
    gptps_ledger_stats st;
    gptps_handle h, h2, hs[10];
    size_t n, total;
    uint64_t t;
    int i;

    /* ===== 1) a row's life ===== */
    e = open_engine(GPTPS_RUN_MANUAL, 1); if (!e) return 1;
    CHECK(gptps_ledger_install(e, 0, &lg) == GPTPS_OK);
    h = submit_tag(e, "ok", 77);
    CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
    CHECK(row.state == GPTPS_LEDGER_QUEUED && row.tag == 77 && strcmp(row.task, "ok") == 0);
    CHECK(row.queued_ms > 0 && row.started_ms == 0 && row.ended_ms == 0 && row.runs == 0);
    drain(e);
    CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
    CHECK(row.state == GPTPS_LEDGER_FINISHED && gptps_ledger_ended(row.state));
    CHECK(row.runs == 1 && row.attempt >= 1 && row.last_status == GPTPS_OK);
    CHECK(row.started_ms >= row.queued_ms && row.ended_ms >= row.started_ms);
    CHECK(strcmp(gptps_ledger_state_name(row.state), "finished") == 0);
    CHECK(gptps_ledger_get(lg, h + 1000, &row) == GPTPS_E_NOTFOUND);

    /* ===== 2) retry, dead letter, cancel ===== */
    g_fail_left = 1;
    CHECK(gptps_submit(e, "flaky", NULL, 0, &h) == GPTPS_OK);
    CHECK(gptps_step(e, &n) == GPTPS_OK);              /* attempt 1 runs and fails */
    CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
    CHECK(row.state == GPTPS_LEDGER_WAITING && row.last_status == GPTPS_E_TASK && row.runs == 1);
    drain(e);
    CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
    CHECK(row.state == GPTPS_LEDGER_FINISHED && row.runs == 2 && row.attempt == 2);

    CHECK(gptps_submit(e, "bad", NULL, 0, &h) == GPTPS_OK);
    drain(e);
    CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
    CHECK(row.state == GPTPS_LEDGER_DEAD_LETTERED && row.last_status == GPTPS_E_TASK);

    /* requeue: runs 1, 2, 3 are attempts 1, 2, 1. On an engine of its own, so the counts
     * below stay those of this one; the row is read as each run starts */
    {
        gptps *q = open_engine(GPTPS_RUN_MANUAL, 1);
        gptps_ledger *lq = NULL;
        gptps_task_def d;
        if (!q) return 1;
        /* registered first, so called after the ledger has seen the event */
        CHECK(gptps_register_observer(q, attempt_at_start, &lq) == GPTPS_OK);
        CHECK(gptps_ledger_install(q, 0, &lq) == GPTPS_OK);
        memset(&d, 0, sizeof d);
        d.struct_size = sizeof d; d.name = "again"; d.run = bad_body;
        d.default_cost.struct_size = sizeof d.default_cost;
        d.default_policy.struct_size = sizeof d.default_policy;
        d.default_policy.max_retries = 1;
        d.default_policy.on_failure = GPTPS_ON_FAILURE_REQUEUE;
        CHECK(gptps_register_task(q, &d) == GPTPS_OK);
        CHECK(gptps_submit(q, "again", NULL, 0, &h) == GPTPS_OK);
        t = gptps_now_ms(NULL);
        while (g_nat < 4 && gptps_now_ms(NULL) - t < 20000) CHECK(gptps_step(q, NULL) == GPTPS_OK);
        CHECK(g_nat == 4 && g_at[0] == 1 && g_at[1] == 2 && g_at[2] == 1 && g_at[3] == 2);   /* [2] was 2 */
        CHECK(gptps_cancel(q, h) == GPTPS_OK);
        CHECK(gptps_shutdown(q) == GPTPS_OK);
        gptps_ledger_close(lq);
    }

    CHECK(gptps_submit(e, "ok", NULL, 0, &h) == GPTPS_OK);
    CHECK(gptps_cancel(e, h) == GPTPS_OK);
    CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
    CHECK(row.state == GPTPS_LEDGER_CANCELLED && row.last_status == GPTPS_E_CANCELLED && row.runs == 0);

    /* ===== 3) find and cancel_where ===== */
    CHECK(gptps_ledger_stats_get(lg, &st) == GPTPS_OK);
    CHECK(st.live == 0 && st.ended == 4);
    for (i = 0; i < 10; ++i) hs[i] = submit_tag(e, "ok", 1000u + (uint64_t)i);
    CHECK(gptps_ledger_find(lg, even_tag, NULL, rows, 3, &total) == GPTPS_OK);
    CHECK(total == 5);                                 /* 1000,1002,...,1008 (live) */
    CHECK(rows[0].handle == hs[0] && rows[1].handle == hs[2] && rows[2].handle == hs[4]);
    CHECK(gptps_ledger_find(lg, NULL, NULL, NULL, 0, &total) == GPTPS_OK && total == 14);
    t = 1003;
    CHECK(gptps_ledger_find(lg, tag_is, &t, rows, 8, &total) == GPTPS_OK && total == 1 && rows[0].handle == hs[3]);
    CHECK(gptps_ledger_cancel_where(lg, even_tag, NULL, 0, &n) == GPTPS_OK);
    CHECK(n == 5);
    for (i = 0; i < 10; ++i) {
        CHECK(gptps_ledger_get(lg, hs[i], &row) == GPTPS_OK);
        CHECK(row.state == (i % 2 == 0 ? GPTPS_LEDGER_CANCELLED : GPTPS_LEDGER_QUEUED));
    }
    /* ended rows are not live: a second sweep finds nothing to cancel */
    CHECK(gptps_ledger_cancel_where(lg, even_tag, NULL, 0, &n) == GPTPS_OK && n == 0);
    drain(e);
    for (i = 1; i < 10; i += 2) {
        CHECK(gptps_ledger_get(lg, hs[i], &row) == GPTPS_OK);
        CHECK(row.state == GPTPS_LEDGER_FINISHED);
    }
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_ledger_close(lg);

    /* ===== 4) eviction order ===== */
    e = open_engine(GPTPS_RUN_MANUAL, 1); if (!e) return 1;
    CHECK(gptps_ledger_install(e, 4, &lg) == GPTPS_OK);
    for (i = 0; i < 4; ++i) { CHECK(gptps_submit(e, "ok", NULL, 0, &hs[i]) == GPTPS_OK); drain(e); }
    CHECK(gptps_submit(e, "ok", NULL, 0, &hs[4]) == GPTPS_OK);   /* drops hs[0], ended first */
    CHECK(gptps_submit(e, "ok", NULL, 0, &hs[5]) == GPTPS_OK);   /* drops hs[1] */
    CHECK(gptps_ledger_get(lg, hs[0], &row) == GPTPS_E_NOTFOUND);
    CHECK(gptps_ledger_get(lg, hs[1], &row) == GPTPS_E_NOTFOUND);
    CHECK(gptps_ledger_get(lg, hs[2], &row) == GPTPS_OK && row.state == GPTPS_LEDGER_FINISHED);
    CHECK(gptps_ledger_get(lg, hs[5], &row) == GPTPS_OK && row.state == GPTPS_LEDGER_QUEUED);
    CHECK(gptps_ledger_stats_get(lg, &st) == GPTPS_OK);
    CHECK(st.evicted_ended == 2 && st.evicted_live == 0 && st.live == 2 && st.ended == 2);
    for (i = 6; i < 10; ++i) CHECK(gptps_submit(e, "ok", NULL, 0, &hs[i]) == GPTPS_OK);
    /* hs[2], hs[3] (ended) went first; then the oldest live, hs[4] and hs[5] */
    CHECK(gptps_ledger_stats_get(lg, &st) == GPTPS_OK);
    CHECK(st.evicted_ended == 4 && st.evicted_live == 2 && st.live == 4 && st.ended == 0);
    CHECK(gptps_ledger_get(lg, hs[4], &row) == GPTPS_E_NOTFOUND);
    CHECK(gptps_ledger_get(lg, hs[6], &row) == GPTPS_OK);
    /* a dropped live handle comes back with its next event */
    drain(e);
    CHECK(gptps_ledger_get(lg, hs[9], &row) == GPTPS_OK && row.state == GPTPS_LEDGER_FINISHED);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_ledger_close(lg);

    /* ===== 5a) an end that outruns QUEUED, then a late QUEUED of a dropped row ===== */
    e = open_engine(GPTPS_RUN_MANUAL, 1); if (!e) return 1;
    g_e = e; g_mode = 1;
    CHECK(gptps_ledger_install(e, 1, &lg) == GPTPS_OK);
    CHECK(gptps_register_observer(e, evil, NULL) == GPTPS_OK);
    CHECK(gptps_register_observer(e, spy, NULL) == GPTPS_OK);
    /* the next handle is the victim: submit sets it as the evil observer's target */
    CHECK(gptps_submit(e, "ok", NULL, 0, &h) == GPTPS_OK);      /* an ordinary one first */
    drain(e);
    g_victim = h + 1; g_watch = h + 1;
    CHECK(gptps_submit(e, "ok", NULL, 0, &h2) == GPTPS_OK);
    CHECK(h2 == h + 1 && g_seen_victim_queued);
    CHECK(gptps_ledger_get(lg, h2, &row) == GPTPS_E_NOTFOUND);   /* no ghost QUEUED row */
    CHECK(gptps_ledger_get(lg, g_filler, &row) == GPTPS_OK && row.state == GPTPS_LEDGER_QUEUED);
    CHECK(gptps_ledger_stats_get(lg, &st) == GPTPS_OK);
    CHECK(st.late_ignored == 1 && st.live == 1 && st.ended == 0);
    drain(e);
    CHECK(gptps_ledger_get(lg, g_filler, &row) == GPTPS_OK && row.state == GPTPS_LEDGER_FINISHED);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_ledger_close(lg);

    /* ===== 5b) a RETRIED after the cancel that ended the item ===== */
    /* capacity 2: the cancel's end stays visible, and must not be reopened */
    e = open_engine(GPTPS_RUN_MANUAL, 1); if (!e) return 1;
    g_e = e; g_mode = 2;
    CHECK(gptps_ledger_install(e, 2, &lg) == GPTPS_OK);
    CHECK(gptps_register_observer(e, evil, NULL) == GPTPS_OK);
    g_fail_left = 1;
    CHECK(gptps_submit(e, "flaky", NULL, 0, &h) == GPTPS_OK);
    g_victim = h;
    drain(e);
    CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
    CHECK(row.state == GPTPS_LEDGER_CANCELLED);         /* the late RETRIED changed nothing */
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_ledger_close(lg);

    /* capacity 1: the cancelled row is dropped before its RETRIED; that makes no row */
    e = open_engine(GPTPS_RUN_MANUAL, 1); if (!e) return 1;
    g_e = e; g_mode = 2;
    CHECK(gptps_ledger_install(e, 1, &lg) == GPTPS_OK);
    CHECK(gptps_register_observer(e, evil, NULL) == GPTPS_OK);
    g_fail_left = 1;
    CHECK(gptps_submit(e, "flaky", NULL, 0, &h) == GPTPS_OK);
    g_victim = h;
    CHECK(gptps_step(e, &n) == GPTPS_OK);
    CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_E_NOTFOUND);
    CHECK(gptps_ledger_stats_get(lg, &st) == GPTPS_OK);
    CHECK(st.late_ignored == 1 && st.live == 1);
    drain(e);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_ledger_close(lg);

    /* ===== 6) a SERVICE reopens per run (services are THREADED-only) ===== */
    /* Its first two runs end FINISHED and the third CANCELLED. Only a row that lives on
     * past each FINISHED can end in that state: a row closed by the first one would
     * keep it. */
    e = open_engine(GPTPS_RUN_THREADED, 1); if (!e) return 1;
    reg(e, "svc", svc_body, 0, GPTPS_TASK_SERVICE);
    CHECK(gptps_ledger_install(e, 0, &lg) == GPTPS_OK);
    h = submit_tag(e, "svc", 5);
    t = gptps_now_ms(NULL);
    do {
        CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
    } while (row.state != GPTPS_LEDGER_CANCELLED && gptps_now_ms(NULL) - t < 20000);
    CHECK(row.runs == 3 && row.state == GPTPS_LEDGER_CANCELLED && row.tag == 5);
    CHECK(gptps_ledger_stats_get(lg, &st) == GPTPS_OK && st.live == 0 && st.ended == 1);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_ledger_close(lg);

    /* ===== 6b) a service in restart backoff - an hour, so it never leaves it ===== */
    {
        gptps_item_phase ph;
        uint64_t tag = 7;
        int direct;
        e = open_engine(GPTPS_RUN_THREADED, 1); if (!e) return 1;
        reg_backoff(e, "always", GPTPS_TASK_SERVICE);
        reg_backoff(e, "once", GPTPS_TASK_SERVICE | GPTPS_TASK_RETIRE_ON_OK);
        CHECK(gptps_ledger_install(e, 0, &lg) == GPTPS_OK);
        for (direct = 0; direct < 2; ++direct) {
            h = submit_tag(e, "always", tag);
            t = gptps_now_ms(NULL);
            do {                                       /* the run is over and accounted for */
                ph = GPTPS_ITEM_GONE;
                CHECK(gptps_item_state(e, h, &ph, NULL) == GPTPS_OK);
            } while (ph != GPTPS_ITEM_DELAYED && gptps_now_ms(NULL) - t < 20000);
            CHECK(ph == GPTPS_ITEM_DELAYED);
            CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
            CHECK(row.state == GPTPS_LEDGER_WAITING && row.runs == 1 && row.ended_ms == 0);
            CHECK(row.last_status == GPTPS_OK);
            if (direct) {
                CHECK(gptps_cancel(e, h) == GPTPS_OK);
            } else {
                CHECK(gptps_ledger_cancel_where(lg, tag_is, &tag, 0, &n) == GPTPS_OK);
                CHECK(n == 1);                         /* was 0: the service came back */
                CHECK(gptps_item_state(e, h, &ph, NULL) == GPTPS_E_NOTFOUND);
            }
            CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
            CHECK(row.state == GPTPS_LEDGER_CANCELLED && row.last_status == GPTPS_E_CANCELLED);
            CHECK(row.runs == 1 && row.ended_ms > 0);
        }
        h = submit_tag(e, "once", tag);
        t = gptps_now_ms(NULL);
        do {
            CHECK(gptps_ledger_get(lg, h, &row) == GPTPS_OK);
        } while (!gptps_ledger_ended(row.state) && gptps_now_ms(NULL) - t < 20000);
        CHECK(row.state == GPTPS_LEDGER_FINISHED && row.runs == 1);
        CHECK(gptps_ledger_stats_get(lg, &st) == GPTPS_OK && st.live == 0 && st.ended == 3);
        CHECK(gptps_shutdown(e) == GPTPS_OK);
        gptps_ledger_close(lg);
    }

    /* ===== 7) THREADED: many short items ===== */
    {
        enum { N = 2000 };
        size_t k;
        e = open_engine(GPTPS_RUN_THREADED, 4); if (!e) return 1;
        CHECK(gptps_ledger_install(e, 4096, &lg) == GPTPS_OK);
        for (k = 0; k < N; ++k) {
            gptps_handle hh;
            CHECK(gptps_submit(e, "ok", NULL, 0, &hh) == GPTPS_OK);
        }
        t = gptps_now_ms(NULL);
        do {
            CHECK(gptps_ledger_stats_get(lg, &st) == GPTPS_OK);
        } while (st.ended < N && gptps_now_ms(NULL) - t < 20000);
        CHECK(st.ended == N && st.live == 0 && st.evicted_live == 0 && st.evicted_ended == 0);
        CHECK(gptps_shutdown(e) == GPTPS_OK);
        CHECK(gptps_ledger_find(lg, NULL, NULL, NULL, 0, &total) == GPTPS_OK && total == N);
        gptps_ledger_close(lg);
    }

    if (fails) { printf("test_ledger: %d failure(s)\n", fails); return 1; }
    printf("test_ledger: OK\n");
    return 0;
}
