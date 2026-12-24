/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_keyed.c - addons/gptps_keyed: per-key concurrency limits and strands.
 *
 *  1) MANUAL limit by tag: with 8 slots and keyed.limit 2, at most 2 attempts of a
 *     tag are in flight (pending attempts, held open with gptps_complete_later, are
 *     counted); untagged work is not limited; completing one lets the next of its tag
 *     in; the count reads back per key and every table is empty at the end.
 *  2) Exactly-once accounting: a failed attempt that retries, a snooze, a cancel of an
 *     item waiting at a full key, a preempt of a pending attempt, and another
 *     constraint DEFERring an item this one had admitted - none leaks a count or
 *     double-counts one; each handle reaches exactly one terminal event.
 *  3) The keyed.key setting ("task", "task+tag") and keyed.limit set live; a key
 *     function that keys and limits by payload bytes.
 *  4) MANUAL strand: items of one key start strictly in submit order whatever their
 *     priorities, one at a time, the next only after the one before reached its
 *     terminal event (a head that fails and retries holds the line); a cancelled item
 *     in line leaves it; other keys are not held up; a failed submit takes no place;
 *     GPTPS_SUBMIT_TAG is refused; max_strand gives GPTPS_E_FULL.
 *  5) Bounded tables fail safe: with max_keys 2 a third key waits (overflow counted,
 *     one WARN) and runs once a key frees up. Keys with a strand line are budgeted on
 *     top of max_keys: with max_keys 2 and two strand keys in line, two plain keys are
 *     still admitted at once (they used to be deferred as overflow until the strands
 *     drained), and a third waits.
 *     Plain items that keep a key present after its strand line drained take nothing
 *     from later strand submits: only max_strand items in line give GPTPS_E_FULL.
 *     A dead-lettered strand item's key can still be told from its tag, and
 *     gptps_keyed_redrive puts it back at the end of its key's line, options and all,
 *     never beside the item running; its entry is reused after every other free one.
 *  6) With gptps_retry, in both install orders: an item waiting out a retry delay holds
 *     no count, so another of its key runs meanwhile (it used to wait out the whole
 *     delay with nothing running); the retry is counted again when it runs, a full key
 *     still holds it back then, a cancel in the wait leaves nothing, and a strand's
 *     head keeps its line while plain items of its key run.
 *  7) THREADED: 4 workers, 3 tags limited to 2 each and a strand, short spinning
 *     bodies - the observed concurrency per tag never exceeds 2, the strand never
 *     overlaps and keeps its order, and everything drains to empty tables.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include "gptps_keyed.h"
#include "../addons/gptps_retry.c"   /* case 6; included, as the target links gptps_keyed alone */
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

#define LD(x)   __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define ST(x,v) __atomic_store_n(&(x), (v), __ATOMIC_SEQ_CST)
#define INC(x)  __atomic_add_fetch(&(x), 1, __ATOMIC_SEQ_CST)
#define DEC(x)  __atomic_sub_fetch(&(x), 1, __ATOMIC_SEQ_CST)

#define HMAX 512
static int g_term[HMAX];             /* terminal events per handle */
static int g_started[HMAX];
static int g_nterm;                  /* terminal events, all handles */
static gptps_completion g_tok[HMAX]; /* pending attempts' tokens */
static int g_pend[HMAX];             /* 1 while the attempt is pending */
static int g_fail_first[HMAX];       /* the first attempt fails */
static int g_snooze_first[HMAX];     /* the first run snoozes 0 ms */
static int g_order[HMAX], g_norder;  /* start order (handles) */

static void reset(void)
{
    memset(g_term, 0, sizeof g_term); memset(g_started, 0, sizeof g_started);
    memset(g_tok, 0, sizeof g_tok); memset(g_pend, 0, sizeof g_pend);
    memset(g_fail_first, 0, sizeof g_fail_first); memset(g_snooze_first, 0, sizeof g_snooze_first);
    memset(g_order, 0, sizeof g_order);
    ST(g_nterm, 0); ST(g_norder, 0);
}

static void on_event(const gptps_event *ev, void *ud)
{
    gptps_handle h = ev->handle;
    int terminal;
    (void)ud;
    if (h >= HMAX) return;
    terminal = ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DEAD_LETTERED ||
               ev->kind == GPTPS_EV_DROPPED ||
               (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED);
    if (ev->kind == GPTPS_EV_STARTED) INC(g_started[h]);
    if (terminal) { INC(g_term[h]); INC(g_nterm); }
}

/* Leaves its attempt pending until the test completes it. */
static gptps_status pend_body(gptps_ctx *c, void *u)
{
    gptps_handle h = gptps_ctx_handle(c);
    (void)u;
    if (h < HMAX) {
        int n = INC(g_norder);
        if (n <= HMAX) g_order[n - 1] = (int)h;
        if (LD(g_snooze_first[h]) == 1) { ST(g_snooze_first[h], 2); return gptps_snooze(c, 0); }
        if (gptps_complete_later(c, &g_tok[h]) != GPTPS_OK) return GPTPS_E_TASK;
        ST(g_pend[h], 1);
    }
    return GPTPS_PENDING;
}

/* Ends at once: fails its first attempt if asked to. */
static gptps_status quick(gptps_ctx *c, void *u)
{
    gptps_handle h = gptps_ctx_handle(c);
    (void)u;
    if (h < HMAX) {
        int n = INC(g_norder);
        if (n <= HMAX) g_order[n - 1] = (int)h;
        if (LD(g_fail_first[h]) == 1) { ST(g_fail_first[h], 2); return GPTPS_E_TASK; }
    }
    return GPTPS_OK;
}

static gptps *open_manual(uint32_t conc)
{
    gptps_config cfg;
    gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc;
    cfg.limits.max_memory_bytes = 1u << 30;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    gptps_set_event_cb(e, on_event, NULL);
    return e;
}

static void reg(gptps *e, const char *name, gptps_run_fn fn, uint32_t retries)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d;
    d.name = name; d.exec = GPTPS_EXEC_INPROC; d.run = fn;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = retries;
    d.default_policy.retry_backoff_seconds = 0;
    d.default_policy.on_failure = GPTPS_ON_FAILURE_DEAD_LETTER;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static gptps_handle sub_tag(gptps *e, const char *task, uint64_t tag, const void *p, size_t n)
{
    gptps_submit_ext x;
    gptps_handle h = 0;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x;
    if (tag) { x.base.flags = GPTPS_SUBMIT_TAG; x.tag = tag; }
    CHECK(gptps_submit_ex(e, task, p, n, &x.base, &h) == GPTPS_OK);
    CHECK(h > 0 && h < HMAX);
    return h;
}

static void step(gptps *e) { size_t n; int k = 0; while (gptps_step(e, &n) == GPTPS_OK && n && ++k < 1000) { } }

/* Step until `cond` holds or about two seconds pass: DEFERred items come back on the
 * engine's clock, so a MANUAL test must let time pass between steps. */
#define STEP_UNTIL(e, cond) do { int w_ = 0; step(e); while (!(cond) && w_ < 2000) { \
        (void)gptps_now_ms(NULL); sleep_ms(1); ++w_; step(e); } } while (0)

static gptps_keyed *install(gptps *e, uint32_t limit, uint32_t max_keys, uint32_t max_strand,
                            gptps_keyed_key_fn fn)
{
    gptps_keyed_config c;
    gptps_keyed *k = NULL;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c;
    c.limit = limit; c.recheck_ms = 1; c.max_keys = max_keys; c.max_strand = max_strand;
    c.key_fn = fn;
    CHECK(gptps_keyed_install(e, &c, &k) == GPTPS_OK);
    return k;
}

static void check_empty(gptps_keyed *k)
{
    gptps_keyed_stats s;
    memset(&s, 0, sizeof s);
    s.struct_size = sizeof s;
    CHECK(gptps_keyed_get_stats(k, &s) == GPTPS_OK);
    CHECK(s.keys == 0);
    CHECK(s.running == 0);
    CHECK(s.strand_items == 0);
}

static int pending_count(const gptps_handle *hs, int n)
{
    int i, c = 0;
    for (i = 0; i < n; ++i) c += LD(g_pend[hs[i]]);
    return c;
}

static void complete(gptps *e, gptps_handle h, gptps_status st)
{
    ST(g_pend[h], 0);
    CHECK(gptps_complete(e, g_tok[h], st, NULL, 0) == GPTPS_OK);
}

/* 1) */
static void test_limit_manual(void)
{
    gptps *e;
    gptps_keyed *k;
    gptps_handle a[6], b[3], u[2];
    int i;
    reset();
    e = open_manual(8);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0);
    k = install(e, 2, 0, 0, NULL);
    if (!k) { gptps_shutdown(e); return; }
    for (i = 0; i < 6; ++i) a[i] = sub_tag(e, "p", 0xA, NULL, 0);
    for (i = 0; i < 3; ++i) b[i] = sub_tag(e, "p", 0xB, NULL, 0);
    for (i = 0; i < 2; ++i) u[i] = sub_tag(e, "p", 0, NULL, 0);
    step(e);
    CHECK(pending_count(a, 6) == 2);              /* two of A, the first two */
    CHECK(LD(g_pend[a[0]]) && LD(g_pend[a[1]]));
    CHECK(pending_count(b, 3) == 2);
    CHECK(pending_count(u, 2) == 2);               /* untagged: not limited */
    CHECK(gptps_keyed_running(k, 0xA) == 2);
    CHECK(gptps_keyed_running(k, 0xB) == 2);
    CHECK(gptps_keyed_running(k, 0) == 0);
    /* nothing of A starts while two are pending, however long it waits */
    sleep_ms(5); step(e); sleep_ms(5); step(e);
    CHECK(pending_count(a, 6) == 2);
    complete(e, a[0], GPTPS_OK);
    STEP_UNTIL(e, pending_count(a, 6) == 2 && LD(g_term[a[0]]) == 1);
    /* One waiting A item took the freed count, and a[1] kept its own. Which one is not
     * promised: LIMIT re-asks every waiting item each recheck_ms, and the first asked
     * after the count frees up gets it (macOS asked a[3] first once). Submission order
     * is a STRAND promise - test_strand_manual holds it. */
    CHECK(LD(g_pend[a[1]]) == 1);
    CHECK(pending_count(a + 2, 4) == 1);
    CHECK(gptps_keyed_running(k, 0xA) == 2);
    /* drain everything */
    for (;;) {
        int any = 0;
        for (i = 0; i < 6; ++i) if (LD(g_pend[a[i]])) { complete(e, a[i], GPTPS_OK); any = 1; }
        for (i = 0; i < 3; ++i) if (LD(g_pend[b[i]])) { complete(e, b[i], GPTPS_OK); any = 1; }
        for (i = 0; i < 2; ++i) if (LD(g_pend[u[i]])) { complete(e, u[i], GPTPS_OK); any = 1; }
        STEP_UNTIL(e, LD(g_nterm) == 11 || pending_count(a, 6) + pending_count(b, 3) > 0);
        if (!any && LD(g_nterm) == 11) break;
        if (!any && pending_count(a, 6) + pending_count(b, 3) == 0) break;
    }
    CHECK(LD(g_nterm) == 11);
    for (i = 0; i < 6; ++i) CHECK(LD(g_term[a[i]]) == 1);
    check_empty(k);
    gptps_shutdown(e);
    gptps_keyed_close(k);
}

/* 2) another constraint that DEFERs one handle once, after keyed admitted it */
static gptps_handle g_defer_h;
static int g_defer_n;
static gptps_admit_decision defer_once(const gptps_constraint_input *in, uint32_t *ra, void *ud)
{
    (void)ud;
    /* 100 ms, not 1: step() keeps stepping while work runs, and on a slow runner (the
     * 32-bit cross job) a 1 ms wait passed inside one step() - the item was running
     * before the check that it waits. STEP_UNTIL lets the 100 ms pass. */
    if (in->handle == g_defer_h && g_defer_n == 0) { g_defer_n = 1; *ra = 100; return GPTPS_DEFER; }
    return GPTPS_ADMIT;
}

static void test_exactly_once(void)
{
    gptps *e;
    gptps_keyed *k;
    gptps_keyed_stats s;
    gptps_handle h[8];
    int i;
    reset();
    e = open_manual(8);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0);
    reg(e, "q", quick, 2);
    /* registered BEFORE keyed: constraints run newest first, so keyed admits, then this
     * one DEFERs the same item - keyed has counted an attempt that did not start */
    CHECK(gptps_register_constraint(e, defer_once, NULL) == GPTPS_OK);
    k = install(e, 1, 0, 0, NULL);
    if (!k) { gptps_shutdown(e); return; }

    /* (a) a retry: fails once, retries, finishes - one count each time, none left */
    h[0] = sub_tag(e, "q", 0x10, NULL, 0);
    /* placed before the submit returns: ok, the body reads it after admission */
    ST(g_fail_first[h[0]], 1);
    STEP_UNTIL(e, LD(g_term[h[0]]) == 1);
    CHECK(LD(g_term[h[0]]) == 1 && LD(g_started[h[0]]) == 2);
    CHECK(gptps_keyed_running(k, 0x10) == 0);

    /* (b) a snooze gives the count back; the re-run takes it again */
    h[1] = sub_tag(e, "p", 0x11, NULL, 0);
    ST(g_snooze_first[h[1]], 1);
    STEP_UNTIL(e, LD(g_pend[h[1]]) == 1);
    CHECK(gptps_keyed_running(k, 0x11) == 1);
    complete(e, h[1], GPTPS_OK);
    STEP_UNTIL(e, LD(g_term[h[1]]) == 1);
    CHECK(gptps_keyed_running(k, 0x11) == 0);

    /* (c) a cancel of an item waiting at a full key gives nothing back */
    h[2] = sub_tag(e, "p", 0x12, NULL, 0);
    h[3] = sub_tag(e, "p", 0x12, NULL, 0);
    STEP_UNTIL(e, LD(g_pend[h[2]]) == 1);
    CHECK(LD(g_pend[h[3]]) == 0);
    CHECK(gptps_cancel(e, h[3]) == GPTPS_OK);
    step(e);
    CHECK(LD(g_term[h[3]]) == 1);
    CHECK(gptps_keyed_running(k, 0x12) == 1);       /* still h[2]'s */

    /* (d) a preempt of the pending attempt: SNOOZED gives it back, the re-run retakes */
    CHECK(gptps_cancel_ex(e, h[2], GPTPS_CANCEL_REQUEUE) == GPTPS_OK);
    CHECK(gptps_keyed_running(k, 0x12) == 0);
    ST(g_pend[h[2]], 0);
    STEP_UNTIL(e, LD(g_pend[h[2]]) == 1);
    CHECK(gptps_keyed_running(k, 0x12) == 1);
    complete(e, h[2], GPTPS_OK);
    STEP_UNTIL(e, LD(g_term[h[2]]) == 1);
    CHECK(gptps_keyed_running(k, 0x12) == 0);

    /* (e) admitted by keyed, DEFERred by the other: counted once, kept while it waits
     * (another of its key waits too), given back when it ends */
    g_defer_n = 0;
    h[4] = sub_tag(e, "p", 0x13, NULL, 0);
    g_defer_h = h[4];
    h[5] = sub_tag(e, "p", 0x13, NULL, 0);
    step(e);
    CHECK(g_defer_n == 1);
    CHECK(LD(g_pend[h[4]]) == 0);
    CHECK(gptps_keyed_running(k, 0x13) == 1);       /* held for h[4], not counted twice */
    CHECK(LD(g_pend[h[5]]) == 0);
    STEP_UNTIL(e, LD(g_pend[h[4]]) == 1);
    CHECK(gptps_keyed_running(k, 0x13) == 1);
    CHECK(LD(g_pend[h[5]]) == 0);
    complete(e, h[4], GPTPS_OK);
    STEP_UNTIL(e, LD(g_pend[h[5]]) == 1);
    CHECK(gptps_keyed_running(k, 0x13) == 1);
    complete(e, h[5], GPTPS_OK);
    STEP_UNTIL(e, LD(g_term[h[5]]) == 1);

    for (i = 0; i < 6; ++i) CHECK(LD(g_term[h[i]]) == 1);
    check_empty(k);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_keyed_get_stats(k, &s) == GPTPS_OK);
    CHECK(s.deferred_limit > 0);
    gptps_shutdown(e);
    gptps_keyed_close(k);
}

/* 3) */
static int by_payload(const gptps_constraint_input *in, uint64_t *key, uint32_t *limit, void *u)
{
    const unsigned char *p = (const unsigned char *)in->payload;
    (void)u;
    if (!p || in->payload_len < 2) return 0;
    *key = p[0];
    *limit = p[1];
    return 1;
}

static void test_settings_and_fn(void)
{
    gptps *e;
    gptps_keyed *k;
    gptps_handle h[6];
    char buf[GPTPS_SETTINGS_VALUE_MAX];
    unsigned char pl[2];
    int i;

    reset();
    e = open_manual(8);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0);
    reg(e, "r", pend_body, 0);
    k = install(e, 2, 0, 0, NULL);
    if (!k) { gptps_shutdown(e); return; }
    CHECK(gptps_settings_get(e, "keyed.limit", buf, sizeof buf) == GPTPS_OK && !strcmp(buf, "2"));
    CHECK(gptps_settings_get(e, "keyed.key", buf, sizeof buf) == GPTPS_OK && !strcmp(buf, "tag"));
    CHECK(gptps_settings_set(e, "keyed.limit", "0") != GPTPS_OK);
    CHECK(gptps_settings_set(e, "keyed.key", "nope") != GPTPS_OK);
    CHECK(gptps_settings_set(e, "keyed.key", "task") == GPTPS_OK);
    CHECK(gptps_settings_set(e, "keyed.limit", "1") == GPTPS_OK);
    /* by task: untagged work of "p" is limited to 1, of "r" to its own 1 */
    h[0] = sub_tag(e, "p", 0, NULL, 0); h[1] = sub_tag(e, "p", 0, NULL, 0);
    h[2] = sub_tag(e, "r", 0, NULL, 0);
    step(e);
    CHECK(LD(g_pend[h[0]]) == 1 && LD(g_pend[h[1]]) == 0 && LD(g_pend[h[2]]) == 1);
    /* live: a higher limit lets the waiting one in */
    CHECK(gptps_settings_set(e, "keyed.limit", "2") == GPTPS_OK);
    STEP_UNTIL(e, LD(g_pend[h[1]]) == 1);
    CHECK(LD(g_pend[h[1]]) == 1);
    /* task+tag: untagged is free again, tags per type */
    CHECK(gptps_settings_set(e, "keyed.key", "task+tag") == GPTPS_OK);
    CHECK(gptps_settings_set(e, "keyed.limit", "1") == GPTPS_OK);
    h[3] = sub_tag(e, "r", 0, NULL, 0);
    h[4] = sub_tag(e, "r", 7, NULL, 0);
    h[5] = sub_tag(e, "p", 7, NULL, 0);
    step(e);
    CHECK(LD(g_pend[h[3]]) == 1 && LD(g_pend[h[4]]) == 1 && LD(g_pend[h[5]]) == 1);
    for (i = 0; i < 6; ++i) if (LD(g_pend[h[i]])) complete(e, h[i], GPTPS_OK);
    STEP_UNTIL(e, LD(g_nterm) == 6);
    CHECK(LD(g_nterm) == 6);
    check_empty(k);
    gptps_shutdown(e);
    gptps_keyed_close(k);

    /* a key function: key and limit from the payload */
    reset();
    e = open_manual(8);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0);
    k = install(e, 1, 0, 0, by_payload);
    if (!k) { gptps_shutdown(e); return; }
    pl[0] = 5; pl[1] = 3;
    for (i = 0; i < 4; ++i) h[i] = sub_tag(e, "p", 0, pl, 2);
    pl[0] = 6; pl[1] = 0;                           /* 0 counts as 1 */
    h[4] = sub_tag(e, "p", 0, pl, 2); h[5] = sub_tag(e, "p", 0, pl, 2);
    step(e);
    CHECK(pending_count(h, 4) == 3);
    CHECK(LD(g_pend[h[4]]) == 1 && LD(g_pend[h[5]]) == 0);
    CHECK(gptps_keyed_running(k, 5) == 3 && gptps_keyed_running(k, 6) == 1);
    for (;;) {
        int any = 0;
        for (i = 0; i < 6; ++i) if (LD(g_pend[h[i]])) { complete(e, h[i], GPTPS_OK); any = 1; }
        STEP_UNTIL(e, LD(g_nterm) == 6 || pending_count(h, 6) > 0);
        if (!any || LD(g_nterm) == 6) break;
    }
    CHECK(LD(g_nterm) == 6);
    check_empty(k);
    gptps_shutdown(e);
    gptps_keyed_close(k);
}

/* 4) */
static void test_strand_manual(void)
{
    gptps *e;
    gptps_keyed *k;
    gptps_handle s[6], j[2], x;
    gptps_submit_options o;
    gptps_submit_ext ext;
    uint64_t key;
    int i, n, pos[HMAX];

    reset();
    e = open_manual(8);
    CHECK(e != NULL); if (!e) return;
    reg(e, "q", quick, 1);
    k = install(e, 4, 0, 8, NULL);
    if (!k) { gptps_shutdown(e); return; }

    /* later items get HIGHER priority: the strand's order must still win */
    memset(&o, 0, sizeof o);
    o.struct_size = sizeof o; o.flags = GPTPS_SUBMIT_PRIORITY;
    for (i = 0; i < 6; ++i) {
        o.priority = i * 10;
        CHECK(gptps_keyed_submit(k, 42, "q", NULL, 0, &o, &s[i]) == GPTPS_OK);
    }
    /* a failed submit takes no place in line, and a tag of one's own is refused */
    CHECK(gptps_keyed_submit(k, 42, "nosuch", NULL, 0, NULL, &x) == GPTPS_E_NOTFOUND);
    memset(&ext, 0, sizeof ext);
    ext.base.struct_size = sizeof ext; ext.base.flags = GPTPS_SUBMIT_TAG; ext.tag = 1;
    CHECK(gptps_keyed_submit(k, 42, "q", NULL, 0, &ext.base, &x) == GPTPS_E_INVAL);
    CHECK(gptps_keyed_strand_depth(k, 42) == 6);
    /* the 7th and 8th fill max_strand (8); a 9th is refused */
    for (i = 0; i < 2; ++i) CHECK(gptps_keyed_submit(k, 43, "q", NULL, 0, NULL, &j[i]) == GPTPS_OK);
    CHECK(gptps_keyed_strand_depth(k, 43) == 2);
    ST(g_fail_first[s[0]], 1);                      /* the head fails once and retries */
    CHECK(gptps_keyed_submit(k, 44, "q", NULL, 0, NULL, &x) == GPTPS_E_FULL);
    /* the 4th leaves the line while it waits */
    CHECK(gptps_cancel(e, s[3]) == GPTPS_OK);
    CHECK(gptps_keyed_strand_depth(k, 42) == 5);

    STEP_UNTIL(e, LD(g_nterm) == 8);
    CHECK(LD(g_nterm) == 8);
    n = LD(g_norder);
    for (i = 0; i < HMAX; ++i) pos[i] = -1;
    for (i = 0; i < n; ++i) if (pos[g_order[i]] < 0) pos[g_order[i]] = i;
    /* s[0] ran twice (fail, retry) and both runs came before s[1]'s */
    for (i = 0; i < n; ++i) if (g_order[i] == (int)s[1]) break;
    CHECK(i < n);
    {
        int runs0 = 0, m;
        for (m = 0; m < i; ++m) runs0 += g_order[m] == (int)s[0];
        CHECK(runs0 == 2);
    }
    CHECK(pos[s[0]] < pos[s[1]] && pos[s[1]] < pos[s[2]] && pos[s[2]] < pos[s[4]] && pos[s[4]] < pos[s[5]]);
    CHECK(pos[s[3]] < 0 && LD(g_term[s[3]]) == 1);  /* cancelled: never ran */
    CHECK(pos[j[0]] < pos[j[1]]);
    CHECK(pos[j[0]] < pos[s[1]]);                    /* key 43 was not held up behind 42 */
    for (i = 0; i < 6; ++i) CHECK(LD(g_term[s[i]]) == 1);
    CHECK(!gptps_keyed_key_of_tag(k, GPTPS_KEYED_TAG_BIT | 1, &key));
    check_empty(k);
    gptps_shutdown(e);
    gptps_keyed_close(k);
}

/* 5) */
static int g_warn;
static void sink(gptps_log_level lvl, const char *msg, void *ud)
{
    (void)ud;
    if (lvl == GPTPS_LOG_WARN && strstr(msg, "gptps_keyed")) ++g_warn;
}

static void test_overflow(void)
{
    gptps *e;
    gptps_keyed *k;
    gptps_keyed_stats st;
    gptps_handle h[4];
    int i;
    reset();
    g_warn = 0;
    gptps_set_log_sink(sink, NULL);
    e = open_manual(8);
    CHECK(e != NULL); if (!e) { gptps_set_log_sink(NULL, NULL); return; }
    reg(e, "p", pend_body, 0);
    k = install(e, 1, 2, 0, NULL);
    if (!k) { gptps_shutdown(e); gptps_set_log_sink(NULL, NULL); return; }
    h[0] = sub_tag(e, "p", 1, NULL, 0);
    h[1] = sub_tag(e, "p", 2, NULL, 0);
    h[2] = sub_tag(e, "p", 3, NULL, 0);
    h[3] = sub_tag(e, "p", 3, NULL, 0);
    step(e); sleep_ms(3); step(e);
    CHECK(LD(g_pend[h[0]]) == 1 && LD(g_pend[h[1]]) == 1 && LD(g_pend[h[2]]) == 0);
    memset(&st, 0, sizeof st); st.struct_size = sizeof st;
    CHECK(gptps_keyed_get_stats(k, &st) == GPTPS_OK);
    CHECK(st.overflow >= 2 && st.keys == 2);
    CHECK(g_warn == 1);                               /* said once */
    complete(e, h[0], GPTPS_OK);
    /* Key 3 got the freed key slot, and exactly one of its two items runs: its own
     * limit of 1 still holds. Which one is not promised: both were DEFERred (overflow)
     * and are re-asked every recheck_ms, and the first asked after the slot frees wins
     * (macOS and s390x asked h[3] first). Submission order is a STRAND promise. */
    STEP_UNTIL(e, pending_count(h + 2, 2) >= 1);
    CHECK(pending_count(h + 2, 2) == 1);
    sleep_ms(3); step(e);                                    /* a few re-asks later: still one */
    CHECK(pending_count(h + 2, 2) == 1);
    CHECK(gptps_keyed_running(k, 3) == 1);
    for (;;) {
        int any = 0;
        for (i = 0; i < 4; ++i) if (LD(g_pend[h[i]])) { complete(e, h[i], GPTPS_OK); any = 1; }
        STEP_UNTIL(e, LD(g_nterm) == 4 || pending_count(h, 4) > 0);
        if (!any || LD(g_nterm) == 4) break;
    }
    CHECK(LD(g_nterm) == 4);
    check_empty(k);
    gptps_shutdown(e);
    gptps_keyed_close(k);
    gptps_set_log_sink(NULL, NULL);
}

/* 5) strand keys do not use up the plain budget */
static void test_strand_budget(void)
{
    gptps *e;
    gptps_keyed *k;
    gptps_keyed_stats st;
    gptps_handle sh[2], h[3];
    int i;
    reset();
    e = open_manual(8);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0);
    k = install(e, 1, 2, 8, NULL);
    if (!k) { gptps_shutdown(e); return; }
    for (i = 0; i < 2; ++i) CHECK(gptps_keyed_submit(k, 100 + (uint64_t)i, "p", NULL, 0, NULL, &sh[i]) == GPTPS_OK);
    step(e);
    CHECK(LD(g_pend[sh[0]]) == 1 && LD(g_pend[sh[1]]) == 1);   /* heads pending: both lines stay */
    for (i = 0; i < 3; ++i) h[i] = sub_tag(e, "p", 7 + (uint64_t)i, NULL, 0);
    step(e); sleep_ms(3); step(e);
    CHECK(LD(g_pend[h[0]]) == 1 && LD(g_pend[h[1]]) == 1);     /* max_keys plain keys */
    CHECK(LD(g_pend[h[2]]) == 0);                              /* and no more */
    memset(&st, 0, sizeof st); st.struct_size = sizeof st;
    CHECK(gptps_keyed_get_stats(k, &st) == GPTPS_OK);
    CHECK(st.keys == 4 && st.overflow >= 1);
    complete(e, h[0], GPTPS_OK);
    STEP_UNTIL(e, LD(g_pend[h[2]]) == 1);
    CHECK(LD(g_pend[h[2]]) == 1);
    complete(e, h[1], GPTPS_OK); complete(e, h[2], GPTPS_OK);
    complete(e, sh[0], GPTPS_OK); complete(e, sh[1], GPTPS_OK);
    STEP_UNTIL(e, LD(g_nterm) == 5);
    CHECK(LD(g_nterm) == 5);
    check_empty(k);
    gptps_shutdown(e);
    gptps_keyed_close(k);
}

/* 5) lines that drained under a plain item of their key */
static void test_strand_drained(void)
{
    gptps *e;
    gptps_keyed *k;
    gptps_keyed_stats st;
    gptps_handle sh, h[8];
    int i;
    reset();
    e = open_manual(16);
    CHECK(e != NULL); if (!e) return;
    reg(e, "p", pend_body, 0);
    k = install(e, 2, 2, 2, NULL);                             /* 2 keys, 2 strand items */
    if (!k) { gptps_shutdown(e); return; }
    for (i = 0; i < 8; ++i) {
        sh = 0;
        CHECK(gptps_keyed_submit(k, 1 + (uint64_t)i, "p", NULL, 0, NULL, &sh) == GPTPS_OK);   /* 5th: FULL */
        if (!sh) break;
        h[i] = sub_tag(e, "p", 1 + (uint64_t)i, NULL, 0);      /* joins the key while it has a line */
        STEP_UNTIL(e, LD(g_pend[sh]) == 1 && LD(g_pend[h[i]]) == 1);
        complete(e, sh, GPTPS_OK);
        STEP_UNTIL(e, LD(g_term[sh]) == 1);
        memset(&st, 0, sizeof st); st.struct_size = sizeof st;
        CHECK(gptps_keyed_get_stats(k, &st) == GPTPS_OK);
        CHECK(st.strand_items == 0 && st.keys == (uint64_t)i + 1);
    }
    CHECK(i == 8);
    while (i-- > 0) complete(e, h[i], GPTPS_OK);
    STEP_UNTIL(e, LD(g_nterm) == 16);
    CHECK(LD(g_nterm) == 16);
    check_empty(k);
    gptps_shutdown(e);
    gptps_keyed_close(k);
}

/* 5) dead-lettered strand items */
static int      g_bad = 1;            /* "bad" fails while set */
static int      g_bad_ran, g_bad_pay; /* ... and what it was given when it did not */
static int32_t  g_dl_prio;
static uint64_t g_dl_tag[8], g_dl_key[8];
static int      g_dl_known[8], g_ndl;
static gptps_status g_redrive_st;
static gptps_handle g_redriven;

static gptps_status bad_body(gptps_ctx *c, void *u)
{
    size_t n = 0;
    const void *p = gptps_payload(c, &n);
    (void)u;
    if (g_bad) return GPTPS_E_TASK;
    g_bad_ran += 1;
    g_bad_pay = n == 3 && memcmp(p, "abc", 3) == 0;
    return GPTPS_OK;
}

static void note_dl(const gptps_dead_letter *dl, void *ud)
{
    gptps_keyed *k = (gptps_keyed *)ud;
    if (g_ndl >= 8) return;
    g_dl_tag[g_ndl] = dl->tag;
    g_dl_known[g_ndl] = gptps_keyed_key_of_tag(k, dl->tag, &g_dl_key[g_ndl]);
    g_ndl += 1;
}

static void redrive_dl(const gptps_dead_letter *dl, void *ud)
{
    note_dl(dl, ud);
    g_dl_prio = dl->options.priority;
    g_redrive_st = gptps_keyed_redrive((gptps_keyed *)ud, dl, &g_redriven);
}

static void test_redrive(void)
{
    gptps *e;
    gptps_keyed *k;
    gptps_submit_options o;
    gptps_dead_letter dl;
    gptps_handle h, run, live[4];
    uint64_t key;
    int i;

    reset();
    g_bad = 1; g_bad_ran = g_bad_pay = g_ndl = 0;
    e = open_manual(8);
    CHECK(e != NULL); if (!e) return;
    reg(e, "bad", bad_body, 0);
    reg(e, "p", pend_body, 0);
    k = install(e, 2, 0, 4, NULL);
    if (!k) { gptps_shutdown(e); return; }

    /* key 50: a failure, and the next in line pending when the dead letter is drained */
    memset(&o, 0, sizeof o);
    o.struct_size = sizeof o; o.flags = GPTPS_SUBMIT_PRIORITY; o.priority = 7;
    CHECK(gptps_keyed_submit(k, 50, "bad", "abc", 3, &o, &h) == GPTPS_OK);
    CHECK(gptps_keyed_submit(k, 50, "p", NULL, 0, NULL, &run) == GPTPS_OK);
    STEP_UNTIL(e, LD(g_pend[run]) == 1);
    CHECK(LD(g_term[h]) == 1 && gptps_dead_letter_count(e) == 1);
    g_bad = 0; g_redriven = 0;
    CHECK(gptps_dead_letter_drain(e, redrive_dl, k) == 1);
    CHECK(g_dl_known[0] && g_dl_key[0] == 50 && g_dl_prio == 7);
    CHECK(g_redrive_st == GPTPS_OK && g_redriven > run);
    CHECK(gptps_keyed_strand_depth(k, 50) == 2);
    for (i = 0; i < 20; ++i) { step(e); sleep_ms(1); }
    CHECK(g_bad_ran == 0 && gptps_keyed_running(k, 50) == 1);  /* behind the one running, not beside it */
    complete(e, run, GPTPS_OK);
    STEP_UNTIL(e, LD(g_term[g_redriven]) == 1);
    CHECK(g_bad_ran == 1 && g_bad_pay == 1);

    /* a finished item's tag tells nothing, and a plain item's dead letter is not ours */
    memset(&dl, 0, sizeof dl);
    dl.struct_size = sizeof dl; dl.task_name = "p"; dl.tag = 7;
    CHECK(gptps_keyed_redrive(k, &dl, NULL) == GPTPS_E_NOTFOUND);
    dl.struct_size = offsetof(gptps_dead_letter, tag);
    CHECK(gptps_keyed_redrive(k, &dl, NULL) == GPTPS_E_INVAL);
    CHECK(gptps_keyed_redrive(k, NULL, NULL) == GPTPS_E_INVAL);
    CHECK(gptps_keyed_redrive(NULL, &dl, NULL) == GPTPS_E_INVAL);
    check_empty(k);
    gptps_shutdown(e);
    gptps_keyed_close(k);

    /* how long a key is kept: max_strand 4, two dead-lettered, then other traffic. Two in
     * line at once, any number of times, reuse the other entries; a third takes the
     * oldest dead letter's and a fourth the next. */
    reset();
    g_bad = 1; g_ndl = 0;
    e = open_manual(8);
    CHECK(e != NULL); if (!e) return;
    reg(e, "bad", bad_body, 0);
    reg(e, "p", pend_body, 0);
    k = install(e, 2, 0, 4, NULL);
    if (!k) { gptps_shutdown(e); return; }
    for (i = 0; i < 2; ++i) {
        CHECK(gptps_keyed_submit(k, 60 + (uint64_t)i, "bad", NULL, 0, NULL, &h) == GPTPS_OK);
        STEP_UNTIL(e, LD(g_term[h]) == 1);
    }
    CHECK(gptps_dead_letter_drain(e, note_dl, k) == 2 && g_ndl == 2);
    CHECK(g_dl_known[0] && g_dl_key[0] == 60 && g_dl_known[1] && g_dl_key[1] == 61);
    for (i = 0; i < 20; ++i) {
        CHECK(gptps_keyed_submit(k, 70, "p", NULL, 0, NULL, &live[0]) == GPTPS_OK);
        CHECK(gptps_keyed_submit(k, 71, "p", NULL, 0, NULL, &live[1]) == GPTPS_OK);
        STEP_UNTIL(e, LD(g_pend[live[0]]) == 1 && LD(g_pend[live[1]]) == 1);
        complete(e, live[i & 1], GPTPS_OK); complete(e, live[!(i & 1)], GPTPS_OK);
        STEP_UNTIL(e, LD(g_term[live[0]]) == 1 && LD(g_term[live[1]]) == 1);
    }
    CHECK(gptps_keyed_key_of_tag(k, g_dl_tag[0], &key) && key == 60);
    CHECK(gptps_keyed_key_of_tag(k, g_dl_tag[1], &key) && key == 61);
    for (i = 0; i < 4; ++i) {
        CHECK(gptps_keyed_submit(k, 80 + (uint64_t)i, "p", NULL, 0, NULL, &live[i]) == GPTPS_OK);
        CHECK(gptps_keyed_key_of_tag(k, g_dl_tag[0], NULL) == (i < 2));
        CHECK(gptps_keyed_key_of_tag(k, g_dl_tag[1], NULL) == (i < 3));
    }
    CHECK(gptps_keyed_submit(k, 90, "p", NULL, 0, NULL, &h) == GPTPS_E_FULL);
    STEP_UNTIL(e, pending_count(live, 4) == 4);
    for (i = 0; i < 4; ++i) complete(e, live[i], GPTPS_OK);
    STEP_UNTIL(e, LD(g_term[live[3]]) == 1);
    /* the list survived being emptied: every entry is usable again */
    for (i = 0; i < 4; ++i) CHECK(gptps_keyed_submit(k, 80, "p", NULL, 0, NULL, &live[i]) == GPTPS_OK);
    CHECK(gptps_keyed_submit(k, 80, "p", NULL, 0, NULL, &h) == GPTPS_E_FULL);
    for (i = 0; i < 4; ++i) CHECK(gptps_cancel(e, live[i]) == GPTPS_OK);
    step(e);
    check_empty(k);
    gptps_shutdown(e);
    gptps_keyed_close(k);
}

/* 6) keyed + retry. The delay is an hour: only a wait that is really released lets the
 * others run, and no slow runner can outlast it. A second rule, 30 ms, is waited out. */
static gptps_status fail_first(gptps_ctx *c, void *u)
{
    gptps_handle h = gptps_ctx_handle(c);
    if (h < HMAX && LD(g_fail_first[h]) == 1) { ST(g_fail_first[h], 2); return GPTPS_E_TASK; }
    return pend_body(c, u);
}

static void test_retry_delay(int retry_first)
{
    gptps *e;
    gptps_keyed *k;
    gptps_retry *r = NULL;
    gptps_keyed_stats s;
    gptps_handle a, b, c, d, n;
    reset();
    e = open_manual(8);
    CHECK(e != NULL); if (!e) return;
    reg(e, "slow", fail_first, 2);
    reg(e, "soon", fail_first, 2);
    reg(e, "p", pend_body, 0);
    if (retry_first) CHECK(gptps_retry_install(e, &r) == GPTPS_OK);
    k = install(e, 1, 0, 0, NULL);
    if (!retry_first) CHECK(gptps_retry_install(e, &r) == GPTPS_OK);
    if (!k || !r) { gptps_shutdown(e); gptps_keyed_close(k); gptps_retry_close(r); return; }
    CHECK(gptps_retry_on_status(r, "slow", GPTPS_E_TASK, 3600000) == GPTPS_OK);
    CHECK(gptps_retry_on_status(r, "soon", GPTPS_E_TASK, 30) == GPTPS_OK);

    /* a fails and waits an hour: b, of the same key, runs now */
    a = sub_tag(e, "slow", 0x21, NULL, 0);
    ST(g_fail_first[a], 1);
    STEP_UNTIL(e, gptps_retry_delayed(r) == 1);
    CHECK(gptps_retry_delayed(r) == 1 && LD(g_started[a]) == 1);
    CHECK(gptps_keyed_running(k, 0x21) == 0);
    b = sub_tag(e, "p", 0x21, NULL, 0);
    STEP_UNTIL(e, LD(g_pend[b]) == 1);
    CHECK(LD(g_pend[b]) == 1);
    CHECK(gptps_keyed_running(k, 0x21) == 1);
    CHECK(gptps_cancel(e, a) == GPTPS_OK);              /* cancelled in its wait */
    STEP_UNTIL(e, LD(g_term[a]) == 1);
    CHECK(gptps_keyed_running(k, 0x21) == 1);           /* b's, still */

    /* a retry whose wait is over is held to the limit like any other attempt */
    complete(e, b, GPTPS_OK);
    c = sub_tag(e, "soon", 0x21, NULL, 0);
    ST(g_fail_first[c], 1);
    STEP_UNTIL(e, gptps_retry_delayed(r) == 2);
    d = sub_tag(e, "p", 0x21, NULL, 0);
    STEP_UNTIL(e, LD(g_pend[d]) == 1 || LD(g_pend[c]) == 1);
    sleep_ms(40); step(e); sleep_ms(5); step(e);
    CHECK(LD(g_pend[c]) + LD(g_pend[d]) == 1);          /* one of the two, past c's wait */
    CHECK(gptps_keyed_running(k, 0x21) == 1);
    if (LD(g_pend[d])) { complete(e, d, GPTPS_OK); STEP_UNTIL(e, LD(g_pend[c]) == 1); }
    else               { complete(e, c, GPTPS_OK); STEP_UNTIL(e, LD(g_pend[d]) == 1); }
    CHECK(LD(g_pend[c]) + LD(g_pend[d]) == 1 && LD(g_started[c]) == 2);
    CHECK(gptps_keyed_running(k, 0x21) == 1);
    if (LD(g_pend[c])) complete(e, c, GPTPS_OK); else complete(e, d, GPTPS_OK);
    STEP_UNTIL(e, LD(g_term[c]) == 1 && LD(g_term[d]) == 1);

    /* a strand's head in its wait: the next of the strand waits, a plain item runs */
    CHECK(gptps_keyed_submit(k, 0x22, "slow", NULL, 0, NULL, &a) == GPTPS_OK);
    ST(g_fail_first[a], 1);
    CHECK(gptps_keyed_submit(k, 0x22, "p", NULL, 0, NULL, &n) == GPTPS_OK);
    STEP_UNTIL(e, gptps_retry_delayed(r) == 3);
    b = sub_tag(e, "p", 0x22, NULL, 0);
    STEP_UNTIL(e, LD(g_pend[b]) == 1);
    CHECK(LD(g_pend[b]) == 1 && LD(g_started[n]) == 0);
    CHECK(gptps_keyed_strand_depth(k, 0x22) == 2);
    complete(e, b, GPTPS_OK);
    CHECK(gptps_cancel(e, a) == GPTPS_OK);              /* the head leaves: the next one runs */
    STEP_UNTIL(e, LD(g_pend[n]) == 1);
    CHECK(LD(g_pend[n]) == 1);
    complete(e, n, GPTPS_OK);
    STEP_UNTIL(e, LD(g_term[n]) == 1);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_keyed_get_stats(k, &s) == GPTPS_OK && s.overflow == 0);
    check_empty(k);
    gptps_shutdown(e);
    gptps_keyed_close(k);
    gptps_retry_close(r);
}

/* 7) */
#define NTAG 3
static int g_in[NTAG + 1], g_max[NTAG + 1];
static int g_strand_seq, g_strand_bad;

static gptps_status spin_body(gptps_ctx *c, void *u)
{
    const unsigned char *p = (const unsigned char *)gptps_payload(c, NULL);
    int t = p ? p[0] : 0, now, m;
    uint64_t until;
    (void)u;
    if (t == NTAG) {                                 /* the strand: in order, alone */
        if (LD(g_in[t]) != 0) INC(g_strand_bad);
        if (p[1] != LD(g_strand_seq)) INC(g_strand_bad);
        INC(g_strand_seq);
    }
    now = INC(g_in[t]);
    while ((m = LD(g_max[t])) < now && !__atomic_compare_exchange_n(&g_max[t], &m, now, 0,
                                                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { }
    until = gptps_now_ms(NULL) + 2;
    while (gptps_now_ms(NULL) < until) { }
    DEC(g_in[t]);
    return GPTPS_OK;
}

static void test_threaded(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_keyed *k;
    gptps_task_def d;
    gptps_submit_ext x;
    unsigned char pl[2];
    int i, w;
    reset();
    memset(g_in, 0, sizeof g_in); memset(g_max, 0, sizeof g_max);
    ST(g_strand_seq, 0); ST(g_strand_bad, 0);
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 4;           /* four workers */
    cfg.limits.max_memory_bytes = 1u << 30;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK); if (!e) return;
    gptps_set_event_cb(e, on_event, NULL);
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "s"; d.exec = GPTPS_EXEC_INPROC; d.run = spin_body;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    k = install(e, 2, 0, 0, NULL);
    if (!k) { gptps_shutdown(e); return; }
    for (i = 0; i < 60; ++i) {
        pl[0] = (unsigned char)(i % NTAG); pl[1] = 0;
        memset(&x, 0, sizeof x);
        x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_TAG; x.tag = 100u + pl[0];
        CHECK(gptps_submit_ex(e, "s", pl, 2, &x.base, NULL) == GPTPS_OK);
        if (i % 3 == 0) {
            pl[0] = NTAG; pl[1] = (unsigned char)(i / 3);
            CHECK(gptps_keyed_submit(k, 7, "s", pl, 2, NULL, NULL) == GPTPS_OK);
        }
    }
    for (w = 0; LD(g_nterm) < 80 && w < 20000; w += 2) { (void)gptps_now_ms(NULL); sleep_ms(2); }
    CHECK(LD(g_nterm) == 80);
    for (i = 0; i < NTAG; ++i) CHECK(LD(g_max[i]) >= 1 && LD(g_max[i]) <= 2);
    CHECK(LD(g_max[NTAG]) == 1);
    CHECK(LD(g_strand_seq) == 20);
    CHECK(LD(g_strand_bad) == 0);
    gptps_shutdown(e);
    check_empty(k);
    gptps_keyed_close(k);
}

int main(void)
{
    test_limit_manual();
    test_exactly_once();
    test_settings_and_fn();
    test_strand_manual();
    test_overflow();
    test_strand_budget();
    test_strand_drained();
    test_redrive();
    test_retry_delay(0);
    test_retry_delay(1);
    test_threaded();
    if (fails) { printf("%d keyed check(s) FAILED\n", fails); return 1; }
    printf("keyed: all checks passed\n");
    return 0;
}
