/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_admission_memo.c - the admission memo ("the admission memo" in src/engine.c),
 * white-box.
 *
 * When a pass proves nothing in intake fits, the engine remembers it and skips the
 * walk until something changes what fits. A change it failed to notice would leave
 * admission stalled behind a stale "nothing fits" - work queued, budget free, nothing
 * admitted, for ever. So this drives an engine into that state and then makes each
 * change on the memo's list, one by one, and requires the next step to act on it:
 *
 *   a completion (the release), a cancel of the holder, a removal of its type,
 *   limits.max_memory_bytes raised, a resource re-budgeted (by the API and by its
 *   setting), a type's resource cost lowered (by the API and by its setting), an
 *   arrival that fits, a dispatch resume, a constraint's DEFER coming back, a budget
 *   cut that strands queued work (dead-lettered GPTPS_E_BUDGET, not hidden), and a
 *   stranded item arriving from `delayed` while the memo stands.
 *
 * And the things that must NOT disturb it: a new resource, a scheduler installed,
 * arrivals that do not fit - the walk is still skipped (no pass over intake).
 *
 * After every step counts_verify re-proves the memo by the walk (adm_check, compiled
 * in by GPTPS_COUNTS_CHECK, as tests/test_counts.c does): whenever the memo says
 * nothing fits, nothing may. A random leg then mixes all of these under tight budgets.
 *
 * THREADED: a producer outrunning an engine saturated by slots, and then by memory,
 * must not wake the dispatcher once per submit (e->passes counts its passes), and
 * every item must still complete once the saturation ends - no wake was lost.
 *
 * It includes engine.c directly, as tests/test_counts.c does.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#define GPTPS_COUNTS_CHECK 1
#include "../src/engine.c"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#if defined(_WIN32)
#  include <windows.h>
#endif

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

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

#define BUDGET 100u

/* --- event tally ---------------------------------------------------------- */
static int g_finished, g_dead_budget, g_terminal;

static void on_event(const gptps_event *ev, void *ud)
{
    (void)ud;
    if (ev->kind == GPTPS_EV_FINISHED) __atomic_add_fetch(&g_finished, 1, __ATOMIC_SEQ_CST);
    if (ev->kind == GPTPS_EV_DEAD_LETTERED && ev->status == GPTPS_E_BUDGET)
        __atomic_add_fetch(&g_dead_budget, 1, __ATOMIC_SEQ_CST);
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DEAD_LETTERED ||
        ev->kind == GPTPS_EV_DROPPED || (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED))
        __atomic_add_fetch(&g_terminal, 1, __ATOMIC_SEQ_CST);
}

/* --- bodies --------------------------------------------------------------- */
#define MAXTOK 64
static gptps_completion g_tok[MAXTOK];
static int              g_ntok;

static gptps_status noop(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

/* holds what it was admitted with until the test completes it */
static gptps_status hold(gptps_ctx *c, void *u)
{
    (void)u;
    if (g_ntok >= MAXTOK || gptps_complete_later(c, &g_tok[g_ntok]) != GPTPS_OK) return GPTPS_E_TASK;
    g_ntok += 1;
    return GPTPS_PENDING;
}

/* THREADED: runs until g_release */
static int g_release, g_started;
static gptps_status block(gptps_ctx *c, void *u)
{
    (void)c; (void)u;
    __atomic_add_fetch(&g_started, 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&g_release, __ATOMIC_SEQ_CST)) sleep_ms(1);
    return GPTPS_OK;
}

/* DEFERs type "dd" once per handle (well: while g_defer is set) */
static int g_defer;
static gptps_admit_decision defer_dd(const gptps_constraint_input *in, uint32_t *retry_after, void *u)
{
    (void)u;
    if (g_defer && strcmp(in->task_name, "dd") == 0) { *retry_after = 20; return GPTPS_DEFER; }
    return GPTPS_ADMIT;
}

static int64_t sched_neg(const gptps_sched_input *in, void *u) { (void)u; return -(int64_t)in->handle; }

/* --- helpers -------------------------------------------------------------- */
static int reg(gptps *e, const char *name, gptps_run_fn fn, uint64_t mem)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_cost.mem_bytes = mem;
    d.default_policy.struct_size = sizeof d.default_policy;
    return gptps_register_task(e, &d) == GPTPS_OK;
}

static gptps *memo_open(gptps_run_mode mode, unsigned conc, uint64_t budget)
{
    gptps_config cfg;
    gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc;
    cfg.limits.max_memory_bytes = budget;
    cfg.mode = mode;
    cfg.shutdown_grace_ms = 2000;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK || !e) { ++fails; return NULL; }
    CHECK(gptps_register_observer(e, on_event, NULL) == GPTPS_OK);
    g_finished = g_dead_budget = g_terminal = 0;
    g_ntok = 0;
    return e;
}

/* the walk agrees with the memo */
static void memo_verify(gptps *e, const char *where)
{
    unsigned bad;
    gptps_mutex_lock(e->m);
    bad = counts_verify(e);
    gptps_mutex_unlock(e->m);
    if (bad) { printf("FAIL %s: %u disagreement(s) with the walk (admission memo or counts)\n", where, bad); ++fails; }
}

static size_t mstep(gptps *e, const char *where)
{
    size_t ran = 0;
    CHECK(gptps_step(e, &ran) == GPTPS_OK);
    memo_verify(e, where);
    return ran;
}

static int memo_blocked(gptps *e)
{
    int b;
    gptps_mutex_lock(e->m);
    b = adm_none_fits(e);
    gptps_mutex_unlock(e->m);
    return b;
}

static unsigned long passes(gptps *e)
{
    unsigned long n;
    gptps_mutex_lock(e->m);
    n = e->passes;
    gptps_mutex_unlock(e->m);
    return n;
}

static void sub(gptps *e, const char *name, gptps_handle *h)
{
    CHECK(gptps_submit(e, name, NULL, 0, h) == GPTPS_OK);
}

/* An engine whose "h" holds 60 of the 100 (pending) and whose three "w" need 50 each:
 * nothing fits, and the memo says so. Type "g" (mem 0, one "gpu" of a budget of 1)
 * holds the gpu the same way and "x" (mem 0, one gpu) waits for it. */
static gptps *blocked(const char *what)
{
    gptps *e = memo_open(GPTPS_RUN_MANUAL, 8, BUDGET);
    int i;
    if (!e) return NULL;
    CHECK(reg(e, "h", hold, 60) && reg(e, "w", noop, 50) && reg(e, "s", noop, 10) &&
          reg(e, "big", noop, 80) && reg(e, "g", hold, 0) && reg(e, "x", noop, 0) &&
          reg(e, "p", noop, 10) && reg(e, "dd", noop, 10));
    CHECK(gptps_define_resource(e, "gpu", 1) == GPTPS_OK);
    CHECK(gptps_set_task_resource_cost(e, "g", "gpu", 1) == GPTPS_OK);
    CHECK(gptps_set_task_resource_cost(e, "x", "gpu", 1) == GPTPS_OK);
    sub(e, "h", NULL); sub(e, "g", NULL);
    CHECK(mstep(e, what) == 2 && g_ntok == 2);           /* both pending, holding */
    for (i = 0; i < 3; ++i) sub(e, "w", NULL);
    sub(e, "x", NULL);
    CHECK(mstep(e, what) == 0);
    if (!memo_blocked(e)) { printf("FAIL %s: the memo did not take\n", what); ++fails; }
    return e;
}

static void finish(gptps *e)
{
    int i;
    for (i = 0; i < g_ntok; ++i) (void)gptps_complete(e, g_tok[i], GPTPS_OK, NULL, 0);
    gptps_shutdown(e);
}

/* --- the scripted events (MANUAL) ---------------------------------------- */
static void events(void)
{
    gptps *e;
    gptps_handle hh = 0;

    /* release: the holder completes, two "w" fit in its place */
    if ((e = blocked("release")) != NULL) {
        CHECK(gptps_complete(e, g_tok[0], GPTPS_OK, NULL, 0) == GPTPS_OK);
        CHECK(mstep(e, "release") == 2);
        finish(e);
    }
    /* the holder cancelled while pending */
    if ((e = blocked("cancel")) != NULL) {
        {   gptps_item *it;
            gptps_mutex_lock(e->m);
            for (it = e->pending.head; it && strcmp(it->reg->name, "h") != 0; it = it->next) { }
            hh = it ? it->handle : 0;
            gptps_mutex_unlock(e->m);
        }
        CHECK(hh && gptps_cancel(e, hh) == GPTPS_OK);
        CHECK(mstep(e, "cancel") == 2);
        finish(e);
    }
    /* its type removed (CANCEL ends the pending attempt and gives back its memory) */
    if ((e = blocked("remove")) != NULL) {
        CHECK(gptps_unregister_task(e, "h", GPTPS_REMOVE_CANCEL) == GPTPS_OK);
        CHECK(mstep(e, "remove") == 2);
        finish(e);
    }
    /* limits.max_memory_bytes raised */
    if ((e = blocked("max_memory")) != NULL) {
        CHECK(gptps_settings_set(e, "limits.max_memory_bytes", "160") == GPTPS_OK);
        CHECK(mstep(e, "max_memory") == 2);
        finish(e);
    }
    /* a resource re-budgeted, by the API and by its setting */
    if ((e = blocked("rebudget")) != NULL) {
        CHECK(gptps_define_resource(e, "gpu", 2) == GPTPS_OK);
        CHECK(mstep(e, "rebudget") == 1);
        finish(e);
    }
    if ((e = blocked("rebudget setting")) != NULL) {
        CHECK(gptps_settings_set(e, "resources.gpu", "2") == GPTPS_OK);
        CHECK(mstep(e, "rebudget setting") == 1);
        finish(e);
    }
    /* a type's resource cost lowered, by the API and by its setting */
    if ((e = blocked("cost")) != NULL) {
        CHECK(gptps_set_task_resource_cost(e, "x", "gpu", 0) == GPTPS_OK);
        CHECK(mstep(e, "cost") == 1);
        finish(e);
    }
    if ((e = blocked("cost setting")) != NULL) {
        CHECK(gptps_settings_set(e, "tasks.x.resources.gpu", "0") == GPTPS_OK);
        CHECK(mstep(e, "cost setting") == 1);
        finish(e);
    }
    /* an arrival that fits (10 beside the 60) runs; one that does not leaves the memo */
    if ((e = blocked("arrival")) != NULL) {
        sub(e, "w", NULL);
        CHECK(memo_blocked(e));
        sub(e, "s", NULL);
        CHECK(!memo_blocked(e));
        CHECK(mstep(e, "arrival") == 1);
        CHECK(memo_blocked(e));                        /* and it is back */
        CHECK(g_finished == 1);
        finish(e);
    }
    /* a dispatch resume: "p" waited in its type's held list, not in intake */
    if ((e = blocked("resume")) != NULL) {
        CHECK(gptps_set_task_dispatch_paused(e, "p", 1) == GPTPS_OK);
        sub(e, "p", NULL);
        CHECK(mstep(e, "pause") == 0);
        CHECK(gptps_set_task_dispatch_paused(e, "p", 0) == GPTPS_OK);
        CHECK(mstep(e, "resume") == 1);
        finish(e);
    }
    /* a constraint's DEFER coming back through `delayed` */
    if ((e = blocked("defer")) != NULL) {
        uint64_t t0;
        CHECK(gptps_register_constraint(e, defer_dd, NULL) == GPTPS_OK);
        g_defer = 1;
        sub(e, "dd", NULL);
        CHECK(mstep(e, "defer") == 0);
        CHECK(memo_blocked(e));
        g_defer = 0;
        t0 = gptps_now_ms(NULL);
        while (gptps_now_ms(NULL) < t0 + 40) sleep_ms(5);
        CHECK(mstep(e, "defer back") == 1);
        finish(e);
    }
    /* a budget cut that strands the queued "w": dead-lettered, not hidden by the memo */
    if ((e = blocked("strand")) != NULL) {
        CHECK(gptps_settings_set(e, "limits.max_memory_bytes", "40") == GPTPS_OK);
        (void)mstep(e, "strand");
        CHECK(g_dead_budget == 3);
        finish(e);
    }
    /* a stranded item arriving from `delayed` while the memo stands: "big" (80) is
     * parked by a constraint while the budget is 100, the budget is cut to 70 - "w"
     * (50) still could fit one day, so the memo is taken again - and when "big" comes
     * back it can never fit: the memo must not hide it from the walk. */
    if ((e = blocked("strand arrival")) != NULL) {
        uint64_t t_sub, t_due;
        gptps_submit_ext xo;
        memset(&xo, 0, sizeof xo);
        xo.base.struct_size = sizeof xo; xo.base.flags = GPTPS_SUBMIT_NOT_BEFORE;
        xo.not_before_in_ms = 100;
        t_sub = gptps_now_ms(NULL);                   /* before: "big" is due no earlier than t_sub + 100 */
        CHECK(gptps_submit_ex(e, "big", NULL, 0, &xo.base, NULL) == GPTPS_OK);
        t_due = gptps_now_ms(NULL) + 100;             /* after: and no later than t_due */
        CHECK(gptps_settings_set(e, "limits.max_memory_bytes", "70") == GPTPS_OK);
        CHECK(mstep(e, "cut") == 0);
        /* "big" is still parked only if the step ran before it was due. A thread held
         * off the CPU past that (a loaded runner) has the step take it in already and
         * dead-letter it - the walk saw it, which is the point, and mstep's memo_verify
         * held the memo to the walk either way. So this is checked when the clock,
         * read after the step, shows it ran in time, and not otherwise. */
        if (gptps_now_ms(NULL) < t_sub + 100) CHECK(g_dead_budget == 0 && memo_blocked(e));
        while (gptps_now_ms(NULL) < t_due) sleep_ms(5);
        (void)mstep(e, "strand arrival");
        CHECK(g_dead_budget == 1);
        finish(e);
    }
    /* what must not disturb it: a new resource and a scheduler cost one walk (they
     * change the rules) and are still blocked; nothing runs */
    if ((e = blocked("no-ops")) != NULL) {
        CHECK(gptps_define_resource(e, "fpga", 4) == GPTPS_OK);
        CHECK(mstep(e, "new resource") == 0 && memo_blocked(e));
        CHECK(gptps_set_scheduler(e, sched_neg, NULL) == GPTPS_OK);
        CHECK(mstep(e, "scheduler") == 0 && memo_blocked(e));
        CHECK(gptps_complete(e, g_tok[0], GPTPS_OK, NULL, 0) == GPTPS_OK);
        CHECK(mstep(e, "scheduler release") == 2);       /* ... and a release still admits */
        finish(e);
    }
}

/* --- random leg: everything above, mixed, under tight budgets ------------- */
static uint64_t rng = 1;
static uint32_t rnd(uint32_t n)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return n ? (uint32_t)((rng >> 11) % n) : 0u;
}

static void random_leg(uint64_t seed)
{
    static const char *const T[] = { "h", "w", "s", "big", "g", "x", "p", "dd" };
    gptps *e;
    int op;
    char v[32];
    rng = seed * 2654435761u + 1;
    e = memo_open(GPTPS_RUN_MANUAL, 3, BUDGET);
    if (!e) return;
    CHECK(reg(e, "h", hold, 60) && reg(e, "w", noop, 50) && reg(e, "s", noop, 10) &&
          reg(e, "big", noop, 80) && reg(e, "g", hold, 0) && reg(e, "x", noop, 0) &&
          reg(e, "p", noop, 10) && reg(e, "dd", noop, 10));
    CHECK(gptps_define_resource(e, "gpu", 1) == GPTPS_OK);
    CHECK(gptps_set_task_resource_cost(e, "g", "gpu", 1) == GPTPS_OK);
    CHECK(gptps_set_task_resource_cost(e, "x", "gpu", 1) == GPTPS_OK);
    CHECK(gptps_register_constraint(e, defer_dd, NULL) == GPTPS_OK);
    for (op = 0; op < 20000 && !fails; ++op) {
        switch (rnd(12)) {
        case 0: case 1: case 2: case 3:
            (void)gptps_submit(e, T[rnd(8)], NULL, 0, NULL);   /* E_BUDGET after a cut: fine */
            break;
        case 4:
            if (g_ntok) {   /* complete one pending holder, at random */
                uint32_t k = rnd((uint32_t)g_ntok);
                (void)gptps_complete(e, g_tok[k], GPTPS_OK, NULL, 0);
                g_tok[k] = g_tok[--g_ntok];
            }
            break;
        case 5:
            snprintf(v, sizeof v, "%u", 40u + rnd(100));
            (void)gptps_settings_set(e, "limits.max_memory_bytes", v);
            break;
        case 6: (void)gptps_define_resource(e, "gpu", rnd(3)); break;
        case 7: (void)gptps_set_task_resource_cost(e, "x", "gpu", rnd(3)); break;
        case 8: (void)gptps_set_task_dispatch_paused(e, "p", (int)rnd(2)); break;
        case 9: g_defer = (int)rnd(2); break;
        default: break;
        }
        (void)mstep(e, "random");
    }
    /* liveness: open every budget, end every holder, and the queue must drain */
    g_defer = 0;
    (void)gptps_settings_set(e, "limits.max_memory_bytes", "1000");
    (void)gptps_define_resource(e, "gpu", 100);
    (void)gptps_set_task_dispatch_paused(e, "p", 0);
    for (op = 0; op < 2000; ++op) {
        gptps_engine_totals t;
        while (g_ntok) { (void)gptps_complete(e, g_tok[g_ntok - 1], GPTPS_OK, NULL, 0); g_ntok -= 1; }
        (void)mstep(e, "drain");
        memset(&t, 0, sizeof t); t.struct_size = sizeof t;
        CHECK(gptps_engine_counts(e, &t) == GPTPS_OK);
        if (t.queued == 0 && t.running == 0 && !g_ntok) break;
        sleep_ms(1);                                       /* let a DEFER fall due */
    }
    CHECK(op < 2000);
    gptps_shutdown(e);
}

/* --- THREADED: no wake per submit while saturated, and none lost ---------- */
static void wait_for(int *v, int want, const char *what)
{
    int k;
    for (k = 0; k < 10000 && __atomic_load_n(v, __ATOMIC_SEQ_CST) < want; ++k) sleep_ms(1);
    if (__atomic_load_n(v, __ATOMIC_SEQ_CST) < want) { printf("FAIL %s: %d of %d\n", what, *v, want); ++fails; }
}

static void threaded(int by_memory)
{
    const char *what = by_memory ? "threaded, saturated by memory" : "threaded, saturated by slots";
    gptps *e = memo_open(GPTPS_RUN_THREADED, by_memory ? 4 : 1, BUDGET);
    unsigned long p0, p1;
    int i, n = 500;
    if (!e) return;
    g_release = 0; g_started = 0;
    CHECK(reg(e, "blk", block, by_memory ? BUDGET : 0) && reg(e, "w", noop, by_memory ? BUDGET : 0));
    sub(e, "blk", NULL);
    wait_for(&g_started, 1, what);
    sub(e, "w", NULL);              /* the first may take a pass: it is what takes the memo */
    sleep_ms(50);
    p0 = passes(e);
    for (i = 1; i < n; ++i) sub(e, "w", NULL);
    sleep_ms(50);
    p1 = passes(e);
    printf("%s: %lu passes for %d submits\n", what, p1 - p0, n - 1);
#if !defined(GPTPS_TEST_HAL_SIM)
    /* One a submit, before: ~n. Not none: a condition variable may wake spuriously,
     * so the bar is a tenth of that. The simulation HAL takes that freedom on purpose
     * (a spurious wakeup, a signal that wakes everyone) on some seeds, so there only
     * the second half - that no wake was lost - is checked. */
    CHECK(p1 - p0 <= (unsigned long)n / 10);
#endif
    __atomic_store_n(&g_release, 1, __ATOMIC_SEQ_CST);
    wait_for(&g_finished, n + 1, what);
    gptps_shutdown(e);
}

int main(int argc, char **argv)
{
    uint64_t seed = (argc > 1) ? (uint64_t)strtoull(argv[1], NULL, 10) : 1u;
    events();
    random_leg(seed);
    threaded(0);
    threaded(1);
    printf("test_admission_memo: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
