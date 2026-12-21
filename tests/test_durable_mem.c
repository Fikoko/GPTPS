/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_durable_mem.c - what the durable queue holds in memory, and what its event
 * path costs.
 *
 * 1. A closed record used to keep its name and payload until the next compaction, and
 *    its header after that too: memory grew with everything submitted since, not with
 *    what is still pending. Now a record's buffers go as it closes, and the array is
 *    squeezed once more than half of it is closed. Checked after every submit and
 *    every step, in a long run that never compacts: no closed record holds a payload,
 *    the array is at most 2 * open + 1 entries, and it stays in seq order (the binary
 *    search the observer and the submit path rely on). The work still open - held
 *    back by a paused type - and a quarantined record's poison payload are kept, and
 *    come back from the journal on the next open.
 * 2. The observer's markers used to malloc a buffer each, on the engine's threads:
 *    stepping work through the engine now allocates nothing in the add-on.
 * 3. The journal's end is tracked rather than read back with fseek/ftell before each
 *    write: the tracked offset must equal the file's real size after submits,
 *    markers, a retraction, a refused submit and a compaction - and records past
 *    DQ_REC_STACK bytes, which are streamed in parts, must still replay.
 * 4. The squeeze keeps the array's capacity (it allocates nothing on the engine's
 *    threads), so after a burst the headers' array stays at its peak until a
 *    compaction gives it back: checked with a batch of BURST records, all closed.
 *
 * The add-on is compiled into this file with its allocator redirected, so the test can
 * count the add-on's allocations and nobody else's. MANUAL mode: deterministic.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#  define _FILE_OFFSET_BITS 64
#endif
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static long g_allocs;           /* the add-on's malloc / calloc / realloc calls */
static void *dq_test_malloc(size_t n);
static void *dq_test_calloc(size_t k, size_t n);
static void *dq_test_realloc(void *p, size_t n);
#define malloc  dq_test_malloc
#define calloc  dq_test_calloc
#define realloc dq_test_realloc
#include "../addons/gptps_durable_queue.c"
#undef malloc
#undef calloc
#undef realloc
static void *dq_test_malloc(size_t n)           { ++g_allocs; return malloc(n); }
static void *dq_test_calloc(size_t k, size_t n) { ++g_allocs; return calloc(k, n); }
static void *dq_test_realloc(void *p, size_t n) { ++g_allocs; return realloc(p, n); }

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define JOURNAL "dq_test_mem.journal"
#define ROUNDS  400             /* submits of plain work */
#define HELD    10              /* records kept open by a paused type */
#define BIG     1000            /* a payload past DQ_REC_STACK: streamed in parts */
#define BURST   3000            /* one batch, all closed before the compaction */

static gptps_status task_ok(gptps_ctx *ctx, void *ud)  { (void)ctx; (void)ud; return GPTPS_OK; }
static gptps_status task_bad(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_E_TASK; }

static void reg(gptps *e, const char *name, gptps_status (*run)(gptps_ctx *, void *))
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = run; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;   /* dead-letter, no retries */
    gptps_register_task(e, &d);
}

static gptps *open_manual(void)
{
    gptps_config cfg; gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 4; cfg.limits.max_memory_bytes = 64u << 20;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    reg(e, "work", task_ok);
    reg(e, "held", task_ok);
    reg(e, "bad", task_bad);
    return e;
}

static long long file_size(const char *path)
{
    FILE *f = fopen(path, "rb");
    long long n = -1;
    if (!f) return -1;
    if (apx_fseek(f, 0, SEEK_END) == 0) n = (long long)apx_ftell(f);
    fclose(f);
    return n;
}

/* The invariants of "closed records", read under the queue's own lock. */
static void check_table(gptps_dq *dq, const char *where)
{
    size_t i, open = 0, done = 0;
    int ok = 1;
    apx_mutex_lock(&dq->mu);
    for (i = 0; i < dq->n; ++i) {
        const dq_rec *rc = &dq->recs[i];
        if (i && rc->seq <= dq->recs[i - 1].seq) ok = 0;            /* seq order */
        if (rc->done) {
            ++done;
            if (rc->payload || rc->name || rc->len) ok = 0;         /* freed on close */
        } else {
            ++open;
            if (!rc->name) ok = 0;
        }
    }
    if (done != dq->ndone) ok = 0;
    if (dq->n > 2 * open + 1) ok = 0;                               /* squeezed */
    apx_mutex_unlock(&dq->mu);
    if (!ok) printf("  at %s: n=%lu open=%lu done=%lu ndone=%lu\n", where, (unsigned long)dq->n,
                    (unsigned long)open, (unsigned long)done, (unsigned long)dq->ndone);
    CHECK(ok);
}

static void check_end(gptps_dq *dq, const char *where)
{
    long long real = file_size(JOURNAL);
    apx_off at;
    apx_mutex_lock(&dq->jmu);
    at = dq->wpos;
    apx_mutex_unlock(&dq->jmu);
    if (at != (apx_off)real) printf("  at %s: tracked end %lld, file %lld\n", where, (long long)at, real);
    CHECK(at == (apx_off)real);
}

static void step_all(gptps *e)
{
    size_t ran;
    do { ran = 0; gptps_step(e, &ran); } while (ran);
}

static int g_q_seen;
static size_t g_q_len;
static void q_cb(const char *name, const void *payload, size_t len, void *ud)
{
    (void)ud;
    if (name && strcmp(name, "bad") == 0 && payload && len == 3 && memcmp(payload, "PSN", 3) == 0) ++g_q_seen;
    g_q_len = len;
}

int main(void)
{
    gptps *e; gptps_dq *dq;
    gptps_handle hh[HELD], h = 0;
    unsigned char big[BIG];
    long before;
    size_t i, peak = 0;
    remove(JOURNAL);
    for (i = 0; i < BIG; ++i) big[i] = (unsigned char)(i * 7 + 3);

    e = open_manual(); CHECK(e != NULL); if (!e) return 1;
    dq = gptps_dq_open(e, JOURNAL); CHECK(dq != NULL);
    if (!dq) { gptps_shutdown(e); return 1; }
    check_end(dq, "open");
    CHECK(gptps_set_task_dispatch_paused(e, "held", 1) == GPTPS_OK);

    /* held work stays open throughout; one of them streamed (past DQ_REC_STACK) */
    for (i = 0; i < HELD; ++i) {
        char pl[16];
        int n = snprintf(pl, sizeof pl, "held-%lu", (unsigned long)i);
        if (i == 0) CHECK(gptps_dq_submit(dq, "held", big, sizeof big, &hh[i]) == GPTPS_OK);
        else        CHECK(gptps_dq_submit(dq, "held", pl, (size_t)n, &hh[i]) == GPTPS_OK);
    }
    check_end(dq, "held submits");
    /* a poison record: quarantined, and its payload kept */
    CHECK(gptps_dq_submit(dq, "bad", "PSN", 3, &h) == GPTPS_OK);
    /* a refused submit closes at once ('D' marker) */
    CHECK(gptps_dq_submit(dq, "no-such-type", "x", 1, &h) != GPTPS_OK);
    check_table(dq, "refused");
    check_end(dq, "refused");

    /* 1. a long run that never compacts */
    for (i = 0; i < ROUNDS; ++i) {
        char pl[32];
        int n = snprintf(pl, sizeof pl, "work-%lu", (unsigned long)i);
        if (i % 50 == 7) CHECK(gptps_dq_submit(dq, "work", big, sizeof big, &h) == GPTPS_OK);
        else             CHECK(gptps_dq_submit(dq, "work", pl, (size_t)n, &h) == GPTPS_OK);
        if (i % 13 == 0) check_table(dq, "submit");
        if (dq->n > peak) peak = dq->n;
        if (i % 25 == 24) {
            /* 2. the event path: STARTED and FINISHED for each, an 'S' and a 'D'
             * marker each, and squeezes - and no allocation in the add-on */
            before = g_allocs;
            step_all(e);
            CHECK(g_allocs == before);
            check_table(dq, "step");
            check_end(dq, "step");
        }
    }
    step_all(e);
    check_table(dq, "end of run");
    CHECK(gptps_dq_pending(dq) == HELD);
    CHECK(gptps_dq_quarantined(dq) == 1);
    /* never more than the open records plus one stepping window, twice over */
    CHECK(peak <= 2 * (HELD + 1 + 25) + 1);
    CHECK(dq->n <= 2 * (HELD + 1) + 1);

    /* a retraction closes and frees too */
    CHECK(gptps_dq_cancel(dq, hh[HELD - 1]) == GPTPS_OK);
    step_all(e);
    check_table(dq, "cancel");
    check_end(dq, "cancel");
    CHECK(gptps_dq_pending(dq) == HELD - 1);

    /* 4. a burst: the squeeze keeps the array's capacity at its peak (it runs on the
     * engine's threads and allocates nothing), and a compaction gives it back */
    {
        static gptps_dq_item burst[BURST];
        for (i = 0; i < BURST; ++i) {
            burst[i].task_name = "work"; burst[i].payload = "b"; burst[i].len = 1;
        }
        CHECK(gptps_dq_submit_batch(dq, burst, BURST) == GPTPS_OK);
        step_all(e);
        check_table(dq, "burst");
        CHECK(dq->cap >= BURST);                                    /* the peak, kept */
    }

    /* a compaction reopens the journal: the tracked end is read again */
    CHECK(gptps_dq_compact(dq) == GPTPS_OK);
    check_end(dq, "compact");
    CHECK(dq->cap <= 4 * 16 && dq->cap >= dq->n);                  /* back to the open records */
    CHECK(gptps_dq_submit(dq, "work", "after", 5, &h) == GPTPS_OK);
    step_all(e);
    check_end(dq, "after compact");
    check_table(dq, "after compact");

    gptps_shutdown(e);
    gptps_dq_close(dq);

    /* 3. the next run reads back the open work, the streamed payload intact, and the
     * quarantined record with its poison */
    e = open_manual(); CHECK(e != NULL); if (!e) return 1;
    dq = gptps_dq_open(e, JOURNAL); CHECK(dq != NULL);
    if (dq) {
        int found_big = 0;
        CHECK(gptps_dq_pending(dq) == HELD - 1);
        CHECK(gptps_dq_quarantined(dq) == 1);
        for (i = 0; i < dq->n; ++i)
            if (!dq->recs[i].done && dq->recs[i].len == BIG && memcmp(dq->recs[i].payload, big, BIG) == 0)
                found_big = 1;
        CHECK(found_big);
        check_table(dq, "reopen");
        CHECK(gptps_dq_drain_quarantine(dq, q_cb, NULL) == 1);
        CHECK(g_q_seen == 1 && g_q_len == 3);
        CHECK(gptps_dq_recover(dq) == HELD - 1);
        step_all(e);
        CHECK(gptps_dq_pending(dq) == 0);
        check_table(dq, "recovered");
        CHECK(dq->n <= 1);
        check_end(dq, "recovered");
    }
    gptps_shutdown(e);
    if (dq) gptps_dq_close(dq);
    remove(JOURNAL);
    if (fails) { printf("%d durable-queue memory check(s) FAILED\n", fails); return 1; }
    printf("all durable-queue memory checks passed\n");
    return 0;
}
