/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * consumer/main.c - the smallest honest proof that the INSTALL tree works.
 *
 * Includes are unqualified ("gptps_pool.h"), exactly as a consumer writes them, so
 * this only compiles if the add-on targets export their include directory through
 * INSTALL_INTERFACE correctly. It links the add-ons and the core, so it only links
 * if every one landed in the export set in a usable order.
 *
 * new_addons() calls into each add-on ABI 2.12 brought, all on one engine: a header that
 * is installed beside a library that is not, or is not exported, passes an #include and
 * fails here. The engine is MANUAL and the add-ons' threads are left off, so what runs is
 * the same every time; what each add-on does is its own test's business.
 */
#include "gptps.h"
#include "gptps_pool.h"
#include "gptps_durable_queue.h"
#include "gptps_dedup.h"
#include "gptps_keyed.h"
#include "gptps_ledger.h"
#include "gptps_ratelimit.h"
#include "gptps_ring.h"
#include "gptps_timer.h"
#include "gptps_watchdog.h"
#include <stdio.h>
#include <string.h>

static gptps_status noop(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

#define NEED(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static int new_addons(void)
{
    static const char *const names[] = { "t" };
    gptps *e;
    gptps_config cfg;
    gptps_task_def d;
    gptps_handle h1, h2, hk;
    size_t ran, n = 0;
    gptps_dedup *dd;              gptps_dedup_outcome how;
    gptps_keyed *ky;              gptps_keyed_stats ks;
    gptps_ledger *lg;             gptps_ledger_entry row;
    gptps_ratelimit *rl;          gptps_ratelimit_stats rs;
    gptps_ring *ring;             gptps_ring_config rc;
    gptps_timer *tm;              gptps_timer_job job;
    gptps_timer_id id;            gptps_timer_info ti;
    gptps_watchdog *wd;           gptps_watchdog_stats ws;

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.mode = GPTPS_RUN_MANUAL;
    NEED(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "t"; d.run = noop; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    NEED(gptps_register_task(e, &d) == GPTPS_OK);

    NEED((dd = gptps_dedup_install(e, NULL)) != NULL);
    NEED(gptps_ledger_install(e, 16, &lg) == GPTPS_OK);
    NEED(gptps_keyed_install(e, NULL, &ky) == GPTPS_OK);
    NEED(gptps_ratelimit_install(e, NULL, &rl) == GPTPS_OK);
    NEED(gptps_ratelimit_set(rl, "t", 1000, 1000, 100) == GPTPS_OK);
    NEED((tm = gptps_timer_create(e, NULL)) != NULL);
    NEED(gptps_watchdog_install(e, NULL, &wd) == GPTPS_OK);
    memset(&rc, 0, sizeof rc);
    rc.struct_size = sizeof rc; rc.tasks = names; rc.task_count = 1;
    NEED(gptps_ring_create(&rc, &ring) == GPTPS_OK);

    /* four items: one under a key (asked for twice), a strand one, a ring's, a timer's */
    NEED(gptps_dedup_submit(dd, "k", "t", NULL, 0, NULL, &h1, &how) == GPTPS_OK && how == GPTPS_DEDUP_NEW);
    NEED(gptps_dedup_submit(dd, "k", "t", NULL, 0, NULL, &h2, &how) == GPTPS_OK && how == GPTPS_DEDUP_INFLIGHT && h2 == h1);
    NEED(gptps_keyed_submit(ky, 7, "t", NULL, 0, NULL, &hk) == GPTPS_OK && gptps_keyed_strand_depth(ky, 7) == 1);
    NEED(gptps_ring_push(ring, 0, 0, NULL, 0) == GPTPS_OK);
    NEED(gptps_ring_drain(ring, e, 0, &n) == GPTPS_OK && n == 1);
    memset(&job, 0, sizeof job);
    job.struct_size = sizeof job; job.task_name = "t";
    NEED(gptps_timer_add_interval(tm, &job, 3600000, 0, &id) == GPTPS_OK);
    NEED(gptps_timer_tick(tm, NULL) == GPTPS_OK);
    while (gptps_step(e, &ran) == GPTPS_OK && ran) {}

    NEED(gptps_ledger_get(lg, h1, &row) == GPTPS_OK && row.state == GPTPS_LEDGER_FINISHED);
    NEED(gptps_ledger_get(lg, hk, &row) == GPTPS_OK && row.state == GPTPS_LEDGER_FINISHED);
    NEED(gptps_ledger_find(lg, NULL, NULL, NULL, 0, &n) == GPTPS_OK && n == 4);
    ks.struct_size = sizeof ks;
    /* two have a key: the strand item, and the timer's, whose tag is its occurrence */
    NEED(gptps_keyed_get_stats(ky, &ks) == GPTPS_OK && ks.admitted == 2 && ks.strand_items == 0);
    rs.struct_size = sizeof rs;
    NEED(gptps_ratelimit_get_stats(rl, &rs) == GPTPS_OK && rs.admitted == 4);
    ti.struct_size = sizeof ti;
    NEED(gptps_timer_get_info(tm, id, &ti) == GPTPS_OK && ti.fired == 1);
    NEED(gptps_watchdog_tick(wd, &n, NULL) == GPTPS_OK && n == 0);
    NEED(gptps_watchdog_stats_get(wd, &ws) == GPTPS_OK && ws.watched == 0);

    gptps_timer_stop(tm, 0);                          /* these two before the shutdown */
    gptps_watchdog_stop(wd);
    NEED(gptps_shutdown(e) == GPTPS_OK);
    gptps_timer_close(tm);                            /* and every close after it */
    gptps_watchdog_close(wd);
    gptps_ratelimit_close(rl);
    gptps_keyed_close(ky);
    gptps_ledger_close(lg);
    gptps_dedup_close(dd);
    gptps_ring_destroy(ring);
    return 0;
}

int main(void)
{
    gptps_pool *p;
    gptps_task_def d;
    gptps_pool_handle h = 0;

    p = gptps_pool_open(2, NULL);
    if (!p) { printf("pool_open failed\n"); return 1; }

    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "t"; d.run = noop; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_pool_register_task(p, &d) != GPTPS_OK) { printf("register failed\n"); return 1; }
    if (gptps_pool_submit(p, "t", NULL, 0, &h) != GPTPS_OK) { printf("submit failed\n"); return 1; }
    gptps_pool_close(p);

    if (new_addons()) return 1;

    printf("consumer OK: gptps %s, core + durable_queue + pool + dedup + keyed + ledger + ratelimit\n"
           "             + ring + timer + watchdog from the install tree\n",
           gptps_version());
    return 0;
}
