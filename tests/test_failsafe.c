/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_failsafe.c - gptps_failsafe: kick while the work gets done, trip once when not.
 *
 *   1) MANUAL, polled by the host, on a clock the test sets: every limit is exact.
 *   2) THREADED, the add-on's thread: it kicks, sees a hung body, and sees an engine
 *      frozen in a hook that holds its lock.
 *
 * The add-on's source is compiled in, so that it alone reads the test's clock.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
static uint32_t g_clock;
static uint64_t test_now_ms(const gptps_ctx *ctx);
#define gptps_now_ms test_now_ms
#include "../addons/gptps_failsafe.c"
#undef gptps_now_ms
static uint64_t test_now_ms(const gptps_ctx *ctx) { (void)ctx; return APX_LOAD_U32(&g_clock); }

#include <stdio.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static void set_clock(uint32_t t) { APX_STORE_U32(&g_clock, t); }
static void advance(uint32_t ms)  { set_clock(APX_LOAD_U32(&g_clock) + ms); }

/* --- the "hardware" ------------------------------------------------------- */
static uint32_t g_kicks, g_safe;              /* written by the poller only */
static gptps_failsafe_reason g_why;
static int g_ud;
static void kick(void *ud) { if (ud == &g_ud) APX_STORE_U32(&g_kicks, g_kicks + 1u); }
static void safe(const gptps_failsafe_reason *why, void *ud)
{
    if (ud != &g_ud) return;
    g_why = *why;
    APX_STORE_U32(&g_safe, g_safe + 1u);
}

/* --- bodies ---------------------------------------------------------------- */
static gptps_status ok(gptps_ctx *c, void *ud)  { (void)c; (void)ud; return GPTPS_OK; }
static gptps_status bad(gptps_ctx *c, void *ud) { (void)c; (void)ud; return GPTPS_E_TASK; }
static uint32_t g_release;
static gptps_status hang(gptps_ctx *c, void *ud)
{
    (void)ud;
    while (!APX_LOAD_U32(&g_release)) (void)gptps_now_ms(c);
    return GPTPS_OK;
}
static uint32_t g_in_hook;
static gptps_admit_decision freeze(const gptps_constraint_input *in, uint32_t *ra, void *ud)
{
    (void)in; (void)ra; (void)ud;
    APX_STORE_U32(&g_in_hook, 1u);
    while (!APX_LOAD_U32(&g_release)) (void)gptps_now_ms(NULL);
    return GPTPS_ADMIT;
}

static gptps *open_engine(gptps_run_mode mode)
{
    gptps *e = NULL;
    gptps_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.mode = mode; cfg.limits.max_concurrent_tasks = 1;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    return e;
}
static void reg(gptps *e, const char *name, gptps_run_fn run, uint64_t flags)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = run; d.exec = GPTPS_EXEC_INPROC; d.flags = flags;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}
static void run_one(gptps *e, const char *name)
{
    size_t n = 0;
    CHECK(gptps_submit(e, name, NULL, 0, NULL) == GPTPS_OK);
    while (gptps_step(e, &n) == GPTPS_OK && n) {}
}
static gptps_failsafe *install(gptps *e, uint32_t period, uint32_t cap)
{
    gptps_failsafe *fs = NULL;
    gptps_failsafe_config c;
    memset(&c, 0, sizeof c);
    c.kick = kick; c.safe_state = safe; c.user_data = &g_ud; c.period_ms = period; c.capacity = cap;
    APX_STORE_U32(&g_kicks, 0u); APX_STORE_U32(&g_safe, 0u); APX_STORE_U32(&g_release, 0u);
    memset(&g_why, 0, sizeof g_why);
    CHECK(gptps_failsafe_install(e, &c, &fs) == GPTPS_OK);
    return fs;
}

static void t_refusals(void)
{
    gptps *e = open_engine(GPTPS_RUN_MANUAL);
    gptps_failsafe *fs = NULL;
    gptps_failsafe_config c;
    uint32_t id = 99;
    char name[GPTPS_TASK_NAME_MAX + 2];

    memset(&c, 0, sizeof c);
    CHECK(gptps_failsafe_install(e, &c, &fs) == GPTPS_E_INVAL && !fs);          /* no kick */
    c.kick = kick; c.capacity = 65537;
    CHECK(gptps_failsafe_install(e, &c, &fs) == GPTPS_E_INVAL && !fs);
    c.capacity = 0;
    CHECK(gptps_failsafe_install(NULL, &c, &fs) == GPTPS_E_INVAL);
    CHECK(gptps_failsafe_install(e, NULL, &fs) == GPTPS_E_INVAL);

    reg(e, "t", ok, 0);
    fs = install(e, 0, 2);
    CHECK(gptps_failsafe_start(fs) == GPTPS_E_INVAL);                            /* watches nothing */
    CHECK(gptps_failsafe_poll(fs) == GPTPS_E_INVAL && g_kicks == 0);
    CHECK(gptps_failsafe_watch_task(fs, NULL, 10) == GPTPS_E_INVAL);
    CHECK(gptps_failsafe_watch_task(fs, "", 10) == GPTPS_E_INVAL);
    CHECK(gptps_failsafe_watch_task(fs, "t", 0) == GPTPS_E_INVAL);
    CHECK(gptps_failsafe_watch_task(fs, "t", GPTPS_FAILSAFE_MAX_GAP_MS + 1u) == GPTPS_E_INVAL);
    memset(name, 'x', sizeof name); name[sizeof name - 1] = '\0';
    CHECK(gptps_failsafe_watch_task(fs, name, 10) == GPTPS_E_INVAL);
    CHECK(gptps_failsafe_add_checkpoint(fs, "c", 10, NULL) == GPTPS_E_INVAL);
    CHECK(gptps_failsafe_watch_task(fs, "nosuch", 10) == GPTPS_OK);
    CHECK(gptps_failsafe_watch_task(fs, "nosuch", 20) == GPTPS_E_DUP);
    CHECK(gptps_failsafe_start(fs) == GPTPS_E_NOTFOUND);                         /* a typing error */
    CHECK(gptps_failsafe_poll(fs) == GPTPS_E_INVAL && g_kicks == 0);
    CHECK(gptps_failsafe_add_checkpoint(fs, "c", 10, &id) == GPTPS_OK && id == 1);
    CHECK(gptps_failsafe_watch_task(fs, "t", 10) == GPTPS_E_FULL);
    CHECK(gptps_failsafe_beat(fs, 0) == GPTPS_E_INVAL);                          /* a type, not a checkpoint */
    CHECK(gptps_failsafe_beat(fs, 2) == GPTPS_E_INVAL);
    gptps_failsafe_stop(fs);
    CHECK(gptps_failsafe_start(fs) == GPTPS_E_SHUTDOWN);
    gptps_shutdown(e);
    gptps_failsafe_close(fs);

    e = open_engine(GPTPS_RUN_THREADED);              /* the mode that has services */
    reg(e, "svc", ok, GPTPS_TASK_SERVICE);
    fs = install(e, 0, 0);
    CHECK(gptps_failsafe_watch_task(fs, "svc", 10) == GPTPS_OK);
    CHECK(gptps_failsafe_start(fs) == GPTPS_E_INVAL);                            /* never finishes */
    gptps_shutdown(e);
    gptps_failsafe_close(fs);
    gptps_failsafe_close(NULL);
}

/* `t0`: where the 32-bit clock starts, so the same story also runs across its wrap. */
static void t_task(uint32_t t0)
{
    gptps *e = open_engine(GPTPS_RUN_MANUAL);
    gptps_failsafe *fs = install(e, 0, 0);
    gptps_failsafe_state st;
    int i;
    reg(e, "control", ok, 0); reg(e, "other", ok, 0);
    set_clock(t0);
    CHECK(gptps_failsafe_watch_task(fs, "control", 100) == GPTPS_OK);
    advance(5000);                                    /* before start no window is open */
    CHECK(gptps_failsafe_start(fs) == GPTPS_OK);
    CHECK(gptps_failsafe_start(fs) == GPTPS_E_BUSY);
    CHECK(gptps_failsafe_watch_task(fs, "other", 100) == GPTPS_E_BUSY);
    for (i = 0; i < 5; ++i) {
        advance(100);                                 /* the limit itself is in time */
        CHECK(gptps_failsafe_poll(fs) == GPTPS_OK);
        run_one(e, "control");
    }
    CHECK(g_kicks == 5 && g_safe == 0);
    CHECK(gptps_failsafe_state_get(fs, &st) == GPTPS_OK && st.started && !st.tripped && st.kicks == 5);
    advance(60); run_one(e, "other"); advance(41);    /* another type's finish does not count */
    CHECK(gptps_failsafe_poll(fs) == GPTPS_E_DENIED);
    CHECK(g_kicks == 5 && g_safe == 1);
    CHECK(g_why.cause == GPTPS_FAILSAFE_TASK && strcmp(g_why.name, "control") == 0);
    CHECK(g_why.silent_ms == 101 && g_why.max_gap_ms == 100);
    run_one(e, "control");                            /* too late: a trip is for good */
    CHECK(gptps_failsafe_poll(fs) == GPTPS_E_DENIED && g_kicks == 5 && g_safe == 1);
    CHECK(gptps_failsafe_state_get(fs, &st) == GPTPS_OK && st.tripped && st.why.silent_ms == 101);
    gptps_shutdown(e);
    gptps_failsafe_close(fs);
}

static void t_failing(void)       /* a run that fails is no sign of life */
{
    gptps *e = open_engine(GPTPS_RUN_MANUAL);
    gptps_failsafe *fs = install(e, 0, 0);
    reg(e, "control", bad, 0);
    CHECK(gptps_failsafe_watch_task(fs, "control", 100) == GPTPS_OK);
    CHECK(gptps_failsafe_start(fs) == GPTPS_OK);
    advance(60); run_one(e, "control");
    CHECK(gptps_failsafe_poll(fs) == GPTPS_OK);
    advance(41);
    CHECK(gptps_failsafe_poll(fs) == GPTPS_E_DENIED && g_safe == 1);
    gptps_shutdown(e);
    gptps_failsafe_close(fs);
}

static void t_checkpoint_and_request(void)
{
    gptps *e = open_engine(GPTPS_RUN_MANUAL);
    gptps_failsafe *fs = install(e, 0, 0), *f2;
    gptps_failsafe_config c;
    uint32_t a = 9, b = 9;
    CHECK(gptps_failsafe_add_checkpoint(fs, "loop", 50, &a) == GPTPS_OK);
    CHECK(gptps_failsafe_add_checkpoint(fs, "radio", 500, &b) == GPTPS_OK);
    CHECK(gptps_failsafe_start(fs) == GPTPS_OK);
    advance(50); CHECK(gptps_failsafe_poll(fs) == GPTPS_OK);
    CHECK(gptps_failsafe_beat(fs, a) == GPTPS_OK);
    advance(50); CHECK(gptps_failsafe_poll(fs) == GPTPS_OK);
    CHECK(gptps_failsafe_beat(fs, b) == GPTPS_OK);    /* each beats for itself only */
    advance(1);  CHECK(gptps_failsafe_poll(fs) == GPTPS_E_DENIED);
    CHECK(g_why.cause == GPTPS_FAILSAFE_CHECKPOINT && strcmp(g_why.name, "loop") == 0 && g_safe == 1);

    /* a request, made before start; and no safe_state to call */
    memset(&c, 0, sizeof c); c.kick = kick; c.user_data = &g_ud;
    APX_STORE_U32(&g_kicks, 0u);
    CHECK(gptps_failsafe_install(e, &c, &f2) == GPTPS_OK);
    CHECK(gptps_failsafe_add_checkpoint(f2, "x", 1000, &a) == GPTPS_OK);
    gptps_failsafe_trip(f2, 42);
    CHECK(gptps_failsafe_start(f2) == GPTPS_OK);
    CHECK(gptps_failsafe_poll(f2) == GPTPS_E_DENIED && g_kicks == 0);
    { gptps_failsafe_state st;
      CHECK(gptps_failsafe_state_get(f2, &st) == GPTPS_OK && st.tripped
            && st.why.cause == GPTPS_FAILSAFE_REQUEST && st.why.code == 42 && st.why.name[0] == '\0'); }
    gptps_shutdown(e);
    gptps_failsafe_close(f2);
    gptps_failsafe_close(fs);
}

static void t_stop(void)          /* an orderly stop: no kick, no safe_state */
{
    gptps *e = open_engine(GPTPS_RUN_MANUAL);
    gptps_failsafe *fs = install(e, 0, 0);
    uint32_t a;
    CHECK(gptps_failsafe_add_checkpoint(fs, "loop", 50, &a) == GPTPS_OK);
    CHECK(gptps_failsafe_start(fs) == GPTPS_OK && gptps_failsafe_poll(fs) == GPTPS_OK);
    gptps_failsafe_stop(fs); gptps_failsafe_stop(fs);
    advance(1000);
    CHECK(gptps_failsafe_poll(fs) == GPTPS_E_SHUTDOWN && g_kicks == 1 && g_safe == 0);
    gptps_shutdown(e);
    gptps_failsafe_close(fs);
}

static int wait_for(const uint32_t *v, uint32_t at_least)
{
    uint64_t t = gptps_now_ms(NULL);
    while (APX_LOAD_U32(v) < at_least) if (gptps_now_ms(NULL) - t > 20000) return 0;
    return 1;
}

/* frozen = 0: a body hangs. 1: a hook hangs with the engine lock held. */
static void t_thread(int frozen)
{
    gptps *e = open_engine(GPTPS_RUN_THREADED);
    gptps_failsafe *fs = install(e, 2, 0);
    uint32_t k;
    reg(e, "control", hang, 0);
    CHECK(gptps_failsafe_watch_task(fs, "control", 100) == GPTPS_OK);
    CHECK(gptps_failsafe_start(fs) == GPTPS_OK);
    CHECK(gptps_failsafe_poll(fs) == GPTPS_E_BUSY);
    CHECK(wait_for(&g_kicks, 3));                     /* the clock stands: all is well */
    if (frozen) {
        APX_STORE_U32(&g_in_hook, 0u);
        CHECK(gptps_register_constraint(e, freeze, NULL) == GPTPS_OK);
    }
    CHECK(gptps_submit(e, "control", NULL, 0, NULL) == GPTPS_OK);
    if (frozen) CHECK(wait_for(&g_in_hook, 1));
    CHECK(APX_LOAD_U32(&g_safe) == 0);
    advance(101);
    CHECK(wait_for(&g_safe, 1));
    CHECK(g_why.cause == GPTPS_FAILSAFE_TASK && strcmp(g_why.name, "control") == 0);
    k = APX_LOAD_U32(&g_kicks);
    APX_STORE_U32(&g_release, 1u);
    gptps_failsafe_stop(fs);
    gptps_shutdown(e);
    CHECK(APX_LOAD_U32(&g_kicks) == k && APX_LOAD_U32(&g_safe) == 1);
    gptps_failsafe_close(fs);
}

static void t_thread_stop(void)   /* stop does not wait a long period out */
{
    gptps *e = open_engine(GPTPS_RUN_THREADED);
    gptps_failsafe *fs = install(e, 600000, 0);
    uint32_t a;
    CHECK(gptps_failsafe_add_checkpoint(fs, "loop", 50, &a) == GPTPS_OK);
    CHECK(gptps_failsafe_start(fs) == GPTPS_OK);
    CHECK(wait_for(&g_kicks, 1));                     /* the first check is at once */
    gptps_failsafe_stop(fs);
    CHECK(g_kicks == 1 && g_safe == 0);
    gptps_shutdown(e);
    gptps_failsafe_close(fs);
}

int main(void)
{
    t_refusals();
    t_task(1000);
    t_task(0xFFFFFFFFu - 5250u);                      /* wraps amid the kicks */
    t_failing();
    t_checkpoint_and_request();
    t_stop();
    t_thread(0);
    t_thread(1);
    t_thread_stop();
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("all failsafe checks passed\n");
    return 0;
}
