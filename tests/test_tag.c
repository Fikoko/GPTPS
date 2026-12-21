/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_tag.c - ABI 2.12: the per-item tag (GPTPS_SUBMIT_TAG, gptps_submit_ext.tag), the
 * item's due time on gptps_event (deadline_ms), and gptps_ctx_handle / gptps_ctx_tag.
 *
 *  1) every event of a tagged item - QUEUED, STARTED, FINISHED - carries its tag and
 *     its due time; the body sees its own handle and the tag; an untagged item has 0;
 *     the flag in a plain gptps_submit_options (struct_size short of `tag`) is ignored;
 *  2) the scheduler and the constraint seams see the tag;
 *  3) retries: every attempt's body, its FAILED and RETRIED events keep the tag;
 *  4) REQUEUE: the next cycle still carries it;
 *  5) a dead letter hands the tag back (options.flags has GPTPS_SUBMIT_TAG), and a
 *     re-drive through a gptps_submit_ext built from it carries it again; a DENY's
 *     DEAD_LETTERED event carries it;
 *  6) a queued item's cancel: its FAILED / GPTPS_E_CANCELLED carries the tag;
 *  7) MANUAL gptps_shutdown_ex hands work back with its tag;
 *  8) THREADED: a SERVICE keeps its tag across restarts, and its stop carries it.
 *
 * MANUAL mode except 8, so the queue is exactly what each step leaves.
 */
#include "gptps.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define EV_MAX 256
typedef struct { gptps_event_kind kind; gptps_handle h; uint64_t tag, due; gptps_status st; } ev_rec;
static ev_rec g_ev[EV_MAX];
static int    g_nev;
static int    g_ev_lock;   /* 8) is THREADED: a submitter's QUEUED can race a worker's STARTED */

static void on_event(const gptps_event *ev, void *ud)
{
    (void)ud;
    while (__atomic_exchange_n(&g_ev_lock, 1, __ATOMIC_SEQ_CST)) { }
    if (g_nev < EV_MAX) {
        CHECK(ev->struct_size >= offsetof(gptps_event, deadline_ms) + sizeof ev->deadline_ms);
        g_ev[g_nev].kind = ev->kind; g_ev[g_nev].h = ev->handle;
        g_ev[g_nev].tag = ev->tag; g_ev[g_nev].due = ev->deadline_ms; g_ev[g_nev].st = ev->status;
        ++g_nev;
    }
    __atomic_store_n(&g_ev_lock, 0, __ATOMIC_SEQ_CST);
}

/* How many events of `kind` handle h had, and whether every one of h's events carried
 * `tag`. */
static int count_kind(gptps_handle h, gptps_event_kind kind)
{
    int i, n = 0;
    for (i = 0; i < g_nev; ++i) if (g_ev[i].h == h && g_ev[i].kind == kind) ++n;
    return n;
}
static int all_tagged(gptps_handle h, uint64_t tag)
{
    int i, n = 0;
    for (i = 0; i < g_nev; ++i) {
        if (g_ev[i].h != h) continue;
        if (g_ev[i].tag != tag) return 0;
        ++n;
    }
    return n > 0;
}

/* What the body saw, per run. */
#define RUN_MAX 64
static gptps_handle g_run_h[RUN_MAX];
static uint64_t     g_run_tag[RUN_MAX];
static int          g_nrun;
static int          g_fail_runs;   /* the first this many runs fail */

static gptps_status body(gptps_ctx *ctx, void *ud)
{
    (void)ud;
    if (g_nrun < RUN_MAX) { g_run_h[g_nrun] = gptps_ctx_handle(ctx); g_run_tag[g_nrun] = gptps_ctx_tag(ctx); }
    ++g_nrun;
    if (g_fail_runs > 0) { --g_fail_runs; return GPTPS_E_TASK; }
    return GPTPS_OK;
}

static uint64_t g_sched_tag, g_cons_tag;
static int      g_deny;
static int64_t sched_spy(const gptps_sched_input *in, void *ud)
{
    (void)ud;
    CHECK(in->struct_size >= offsetof(gptps_sched_input, tag) + sizeof in->tag);
    g_sched_tag = in->tag;
    return in->priority;
}
static gptps_admit_decision cons_spy(const gptps_constraint_input *in, uint32_t *ra, void *ud)
{
    (void)ra; (void)ud;
    CHECK(in->struct_size >= offsetof(gptps_constraint_input, tag) + sizeof in->tag);
    g_cons_tag = in->tag;
    return g_deny ? GPTPS_DENY : GPTPS_ADMIT;
}

static void reset(void) { g_nev = 0; g_nrun = 0; g_fail_runs = 0; g_sched_tag = g_cons_tag = 0; g_deny = 0; }
static void drain(gptps *e) { size_t n; while (gptps_step(e, &n) == GPTPS_OK && n) { } }

static gptps *open_manual(uint32_t retries, gptps_on_failure onf)
{
    gptps_config cfg; gptps *e = NULL; gptps_task_def d;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1; cfg.limits.max_memory_bytes = 1u << 20;
    cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return NULL;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "job"; d.run = body;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = retries; d.default_policy.on_failure = onf;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    CHECK(gptps_set_event_cb(e, on_event, NULL) == GPTPS_OK);
    return e;
}

static gptps_submit_ext tagged(uint64_t tag)
{
    gptps_submit_ext x;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x;
    x.base.flags = GPTPS_SUBMIT_TAG;
    x.tag = tag;
    return x;
}

/* what the dead-letter callbacks hand back */
static uint64_t     g_dl_tag;
static unsigned     g_dl_flags;
static int          g_ndl;
static gptps_submit_ext g_dl_ext;   /* the re-drive struct built from it */
static void grab_dl(const gptps_dead_letter *dl, void *ud)
{
    (void)ud;
    CHECK(dl->struct_size >= offsetof(gptps_dead_letter, tag) + sizeof dl->tag);
    g_dl_tag = dl->tag; g_dl_flags = dl->options.flags; ++g_ndl;
    /* the documented re-drive: options into a gptps_submit_ext's base, then its tag */
    memset(&g_dl_ext, 0, sizeof g_dl_ext);
    g_dl_ext.base = dl->options;
    g_dl_ext.base.struct_size = sizeof g_dl_ext;
    g_dl_ext.not_before_in_ms = dl->not_before_in_ms;
    g_dl_ext.tag = dl->tag;
}

static void spin_ms(uint64_t ms) { uint64_t t = gptps_now_ms(NULL); while (gptps_now_ms(NULL) - t < ms) { } }

/* 8) a SERVICE: each run records, and returns OK (an always-up service restarts) until
 * the third, which waits to be stopped. */
static int g_svc_runs;   /* the body writes it, main polls it */
static gptps_status svc_body(gptps_ctx *ctx, void *ud)
{
    int k = __atomic_load_n(&g_svc_runs, __ATOMIC_SEQ_CST);
    (void)ud;
    if (k < RUN_MAX) { g_run_h[k] = gptps_ctx_handle(ctx); g_run_tag[k] = gptps_ctx_tag(ctx); }
    __atomic_store_n(&g_svc_runs, k + 1, __ATOMIC_SEQ_CST);
    if (k < 2) return GPTPS_OK;
    while (!gptps_is_cancelled(ctx)) gptps_now_ms(ctx);
    return GPTPS_OK;
}

int main(void)
{
    gptps *e;
    gptps_submit_ext x;
    gptps_handle h1 = 0, h2 = 0, h3 = 0;
    const uint64_t T1 = 0xFEEDFACECAFEBEEFull;

    /* 1) events, ctx, an untagged item, a flag the struct cannot back */
    reset();
    e = open_manual(0, GPTPS_ON_FAILURE_DEAD_LETTER);
    if (!e) return 1;
    x = tagged(T1);
    x.base.flags |= GPTPS_SUBMIT_DEADLINE; x.base.deadline_in_ms = 60000;
    CHECK(gptps_submit_ex(e, "job", NULL, 0, &x.base, &h1) == GPTPS_OK);
    CHECK(gptps_submit(e, "job", NULL, 0, &h2) == GPTPS_OK);
    {
        gptps_submit_options o;           /* the 2.6 struct: no room for a tag */
        memset(&o, 0, sizeof o);
        o.struct_size = sizeof o; o.flags = GPTPS_SUBMIT_TAG;
        CHECK(gptps_submit_ex(e, "job", NULL, 0, &o, &h3) == GPTPS_OK);
    }
    drain(e);
    CHECK(count_kind(h1, GPTPS_EV_QUEUED) == 1 && count_kind(h1, GPTPS_EV_STARTED) == 1 &&
          count_kind(h1, GPTPS_EV_FINISHED) == 1);
    CHECK(all_tagged(h1, T1));
    CHECK(all_tagged(h2, 0) && all_tagged(h3, 0));
    {
        int i, due_seen = 0;
        for (i = 0; i < g_nev; ++i) {
            if (g_ev[i].h == h1) {
                CHECK(g_ev[i].due != 0);
                if (g_ev[i].kind == GPTPS_EV_FINISHED) due_seen = 1;
            }
            if (g_ev[i].h == h2) CHECK(g_ev[i].due == 0);   /* none given */
        }
        CHECK(due_seen);
    }
    CHECK(g_nrun == 3);
    CHECK(g_run_h[0] == h1 && g_run_tag[0] == T1);
    CHECK(g_run_h[1] == h2 && g_run_tag[1] == 0);
    CHECK(g_run_h[2] == h3 && g_run_tag[2] == 0);
    CHECK(gptps_ctx_handle(NULL) == 0 && gptps_ctx_tag(NULL) == 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);

    /* 2) the seams */
    reset();
    e = open_manual(0, GPTPS_ON_FAILURE_DEAD_LETTER);
    if (!e) return 1;
    CHECK(gptps_set_scheduler(e, sched_spy, NULL) == GPTPS_OK);
    CHECK(gptps_register_constraint(e, cons_spy, NULL) == GPTPS_OK);
    x = tagged(77);
    CHECK(gptps_submit_ex(e, "job", NULL, 0, &x.base, &h1) == GPTPS_OK);
    drain(e);
    CHECK(g_sched_tag == 77 && g_cons_tag == 77);
    /* a DENY: its DEAD_LETTERED, and the dead letter, carry the tag */
    g_deny = 1;
    x = tagged(78);
    CHECK(gptps_submit_ex(e, "job", NULL, 0, &x.base, &h2) == GPTPS_OK);
    drain(e);
    CHECK(g_cons_tag == 78);
    CHECK(count_kind(h2, GPTPS_EV_DEAD_LETTERED) == 1 && all_tagged(h2, 78));
    g_ndl = 0;
    CHECK(gptps_dead_letter_drain(e, grab_dl, NULL) == 1);
    CHECK(g_ndl == 1 && g_dl_tag == 78 && (g_dl_flags & GPTPS_SUBMIT_TAG));
    CHECK(gptps_shutdown(e) == GPTPS_OK);

    /* 3) retries */
    reset();
    e = open_manual(2, GPTPS_ON_FAILURE_DEAD_LETTER);
    if (!e) return 1;
    g_fail_runs = 2;
    x = tagged(5);
    CHECK(gptps_submit_ex(e, "job", NULL, 0, &x.base, &h1) == GPTPS_OK);
    drain(e);
    CHECK(g_nrun == 3);
    CHECK(g_run_tag[0] == 5 && g_run_tag[1] == 5 && g_run_tag[2] == 5);
    CHECK(g_run_h[0] == h1 && g_run_h[1] == h1 && g_run_h[2] == h1);
    CHECK(count_kind(h1, GPTPS_EV_FAILED) == 2 && count_kind(h1, GPTPS_EV_RETRIED) == 2 &&
          count_kind(h1, GPTPS_EV_FINISHED) == 1);
    CHECK(all_tagged(h1, 5));
    CHECK(gptps_shutdown(e) == GPTPS_OK);

    /* 4) REQUEUE: the next cycle, after its floor backoff, still carries the tag */
    reset();
    e = open_manual(0, GPTPS_ON_FAILURE_REQUEUE);
    if (!e) return 1;
    g_fail_runs = 1;
    x = tagged(6);
    CHECK(gptps_submit_ex(e, "job", NULL, 0, &x.base, &h1) == GPTPS_OK);
    drain(e);
    CHECK(g_nrun == 1);
    {
        uint64_t t0 = gptps_now_ms(NULL);
        while (g_nrun < 2 && gptps_now_ms(NULL) - t0 < 5000) { drain(e); spin_ms(5); }
    }
    CHECK(g_nrun == 2 && g_run_tag[1] == 6 && g_run_h[1] == h1);
    CHECK(count_kind(h1, GPTPS_EV_FINISHED) == 1 && all_tagged(h1, 6));
    CHECK(gptps_shutdown(e) == GPTPS_OK);

    /* 5) a dead letter, and its re-drive */
    reset();
    e = open_manual(0, GPTPS_ON_FAILURE_DEAD_LETTER);
    if (!e) return 1;
    g_fail_runs = 1;
    x = tagged(0x1234);
    x.base.flags |= GPTPS_SUBMIT_PRIORITY; x.base.priority = 3;
    CHECK(gptps_submit_ex(e, "job", NULL, 0, &x.base, &h1) == GPTPS_OK);
    drain(e);
    CHECK(count_kind(h1, GPTPS_EV_DEAD_LETTERED) == 1 && all_tagged(h1, 0x1234));
    g_ndl = 0;
    CHECK(gptps_dead_letter_drain(e, grab_dl, NULL) == 1);
    CHECK(g_dl_tag == 0x1234 && g_dl_flags == (GPTPS_SUBMIT_TAG | GPTPS_SUBMIT_PRIORITY));
    CHECK(gptps_submit_ex(e, "job", NULL, 0, &g_dl_ext.base, &h2) == GPTPS_OK);
    drain(e);
    CHECK(h2 != h1 && count_kind(h2, GPTPS_EV_FINISHED) == 1 && all_tagged(h2, 0x1234));
    CHECK(g_nrun == 2 && g_run_tag[1] == 0x1234 && g_run_h[1] == h2);
    /* a tag of 0 given is still given: the flag goes back with it */
    g_fail_runs = 1;
    x = tagged(0);
    CHECK(gptps_submit_ex(e, "job", NULL, 0, &x.base, &h3) == GPTPS_OK);
    drain(e);
    g_ndl = 0;
    CHECK(gptps_dead_letter_drain(e, grab_dl, NULL) == 1);
    CHECK(g_dl_tag == 0 && g_dl_flags == GPTPS_SUBMIT_TAG);
    CHECK(gptps_shutdown(e) == GPTPS_OK);

    /* 6) cancel a queued item */
    reset();
    e = open_manual(0, GPTPS_ON_FAILURE_DEAD_LETTER);
    if (!e) return 1;
    x = tagged(9);
    CHECK(gptps_submit_ex(e, "job", NULL, 0, &x.base, &h1) == GPTPS_OK);
    CHECK(gptps_cancel(e, h1) == GPTPS_OK);
    CHECK(count_kind(h1, GPTPS_EV_FAILED) == 1 && all_tagged(h1, 9));
    CHECK(gptps_shutdown(e) == GPTPS_OK);

    /* 7) MANUAL shutdown_ex: never stepped, handed back with its tag */
    reset();
    e = open_manual(0, GPTPS_ON_FAILURE_DEAD_LETTER);
    if (!e) return 1;
    x = tagged(0xABCDEF);
    CHECK(gptps_submit_ex(e, "job", NULL, 0, &x.base, &h1) == GPTPS_OK);
    {
        gptps_shutdown_options so;
        memset(&so, 0, sizeof so); so.struct_size = sizeof so;
        so.dead_letter = grab_dl;
        g_ndl = 0;
        CHECK(gptps_shutdown_ex(e, &so) == GPTPS_OK);
    }
    CHECK(g_ndl == 1 && g_dl_tag == 0xABCDEF && (g_dl_flags & GPTPS_SUBMIT_TAG));
    CHECK(count_kind(h1, GPTPS_EV_DEAD_LETTERED) == 1 && all_tagged(h1, 0xABCDEF));
    CHECK(g_nrun == 0);

    /* 8) THREADED: a service keeps its tag across restarts; its stop carries it */
    {
        gptps_config cfg; gptps_task_def d;
        uint64_t t0;
        reset();
        g_svc_runs = 0;
        e = NULL;
        memset(&cfg, 0, sizeof cfg);
        cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
        cfg.limits.max_concurrent_tasks = 2; cfg.limits.max_memory_bytes = 1u << 20;
        cfg.mode = GPTPS_RUN_THREADED;
        CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
        if (!e) return 1;
        memset(&d, 0, sizeof d);
        d.struct_size = sizeof d; d.name = "svc"; d.run = svc_body; d.flags = GPTPS_TASK_SERVICE;
        d.default_cost.struct_size = sizeof d.default_cost;
        d.default_policy.struct_size = sizeof d.default_policy;
        CHECK(gptps_register_task(e, &d) == GPTPS_OK);
        CHECK(gptps_set_event_cb(e, on_event, NULL) == GPTPS_OK);
        x = tagged(42);
        CHECK(gptps_submit_ex(e, "svc", NULL, 0, &x.base, &h1) == GPTPS_OK);
        t0 = gptps_now_ms(NULL);
        while (__atomic_load_n(&g_svc_runs, __ATOMIC_SEQ_CST) < 3 && gptps_now_ms(NULL) - t0 < 10000) { }
        CHECK(__atomic_load_n(&g_svc_runs, __ATOMIC_SEQ_CST) >= 3);
        CHECK(gptps_cancel(e, h1) == GPTPS_OK);
        CHECK(gptps_shutdown(e) == GPTPS_OK);
        CHECK(g_run_h[0] == h1 && g_run_h[1] == h1 && g_run_h[2] == h1);
        CHECK(g_run_tag[0] == 42 && g_run_tag[1] == 42 && g_run_tag[2] == 42);
        CHECK(count_kind(h1, GPTPS_EV_FINISHED) == 2 && count_kind(h1, GPTPS_EV_FAILED) == 1);
        CHECK(all_tagged(h1, 42));
    }

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("all tag checks passed\n");
    return 0;
}
