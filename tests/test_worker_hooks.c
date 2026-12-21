/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_worker_hooks.c - ABI 2.12: gptps_config.worker_start / worker_stop /
 * worker_user, the hooks a host uses to set up the engine's own threads.
 *
 *  1) THREADED, 3 workers: worker_start runs exactly once for each index 0..2 and
 *     once for GPTPS_WORKER_DISPATCHER, each with worker_user, each on a thread of
 *     its own; worker_stop runs exactly once per index too, each on the thread its
 *     start ran on, and all of them before gptps_shutdown returns - none before;
 *  2) every task body runs on a thread whose start hook ran first: what a host sets
 *     there (here, a per-thread slot keyed by the thread's id) is in place for it;
 *  3) MANUAL starts no threads: neither hook is called;
 *  4) a caller whose struct_size ends before the hooks gets none, whatever lies past
 *     its end.
 */
#include "gptps.h"
#include "gptps_hal.h"     /* gptps_hal_thread_id, gptps_mutex_*: the engine's own HAL */
#include <stdio.h>
#include <stddef.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define NW     3
#define SLOTS  (NW + 1)        /* the workers, then the dispatcher */
#define NTASKS 64

static gptps_mutex *g_m;
static int          g_user_tag;              /* &g_user_tag is the worker_user */
static int          g_starts[SLOTS], g_stops[SLOTS], g_bad_index, g_bad_user;
static uint64_t     g_start_tid[SLOTS], g_stop_tid[SLOTS];
static int          g_body_ok, g_body_bad;

static int slot_of(uint32_t index)
{
    if (index == GPTPS_WORKER_DISPATCHER) return NW;
    if (index < NW) return (int)index;
    return -1;
}

static void on_start(uint32_t index, void *user)
{
    int k = slot_of(index);
    gptps_mutex_lock(g_m);
    if (user != &g_user_tag) ++g_bad_user;
    if (k < 0) ++g_bad_index;
    else { ++g_starts[k]; g_start_tid[k] = gptps_hal_thread_id(); }
    gptps_mutex_unlock(g_m);
}

static void on_stop(uint32_t index, void *user)
{
    int k = slot_of(index);
    gptps_mutex_lock(g_m);
    if (user != &g_user_tag) ++g_bad_user;
    if (k < 0) ++g_bad_index;
    else { ++g_stops[k]; g_stop_tid[k] = gptps_hal_thread_id(); }
    gptps_mutex_unlock(g_m);
}

/* A body checks that it runs on a worker whose start hook already ran: the setup a
 * host does there (priority, affinity, TLS) would be in place for it. */
static gptps_status body(gptps_ctx *c, void *u)
{
    uint64_t me = gptps_hal_thread_id();
    int k, found = 0;
    (void)c; (void)u;
    gptps_mutex_lock(g_m);
    for (k = 0; k < NW; ++k)
        if (g_starts[k] == 1 && g_start_tid[k] == me) found = 1;
    if (found) ++g_body_ok; else ++g_body_bad;
    gptps_mutex_unlock(g_m);
    return GPTPS_OK;
}

static void reset(void)
{
    memset(g_starts, 0, sizeof g_starts); memset(g_stops, 0, sizeof g_stops);
    memset(g_start_tid, 0, sizeof g_start_tid); memset(g_stop_tid, 0, sizeof g_stop_tid);
    g_bad_index = g_bad_user = g_body_ok = g_body_bad = 0;
}

static void reg(gptps *e)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "t"; d.run = body; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static void test_threaded(void)
{
    gptps *e = NULL;
    gptps_config cfg;
    int i, j;
    reset();
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = NW;
    cfg.worker_start = on_start;
    cfg.worker_stop  = on_stop;
    cfg.worker_user  = &g_user_tag;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return;
    reg(e);
    for (i = 0; i < NTASKS; ++i) CHECK(gptps_submit(e, "t", NULL, 0, NULL) == GPTPS_OK);
    gptps_mutex_lock(g_m);
    for (i = 0; i < SLOTS; ++i) CHECK(g_stops[i] == 0);   /* nothing stops before shutdown */
    gptps_mutex_unlock(g_m);

    gptps_shutdown(e);                                 /* drains the work, joins the threads */

    for (i = 0; i < SLOTS; ++i)                        /* a thread each */
        for (j = i + 1; j < SLOTS; ++j) CHECK(g_start_tid[i] != g_start_tid[j]);
    for (i = 0; i < SLOTS; ++i) {
        CHECK(g_starts[i] == 1);
        CHECK(g_stops[i] == 1);                        /* all of them, before it returned */
        CHECK(g_stop_tid[i] == g_start_tid[i]);        /* on the thread its start ran on */
    }
    CHECK(g_body_ok == NTASKS && g_body_bad == 0);
    CHECK(g_bad_index == 0 && g_bad_user == 0);
}

static void test_manual(void)
{
    gptps *e = NULL;
    gptps_config cfg;
    size_t ran = 0;
    int i;
    reset();
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.mode = GPTPS_RUN_MANUAL;
    cfg.worker_start = on_start;
    cfg.worker_stop  = on_stop;
    cfg.worker_user  = &g_user_tag;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return;
    reg(e);
    CHECK(gptps_submit(e, "t", NULL, 0, NULL) == GPTPS_OK);
    CHECK(gptps_step(e, &ran) == GPTPS_OK && ran == 1);
    gptps_shutdown(e);
    for (i = 0; i < SLOTS; ++i) CHECK(g_starts[i] == 0 && g_stops[i] == 0);
}

static void test_short_struct(void)
{
    gptps *e = NULL;
    gptps_config cfg;
    int i;
    reset();
    memset(&cfg, 0, sizeof cfg);
    /* a caller built before the hooks: its struct ends at shutdown_grace_ms, and what
     * follows in memory here only looks like hooks */
    cfg.struct_size = offsetof(gptps_config, shutdown_grace_ms) + sizeof cfg.shutdown_grace_ms;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.worker_start = on_start;
    cfg.worker_stop  = on_stop;
    cfg.worker_user  = &g_user_tag;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return;
    gptps_shutdown(e);
    for (i = 0; i < SLOTS; ++i) CHECK(g_starts[i] == 0 && g_stops[i] == 0);
}

int main(void)
{
    g_m = gptps_mutex_create();
    if (!g_m) { printf("FAIL: no mutex\n"); return 1; }
    test_threaded();
    test_manual();
    test_short_struct();
    gptps_mutex_destroy(g_m);
    if (fails) { printf("test_worker_hooks: %d failure(s)\n", fails); return 1; }
    printf("test_worker_hooks: OK\n");
    return 0;
}
