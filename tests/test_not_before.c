/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_not_before.c - ABI 2.12: GPTPS_SUBMIT_NOT_BEFORE, a start time on a submit
 * (gptps_submit_ext.not_before_in_ms), and the delayed queue it waits in, which is
 * kept in due order (src/engine.c, "the delayed queue").
 *
 *  1) a start-later item is QUEUED at once, counts as queued and delayed, runs nothing
 *     before its start however often the engine is stepped, then runs once - no earlier
 *     than its start;
 *  2) items that fall due in the same pass are promoted EARLIEST DUE FIRST, not in the
 *     order they were parked: submitted due 300 / 100 / 200 ms, they run 100, 200, 300;
 *     (an item's due time is known only to lie between the clock read just before its
 *     submit and just after it, plus its wait: run orders are checked against those
 *     bounds, so a host that stalls the test between two submits - which moves their
 *     due times apart - is judged by the due times it actually produced);
 *  3) equal due times keep FIFO order: a constraint DEFERs a batch in one pass, so all
 *     of it is parked with one due time, and it comes back in submission order;
 *  4) cancel: a parked item is removed with one FAILED / GPTPS_E_CANCELLED and holds
 *     nothing after; cancelling every third of a staggered batch leaves the rest
 *     running in due order (the order tree stays whole through the removals);
 *  5) the flag without the struct to back it - a plain gptps_submit_options - is
 *     ignored: the item runs at once;
 *  6) limits.max_intake_depth counts parked work for a start-later submit;
 *  7) MANUAL gptps_shutdown_ex: an item an hour from its start ends DEAD_LETTERED /
 *     GPTPS_E_SHUTDOWN once, and is handed back with the flag and what is left of its
 *     wait - which a gptps_submit_ext re-drive parks again;
 *  8) THREADED: an item runs once its start comes, not before; and a shutdown with an
 *     item whose start lies past the grace returns at once rather than waiting out the
 *     30 s grace, handing it back;
 *  9) THREADED with no grace (limits.shutdown_grace_ms = 0, "wait forever"): an item a
 *     day from its start and one whose body snoozed for ever end DEAD_LETTERED /
 *     GPTPS_E_SHUTDOWN at once, as MANUAL ends them. Before the fix the grace's tail
 *     cut was the only rule that ended parked work, and with no grace it never ran:
 *     gptps_shutdown waited a day, or for ever.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#  include <windows.h>
#endif

static void sleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u); ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0) { }
#endif
}

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define ORD_MAX 64
static int      g_order[ORD_MAX];   /* payload byte of each item run, in run order */
static uint64_t g_ran_at[ORD_MAX];  /* gptps_now_ms when it ran */
static int      g_n;
static int      g_queued, g_terminal, g_cancelled, g_shutdown_dl, g_snoozed;

static gptps_status task_job(gptps_ctx *c, void *u)
{
    size_t len;
    const unsigned char *p = (const unsigned char *)gptps_payload(c, &len);
    int k = __atomic_fetch_add(&g_n, 1, __ATOMIC_SEQ_CST);
    (void)u;
    if (k < ORD_MAX) {
        g_order[k] = (p && len) ? (int)p[0] : -1;
        g_ran_at[k] = gptps_now_ms(NULL);
    }
    return GPTPS_OK;
}

static void on_event(const gptps_event *ev, void *ud)
{
    (void)ud;
    switch (ev->kind) {
    case GPTPS_EV_QUEUED: __atomic_add_fetch(&g_queued, 1, __ATOMIC_SEQ_CST); break;
    case GPTPS_EV_SNOOZED: __atomic_add_fetch(&g_snoozed, 1, __ATOMIC_SEQ_CST); break;
    case GPTPS_EV_FINISHED: case GPTPS_EV_DROPPED: __atomic_add_fetch(&g_terminal, 1, __ATOMIC_SEQ_CST); break;
    case GPTPS_EV_DEAD_LETTERED:
        __atomic_add_fetch(&g_terminal, 1, __ATOMIC_SEQ_CST);
        if (ev->status == GPTPS_E_SHUTDOWN && (ev->flags & GPTPS_EV_FLAG_SHUTDOWN))
            __atomic_add_fetch(&g_shutdown_dl, 1, __ATOMIC_SEQ_CST);
        break;
    case GPTPS_EV_FAILED:
        if (ev->status == GPTPS_E_CANCELLED) {
            __atomic_add_fetch(&g_terminal, 1, __ATOMIC_SEQ_CST);
            __atomic_add_fetch(&g_cancelled, 1, __ATOMIC_SEQ_CST);
        }
        break;
    default: break;
    }
}

/* Each start-later item's due time lies in [lo, hi]: the engine reads its clock inside
 * the submit, between the test's readings around it (the same clock), and adds the
 * wait. Indexed by the item's tag. */
static uint64_t g_due_lo[ORD_MAX], g_due_hi[ORD_MAX];

static void reset(void)
{
    memset(g_order, 0, sizeof g_order); memset(g_ran_at, 0, sizeof g_ran_at);
    memset(g_due_lo, 0, sizeof g_due_lo); memset(g_due_hi, 0, sizeof g_due_hi);
    g_n = 0; g_queued = g_terminal = g_cancelled = g_shutdown_dl = g_snoozed = 0;
}

static gptps *open_engine(int manual, uint32_t depth)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_task_def d;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.limits.max_intake_depth = depth;
    cfg.mode = manual ? GPTPS_RUN_MANUAL : GPTPS_RUN_THREADED;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK || !e) return NULL;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "job"; d.run = task_job; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(e, &d) != GPTPS_OK) { gptps_shutdown(e); return NULL; }
    gptps_set_event_cb(e, on_event, NULL);
    reset();
    return e;
}

static gptps_status submit_at(gptps *e, int tag, uint64_t in_ms, gptps_handle *h)
{
    gptps_submit_ext x;
    unsigned char pay[1];
    gptps_status st;
    uint64_t lo = gptps_now_ms(NULL);
    pay[0] = (unsigned char)tag;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x;
    x.base.flags = GPTPS_SUBMIT_NOT_BEFORE;
    x.not_before_in_ms = in_ms;
    st = gptps_submit_ex(e, "job", pay, 1, &x.base, h);
    if (tag >= 0 && tag < ORD_MAX) {
        g_due_lo[tag] = lo + in_ms;
        g_due_hi[tag] = gptps_now_ms(NULL) + in_ms;
    }
    return st;
}

/* Wait until the engine's clock reads `when` or later: a sleep is measured on another
 * clock, which a HAL may coarsen (hal_chaos: 16 ms steps). */
static void wait_clock(uint64_t when)
{
    while (gptps_now_ms(NULL) < when) sleep_ms(5);
}

/* The latest any of the first n tags' items can be due. */
static uint64_t latest_due(int n)
{
    uint64_t m = 0;
    int i;
    for (i = 0; i < n && i < ORD_MAX; ++i) if (g_due_hi[i] > m) m = g_due_hi[i];
    return m;
}

/* The run order g_order[0..g_n) is earliest due first: no item ran after one that was
 * surely due later than it. (Ties keep submission order, which the callers' tags do
 * not need: equal due times are never "surely" ordered.) And none ran before its due
 * time, and none twice. */
static void check_due_order(void)
{
    int i, j;
    for (i = 0; i < g_n && i < ORD_MAX; ++i) {
        int x = g_order[i];
        if (x < 0 || x >= ORD_MAX) { CHECK(x >= 0 && x < ORD_MAX); continue; }
        CHECK(g_ran_at[i] >= g_due_lo[x]);         /* never before its start */
        for (j = i + 1; j < g_n && j < ORD_MAX; ++j) {
            int y = g_order[j];
            if (y < 0 || y >= ORD_MAX) continue;
            CHECK(y != x);                         /* none ran twice */
            if (g_due_hi[y] < g_due_lo[x]) {       /* y was due first, for sure */
                printf("FAIL item %d ran before %d, due in [%llu,%llu] vs [%llu,%llu]\n", x, y,
                       (unsigned long long)g_due_lo[x], (unsigned long long)g_due_hi[x],
                       (unsigned long long)g_due_lo[y], (unsigned long long)g_due_hi[y]);
                ++fails;
            }
        }
    }
}

static void totals(gptps *e, uint64_t *queued, uint64_t *delayed)
{
    gptps_engine_totals t;
    memset(&t, 0, sizeof t); t.struct_size = sizeof t;
    CHECK(gptps_engine_counts(e, &t) == GPTPS_OK);
    *queued = t.queued; *delayed = t.delayed;
}

/* Step until a step runs nothing, `limit` steps at most. */
static void step_all(gptps *e, int limit)
{
    size_t ran = 1;
    while (limit-- > 0 && ran) CHECK(gptps_step(e, &ran) == GPTPS_OK);
}

static void case_waits_for_start(void)
{
    gptps *e = open_engine(1, 0);
    gptps_handle h = 0;
    uint64_t q, dl, t0;
    size_t ran = 0;
    int k;
    CHECK(e != NULL); if (!e) return;
    t0 = gptps_now_ms(NULL);
    CHECK(submit_at(e, 7, 150, &h) == GPTPS_OK && h != 0);
    CHECK(g_queued == 1);                          /* QUEUED at submit, as any item */
    totals(e, &q, &dl);
    CHECK(q == 1 && dl == 1);
    /* Nothing runs before the start, however often stepped - checked for each step the
     * clock says came before it: a host may stall this thread past 150 ms anywhere
     * here, and then the item is rightly due. */
    for (k = 0; k < 20; ++k) {
        CHECK(gptps_step(e, &ran) == GPTPS_OK);
        if (gptps_now_ms(NULL) < t0 + 150) CHECK(ran == 0 && g_n == 0);
    }
    wait_clock(g_due_hi[7]);                       /* surely due now */
    step_all(e, 10);
    CHECK(g_n == 1 && g_order[0] == 7);
    CHECK(g_ran_at[0] >= t0 + 150);                /* never before its start */
    CHECK(g_terminal == 1);
    totals(e, &q, &dl);
    CHECK(q == 0 && dl == 0);
    gptps_shutdown(e);
}

static void case_due_order(void)
{
    gptps *e = open_engine(1, 0);
    CHECK(e != NULL); if (!e) return;
    CHECK(submit_at(e, 3, 300, NULL) == GPTPS_OK);
    CHECK(submit_at(e, 1, 100, NULL) == GPTPS_OK);
    CHECK(submit_at(e, 2, 200, NULL) == GPTPS_OK);
    wait_clock(latest_due(4));                     /* all three fall due before the next pass */
    step_all(e, 20);
    CHECK(g_n == 3);
    check_due_order();                             /* 1, 2, 3 - unless the submits were stalled 100 ms apart */
    gptps_shutdown(e);
}

/* DEFER each item the first time it is offered: one pass parks the whole batch, every
 * item with the same due time. */
static int g_offered[256];
static gptps_admit_decision defer_once(const gptps_constraint_input *in, uint32_t *retry_after, void *ud)
{
    (void)ud;
    if (in->handle < 256 && !g_offered[in->handle]++) { *retry_after = 60u; return GPTPS_DEFER; }
    return GPTPS_ADMIT;
}

static void case_equal_due_fifo(void)
{
    gptps *e = open_engine(1, 0);
    size_t ran = 0;
    int i;
    uint64_t t0;
    CHECK(e != NULL); if (!e) return;
    memset(g_offered, 0, sizeof g_offered);
    CHECK(gptps_register_constraint(e, defer_once, NULL) == GPTPS_OK);
    for (i = 0; i < 6; ++i) {
        unsigned char pay[1];
        pay[0] = (unsigned char)(10 + i);
        CHECK(gptps_submit(e, "job", pay, 1, NULL) == GPTPS_OK);
    }
    t0 = gptps_now_ms(NULL);
    CHECK(gptps_step(e, &ran) == GPTPS_OK);
    /* all six deferred, together - and none back yet, unless the step itself outlasted
     * the 60 ms deferral (its closing pass promotes and admits what is due) */
    if (gptps_now_ms(NULL) < t0 + 60u) CHECK(ran == 0 && g_n == 0);
    wait_clock(gptps_now_ms(NULL) + 60u);          /* past the deferral, on the engine's clock */
    step_all(e, 20);
    CHECK(g_n == 6);
    for (i = 0; i < 6 && i < g_n; ++i) CHECK(g_order[i] == 10 + i);
    gptps_shutdown(e);
}

static void case_cancel(void)
{
    gptps *e = open_engine(1, 0);
    gptps_handle h = 0, hs[30];
    uint64_t q, dl;
    int i, kept;
    CHECK(e != NULL); if (!e) return;

    CHECK(submit_at(e, 1, 3600000u, &h) == GPTPS_OK);
    CHECK(gptps_cancel(e, h) == GPTPS_OK);
    CHECK(g_cancelled == 1 && g_terminal == 1);
    CHECK(gptps_cancel(e, h) == GPTPS_E_NOTFOUND);
    totals(e, &q, &dl);
    CHECK(q == 0 && dl == 0);

    /* staggered, submitted latest-due first so each park lands at the front */
    reset();
    for (i = 29; i >= 0; --i) CHECK(submit_at(e, i, 40u + (uint64_t)i * 4u, &hs[i]) == GPTPS_OK);
    for (i = 0; i < 30; i += 3) CHECK(gptps_cancel(e, hs[i]) == GPTPS_OK);
    CHECK(g_cancelled == 10);
    totals(e, &q, &dl);
    CHECK(dl == 20);
    wait_clock(latest_due(30));
    step_all(e, 100);
    CHECK(g_n == 20);
    /* Earliest due first. That is the tag order only while no two submits are more
     * than the 4 ms stagger apart on the engine's clock - not a given: a host that
     * stalls this thread between two submits, or a clock that steps 16 ms between
     * them (hal_chaos; Windows), gives the later submit, staggered earlier, the later
     * due time. So the order is checked against the due times the submits got. */
    check_due_order();
    for (i = 0, kept = 0; i < g_n && i < ORD_MAX; ++i) {
        CHECK(g_order[i] % 3 != 0);                /* no cancelled item ran */
        ++kept;
    }
    CHECK(kept == 20 && g_terminal == 30);
    gptps_shutdown(e);
}

static void case_flag_without_struct(void)
{
    gptps *e = open_engine(1, 0);
    gptps_submit_options o;
    unsigned char pay[1] = { 5 };
    uint64_t q, dl;
    CHECK(e != NULL); if (!e) return;
    memset(&o, 0, sizeof o);
    o.struct_size = sizeof o;                      /* a plain struct: cannot carry the start */
    o.flags = GPTPS_SUBMIT_NOT_BEFORE;
    CHECK(gptps_submit_ex(e, "job", pay, 1, &o, NULL) == GPTPS_OK);
    totals(e, &q, &dl);
    CHECK(q == 1 && dl == 0);
    step_all(e, 5);
    CHECK(g_n == 1);
    gptps_shutdown(e);
}

static void case_depth(void)
{
    gptps *e = open_engine(1, 2);
    unsigned char pay[1] = { 1 };
    CHECK(e != NULL); if (!e) return;
    CHECK(submit_at(e, 1, 3600000u, NULL) == GPTPS_OK);
    CHECK(submit_at(e, 2, 3600000u, NULL) == GPTPS_OK);
    CHECK(submit_at(e, 3, 3600000u, NULL) == GPTPS_E_FULL);   /* two parked: the bound */
    CHECK(gptps_submit(e, "job", pay, 1, NULL) == GPTPS_OK);   /* intake itself is empty */
    gptps_shutdown(e);
}

static int g_dl_seen, g_dl_ok;
static uint64_t g_dl_left;
static gptps_submit_options g_dl_opts;
static void on_dl(const gptps_dead_letter *dl, void *ud)
{
    (void)ud;
    ++g_dl_seen;
    if (dl->struct_size >= offsetof(gptps_dead_letter, not_before_in_ms) + sizeof dl->not_before_in_ms &&
        dl->status == GPTPS_E_SHUTDOWN && dl->payload_len == 1 &&
        ((const unsigned char *)dl->payload)[0] == 9) {
        g_dl_ok = 1;
        g_dl_left = dl->not_before_in_ms;
        g_dl_opts = dl->options;
    }
}

static void case_shutdown_ex_manual(void)
{
    gptps *e = open_engine(1, 0);
    gptps_shutdown_options so;
    gptps_submit_ext x;
    unsigned char pay[1] = { 9 };
    uint64_t q, dl;
    CHECK(e != NULL); if (!e) return;
    CHECK(submit_at(e, 9, 3600000u, NULL) == GPTPS_OK);
    step_all(e, 3);
    g_dl_seen = g_dl_ok = 0; g_dl_left = 0;
    memset(&so, 0, sizeof so); so.struct_size = sizeof so;
    so.dead_letter = on_dl;
    CHECK(gptps_shutdown_ex(e, &so) == GPTPS_OK);
    CHECK(g_dl_seen == 1 && g_dl_ok == 1);
    CHECK(g_shutdown_dl == 1 && g_terminal == 1);   /* exactly one terminal event */
    CHECK((g_dl_opts.flags & GPTPS_SUBMIT_NOT_BEFORE) != 0);
    CHECK(g_dl_left > 3590000u && g_dl_left <= 3600000u);

    /* the re-drive the header describes: it waits again for what was left */
    e = open_engine(1, 0);
    CHECK(e != NULL); if (!e) return;
    memset(&x, 0, sizeof x);
    x.base = g_dl_opts;
    x.base.struct_size = sizeof x;
    x.not_before_in_ms = g_dl_left;
    CHECK(gptps_submit_ex(e, "job", pay, 1, &x.base, NULL) == GPTPS_OK);
    step_all(e, 3);
    totals(e, &q, &dl);
    CHECK(q == 1 && dl == 1 && g_n == 0);
    gptps_shutdown(e);
}

static void case_threaded(void)
{
    gptps *e = open_engine(0, 0);
    gptps_shutdown_options so;
    uint64_t t0, t1;
    int k;
    CHECK(e != NULL); if (!e) return;
    t0 = gptps_now_ms(NULL);
    CHECK(submit_at(e, 4, 120, NULL) == GPTPS_OK);
    for (k = 0; k < 3000 && __atomic_load_n(&g_terminal, __ATOMIC_SEQ_CST) == 0; ++k) sleep_ms(2);
    CHECK(__atomic_load_n(&g_n, __ATOMIC_SEQ_CST) == 1);
    CHECK(g_ran_at[0] >= t0 + 120);

    /* an hour out: past the 30 s default grace, so shutdown need not wait for it */
    CHECK(submit_at(e, 9, 3600000u, NULL) == GPTPS_OK);
    g_dl_seen = g_dl_ok = 0;
    memset(&so, 0, sizeof so); so.struct_size = sizeof so;
    so.dead_letter = on_dl;
    t0 = gptps_now_ms(NULL);
    CHECK(gptps_shutdown_ex(e, &so) == GPTPS_OK);
    t1 = gptps_now_ms(NULL);
    CHECK(t1 - t0 < 10000u);
    CHECK(g_dl_seen == 1 && g_dl_ok == 1);
    CHECK(__atomic_load_n(&g_shutdown_dl, __ATOMIC_SEQ_CST) == 1);
    CHECK(__atomic_load_n(&g_terminal, __ATOMIC_SEQ_CST) == 2);
}

static gptps_status task_snooze_forever(gptps_ctx *c, void *u)
{
    (void)u;
    return gptps_snooze(c, UINT64_MAX);
}

static void case_threaded_no_grace(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_task_def d;
    uint64_t t0, t1;
    int k;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.shutdown_grace_ms = GPTPS_LIMIT_NONE;   /* wait forever for work in flight */
    cfg.mode = GPTPS_RUN_THREADED;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK && e != NULL); if (!e) return;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "job"; d.run = task_job; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    d.name = "nap"; d.run = task_snooze_forever;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    gptps_set_event_cb(e, on_event, NULL);
    reset();
    CHECK(submit_at(e, 9, 86400000u, NULL) == GPTPS_OK);       /* a day out */
    CHECK(gptps_submit(e, "nap", NULL, 0, NULL) == GPTPS_OK);
    for (k = 0; k < 3000 && __atomic_load_n(&g_snoozed, __ATOMIC_SEQ_CST) == 0; ++k) sleep_ms(2);
    CHECK(__atomic_load_n(&g_snoozed, __ATOMIC_SEQ_CST) == 1);
    t0 = gptps_now_ms(NULL);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    t1 = gptps_now_ms(NULL);
    CHECK(t1 - t0 < 10000u);
    CHECK(__atomic_load_n(&g_n, __ATOMIC_SEQ_CST) == 0);
    CHECK(__atomic_load_n(&g_shutdown_dl, __ATOMIC_SEQ_CST) == 2);
    CHECK(__atomic_load_n(&g_terminal, __ATOMIC_SEQ_CST) == 2);
}

int main(void)
{
    case_waits_for_start();
    case_due_order();
    case_equal_due_fifo();
    case_cancel();
    case_flag_without_struct();
    case_depth();
    case_shutdown_ex_manual();
    case_threaded();
    case_threaded_no_grace();
    if (fails) { printf("%d not_before check(s) FAILED\n", fails); return 1; }
    printf("all not_before checks passed\n");
    return 0;
}
