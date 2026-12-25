/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * tenant_limits.c - a fair share per tenant, and each device's commands in order, on one
 * engine: gptps_keyed.
 *
 * Two problems of any multi-tenant service. One tenant submits a thousand exports and
 * takes every worker: here each tenant runs at most two at once, whatever it queued. And
 * a device must get its commands in the order they were sent, even when one fails and is
 * retried, though different devices need not wait for each other: here each device is a
 * STRAND. A limit goes by the item's tag, a strand by the key given to
 * gptps_keyed_submit. Tenants and devices share one key space, so their ids must differ.
 *
 *   sh tools/amalgamate.sh out --addons keyed
 *   cc -std=c99 -Iout examples/tenant_limits.c out/gptps.c out/gptps_keyed.c -lpthread -ldl
 *   (macOS: drop -ldl. Windows, mingw: -std=gnu99 and neither library.)
 *
 * Prints how many exports each tenant ran and the most it had running at once (never
 * over 2), then how many commands each device got and whether they came in order.
 */
#include "gptps.h"
#include "gptps_keyed.h"
#include <stdio.h>
#include <string.h>

enum { TENANTS = 3, LIMIT = 2, DEVICES = 2, COMMANDS = 6, DEVICE_BASE = 1000 };
static const int EXPORTS[TENANTS + 1] = { 0, 14, 4, 4 };   /* tenant 1 is the greedy one */

/* workers write these, so atomic */
static int g_running[TENANTS + 1], g_peak[TENANTS + 1], g_exports[TENANTS + 1];
static int g_next[DEVICES], g_disorder, g_failed_once;

typedef struct { int device, seq; } command;

static gptps_status export_data(gptps_ctx *ctx, void *ud)
{
    int t = (int)gptps_ctx_tag(ctx);                  /* the tenant */
    int now = __atomic_add_fetch(&g_running[t], 1, __ATOMIC_SEQ_CST);
    int peak = __atomic_load_n(&g_peak[t], __ATOMIC_SEQ_CST);
    uint64_t t0 = gptps_now_ms(ctx);
    (void)ud;
    while (now > peak && !__atomic_compare_exchange_n(&g_peak[t], &peak, now, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
    while (gptps_now_ms(ctx) - t0 < 3) {}             /* stands in for the export */
    __atomic_add_fetch(&g_exports[t], 1, __ATOMIC_SEQ_CST);
    __atomic_sub_fetch(&g_running[t], 1, __ATOMIC_SEQ_CST);
    return GPTPS_OK;
}

static gptps_status send_command(gptps_ctx *ctx, void *ud)
{
    command c;
    size_t n;
    const void *p = gptps_payload(ctx, &n);
    (void)ud;
    if (n != sizeof c) return GPTPS_E_INVAL;
    memcpy(&c, p, sizeof c);
    if (__atomic_load_n(&g_next[c.device], __ATOMIC_SEQ_CST) != c.seq)
        __atomic_add_fetch(&g_disorder, 1, __ATOMIC_SEQ_CST);
    /* device 0 does not answer command 2 the first time: 3, 4 and 5 wait for its retry */
    if (c.device == 0 && c.seq == 2 && __atomic_exchange_n(&g_failed_once, 1, __ATOMIC_SEQ_CST) == 0)
        return GPTPS_E_TASK;
    __atomic_store_n(&g_next[c.device], c.seq + 1, __ATOMIC_SEQ_CST);
    return GPTPS_OK;
}

static gptps_status reg(gptps *e, const char *name, gptps_run_fn run, uint32_t retries)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = run; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy; d.default_policy.max_retries = retries;
    return gptps_register_task(e, &d);
}

int main(void)
{
    gptps *e;
    gptps_config cfg;
    gptps_keyed *k;
    gptps_keyed_config kc;
    gptps_keyed_stats st;
    gptps_submit_ext x;
    command c;
    int t, i, rc = 0;

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 6;              /* room for every tenant's two */
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) { fprintf(stderr, "open failed\n"); return 1; }

    memset(&kc, 0, sizeof kc);
    kc.struct_size = sizeof kc;
    kc.limit = LIMIT;                                 /* an operator's [keyed] limit wins over it */
    kc.recheck_ms = 2;                                /* how soon a freed key is taken up */
    if (gptps_keyed_install(e, &kc, &k) != GPTPS_OK) { fprintf(stderr, "keyed install failed\n"); return 1; }
    if (reg(e, "export", export_data, 0) != GPTPS_OK || reg(e, "command", send_command, 2) != GPTPS_OK) return 1;

    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_TAG;
    for (t = 1; t <= TENANTS; ++t)                    /* the greedy tenant is first in the queue */
        for (i = 0; i < EXPORTS[t]; ++i) {
            x.tag = (uint64_t)t;
            if (gptps_submit_ex(e, "export", NULL, 0, &x.base, NULL) != GPTPS_OK) rc = 1;
        }
    for (c.seq = 0; c.seq < COMMANDS; ++c.seq)
        for (c.device = 0; c.device < DEVICES; ++c.device)
            if (gptps_keyed_submit(k, (uint64_t)(DEVICE_BASE + c.device), "command", &c, sizeof c, NULL, NULL) != GPTPS_OK)
                rc = 1;

    gptps_shutdown(e);                                /* finishes what is queued, then returns */
    st.struct_size = sizeof st;
    if (gptps_keyed_get_stats(k, &st) != GPTPS_OK || st.running || st.strand_items || st.overflow) rc = 1;
    gptps_keyed_close(k);                             /* AFTER shutdown */

    for (t = 1; t <= TENANTS; ++t) {
        printf("tenant %d: %d exports, at most %d at once\n", t, g_exports[t], g_peak[t]);
        if (g_exports[t] != EXPORTS[t] || g_peak[t] > LIMIT) rc = 1;
    }
    for (i = 0; i < DEVICES; ++i) {
        printf("device %d: %d commands\n", DEVICE_BASE + i, g_next[i]);
        if (g_next[i] != COMMANDS) rc = 1;
    }
    printf("commands in order: %s, with one retried\n", g_disorder ? "NO" : "yes");
    if (g_disorder || !g_failed_once) rc = 1;
    printf("%s\n", rc ? "FAILED" : "ok");
    return rc;
}
