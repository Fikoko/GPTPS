/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_orch_dag.c - gptps_orch graphs: gate ids as dependencies, trigger rules, data
 * passing, failure propagation and cancel.
 *
 * Before gate ids a held gate had no handle, so A -> B -> C could not be declared up
 * front. Here a three-level graph is declared behind a latch and runs in order with
 * each level's result handed to the next; every trigger rule is checked against every
 * mix of outcomes (success, failure, a skipped parent) including the rules that decide
 * before all deps end; a failure runs down a chain as SKIPPED; and a cancelled gate -
 * waiting, or already submitted - resolves FAILED/E_CANCELLED for the gates after it.
 *
 * MANUAL mode: nothing runs unless this thread steps it, so every state is exact.
 * Portable.
 */
#include "gptps.h"
#include "gptps_orch.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static char run_log[256];   /* each emit run appends its payload, then '/' */

/* Echo the payload as the result, and log it: the order runs happened in, and what
 * a combine built. */
static gptps_status task_emit(gptps_ctx *ctx, void *ud)
{
    size_t n = 0, L = strlen(run_log);
    const char *p = (const char *)gptps_payload(ctx, &n);
    (void)ud;
    if (L + n + 2 < sizeof run_log) { memcpy(run_log + L, p, n); run_log[L + n] = '/'; run_log[L + n + 1] = '\0'; }
    return gptps_result_set(ctx, p, n);
}
static gptps_status task_fail(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_E_IO; }

static void reg(gptps *e, const char *n, gptps_run_fn f, uint64_t mem)
{
    gptps_task_def d; memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = n; d.run = f; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = mem;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = 0;
    d.default_policy.on_failure = GPTPS_ON_FAILURE_DEAD_LETTER;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static gptps *open_manual(void)
{
    gptps_config cfg; gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1; cfg.limits.max_memory_bytes = 64u << 20;
    cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (e) {
        reg(e, "emit", task_emit, 0);
        reg(e, "fail", task_fail, 0);
        reg(e, "huge", task_emit, (uint64_t)1 << 30);   /* never fits: refused for good */
    }
    return e;
}

static void step_all(gptps *e) { size_t r = 1; while (r) { r = 0; if (gptps_step(e, &r) != GPTPS_OK) break; } }

/* notes, as delivered */
#define MAXN 64
static gptps_orch_note notes[MAXN];
static int nnotes;
static void on_note(const gptps_orch_note *n, void *ud) { (void)ud; if (nnotes < MAXN) notes[nnotes++] = *n; }
static int note_count(gptps_handle id, gptps_orch_event_kind k)
{
    int i, c = 0;
    for (i = 0; i < nnotes; ++i) if (notes[i].id == id && notes[i].kind == k) ++c;
    return c;
}
static const gptps_orch_note *note_of(gptps_handle id, gptps_orch_event_kind k)
{
    int i;
    for (i = 0; i < nnotes; ++i) if (notes[i].id == id && notes[i].kind == k) return &notes[i];
    return NULL;
}

static gptps_orch_spec spec_of(const char *task, const char *payload, const gptps_handle *deps,
                               size_t ndeps, gptps_orch_trigger rule)
{
    gptps_orch_spec s; memset(&s, 0, sizeof s);
    s.struct_size = sizeof s; s.task = task;
    s.payload = payload; s.len = payload ? strlen(payload) : 0;
    s.deps = deps; s.ndeps = ndeps; s.trigger = rule;
    s.notify = on_note;
    return s;
}

static gptps_orch_state state_of(gptps_orch *o, gptps_handle id, gptps_orch_outcome *out, gptps_status *st)
{
    gptps_orch_state s = GPTPS_ORCH_GONE;
    CHECK(gptps_orch_gate_state(o, id, &s, NULL, out, st) == GPTPS_OK);
    return s;
}

/* "parent results, then '+', then my payload"; a cut result is marked with '~' */
static gptps_status combine_cat(const gptps_orch_parent *p, size_t n, const void *pl, size_t len,
                                void *out, size_t cap, size_t *out_len, void *ud)
{
    size_t i, k = 0;
    char *o = (char *)out;
    (void)ud;
    for (i = 0; i < n; ++i) {
        if (p[i].outcome != GPTPS_ORCH_SUCCESS) continue;
        if (k + p[i].result_len + 1 > cap) return GPTPS_E_INVAL;
        memcpy(o + k, p[i].result, p[i].result_len); k += p[i].result_len;
        if (p[i].full_len > p[i].result_len) o[k++] = '~';
    }
    if (k + 1 + len > cap) return GPTPS_E_INVAL;
    o[k++] = '+';
    memcpy(o + k, pl, len); k += len;
    *out_len = k;
    return GPTPS_OK;
}
static gptps_status combine_refuse(const gptps_orch_parent *p, size_t n, const void *pl, size_t len,
                                   void *out, size_t cap, size_t *out_len, void *ud)
{ (void)p; (void)n; (void)pl; (void)len; (void)out; (void)cap; (void)out_len; (void)ud; return GPTPS_E_BUDGET; }

/* 1) a three-level graph declared up front, results flowing down it */
static void check_dag(void)
{
    gptps *e = open_manual(); gptps_orch *o; gptps_orch_spec s;
    gptps_handle go = 0, a = 0, b = 0, c = 0, d = 0, bc[2], h = 0;
    gptps_orch_outcome out; gptps_status st;
    if (!e) return;
    o = gptps_orch_install(e);
    CHECK(o != NULL);
    run_log[0] = '\0'; nnotes = 0;

    CHECK(gptps_orch_latch(o, &go) == GPTPS_OK && GPTPS_ORCH_IS_ID(go));
    s = spec_of("emit", "a", &go, 1, GPTPS_ORCH_ALL_SUCCESS);  CHECK(gptps_orch_gate(o, &s, &a) == GPTPS_OK);
    s = spec_of("emit", "b", &a, 1, GPTPS_ORCH_ALL_SUCCESS);   CHECK(gptps_orch_gate(o, &s, &b) == GPTPS_OK);
    s = spec_of("emit", "c", &a, 1, GPTPS_ORCH_ALL_SUCCESS);   CHECK(gptps_orch_gate(o, &s, &c) == GPTPS_OK);
    bc[0] = b; bc[1] = c;
    s = spec_of("emit", "d", bc, 2, GPTPS_ORCH_ALL_SUCCESS);
    s.combine = combine_cat; s.capture_max = 8;
    CHECK(gptps_orch_gate(o, &s, &d) == GPTPS_OK);
    CHECK(a && b && c && d && a != b && GPTPS_ORCH_IS_ID(d));
    CHECK(gptps_orch_pending(o) == 5);                 /* the latch and four gates */
    step_all(e);
    CHECK(run_log[0] == '\0');                         /* nothing runs before the latch opens */
    CHECK(state_of(o, d, NULL, NULL) == GPTPS_ORCH_WAITING);

    CHECK(gptps_orch_open(o, go, GPTPS_OK) == GPTPS_OK);
    CHECK(gptps_orch_open(o, go, GPTPS_OK) == GPTPS_E_NOTFOUND);   /* opened once */
    CHECK(state_of(o, a, NULL, NULL) == GPTPS_ORCH_RUNNING);
    CHECK(gptps_orch_gate_state(o, a, NULL, &h, NULL, NULL) == GPTPS_OK && h != 0);
    CHECK(note_of(a, GPTPS_ORCH_EV_RELEASED) && note_of(a, GPTPS_ORCH_EV_RELEASED)->handle == h);
    step_all(e);
    /* level by level, siblings in creation order; D got B's and C's results */
    CHECK(strcmp(run_log, "a/b/c/bc+d/") == 0);
    if (strcmp(run_log, "a/b/c/bc+d/") != 0) printf("  run log: %s\n", run_log);
    CHECK(state_of(o, d, &out, &st) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SUCCESS && st == GPTPS_OK);
    CHECK(note_count(d, GPTPS_ORCH_EV_RELEASED) == 1 && note_count(d, GPTPS_ORCH_EV_RESOLVED) == 1);
    CHECK(note_count(go, GPTPS_ORCH_EV_RESOLVED) == 0);   /* a latch has no notify */
    CHECK(gptps_orch_pending(o) == 0);

    /* a capture is bounded: capture_max 1 keeps one byte and says it was cut */
    {
        gptps_handle l2 = 0, p = 0, q = 0;
        run_log[0] = '\0';
        CHECK(gptps_orch_latch(o, &l2) == GPTPS_OK);
        s = spec_of("emit", "long", &l2, 1, GPTPS_ORCH_ALL_DONE); CHECK(gptps_orch_gate(o, &s, &p) == GPTPS_OK);
        s = spec_of("emit", "q", &p, 1, GPTPS_ORCH_ALL_DONE);
        s.combine = combine_cat; s.capture_max = 1; s.combine_cap = 16;
        CHECK(gptps_orch_gate(o, &s, &q) == GPTPS_OK);
        CHECK(gptps_orch_open(o, l2, GPTPS_OK) == GPTPS_OK);
        step_all(e);
        CHECK(strcmp(run_log, "long/l~+q/") == 0);
        if (strcmp(run_log, "long/l~+q/") != 0) printf("  run log: %s\n", run_log);
    }
    /* a combine that refuses ends its gate FAILED with its status - and the gates
     * after it see a failure */
    {
        gptps_handle l3 = 0, r = 0, t = 0;
        CHECK(gptps_orch_latch(o, &l3) == GPTPS_OK);
        s = spec_of("emit", "r", &l3, 1, GPTPS_ORCH_ALL_DONE);
        s.combine = combine_refuse;
        CHECK(gptps_orch_gate(o, &s, &r) == GPTPS_OK);
        s = spec_of("emit", "t", &r, 1, GPTPS_ORCH_ANY_FAILED); CHECK(gptps_orch_gate(o, &s, &t) == GPTPS_OK);
        CHECK(gptps_orch_open(o, l3, GPTPS_OK) == GPTPS_OK);
        CHECK(state_of(o, r, &out, &st) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_FAILED && st == GPTPS_E_BUDGET);
        CHECK(state_of(o, t, NULL, NULL) == GPTPS_ORCH_RUNNING);   /* released in the same call */
        step_all(e);
    }

    gptps_shutdown(e);
    gptps_orch_close(o);
}

/* 2) every trigger rule against every mix of outcomes */
enum { F = 1, S = 2 };   /* expected: fired (ran, SUCCESS) or SKIPPED */
static void check_rules(void)
{
    /* columns: (ok, fail), (ok, ok), (fail, fail), (skipped, ok) */
    static const int want[7][4] = {
        /* ALL_DONE    */ { F, F, F, F },
        /* ALL_SUCCESS */ { S, F, S, S },
        /* ANY_FAILED  */ { F, S, F, S },
        /* ANY_DONE    */ { F, F, F, F },
        /* ANY_SUCCESS */ { F, F, S, F },
        /* NONE_FAILED */ { S, F, S, F },
        /* ALL_FAILED  */ { S, S, F, S }
    };
    int rule, mix;
    for (rule = 0; rule < 7; ++rule) {
        for (mix = 0; mix < 4; ++mix) {
            gptps *e = open_manual(); gptps_orch *o; gptps_orch_spec s;
            gptps_handle l1 = 0, l2 = 0, lf = 0, k = 0, g = 0, deps[2];
            gptps_orch_outcome out = (gptps_orch_outcome)0;
            gptps_orch_state stt;
            if (!e) return;
            o = gptps_orch_install(e);
            CHECK(gptps_orch_latch(o, &l1) == GPTPS_OK && gptps_orch_latch(o, &l2) == GPTPS_OK);
            deps[0] = l1; deps[1] = l2;
            if (mix == 3) {   /* a parent that was SKIPPED: ALL_SUCCESS behind a failure */
                CHECK(gptps_orch_latch(o, &lf) == GPTPS_OK);
                s = spec_of("emit", "k", &lf, 1, GPTPS_ORCH_ALL_SUCCESS);
                CHECK(gptps_orch_gate(o, &s, &k) == GPTPS_OK);
                CHECK(gptps_orch_open(o, lf, GPTPS_E_IO) == GPTPS_OK);
                CHECK(state_of(o, k, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SKIPPED);
                deps[0] = k;
                CHECK(gptps_orch_cancel(o, l1) == GPTPS_OK);   /* unused here */
            }
            s = spec_of("emit", "g", deps, 2, (gptps_orch_trigger)rule);
            CHECK(gptps_orch_gate(o, &s, &g) == GPTPS_OK);
            if (mix != 3) CHECK(gptps_orch_open(o, l1, (mix == 2) ? GPTPS_E_IO : GPTPS_OK) == GPTPS_OK);
            CHECK(gptps_orch_open(o, l2, (mix == 0 || mix == 2) ? GPTPS_E_IO : GPTPS_OK) == GPTPS_OK);
            step_all(e);
            stt = state_of(o, g, &out, NULL);
            CHECK(stt == GPTPS_ORCH_RESOLVED);
            if (want[rule][mix] == F) CHECK(out == GPTPS_ORCH_SUCCESS);
            else                      CHECK(out == GPTPS_ORCH_SKIPPED);
            if (stt != GPTPS_ORCH_RESOLVED || out != (want[rule][mix] == F ? GPTPS_ORCH_SUCCESS : GPTPS_ORCH_SKIPPED))
                printf("  rule %d mix %d: state %d outcome %d\n", rule, mix, (int)stt, (int)out);
            CHECK(gptps_orch_pending(o) == 0);
            gptps_shutdown(e);
            gptps_orch_close(o);
        }
    }

    /* rules decide as early as they can: one failed parent settles ANY_FAILED,
     * ALL_SUCCESS and NONE_FAILED while the other is still open */
    {
        gptps *e = open_manual(); gptps_orch *o; gptps_orch_spec s;
        gptps_handle l1 = 0, l2 = 0, af = 0, as = 0, nf = 0, ad = 0, deps[2];
        gptps_orch_outcome out;
        if (!e) return;
        o = gptps_orch_install(e);
        CHECK(gptps_orch_latch(o, &l1) == GPTPS_OK && gptps_orch_latch(o, &l2) == GPTPS_OK);
        deps[0] = l1; deps[1] = l2;
        s = spec_of("emit", "af", deps, 2, GPTPS_ORCH_ANY_FAILED);  CHECK(gptps_orch_gate(o, &s, &af) == GPTPS_OK);
        s = spec_of("emit", "as", deps, 2, GPTPS_ORCH_ALL_SUCCESS); CHECK(gptps_orch_gate(o, &s, &as) == GPTPS_OK);
        s = spec_of("emit", "nf", deps, 2, GPTPS_ORCH_NONE_FAILED); CHECK(gptps_orch_gate(o, &s, &nf) == GPTPS_OK);
        s = spec_of("emit", "ad", deps, 2, GPTPS_ORCH_ALL_DONE);    CHECK(gptps_orch_gate(o, &s, &ad) == GPTPS_OK);
        CHECK(gptps_orch_open(o, l1, GPTPS_E_IO) == GPTPS_OK);
        CHECK(state_of(o, af, NULL, NULL) == GPTPS_ORCH_RUNNING);
        CHECK(state_of(o, as, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SKIPPED);
        CHECK(state_of(o, nf, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SKIPPED);
        CHECK(state_of(o, ad, NULL, NULL) == GPTPS_ORCH_WAITING);
        CHECK(gptps_orch_pending(o) == 2);   /* ad and the l2 latch */
        CHECK(gptps_orch_open(o, l2, GPTPS_OK) == GPTPS_OK);
        step_all(e);
        CHECK(state_of(o, ad, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SUCCESS);
        /* no deps: ALL_* fire at once, ANY_* skip at once */
        s = spec_of("emit", "z", NULL, 0, GPTPS_ORCH_ALL_SUCCESS); CHECK(gptps_orch_gate(o, &s, &as) == GPTPS_OK);
        CHECK(state_of(o, as, NULL, NULL) == GPTPS_ORCH_RUNNING);
        s = spec_of("emit", "z", NULL, 0, GPTPS_ORCH_ANY_DONE);    CHECK(gptps_orch_gate(o, &s, &ad) == GPTPS_OK);
        CHECK(state_of(o, ad, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SKIPPED);
        /* the same dependency twice counts twice, and still resolves */
        CHECK(gptps_orch_latch(o, &l1) == GPTPS_OK);
        deps[0] = l1; deps[1] = l1;
        s = spec_of("emit", "dup", deps, 2, GPTPS_ORCH_ALL_SUCCESS); CHECK(gptps_orch_gate(o, &s, &as) == GPTPS_OK);
        CHECK(gptps_orch_open(o, l1, GPTPS_OK) == GPTPS_OK);
        CHECK(state_of(o, as, NULL, NULL) == GPTPS_ORCH_RUNNING);
        step_all(e);
        gptps_shutdown(e);
        gptps_orch_close(o);
    }
}

/* 3) a real failure running down a graph */
static void check_propagation(void)
{
    gptps *e = open_manual(); gptps_orch *o; gptps_orch_spec s;
    gptps_handle go = 0, a = 0, b = 0, c = 0, d = 0, f = 0, n = 0, h = 0, ah = 0;
    gptps_orch_outcome out; gptps_status st;
    if (!e) return;
    o = gptps_orch_install(e);
    run_log[0] = '\0'; nnotes = 0;
    CHECK(gptps_orch_latch(o, &go) == GPTPS_OK);
    s = spec_of("fail", NULL, &go, 1, GPTPS_ORCH_ALL_SUCCESS); CHECK(gptps_orch_gate(o, &s, &a) == GPTPS_OK);
    s = spec_of("emit", "b", &a, 1, GPTPS_ORCH_ALL_SUCCESS);  CHECK(gptps_orch_gate(o, &s, &b) == GPTPS_OK);
    s = spec_of("emit", "c", &b, 1, GPTPS_ORCH_ALL_SUCCESS);  CHECK(gptps_orch_gate(o, &s, &c) == GPTPS_OK);
    s = spec_of("emit", "d", &a, 1, GPTPS_ORCH_ANY_FAILED);   CHECK(gptps_orch_gate(o, &s, &d) == GPTPS_OK);
    s = spec_of("emit", "f", &b, 1, GPTPS_ORCH_ALL_DONE);     CHECK(gptps_orch_gate(o, &s, &f) == GPTPS_OK);
    s = spec_of("emit", "n", &b, 1, GPTPS_ORCH_NONE_FAILED);  CHECK(gptps_orch_gate(o, &s, &n) == GPTPS_OK);
    CHECK(gptps_orch_open(o, go, GPTPS_OK) == GPTPS_OK);
    CHECK(gptps_orch_gate_state(o, a, NULL, &ah, NULL, NULL) == GPTPS_OK && ah != 0);
    step_all(e);
    CHECK(state_of(o, a, &out, &st) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_FAILED && st == GPTPS_E_IO);
    CHECK(note_of(a, GPTPS_ORCH_EV_RESOLVED) && note_of(a, GPTPS_ORCH_EV_RESOLVED)->handle == ah);
    CHECK(state_of(o, b, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SKIPPED);
    CHECK(state_of(o, c, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SKIPPED);
    CHECK(note_of(c, GPTPS_ORCH_EV_RESOLVED) && note_of(c, GPTPS_ORCH_EV_RESOLVED)->handle == 0);
    CHECK(note_count(c, GPTPS_ORCH_EV_RELEASED) == 0);
    CHECK(state_of(o, d, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SUCCESS);
    CHECK(state_of(o, f, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SUCCESS);
    CHECK(state_of(o, n, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SUCCESS);
    CHECK(strcmp(run_log, "d/f/n/") == 0);
    if (strcmp(run_log, "d/f/n/") != 0) printf("  run log: %s\n", run_log);
    CHECK(gptps_orch_pending(o) == 0);

    /* gptps_orch_after takes a gate id too: held until the gate resolves, however */
    CHECK(gptps_orch_latch(o, &go) == GPTPS_OK);
    s = spec_of("fail", NULL, &go, 1, GPTPS_ORCH_ALL_DONE); CHECK(gptps_orch_gate(o, &s, &a) == GPTPS_OK);
    run_log[0] = '\0';
    CHECK(gptps_orch_after(o, "emit", "x", 1, &a, 1, &h) == GPTPS_OK && h == 0);
    CHECK(gptps_orch_pending(o) == 3);
    CHECK(gptps_orch_open(o, go, GPTPS_OK) == GPTPS_OK);
    step_all(e);
    CHECK(strcmp(run_log, "x/") == 0);
    CHECK(gptps_orch_pending(o) == 0);
    /* ...and a resolved one is submitted at once, its handle given back */
    CHECK(gptps_orch_after(o, "emit", "y", 1, &a, 1, &h) == GPTPS_OK && h != 0);
    step_all(e);

    gptps_shutdown(e);
    gptps_orch_close(o);
}

/* 4) cancel: a waiting gate, then a submitted one */
static void check_cancel(void)
{
    gptps *e = open_manual(); gptps_orch *o; gptps_orch_spec s;
    gptps_handle go = 0, x = 0, y = 0, z = 0, r = 0, r2 = 0;
    gptps_orch_outcome out; gptps_status st;
    if (!e) return;
    o = gptps_orch_install(e);
    run_log[0] = '\0'; nnotes = 0;
    CHECK(gptps_orch_latch(o, &go) == GPTPS_OK);
    s = spec_of("emit", "x", &go, 1, GPTPS_ORCH_ALL_SUCCESS); CHECK(gptps_orch_gate(o, &s, &x) == GPTPS_OK);
    s = spec_of("emit", "y", &x, 1, GPTPS_ORCH_ALL_SUCCESS);  CHECK(gptps_orch_gate(o, &s, &y) == GPTPS_OK);
    s = spec_of("emit", "z", &x, 1, GPTPS_ORCH_ALL_DONE);     CHECK(gptps_orch_gate(o, &s, &z) == GPTPS_OK);
    CHECK(gptps_orch_cancel(o, x) == GPTPS_OK);
    CHECK(gptps_orch_cancel(o, x) == GPTPS_E_NOTFOUND);       /* resolved already */
    CHECK(state_of(o, x, &out, &st) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_FAILED && st == GPTPS_E_CANCELLED);
    CHECK(state_of(o, y, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SKIPPED);
    CHECK(state_of(o, z, NULL, NULL) == GPTPS_ORCH_RUNNING);
    CHECK(note_count(x, GPTPS_ORCH_EV_RESOLVED) == 1 && note_count(x, GPTPS_ORCH_EV_RELEASED) == 0);

    /* a submitted gate is cancelled in the engine; its terminal event - emitted on
     * this very thread, as the item has not started - resolves it. The orchestrator
     * must not hold its lock across gptps_cancel, or this deadlocks. */
    s = spec_of("emit", "r", NULL, 0, GPTPS_ORCH_ALL_DONE); CHECK(gptps_orch_gate(o, &s, &r) == GPTPS_OK);
    CHECK(state_of(o, r, NULL, NULL) == GPTPS_ORCH_RUNNING);
    s = spec_of("emit", "r2", &r, 1, GPTPS_ORCH_ANY_FAILED); CHECK(gptps_orch_gate(o, &s, &r2) == GPTPS_OK);
    CHECK(gptps_orch_cancel(o, r) == GPTPS_OK);
    CHECK(state_of(o, r, &out, &st) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_FAILED && st == GPTPS_E_CANCELLED);
    CHECK(state_of(o, r2, NULL, NULL) == GPTPS_ORCH_RUNNING);
    step_all(e);
    CHECK(strcmp(run_log, "z/r2/") == 0);
    if (strcmp(run_log, "z/r2/") != 0) printf("  run log: %s\n", run_log);
    CHECK(gptps_orch_cancel(o, go) == GPTPS_OK);                                           /* a latch too */
    CHECK(gptps_orch_pending(o) == 0);
    gptps_shutdown(e);
    gptps_orch_close(o);
}

/* 5) what is refused: cycles (an id not yet issued), bad specs, forgotten ids;
 *    and transient refusals retried from the READY list */
static void check_refusals(void)
{
    gptps *e = open_manual(); gptps_orch *o; gptps_orch_spec s;
    gptps_handle go = 0, g = 0, g2 = 0, k = 0, future, dep = 0;
    gptps_orch_state stt;
    gptps_orch_outcome out; gptps_status st;
    char name[16];
    if (!e) return;
    o = gptps_orch_install(e);
    CHECK(gptps_orch_latch(o, &go) == GPTPS_OK);
    future = go + 1;                                   /* the next id: not issued yet */
    s = spec_of("emit", "c", &future, 1, GPTPS_ORCH_ALL_DONE);
    CHECK(gptps_orch_gate(o, &s, &g) == GPTPS_E_INVAL && g == 0);
    CHECK(gptps_orch_after(o, "emit", NULL, 0, &future, 1, NULL) == GPTPS_E_INVAL);
    future = GPTPS_ORCH_ID_BIT;                        /* number 0: never an id */
    CHECK(gptps_orch_gate(o, &s, &g) == GPTPS_E_INVAL);
    s = spec_of("emit", "c", &go, 1, (gptps_orch_trigger)7);
    CHECK(gptps_orch_gate(o, &s, &g) == GPTPS_E_INVAL);
    s = spec_of(NULL, NULL, &go, 1, GPTPS_ORCH_ALL_DONE);
    CHECK(gptps_orch_gate(o, &s, &g) == GPTPS_E_INVAL);
    s = spec_of("emit", "c", &go, 1, GPTPS_ORCH_ALL_DONE); s.struct_size = sizeof(size_t);
    CHECK(gptps_orch_gate(o, &s, &g) == GPTPS_E_INVAL);
    CHECK(gptps_orch_gate_state(o, 5, &stt, NULL, NULL, NULL) == GPTPS_E_INVAL);   /* not an id */
    CHECK(gptps_orch_open(o, 5, GPTPS_OK) == GPTPS_E_NOTFOUND);
    CHECK(gptps_orch_cancel(o, GPTPS_ORCH_ID_BIT | 99999u) == GPTPS_E_NOTFOUND);
    CHECK(gptps_orch_open(o, go, GPTPS_OK) == GPTPS_OK);
    /* resolved and remembered: a new gate sees its outcome; forgotten: refused, not
     * held forever as a forgotten engine handle is */
    s = spec_of("emit", "c", &go, 1, GPTPS_ORCH_ALL_SUCCESS);
    CHECK(gptps_orch_gate(o, &s, &g) == GPTPS_OK && state_of(o, g, NULL, NULL) == GPTPS_ORCH_RUNNING);
    step_all(e);
    CHECK(gptps_orch_prune(o) > 0);
    CHECK(gptps_orch_gate(o, &s, &g2) == GPTPS_E_NOTFOUND);
    CHECK(state_of(o, go, NULL, NULL) == GPTPS_ORCH_GONE);

    /* a transient refusal (type disabled): READY, retried on the next terminal event */
    CHECK(gptps_orch_latch(o, &go) == GPTPS_OK);
    s = spec_of("emit", "p", &go, 1, GPTPS_ORCH_ALL_DONE); CHECK(gptps_orch_gate(o, &s, &g) == GPTPS_OK);
    CHECK(gptps_set_task_enabled(e, "emit", 0) == GPTPS_OK);
    CHECK(gptps_orch_open(o, go, GPTPS_OK) == GPTPS_OK);
    CHECK(state_of(o, g, NULL, &st) == GPTPS_ORCH_READY);
    CHECK(gptps_orch_pending(o) == 1);
    CHECK(gptps_set_task_enabled(e, "emit", 1) == GPTPS_OK);
    CHECK(state_of(o, g, NULL, NULL) == GPTPS_ORCH_READY);    /* nothing has happened yet */
    CHECK(gptps_submit(e, "fail", NULL, 0, &dep) == GPTPS_OK);
    step_all(e);                                              /* its end is the retry */
    CHECK(state_of(o, g, &out, NULL) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_SUCCESS);

    /* a permanent refusal: abandoned, and the gates after it wait - until it is
     * discarded, which resolves it FAILED with the status it was refused with */
    CHECK(gptps_orch_latch(o, &go) == GPTPS_OK);
    s = spec_of("huge", "h", &go, 1, GPTPS_ORCH_ALL_DONE); CHECK(gptps_orch_gate(o, &s, &g) == GPTPS_OK);
    s = spec_of("emit", "k", &g, 1, GPTPS_ORCH_ANY_FAILED); CHECK(gptps_orch_gate(o, &s, &k) == GPTPS_OK);
    CHECK(gptps_orch_open(o, go, GPTPS_OK) == GPTPS_OK);
    CHECK(state_of(o, g, NULL, &st) == GPTPS_ORCH_ABANDONED && st == GPTPS_E_BUDGET);
    CHECK(gptps_orch_stalled(o) == 1);
    CHECK(gptps_orch_stalled_at(o, 0, name, sizeof name, &st) == GPTPS_OK && strcmp(name, "huge") == 0);
    CHECK(state_of(o, k, NULL, NULL) == GPTPS_ORCH_WAITING);
    CHECK(gptps_orch_discard_stalled(o) == 1);
    CHECK(state_of(o, g, &out, &st) == GPTPS_ORCH_RESOLVED && out == GPTPS_ORCH_FAILED && st == GPTPS_E_BUDGET);
    CHECK(state_of(o, k, NULL, NULL) == GPTPS_ORCH_RUNNING);
    CHECK(gptps_orch_stalled(o) == 0 && gptps_orch_pending(o) == 0);
    step_all(e);
    gptps_shutdown(e);
    gptps_orch_close(o);
}

int main(void)
{
    check_dag();
    check_rules();
    check_propagation();
    check_cancel();
    check_refusals();
    if (fails) { printf("%d orch dag check(s) FAILED\n", fails); return 1; }
    printf("all orch dag checks passed\n");
    return 0;
}
