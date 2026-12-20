/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_retry_backoff.c - addons/gptps_retry beyond exit codes: rules by status for any
 * exec kind, by attempt, with exponential backoff and seeded jitter, and its pending
 * verdicts kept in a hash table.
 *
 * It includes the add-on's source, so the unit cases can feed the observer and the
 * constraint exactly the events and admissions an engine would, and read the waits it
 * chose; the engine cases run real in-process bodies in MANUAL mode.
 *
 *  1) Unit: a growing wait - base, doubled, capped - per failed attempt.
 *  2) Unit: jitter. FULL stays in [0, w] and EQUAL in [w/2, w]; they spread; the same
 *     seed gives the same waits, another seed others.
 *  3) Unit: which rule. Task before every task, exit before status before any, the
 *     highest from_attempt not above the attempt; a FAILED / GPTPS_E_CANCELLED keeps
 *     no verdict.
 *  4) Unit: the hash table against a reference, through inserts, replacements,
 *     admissions, terminal events and growth, with the age order eviction keeps.
 *  5) Argument checks.
 *  6) Engine: an in-process body's status with a NEVER rule is dead-lettered after
 *     one run (GPTPS_E_DENIED), its retries unspent.
 *  7) Engine: the attempt-keyed "two quick retries, then never", and an exponential
 *     wait between runs that is at least what the rule says.
 */
#include "../addons/gptps_retry.c"
#include <stdio.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static gptps_retry *bare(void)
{
    gptps_retry *r = (gptps_retry *)calloc(1, sizeof *r);
    if (r) apx_mutex_init(&r->mu);
    return r;
}

/* Feed a FAILED of `attempt` with `status`; exit code `code` when code >= 0. */
static void failed(gptps_retry *r, gptps_handle h, const char *task, uint32_t attempt,
                   gptps_status status, long code)
{
    gptps_measure m;
    gptps_event ev;
    memset(&m, 0, sizeof m);
    m.name = GPTPS_M_EXIT_CODE; m.value = (uint64_t)(code < 0 ? 0 : code); m.unit = GPTPS_UNIT_CODE;
    m.kind = GPTPS_MEASURE_CURRENT; m.method = "test";
    memset(&ev, 0, sizeof ev);
    ev.struct_size = sizeof ev; ev.kind = GPTPS_EV_FAILED; ev.handle = h; ev.task_name = task;
    ev.attempt = attempt; ev.status = status;
    if (code >= 0) { ev.measures = &m; ev.n_measures = 1; }
    retry_obs(&ev, r);
}

static void terminal(gptps_retry *r, gptps_handle h)
{
    gptps_event ev;
    memset(&ev, 0, sizeof ev);
    ev.struct_size = sizeof ev; ev.kind = GPTPS_EV_DEAD_LETTERED; ev.handle = h; ev.task_name = "t";
    retry_obs(&ev, r);
}

/* Admit h at time `now`: the decision, and the wait a DEFER asked for. */
static gptps_admit_decision admit(gptps_retry *r, gptps_handle h, uint64_t now, uint32_t *after)
{
    gptps_constraint_input in;
    memset(&in, 0, sizeof in);
    in.struct_size = sizeof in; in.task_name = "t"; in.handle = h; in.now_ms = now;
    *after = 0;
    return retry_fn(&in, after, r);
}

/* The wait the add-on chose for h's retry (0 = none, NEVER = refused). Consumes it. */
static uint32_t wait_of(gptps_retry *r, gptps_handle h)
{
    uint32_t after;
    gptps_admit_decision d = admit(r, h, 1000, &after);
    if (d == GPTPS_DENY) return GPTPS_RETRY_NEVER;
    if (d == GPTPS_ADMIT) return 0;
    terminal(r, h);
    return after;
}

static gptps_retry_rule mk(const char *task, gptps_retry_match match, uint32_t wait)
{
    gptps_retry_rule x;
    memset(&x, 0, sizeof x);
    x.struct_size = sizeof x; x.task_name = task; x.match = match; x.wait_ms = wait;
    return x;
}

static void unit_backoff(void)
{
    gptps_retry *r = bare();
    gptps_retry_rule x = mk(NULL, GPTPS_RETRY_MATCH_ANY, 100);
    if (!r) { ++fails; return; }
    x.multiplier_pct = 200; x.max_wait_ms = 1000;
    CHECK(gptps_retry_set(r, &x) == GPTPS_OK);
    failed(r, 1, "t", 1, GPTPS_E_TASK, -1); CHECK(wait_of(r, 1) == 100);
    failed(r, 1, "t", 2, GPTPS_E_TASK, -1); CHECK(wait_of(r, 1) == 200);
    failed(r, 1, "t", 3, GPTPS_E_TASK, -1); CHECK(wait_of(r, 1) == 400);
    failed(r, 1, "t", 4, GPTPS_E_TASK, -1); CHECK(wait_of(r, 1) == 800);
    failed(r, 1, "t", 5, GPTPS_E_TASK, -1); CHECK(wait_of(r, 1) == 1000);        /* capped */
    failed(r, 1, "t", 4000000000u, GPTPS_E_TASK, -1); CHECK(wait_of(r, 1) == 1000); /* and fast */
    /* 150% rounds up: 1 ms still grows */
    x.wait_ms = 1; x.multiplier_pct = 150; x.max_wait_ms = 0;
    CHECK(gptps_retry_set(r, &x) == GPTPS_OK);                                  /* replaces */
    failed(r, 1, "t", 2, GPTPS_E_TASK, -1); CHECK(wait_of(r, 1) == 2);
    /* no cap: saturates below NEVER, never wraps into it */
    failed(r, 1, "t", 4000000000u, GPTPS_E_TASK, -1); CHECK(wait_of(r, 1) == 0xFFFFFFFEu);
    /* a rule's growth counts from its own from_attempt */
    x.wait_ms = 10; x.multiplier_pct = 300; x.from_attempt = 3;
    CHECK(gptps_retry_set(r, &x) == GPTPS_OK);
    failed(r, 1, "t", 3, GPTPS_E_TASK, -1); CHECK(wait_of(r, 1) == 10);
    failed(r, 1, "t", 4, GPTPS_E_TASK, -1); CHECK(wait_of(r, 1) == 30);
    gptps_retry_close(r);
}

static void unit_jitter(void)
{
    enum { N = 400 };
    static uint32_t a[N], b[N];
    gptps_retry *r = bare();
    gptps_retry_rule x = mk("full", GPTPS_RETRY_MATCH_ANY, 1000);
    uint32_t lo = 0xFFFFFFFFu, hi = 0, w;
    int i, differ = 0, zero_seen = 0;
    if (!r) { ++fails; return; }
    x.jitter = GPTPS_RETRY_JITTER_FULL;
    CHECK(gptps_retry_set(r, &x) == GPTPS_OK);
    x = mk("equal", GPTPS_RETRY_MATCH_ANY, 1000); x.jitter = GPTPS_RETRY_JITTER_EQUAL;
    CHECK(gptps_retry_set(r, &x) == GPTPS_OK);

    gptps_retry_seed(r, 42);
    for (i = 0; i < N; ++i) {
        failed(r, 7, "full", 1, GPTPS_E_TASK, -1);
        a[i] = wait_of(r, 7);                  /* a draw of 0 is "as the policy says" */
        if (!a[i]) zero_seen = 1;
        CHECK(a[i] <= 1000);
        if (a[i] < lo) lo = a[i];
        if (a[i] > hi) hi = a[i];
    }
    (void)zero_seen;
    CHECK(lo < 100 && hi > 900);               /* it spreads over the range */
    gptps_retry_seed(r, 42);                   /* same seed: same waits */
    for (i = 0; i < N; ++i) { failed(r, 7, "full", 1, GPTPS_E_TASK, -1); b[i] = wait_of(r, 7); }
    CHECK(memcmp(a, b, sizeof a) == 0);
    gptps_retry_seed(r, 43);                   /* another seed: others */
    for (i = 0; i < N; ++i) {
        failed(r, 7, "full", 1, GPTPS_E_TASK, -1);
        if (wait_of(r, 7) != a[i]) ++differ;
    }
    CHECK(differ > N / 2);

    lo = 0xFFFFFFFFu; hi = 0;
    for (i = 0; i < N; ++i) {
        failed(r, 8, "equal", 1, GPTPS_E_TASK, -1);
        w = wait_of(r, 8);
        if (w < lo) lo = w;
        if (w > hi) hi = w;
    }
    CHECK(lo >= 500 && hi <= 1000);            /* never less than half */
    CHECK(lo < 600 && hi > 900);
    gptps_retry_seed(NULL, 1);                 /* a no-op */
    gptps_retry_close(r);
}

static void unit_precedence(void)
{
    gptps_retry *r = bare();
    gptps_retry_rule x;
    if (!r) { ++fails; return; }
    x = mk(NULL, GPTPS_RETRY_MATCH_ANY, 1);               CHECK(gptps_retry_set(r, &x) == GPTPS_OK);
    CHECK(gptps_retry_on_status(r, NULL, GPTPS_E_IO, 2) == GPTPS_OK);
    CHECK(gptps_retry_on_exit(r, NULL, 5, 3) == GPTPS_OK);
    x = mk("own", GPTPS_RETRY_MATCH_ANY, 4);              CHECK(gptps_retry_set(r, &x) == GPTPS_OK);
    x = mk(NULL, GPTPS_RETRY_MATCH_STATUS, GPTPS_RETRY_NEVER);
    x.status = GPTPS_E_IO; x.from_attempt = 3;            CHECK(gptps_retry_set(r, &x) == GPTPS_OK);

    failed(r, 1, "t", 1, GPTPS_E_TASK, -1);   CHECK(wait_of(r, 1) == 1);   /* any */
    failed(r, 1, "t", 1, GPTPS_E_IO, -1);     CHECK(wait_of(r, 1) == 2);   /* status over any */
    failed(r, 1, "t", 1, GPTPS_E_IO, 5);      CHECK(wait_of(r, 1) == 3);   /* exit over status */
    failed(r, 1, "t", 1, GPTPS_E_IO, 6);      CHECK(wait_of(r, 1) == 2);   /* another code: status */
    failed(r, 1, "own", 1, GPTPS_E_IO, 5);    CHECK(wait_of(r, 1) == 4);   /* its own task first */
    failed(r, 1, "t", 2, GPTPS_E_IO, -1);     CHECK(wait_of(r, 1) == 2);   /* from 3: not yet */
    failed(r, 1, "t", 3, GPTPS_E_IO, -1);     CHECK(wait_of(r, 1) == GPTPS_RETRY_NEVER);
    failed(r, 1, "t", 9, GPTPS_E_IO, -1);     CHECK(wait_of(r, 1) == GPTPS_RETRY_NEVER);
    /* a cancel closes the handle: no verdict is kept for it, and an older one goes */
    failed(r, 2, "t", 1, GPTPS_E_TASK, -1);
    failed(r, 2, "t", 2, GPTPS_E_CANCELLED, -1);
    CHECK(r->npend == 0);
    CHECK(wait_of(r, 2) == 0);
    /* a rule's wait of 0 forgets an earlier verdict: this failure has none */
    CHECK(gptps_retry_on_status(r, NULL, GPTPS_E_TIMEOUT, 0) == GPTPS_OK);
    failed(r, 3, "t", 1, GPTPS_E_TASK, -1);
    failed(r, 3, "t", 2, GPTPS_E_TIMEOUT, -1);
    CHECK(wait_of(r, 3) == 0);
    gptps_retry_close(r);
}

/* 4) the table against a plain array, with a small LCG for the operations */
static void unit_table(void)
{
    enum { H = 6000 };
    static uint32_t ref[H + 1];        /* the wait each handle should hold; 0 = none */
    static uint64_t age[H + 1];        /* when it was stored, for "oldest" */
    gptps_retry *r = bare();
    uint64_t lcg = 12345, clock = 0;
    long op;
    gptps_handle h;
    if (!r) { ++fails; return; }
    CHECK(gptps_retry_on_status(r, NULL, GPTPS_E_TASK, 77) == GPTPS_OK);
    CHECK(gptps_retry_on_status(r, NULL, GPTPS_E_IO, GPTPS_RETRY_NEVER) == GPTPS_OK);
    /* failures three times as often as admissions plus terminal events, so the live
     * set climbs past MAX_PENDING and eviction is exercised along with growth */
    for (op = 0; op < 40000; ++op) {
        unsigned k;
        lcg = lcg * 6364136223846793005ull + 1442695040888963407ull;
        k = (unsigned)(lcg >> 33);
        h = 1 + (gptps_handle)(k % H);
        switch ((lcg >> 20) % 8) {
        case 0: case 1: case 3: case 4: case 5: case 6: {        /* a failure */
            int io = (int)((lcg >> 25) & 1);
            uint64_t before = r->forgotten;
            failed(r, h, "t", 1, io ? GPTPS_E_IO : GPTPS_E_TASK, -1);
            ref[h] = io ? GPTPS_RETRY_NEVER : 77;
            age[h] = ++clock;
            if (r->forgotten != before) {
                /* the table forgot its oldest to make room: so does the reference */
                size_t i, old = 0;
                for (i = 1; i <= H; ++i) if (ref[i] && (!old || age[i] < age[old])) old = i;
                ref[old] = 0;
            }
            break;
        }
        case 2:                                                  /* its admission */
            CHECK(wait_of(r, h) == ref[h]);
            ref[h] = 0;
            break;
        default:                                                 /* its terminal event (7) */
            terminal(r, h);
            ref[h] = 0;
            break;
        }
    }
    CHECK(r->forgotten > 0);                  /* it was full, and evicted */
    CHECK(r->cappend == MAX_PENDING);
    {
        size_t live = 0, i;
        for (i = 1; i <= H; ++i) if (ref[i]) ++live;
        CHECK(live == r->npend);
        for (i = 1; i <= H; ++i) CHECK(wait_of(r, (gptps_handle)i) == ref[i]);
        CHECK(r->npend == 0);
    }
    gptps_retry_close(r);
}

static void unit_args(void)
{
    gptps_retry *r = bare();
    gptps_retry_rule x;
    char longname[200];
    if (!r) { ++fails; return; }
    x = mk(NULL, GPTPS_RETRY_MATCH_ANY, 1);
    CHECK(gptps_retry_set(NULL, &x) == GPTPS_E_INVAL);
    CHECK(gptps_retry_set(r, NULL) == GPTPS_E_INVAL);
    x.struct_size = sizeof(size_t);                       CHECK(gptps_retry_set(r, &x) == GPTPS_E_INVAL);
    x = mk(NULL, (gptps_retry_match)9, 1);                CHECK(gptps_retry_set(r, &x) == GPTPS_E_INVAL);
    x = mk(NULL, GPTPS_RETRY_MATCH_ANY, 1); x.jitter = (gptps_retry_jitter)7;
    CHECK(gptps_retry_set(r, &x) == GPTPS_E_INVAL);
    x = mk(NULL, GPTPS_RETRY_MATCH_ANY, 1); x.multiplier_pct = 50;
    CHECK(gptps_retry_set(r, &x) == GPTPS_E_INVAL);
    x.multiplier_pct = 100;                               CHECK(gptps_retry_set(r, &x) == GPTPS_OK);
    CHECK(gptps_retry_on_status(r, NULL, GPTPS_OK, 1) == GPTPS_E_INVAL);
    CHECK(gptps_retry_on_status(r, NULL, GPTPS_E_CANCELLED, 1) == GPTPS_E_INVAL);
    CHECK(gptps_retry_on_status(NULL, NULL, GPTPS_E_IO, 1) == GPTPS_E_INVAL);
    memset(longname, 'x', sizeof longname - 1); longname[sizeof longname - 1] = 0;
    CHECK(gptps_retry_on_status(r, longname, GPTPS_E_IO, 1) == GPTPS_E_INVAL);
    CHECK(r->nrules == 1);
    gptps_retry_close(r);
}

/* ---- the engine cases ----------------------------------------------------------- */

enum { T_FINAL, T_QUICK, T_EXP, T_N };
static const char *const NAMES[T_N] = { "final", "quick", "exp" };
static int          g_runs[T_N], g_terminal;
static uint64_t     g_start[T_N][8];
static gptps_status g_dl_status[T_N];

static int idx(const char *name)
{
    int i;
    for (i = 0; i < T_N; ++i) if (name && strcmp(name, NAMES[i]) == 0) return i;
    return -1;
}

static void on_ev(const gptps_event *ev, void *ud)
{
    int i = idx(ev->task_name);
    (void)ud;
    if (i < 0) return;
    if (ev->kind == GPTPS_EV_STARTED) {
        if (g_runs[i] < 8) g_start[i][g_runs[i]] = ev->ts_ms;
        ++g_runs[i];
    }
    if (ev->kind == GPTPS_EV_DEAD_LETTERED || ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DROPPED)
        ++g_terminal;
}

static void on_dl(const gptps_dead_letter *dl, void *ud)
{
    int i = idx(dl->task_name);
    (void)ud;
    if (i >= 0) g_dl_status[i] = dl->status;
}

/* "final" fails as bad input, the others as an upstream hiccup */
static gptps_status body(gptps_ctx *ctx, void *ud)
{
    (void)ctx;
    return ud ? GPTPS_E_INVAL : GPTPS_E_IO;
}

static void reg(gptps *e, const char *name, int final, uint32_t retries)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = body; d.user_data = final ? (void *)name : NULL;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = retries;   /* backoff 0: this add-on's wait is all of it */
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static void engine_cases(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_retry *r = NULL;
    gptps_retry_rule x;
    uint64_t t0;
    int i;

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) { ++fails; return; }
    CHECK(gptps_set_event_cb(e, on_ev, NULL) == GPTPS_OK);
    reg(e, "final", 1, 5);
    reg(e, "quick", 0, 6);
    reg(e, "exp", 0, 3);

    CHECK(gptps_retry_install(e, &r) == GPTPS_OK && r != NULL);
    /* 6) bad input is final, for every task and exec kind */
    CHECK(gptps_retry_on_status(r, NULL, GPTPS_E_INVAL, GPTPS_RETRY_NEVER) == GPTPS_OK);
    /* 7) "quick": two retries 5 ms apart, then never */
    x = mk("quick", GPTPS_RETRY_MATCH_STATUS, 5); x.status = GPTPS_E_IO;
    CHECK(gptps_retry_set(r, &x) == GPTPS_OK);
    x.from_attempt = 3; x.wait_ms = GPTPS_RETRY_NEVER;
    CHECK(gptps_retry_set(r, &x) == GPTPS_OK);
    /*    "exp": 20 ms, 40, 80 */
    x = mk("exp", GPTPS_RETRY_MATCH_ANY, 20); x.multiplier_pct = 200; x.max_wait_ms = 80;
    CHECK(gptps_retry_set(r, &x) == GPTPS_OK);

    for (i = 0; i < T_N; ++i) CHECK(gptps_submit(e, NAMES[i], NULL, 0, NULL) == GPTPS_OK);
    t0 = gptps_now_ms(NULL);
    while (g_terminal < T_N && gptps_now_ms(NULL) - t0 < 20000) {
        size_t n;
        gptps_step(e, &n);        /* 0 while a retry is held: keep stepping */
    }
    CHECK(g_terminal == T_N);
    CHECK(gptps_dead_letter_drain(e, on_dl, NULL) == T_N);

    CHECK(g_runs[T_FINAL] == 1 && g_dl_status[T_FINAL] == GPTPS_E_DENIED);
    CHECK(g_runs[T_QUICK] == 3 && g_dl_status[T_QUICK] == GPTPS_E_DENIED);
    CHECK(g_start[T_QUICK][1] - g_start[T_QUICK][0] >= 5);
    CHECK(g_runs[T_EXP] == 4 && g_dl_status[T_EXP] == GPTPS_E_IO);
    CHECK(g_start[T_EXP][1] - g_start[T_EXP][0] >= 20);
    CHECK(g_start[T_EXP][2] - g_start[T_EXP][1] >= 40);
    CHECK(g_start[T_EXP][3] - g_start[T_EXP][2] >= 80);
    CHECK(gptps_retry_refused(r) == 2);
    CHECK(gptps_retry_delayed(r) == 5);       /* quick 2, exp 3 */
    CHECK(gptps_retry_forgotten(r) == 0);
    CHECK(r->npend == 0);                     /* nothing left behind */

    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_retry_close(r);
}

int main(void)
{
    unit_backoff();
    unit_jitter();
    unit_precedence();
    unit_table();
    unit_args();
    engine_cases();
    if (fails) { printf("%d retry-backoff check(s) FAILED\n", fails); return 1; }
    printf("retry backoff: all checks passed\n");
    return 0;
}
