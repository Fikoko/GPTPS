/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_dedup.c - the coalescing submit add-on (addons/gptps_dedup).
 *
 * Each case is a way the add-on could be silently wrong:
 *   1) a second submit of a key in flight starts a second item (or hands back a
 *      handle other than the first one's), or the key is not freed at the end;
 *   2) the recent window answers past its TTL, remembers a failure by default, or
 *      forgets a FINISHED one inside it;
 *   3) an attempt that fails and retries, or a snooze, frees the key - a non-terminal
 *      event treated as terminal - so the duplicate runs beside the retry;
 *   4) a cancel does NOT free it;
 *   5) a tag key does not reach the item as its tag, or matches a string key;
 *   6) the bounds: a full table of keys in flight must refuse (E_FULL) rather than
 *      submit untracked, and must evict recent keys before refusing;
 *   7) the race: an item that ends before its submit returns - claimed from the ring,
 *      or, when the ring overflowed, freed by asking the engine - never strands its
 *      key. Driven deterministically through the config's `submit` hook, which steps
 *      a MANUAL engine to the item's end before the submit "returns";
 *   8) THREADED, many threads, the same few keys: never two items of one key at once,
 *      and nothing left in flight at the end (the TSan leg runs this);
 *   9) a key submitted again from the host's own event callback, which the engine calls
 *      before this add-on's observer, is answered with the item that has just ended, so
 *      the new work is lost - or a FAILED attempt or a snooze seen there frees the key.
 *  10) the settings: a new recent window holds for the keys remembered already, counted
 *      from when their items ended - and no expired key comes back, none in flight is
 *      touched, and a submit waiting for another's goes by the new flags; refusals,
 *      read back, a config file over the host's config, save and open again, two
 *      gptps_dedup on one engine, sets while other threads submit.
 * Plus refusals (service type, unknown type, long key), forget and adopt.
 */
#include "gptps_dedup.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)
#include "addon_settings.h"

static int inc(int *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static int dec(int *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static int get(int *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }

static int g_runs, g_terminal, g_snoozed_once, g_overlap;
static uint64_t g_last_tag;
static int g_live[4];

static gptps_status task_ok(gptps_ctx *c, void *u)   { (void)c; (void)u; inc(&g_runs); return GPTPS_OK; }
static gptps_status task_fail(gptps_ctx *c, void *u) { (void)c; (void)u; inc(&g_runs); return GPTPS_E_IO; }
/* fails its first attempt, then succeeds: one retry */
static int g_flaky;
static gptps_status task_flaky(gptps_ctx *c, void *u)
{ (void)c; (void)u; inc(&g_runs); return inc(&g_flaky) == 1 ? GPTPS_E_IO : GPTPS_OK; }
static gptps_status task_snooze(gptps_ctx *c, void *u)
{
    (void)u; inc(&g_runs);
    if (gptps_ctx_snoozes(c) == 0) { inc(&g_snoozed_once); return gptps_snooze(c, 0); }
    return GPTPS_OK;
}
static gptps_status task_tag(gptps_ctx *c, void *u)
{ (void)u; g_last_tag = gptps_ctx_tag(c); return GPTPS_OK; }
static gptps_status task_svc(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }
/* THREADED: the payload names the key; two of one key at once is the bug */
static gptps_status task_keyed(gptps_ctx *c, void *u)
{
    size_t n; const unsigned char *p = (const unsigned char *)gptps_payload(c, &n);
    int k = (n == 1 && p[0] < 4) ? p[0] : 0;
    (void)u;
    if (inc(&g_live[k]) != 1) inc(&g_overlap);
    dec(&g_live[k]);
    return GPTPS_OK;
}

static int is_terminal(const gptps_event *ev)
{
    return ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DROPPED ||
           ev->kind == GPTPS_EV_DEAD_LETTERED ||
           (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED);
}
static void count_obs(const gptps_event *ev, void *ud)
{ (void)ud; if (is_terminal(ev)) inc(&g_terminal); }

static void reg(gptps *e, const char *n, gptps_run_fn f, int retries, uint64_t flags)
{
    gptps_task_def d; memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = n; d.run = f; d.exec = GPTPS_EXEC_INPROC;
    d.flags = flags;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = retries;
    d.default_policy.retry_backoff_seconds = 0;
    if (!flags) d.default_policy.on_failure = GPTPS_ON_FAILURE_DEAD_LETTER;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static gptps *open_engine(int manual, unsigned conc)
{
    gptps_config cfg; gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc;
    cfg.mode = manual ? GPTPS_RUN_MANUAL : GPTPS_RUN_THREADED;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    reg(e, "ok", task_ok, 0, 0);
    reg(e, "fail", task_fail, 0, 0);
    reg(e, "flaky", task_flaky, 1, 0);
    reg(e, "snooze", task_snooze, 0, 0);
    reg(e, "tag", task_tag, 0, 0);
    reg(e, "keyed", task_keyed, 0, 0);
    if (!manual) reg(e, "svc", task_svc, 0, GPTPS_TASK_SERVICE);   /* MANUAL refuses services */
    gptps_register_observer(e, count_obs, NULL);
    g_runs = g_terminal = g_snoozed_once = g_overlap = g_flaky = 0;
    return e;
}

/* step until nothing more runs (MANUAL) */
static void drain(gptps *e)
{
    size_t ran = 1; int guard = 0;
    while (guard++ < 1000) {
        gptps_step(e, &ran);
        if (!ran) {
            uint64_t ms = 0;
            if (gptps_next_wake_ms(e, &ms) != GPTPS_OK || ms != 0) break;
        }
    }
}

static uint64_t g_clock;
static uint64_t fake_clock(void *u) { (void)u; return g_clock; }

static gptps_dedup *install(gptps *e, size_t keys, uint64_t ttl, unsigned flags)
{
    gptps_dedup_config c;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c;
    c.max_keys = keys; c.recent_ttl_ms = ttl; c.flags = flags;
    c.clock = fake_clock;
    return gptps_dedup_install(e, &c);
}

static gptps_dedup_counts counts(gptps_dedup *dd)
{
    gptps_dedup_counts k;
    memset(&k, 0, sizeof k); k.struct_size = sizeof k;
    CHECK(gptps_dedup_get_counts(dd, &k) == GPTPS_OK);
    return k;
}

/* submit `key` as "ok" (or "fail"): what the answer was */
static gptps_dedup_outcome how_of(gptps *e, gptps_dedup *dd, const char *key, const char *task)
{
    gptps_handle h = 0;
    gptps_dedup_outcome how = GPTPS_DEDUP_NEW;
    CHECK(gptps_dedup_submit(dd, key, task, NULL, 0, NULL, &h, &how) == GPTPS_OK);
    drain(e);
    return how;
}

static void test_settings(void)
{
    static const char PATH[] = "test_dedup_settings.toml", SAVED[] = "test_dedup_saved.toml";
    gptps *e = open_engine(1, 1);
    gptps_dedup *dd, *d2;
    gptps_dedup_config c;
    gptps_handle h = 0;
    gptps_dedup_outcome how;

    gptps_set_log_sink(as_sink, NULL);
    as_warns = 0;
    CHECK(as_absent(e, "dedup.recent_ttl_ms"));
    dd = install(e, 0, 0, 0);
    CHECK(as_warns == 0);
    CHECK(as_listed(e, "dedup.recent_ttl_ms", GPTPS_SETTING_UINT, "0"));
    CHECK(as_listed(e, "dedup.remember_failed", GPTPS_SETTING_BOOL, "false"));
    CHECK(as_refused(e, "dedup.recent_ttl_ms", "-1"));
    CHECK(as_refused(e, "dedup.recent_ttl_ms", "1h"));
    CHECK(as_refused(e, "dedup.recent_ttl_ms", "18446744073709551616"));
    CHECK(as_refused(e, "dedup.remember_failed", "yes"));

    /* off, then on: only what ends afterwards is remembered */
    g_clock = 1000;
    CHECK(how_of(e, dd, "x", "ok") == GPTPS_DEDUP_NEW && how_of(e, dd, "x", "ok") == GPTPS_DEDUP_NEW);
    CHECK(as_set(e, "dedup.recent_ttl_ms", "100"));
    CHECK(how_of(e, dd, "x", "ok") == GPTPS_DEDUP_NEW && how_of(e, dd, "x", "ok") == GPTPS_DEDUP_RECENT);
    /* longer: the key remembered already stays longer, from when its item ended */
    CHECK(as_set(e, "dedup.recent_ttl_ms", "300"));
    g_clock = 1299;
    CHECK(how_of(e, dd, "x", "ok") == GPTPS_DEDUP_RECENT);
    /* a second key, 200 younger; shorter lets go of the first and not of it */
    g_clock = 1200;
    CHECK(how_of(e, dd, "y", "ok") == GPTPS_DEDUP_NEW);
    CHECK(as_set(e, "dedup.recent_ttl_ms", "150"));
    CHECK(counts(dd).recent == 1);
    CHECK(how_of(e, dd, "y", "ok") == GPTPS_DEDUP_RECENT);
    /* its time is up; a longer window set before anybody looked does not bring it back */
    g_clock = 1350;
    CHECK(as_set(e, "dedup.recent_ttl_ms", "18446744073709551615"));
    CHECK(how_of(e, dd, "y", "ok") == GPTPS_DEDUP_NEW);
    g_clock = UINT64_MAX - 1;
    CHECK(how_of(e, dd, "y", "ok") == GPTPS_DEDUP_RECENT);          /* saturates, does not wrap */
    /* 0: the window is gone at once; a key in flight is not */
    CHECK(gptps_dedup_submit(dd, "z", "ok", NULL, 0, NULL, &h, &how) == GPTPS_OK && how == GPTPS_DEDUP_NEW);
    CHECK(as_set(e, "dedup.recent_ttl_ms", "0"));
    CHECK(counts(dd).recent == 0 && counts(dd).in_flight == 1);
    CHECK(gptps_dedup_submit(dd, "z", "ok", NULL, 0, NULL, &h, &how) == GPTPS_OK && how == GPTPS_DEDUP_INFLIGHT);
    drain(e);
    CHECK(counts(dd).recent == 0 && counts(dd).in_flight == 0);

    /* failures: for the items that end after the change */
    g_clock = 5000;
    CHECK(as_set(e, "dedup.recent_ttl_ms", "100"));
    CHECK(how_of(e, dd, "f", "fail") == GPTPS_DEDUP_NEW && how_of(e, dd, "f", "fail") == GPTPS_DEDUP_NEW);
    CHECK(as_set(e, "dedup.remember_failed", "true"));
    CHECK(how_of(e, dd, "f", "fail") == GPTPS_DEDUP_NEW && how_of(e, dd, "f", "fail") == GPTPS_DEDUP_RECENT);
    CHECK(as_set(e, "dedup.remember_failed", "false"));
    CHECK(how_of(e, dd, "f", "fail") == GPTPS_DEDUP_RECENT);        /* remembered while it was on */
    CHECK(how_of(e, dd, "g", "fail") == GPTPS_DEDUP_NEW && how_of(e, dd, "g", "fail") == GPTPS_DEDUP_NEW);
    CHECK(as_warns == 0);

    /* a second one on the engine: its own config, one WARN, untouched by the settings */
    d2 = install(e, 0, 50, 0);
    CHECK(d2 != NULL && as_warns == 1 && strstr(as_last_warn, "dedup.recent_ttl_ms") != NULL);
    CHECK(as_is(e, "dedup.recent_ttl_ms", "100"));
    CHECK(as_set(e, "dedup.recent_ttl_ms", "0"));
    CHECK(how_of(e, d2, "x", "ok") == GPTPS_DEDUP_NEW && how_of(e, d2, "x", "ok") == GPTPS_DEDUP_RECENT);
    gptps_shutdown(e); gptps_dedup_close(d2); gptps_dedup_close(dd);

    /* a config file, read before the add-on is there; saved, and opened again */
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    c.recent_ttl_ms = 7;
    e = as_open(PATH, "[dedup]\nrecent_ttl_ms = 5000\nremember_failed = true\n", GPTPS_RUN_MANUAL, 1);
    if (!e) return;
    dd = gptps_dedup_install(e, &c);
    CHECK(as_is(e, "dedup.recent_ttl_ms", "5000") && as_is(e, "dedup.remember_failed", "true"));
    CHECK(gptps_config_check(e) == GPTPS_OK && as_warns == 0);
    CHECK(as_set(e, "dedup.recent_ttl_ms", "18446744073709551615") && as_set(e, "dedup.remember_failed", "false"));
    CHECK(gptps_settings_save(e, SAVED) == GPTPS_OK);
    gptps_shutdown(e); gptps_dedup_close(dd);
    e = as_open(SAVED, NULL, GPTPS_RUN_MANUAL, 1);
    if (!e) return;
    dd = gptps_dedup_install(e, &c);
    CHECK(as_is(e, "dedup.recent_ttl_ms", "18446744073709551615") && as_is(e, "dedup.remember_failed", "false"));
    gptps_shutdown(e); gptps_dedup_close(dd);
    remove(PATH); remove(SAVED);
    gptps_set_log_sink(NULL, NULL);
}

static void test_coalesce(void)
{
    gptps *e = open_engine(1, 1);
    gptps_dedup *dd = install(e, 0, 0, 0);
    gptps_handle h1 = 0, h2 = 0, h3 = 0, h4 = 0;
    gptps_dedup_outcome how = GPTPS_DEDUP_RECENT;

    CHECK(gptps_dedup_submit(dd, "a", "ok", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_NEW && h1 != 0);
    CHECK(gptps_dedup_submit(dd, "a", "ok", NULL, 0, NULL, &h2, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_INFLIGHT && h2 == h1);
    CHECK(gptps_dedup_submit(dd, "b", "ok", NULL, 0, NULL, &h3, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_NEW && h3 != h1);
    CHECK(gptps_dedup_lookup(dd, "a", &h2, &how, NULL, NULL) == GPTPS_OK && h2 == h1 &&
          how == GPTPS_DEDUP_INFLIGHT);
    drain(e);
    CHECK(get(&g_runs) == 2);                       /* not three */
    CHECK(gptps_dedup_lookup(dd, "a", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);
    CHECK(gptps_dedup_submit(dd, "a", "ok", NULL, 0, NULL, &h4, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_NEW && h4 != h1);
    drain(e);
    {
        gptps_dedup_counts k = counts(dd);
        CHECK(k.submitted == 3 && k.coalesced == 1 && k.in_flight == 0 && k.recent == 0);
    }
    gptps_shutdown(e); gptps_dedup_close(dd);
}

static void test_recent(void)
{
    gptps *e = open_engine(1, 1);
    gptps_dedup *dd = install(e, 0, 100, 0);
    gptps_handle h1 = 0, h2 = 0;
    gptps_dedup_outcome how;
    gptps_event_kind kind = GPTPS_EV_QUEUED;
    gptps_status st = GPTPS_E_IO;

    g_clock = 1000;
    CHECK(gptps_dedup_submit(dd, "r", "ok", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    drain(e);
    CHECK(gptps_dedup_submit(dd, "r", "ok", NULL, 0, NULL, &h2, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_RECENT && h2 == h1);
    CHECK(gptps_dedup_lookup(dd, "r", NULL, &how, &kind, &st) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_RECENT && kind == GPTPS_EV_FINISHED && st == GPTPS_OK);
    g_clock = 1099;                                 /* still inside */
    CHECK(gptps_dedup_submit(dd, "r", "ok", NULL, 0, NULL, &h2, &how) == GPTPS_OK && how == GPTPS_DEDUP_RECENT);
    g_clock = 1100;                                 /* TTL is up */
    CHECK(gptps_dedup_submit(dd, "r", "ok", NULL, 0, NULL, &h2, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_NEW && h2 != h1);
    drain(e);
    CHECK(get(&g_runs) == 2);

    /* a failure is not remembered by default: free at once */
    CHECK(gptps_dedup_submit(dd, "f", "fail", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    drain(e);
    CHECK(gptps_dedup_lookup(dd, "f", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);
    CHECK(gptps_dedup_submit(dd, "f", "fail", NULL, 0, NULL, &h2, &how) == GPTPS_OK && how == GPTPS_DEDUP_NEW);
    drain(e);
    /* forget leaves the window early */
    CHECK(gptps_dedup_forget(dd, "r") == GPTPS_OK);
    CHECK(gptps_dedup_forget(dd, "r") == GPTPS_E_NOTFOUND);
    gptps_shutdown(e); gptps_dedup_close(dd);

    /* ...and with REMEMBER_FAILED it is, with how it ended */
    e = open_engine(1, 1);
    dd = install(e, 0, 100, GPTPS_DEDUP_REMEMBER_FAILED);
    g_clock = 0;
    CHECK(gptps_dedup_submit(dd, "f", "fail", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    drain(e);
    CHECK(gptps_dedup_lookup(dd, "f", &h2, &how, &kind, &st) == GPTPS_OK);
    CHECK(h2 == h1 && how == GPTPS_DEDUP_RECENT && kind == GPTPS_EV_DEAD_LETTERED);
    gptps_shutdown(e); gptps_dedup_close(dd);
}

static void test_nonterminal(void)
{
    gptps *e = open_engine(1, 1);
    gptps_dedup *dd = install(e, 0, 0, 0);
    gptps_handle h1 = 0, h2 = 0;
    gptps_dedup_outcome how;
    size_t ran; int i;

    /* a failed attempt with a retry ahead is not the end */
    CHECK(gptps_dedup_submit(dd, "x", "flaky", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    gptps_step(e, &ran);
    CHECK(get(&g_runs) == 1 && get(&g_terminal) == 0);
    CHECK(gptps_dedup_submit(dd, "x", "flaky", NULL, 0, NULL, &h2, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_INFLIGHT && h2 == h1);
    drain(e);
    CHECK(get(&g_runs) == 2 && get(&g_terminal) == 1);
    CHECK(gptps_dedup_lookup(dd, "x", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);

    /* a snooze is not the end either */
    g_runs = 0;
    CHECK(gptps_dedup_submit(dd, "s", "snooze", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    for (i = 0; i < 50 && !get(&g_snoozed_once); ++i) gptps_step(e, &ran);
    CHECK(get(&g_snoozed_once) == 1);
    CHECK(gptps_dedup_submit(dd, "s", "snooze", NULL, 0, NULL, &h2, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_INFLIGHT && h2 == h1);
    drain(e);
    CHECK(gptps_dedup_lookup(dd, "s", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);

    /* a cancel IS the end */
    CHECK(gptps_dedup_submit(dd, "c", "ok", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    CHECK(gptps_cancel(e, h1) == GPTPS_OK);
    drain(e);
    CHECK(gptps_dedup_lookup(dd, "c", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);
    CHECK(counts(dd).in_flight == 0);
    gptps_shutdown(e); gptps_dedup_close(dd);
}

static void test_tag_and_refusals(void)
{
    gptps *e = open_engine(1, 1);
    gptps_dedup *dd = install(e, 0, 0, 0);
    gptps_handle h1 = 0, h2 = 0, h3 = 0, hp = 0;
    gptps_dedup_outcome how;
    gptps_submit_options o;
    char longkey[80];

    memset(&o, 0, sizeof o); o.struct_size = sizeof o;
    CHECK(gptps_dedup_submit_tag(dd, 42, "tag", NULL, 0, &o, &h1, &how) == GPTPS_OK && how == GPTPS_DEDUP_NEW);
    CHECK(gptps_dedup_submit_tag(dd, 42, "tag", NULL, 0, NULL, &h2, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_INFLIGHT && h2 == h1);
    /* "42" the string is another key altogether */
    CHECK(gptps_dedup_submit(dd, "42", "ok", NULL, 0, NULL, &h3, &how) == GPTPS_OK && how == GPTPS_DEDUP_NEW);
    CHECK(gptps_dedup_lookup_tag(dd, 42, &h2, NULL, NULL, NULL) == GPTPS_OK && h2 == h1);
    g_last_tag = 0;
    drain(e);
    CHECK(g_last_tag == 42);
    CHECK(gptps_dedup_lookup_tag(dd, 42, NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);

    /* an options struct too small for gptps_submit_ex stays refused */
    o.struct_size = 4;
    CHECK(gptps_dedup_submit_tag(dd, 7, "tag", NULL, 0, &o, &h1, &how) == GPTPS_E_INVAL);
    CHECK(gptps_dedup_lookup_tag(dd, 7, NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);

    CHECK(gptps_dedup_submit(dd, "n", "no-such-type", NULL, 0, NULL, &h1, &how) == GPTPS_E_NOTFOUND);
    CHECK(gptps_dedup_lookup(dd, "n", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);   /* nothing stays */
    memset(longkey, 'k', sizeof longkey - 1); longkey[sizeof longkey - 1] = 0;
    CHECK(gptps_dedup_submit(dd, longkey, "ok", NULL, 0, NULL, &h1, &how) == GPTPS_E_INVAL);
    CHECK(gptps_dedup_submit(dd, "", "ok", NULL, 0, NULL, &h1, &how) == GPTPS_E_INVAL);

    /* adopt: an item submitted without the add-on, put under a key */
    CHECK(gptps_submit(e, "ok", NULL, 0, &hp) == GPTPS_OK);
    CHECK(gptps_dedup_adopt(dd, "p", hp) == GPTPS_OK);
    CHECK(gptps_dedup_adopt(dd, "p", hp) == GPTPS_OK);              /* same again */
    CHECK(gptps_dedup_adopt(dd, "q", hp) == GPTPS_E_DUP);           /* one handle, one key */
    CHECK(gptps_dedup_submit(dd, "p", "ok", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_INFLIGHT && h1 == hp);
    drain(e);
    CHECK(gptps_dedup_lookup(dd, "p", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);
    CHECK(gptps_dedup_adopt(dd, "p", hp) == GPTPS_E_NOTFOUND);      /* it has ended */
    CHECK(gptps_dedup_lookup(dd, "p", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);
    /* forget an in-flight key: the next submit makes a new item */
    CHECK(gptps_dedup_submit(dd, "z", "ok", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    CHECK(gptps_dedup_forget(dd, "z") == GPTPS_OK);
    CHECK(gptps_dedup_submit(dd, "z", "ok", NULL, 0, NULL, &h2, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_NEW && h2 != h1);
    drain(e);
    CHECK(counts(dd).in_flight == 0);
    gptps_shutdown(e); gptps_dedup_close(dd);
}

static void test_bounds(void)
{
    gptps *e = open_engine(1, 1);
    gptps_dedup *dd = install(e, 2, 1000, 0);
    gptps_handle h = 0;
    gptps_dedup_outcome how;
    gptps_dedup_counts k;
    int runs0;

    g_clock = 0;
    CHECK(gptps_dedup_submit(dd, "k1", "ok", NULL, 0, NULL, &h, &how) == GPTPS_OK);
    CHECK(gptps_dedup_submit(dd, "k2", "ok", NULL, 0, NULL, &h, &how) == GPTPS_OK);
    runs0 = get(&g_terminal);
    /* both entries are keys in flight: refuse, submit nothing */
    CHECK(gptps_dedup_submit(dd, "k3", "ok", NULL, 0, NULL, &h, &how) == GPTPS_E_FULL);
    /* a key already present needs no entry: still answered */
    CHECK(gptps_dedup_submit(dd, "k1", "ok", NULL, 0, NULL, &h, &how) == GPTPS_OK && how == GPTPS_DEDUP_INFLIGHT);
    drain(e);
    CHECK(get(&g_terminal) == runs0 + 2);           /* k3 never ran */
    k = counts(dd);
    CHECK(k.full == 1 && k.recent == 2 && k.in_flight == 0);
    /* both now recent: a new key evicts the OLDEST of them, k1 */
    CHECK(gptps_dedup_submit(dd, "k3", "ok", NULL, 0, NULL, &h, &how) == GPTPS_OK && how == GPTPS_DEDUP_NEW);
    CHECK(gptps_dedup_lookup(dd, "k1", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);
    CHECK(gptps_dedup_lookup(dd, "k2", NULL, &how, NULL, NULL) == GPTPS_OK && how == GPTPS_DEDUP_RECENT);
    k = counts(dd);
    CHECK(k.evicted == 1);
    /* an expired entry is reused without counting as an eviction */
    drain(e);
    g_clock = 5000;
    CHECK(gptps_dedup_submit(dd, "k4", "ok", NULL, 0, NULL, &h, &how) == GPTPS_OK && how == GPTPS_DEDUP_NEW);
    CHECK(counts(dd).evicted == 1);
    drain(e);
    gptps_shutdown(e); gptps_dedup_close(dd);
}

/* The race, forced: a `submit` that steps the MANUAL engine until the item has ended
 * before it returns, as a fast worker can in THREADED mode. With `flood`, it then runs
 * more unrelated items to their end than the add-on's ring holds, so this item's
 * event is pushed out and only the gptps_item_state fallback can free the key. */
typedef struct { gptps *e; int flood; } race_ctx;
static gptps_status racing_submit(void *u, const char *task, const void *p, size_t len,
                                  const gptps_submit_options *o, gptps_handle *h)
{
    race_ctx *rc = (race_ctx *)u;
    gptps_status st = gptps_submit_ex(rc->e, task, p, len, o, h);
    int i;
    if (st != GPTPS_OK) return st;
    drain(rc->e);
    for (i = 0; i < rc->flood; ++i) {
        gptps_handle x;
        CHECK(gptps_submit(rc->e, "ok", NULL, 0, &x) == GPTPS_OK);
        drain(rc->e);
    }
    return st;
}

static void test_race(int flood)
{
    gptps *e = open_engine(1, 1);
    gptps_dedup_config c;
    gptps_dedup *dd;
    race_ctx rc;
    gptps_handle h1 = 0, h2 = 0;
    gptps_dedup_outcome how;
    gptps_dedup_counts k;

    rc.e = e; rc.flood = flood;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.recent_ttl_ms = 1000;
    c.clock = fake_clock; c.submit = racing_submit; c.submit_user = &rc;
    dd = gptps_dedup_install(e, &c);
    g_clock = 0;
    CHECK(gptps_dedup_submit(dd, "race", "ok", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_NEW);
    k = counts(dd);
    CHECK(k.in_flight == 0);                        /* never stranded */
    if (!flood) {
        /* claimed from the ring, with its outcome: remembered */
        CHECK(k.unknown_end == 0 && k.recent == 1);
        CHECK(gptps_dedup_submit(dd, "race", "ok", NULL, 0, NULL, &h2, &how) == GPTPS_OK);
        CHECK(how == GPTPS_DEDUP_RECENT && h2 == h1);
    } else {
        /* pushed out of the ring: freed by asking the engine, outcome unknown, so
         * not remembered */
        CHECK(k.unknown_end == 1 && k.recent == 0);
        CHECK(gptps_dedup_lookup(dd, "race", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);
    }
    gptps_shutdown(e); gptps_dedup_close(dd);
}

/* The host's event callback runs before the add-on's observer. On `g_re_kind` it submits
 * the key again, once; g_re_pass: it passes the event on first (gptps_dedup_on_event). */
static gptps_dedup        *g_re_dd;
static gptps_event_kind    g_re_kind;
static int                 g_re_pass, g_re_done;
static gptps_handle        g_re_old, g_re_new;
static gptps_dedup_outcome g_re_how;
static void resubmit_cb(const gptps_event *ev, void *u)
{
    (void)u;
    if (g_re_pass) gptps_dedup_on_event(g_re_dd, ev);
    if (g_re_done || ev->kind != g_re_kind) return;
    g_re_done = 1; g_re_old = ev->handle;
    CHECK(gptps_dedup_submit(g_re_dd, "again", "ok", NULL, 0, NULL, &g_re_new, &g_re_how) == GPTPS_OK);
}
static void resubmit_on(const char *task, gptps_event_kind kind, int cancel, int pass,
                        uint64_t ttl, unsigned flags, gptps_dedup_outcome want)
{
    gptps *e = open_engine(1, 1);
    gptps_dedup *dd = install(e, 0, ttl, flags);
    gptps_handle h = 0;
    gptps_dedup_counts k;
    g_clock = 0;
    g_re_dd = dd; g_re_kind = kind; g_re_pass = pass; g_re_done = 0;
    g_re_old = g_re_new = 0; g_re_how = GPTPS_DEDUP_NEW;
    CHECK(gptps_set_event_cb(e, resubmit_cb, NULL) == GPTPS_OK);
    CHECK(gptps_dedup_submit(dd, "again", task, NULL, 0, NULL, &h, NULL) == GPTPS_OK);
    if (cancel) CHECK(gptps_cancel(e, h) == GPTPS_OK);
    drain(e);
    CHECK(g_re_done && g_re_old == h);
    CHECK(g_re_how == want);
    CHECK((want == GPTPS_DEDUP_NEW) == (g_re_new != h));
    CHECK(get(&g_terminal) == (want == GPTPS_DEDUP_NEW ? 2 : 1));
    k = counts(dd);
    CHECK(k.in_flight == 0 && k.submitted == (want == GPTPS_DEDUP_NEW ? 2u : 1u));
    gptps_shutdown(e); gptps_dedup_close(dd);
}
/* The host's callback can outrun the submit too: the end is passed on while the submit
 * is still out. What is kept is that call's, not the later delivery to the observer -
 * here the engine's own event has not come at all when the submit returns. */
static gptps_status ended_before_return(void *u, const char *task, const void *p, size_t len,
                                        const gptps_submit_options *o, gptps_handle *h)
{
    gptps_status st = gptps_submit_ex((gptps *)u, task, p, len, o, h);
    gptps_event ev;
    memset(&ev, 0, sizeof ev);
    ev.struct_size = sizeof ev; ev.kind = GPTPS_EV_FINISHED; ev.handle = *h; ev.task_name = task;
    if (st == GPTPS_OK) { gptps_dedup_on_event(g_re_dd, &ev); gptps_dedup_on_event(g_re_dd, &ev); }
    return st;
}
static void test_on_event_outruns_submit(void)
{
    gptps *e = open_engine(1, 1);
    gptps_dedup_config c;
    gptps_handle h1 = 0, h2 = 0;
    gptps_dedup_outcome how;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.submit = ended_before_return; c.submit_user = e;
    g_re_dd = gptps_dedup_install(e, &c);
    CHECK(g_re_dd != NULL);
    CHECK(gptps_dedup_submit(g_re_dd, "fast", "ok", NULL, 0, NULL, &h1, &how) == GPTPS_OK);
    CHECK(counts(g_re_dd).in_flight == 0);
    CHECK(gptps_dedup_submit(g_re_dd, "fast", "ok", NULL, 0, NULL, &h2, &how) == GPTPS_OK);
    CHECK(how == GPTPS_DEDUP_NEW && h2 != h1);
    drain(e);
    gptps_shutdown(e); gptps_dedup_close(g_re_dd);
}
static void test_resubmit_from_callback(void)
{
    resubmit_on("ok",     GPTPS_EV_FINISHED,      0, 1, 0, 0, GPTPS_DEDUP_NEW);     /* was INFLIGHT: lost */
    resubmit_on("ok",     GPTPS_EV_FINISHED,      0, 1, 100, 0, GPTPS_DEDUP_RECENT);
    resubmit_on("fail",   GPTPS_EV_DEAD_LETTERED, 0, 1, 0, 0, GPTPS_DEDUP_NEW);
    /* what the engine has let go of needs no help */
    resubmit_on("fail",   GPTPS_EV_DEAD_LETTERED, 0, 0, 0, 0, GPTPS_DEDUP_NEW);
    resubmit_on("ok",     GPTPS_EV_FAILED,        1, 0, 0, 0, GPTPS_DEDUP_NEW);     /* a cancel */
    resubmit_on("fail",   GPTPS_EV_DEAD_LETTERED, 0, 1, 100, GPTPS_DEDUP_REMEMBER_FAILED, GPTPS_DEDUP_RECENT);
    /* an attempt or a snooze is not the end, passed on or not */
    resubmit_on("flaky",  GPTPS_EV_FAILED,        0, 1, 0, 0, GPTPS_DEDUP_INFLIGHT);
    resubmit_on("snooze", GPTPS_EV_SNOOZED,       0, 1, 0, 0, GPTPS_DEDUP_INFLIGHT);
    gptps_dedup_on_event(NULL, NULL);
}

/* THREADED: threads hammer four keys; the bodies check no key ever runs twice at
 * once, and at the end every key is free again. */
#if !defined(_WIN32)
#include <pthread.h>
typedef struct { gptps_dedup *dd; int coalesced; } th_arg;
static void *hammer(void *u)
{
    th_arg *a = (th_arg *)u;
    int i;
    for (i = 0; i < 2000; ++i) {
        unsigned char k = (unsigned char)(i % 4);
        char key[8];
        gptps_handle h;
        gptps_dedup_outcome how;
        gptps_status st;
        sprintf(key, "key%u", (unsigned)k);
        st = gptps_dedup_submit(a->dd, key, "keyed", &k, 1, NULL, &h, &how);
        if (st == GPTPS_OK && how != GPTPS_DEDUP_NEW) a->coalesced++;
        if (st != GPTPS_OK) CHECK(st == GPTPS_OK);
    }
    return NULL;
}
/* As the case below, with the settings changed all along. */
static void test_threaded_settings(void)
{
    static const char *const TTL[] = { "0", "1", "50", "18446744073709551615" };
    gptps *e = open_engine(0, 4);
    gptps_dedup *dd = gptps_dedup_install(e, NULL);
    pthread_t t[4];
    th_arg a[4];
    gptps_dedup_counts k;
    uint64_t deadline;
    int i;
    for (i = 0; i < 4; ++i) { a[i].dd = dd; a[i].coalesced = 0; pthread_create(&t[i], NULL, hammer, &a[i]); }
    for (i = 0; i < 4000; ++i) {
        CHECK(gptps_settings_set(e, "dedup.recent_ttl_ms", TTL[i % 4]) == GPTPS_OK);
        CHECK(gptps_settings_set(e, "dedup.remember_failed", i & 1 ? "true" : "false") == GPTPS_OK);
    }
    for (i = 0; i < 4; ++i) pthread_join(t[i], NULL);
    CHECK(gptps_settings_set(e, "dedup.recent_ttl_ms", "0") == GPTPS_OK);
    deadline = gptps_now_ms(NULL) + 20000;
    do k = counts(dd); while (k.in_flight != 0 && gptps_now_ms(NULL) < deadline);
    CHECK(k.in_flight == 0 && k.recent == 0);
    CHECK(get(&g_overlap) == 0);
    CHECK(k.submitted + k.coalesced + k.recent_hits == 8000);
    gptps_shutdown(e); gptps_dedup_close(dd);
}

static void test_threaded(void)
{
    gptps *e = open_engine(0, 4);
    gptps_dedup *dd = gptps_dedup_install(e, NULL);
    pthread_t t[4];
    th_arg a[4];
    gptps_dedup_counts k;
    uint64_t deadline;
    int i;

    {
        /* a service handle ends once per run: refused, and nothing stays */
        gptps_handle h; gptps_dedup_outcome how;
        CHECK(gptps_dedup_submit(dd, "v", "svc", NULL, 0, NULL, &h, &how) == GPTPS_E_INVAL);
        CHECK(gptps_dedup_lookup(dd, "v", NULL, NULL, NULL, NULL) == GPTPS_E_NOTFOUND);
    }
    for (i = 0; i < 4; ++i) { a[i].dd = dd; a[i].coalesced = 0; pthread_create(&t[i], NULL, hammer, &a[i]); }
    for (i = 0; i < 4; ++i) pthread_join(t[i], NULL);
    deadline = gptps_now_ms(NULL) + 20000;
    for (;;) {
        k = counts(dd);
        if ((k.in_flight == 0 && (unsigned long)get(&g_terminal) == k.submitted) ||
            gptps_now_ms(NULL) > deadline) break;
    }
    CHECK(k.in_flight == 0);
    CHECK(get(&g_overlap) == 0);
    CHECK(k.submitted + k.coalesced == 8000);
    CHECK((unsigned long)get(&g_terminal) == k.submitted);
    gptps_shutdown(e); gptps_dedup_close(dd);
}
#endif

int main(void)
{
    test_coalesce();
    test_recent();
    test_nonterminal();
    test_tag_and_refusals();
    test_bounds();
    test_race(0);
    test_race(80);
    test_resubmit_from_callback();
    test_on_event_outruns_submit();
    test_settings();
#if !defined(_WIN32)
    test_threaded();
    test_threaded_settings();
#endif
    if (fails) { printf("test_dedup: %d failure(s)\n", fails); return 1; }
    printf("test_dedup: OK\n");
    return 0;
}
