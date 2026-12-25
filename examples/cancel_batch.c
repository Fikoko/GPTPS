/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * cancel_batch.c - "where is my job?" and "cancel everything of batch 12":
 * gptps_ledger.
 *
 * The engine answers gptps_item_state only while it holds an item, and gptps_cancel
 * takes one handle. A host with a job page wants more: each job's state and progress,
 * also after it ended, and one button that cancels a whole batch. The ledger keeps a
 * bounded table of handles from the engine's events, so the host keeps none. The batch
 * is the item's tag (ABI 2.12), which the ledger's rows carry.
 *
 * Two batches of pages to render share a MANUAL engine that this program steps itself,
 * so it prints the same every time. Page 2 of batch 12 waits for its source file with
 * gptps_snooze, which holds no slot: the ledger shows it WAITING. A THREADED host makes
 * the same ledger calls, from any thread.
 *
 *   sh tools/amalgamate.sh out --addons ledger
 *   cc -std=c99 -Iout examples/cancel_batch.c out/gptps.c out/gptps_ledger.c -lpthread -ldl
 *   (macOS: drop -ldl. Windows, mingw: -std=gnu99 and neither library.)
 *
 * Prints the job table before the cancel and after the rest has run: batch 11 finished,
 * batch 12's first two pages finished and its other four cancelled.
 */
#include "gptps.h"
#include "gptps_ledger.h"
#include <stdio.h>
#include <string.h>

typedef struct { int number, source_ready; } page;

static gptps_status render(gptps_ctx *ctx, void *ud)
{
    page p;
    size_t n;
    int line;
    const void *b = gptps_payload(ctx, &n);
    (void)ud;
    if (n != sizeof p) return GPTPS_E_INVAL;
    memcpy(&p, b, sizeof p);
    if (!p.source_ready) return gptps_snooze(ctx, 60000);     /* look again in a minute */
    for (line = 0; line < 100; ++line) {
        if (gptps_is_cancelled(ctx)) return GPTPS_E_CANCELLED;
        if (line == 0) (void)gptps_progress(ctx, 100, 100);   /* rate-limited: call it as often as you like */
    }
    return GPTPS_OK;
}

static int in_batch(const gptps_ledger_entry *row, void *ud) { return row->tag == *(const uint64_t *)ud; }

static void print_table(gptps_ledger *lg, const char *title)
{
    gptps_ledger_entry row[16];
    size_t n = 0, i;
    printf("%s\n", title);
    (void)gptps_ledger_find(lg, NULL, NULL, row, sizeof row / sizeof row[0], &n);
    for (i = 0; i < n && i < sizeof row / sizeof row[0]; ++i)
        printf("  job %-2llu batch %llu  %-9s  %llu/%llu lines\n", (unsigned long long)row[i].handle,
               (unsigned long long)row[i].tag, gptps_ledger_state_name(row[i].state),
               (unsigned long long)row[i].progress_done, (unsigned long long)row[i].progress_total);
}

/* how many of `batch` are in `state` */
static size_t count(gptps_ledger *lg, uint64_t batch, gptps_ledger_state state)
{
    gptps_ledger_entry row[16];
    size_t n = 0, i, hits = 0;
    (void)gptps_ledger_find(lg, in_batch, &batch, row, sizeof row / sizeof row[0], &n);
    for (i = 0; i < n && i < sizeof row / sizeof row[0]; ++i) hits += row[i].state == state;
    return hits;
}

int main(void)
{
    static const page PAGE[6] = { { 0, 1 }, { 1, 1 }, { 2, 0 }, { 3, 1 }, { 4, 1 }, { 5, 1 } };
    gptps *e;
    gptps_config cfg;
    gptps_task_def d;
    gptps_ledger *lg;
    gptps_submit_ext x;
    uint64_t batch12 = 12;
    size_t cancelled = 0, ran;
    int i, rc = 0;

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) { fprintf(stderr, "open failed\n"); return 1; }
    if (gptps_ledger_install(e, 256, &lg) != GPTPS_OK) return 1;    /* BEFORE submitting */
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "render"; d.run = render; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(e, &d) != GPTPS_OK) return 1;

    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_TAG;
    for (i = 0; i < 9; ++i) {                         /* batch 12's six pages, then batch 11's three */
        x.tag = i < 6 ? 12 : 11;
        if (gptps_submit_ex(e, "render", i < 6 ? &PAGE[i] : &PAGE[0], sizeof PAGE[0], &x.base, NULL) != GPTPS_OK) rc = 1;
    }
    for (i = 0; i < 3; ++i) if (gptps_step(e, NULL) != GPTPS_OK) rc = 1;
    print_table(lg, "after three steps:");
    if (count(lg, 12, GPTPS_LEDGER_FINISHED) != 2 || count(lg, 12, GPTPS_LEDGER_WAITING) != 1) rc = 1;

    /* the button: every job of batch 12 that has not ended, queued or waiting */
    if (gptps_ledger_cancel_where(lg, in_batch, &batch12, 0, &cancelled) != GPTPS_OK) rc = 1;
    printf("cancelled %lu jobs of batch 12\n", (unsigned long)cancelled);

    while (gptps_step(e, &ran) == GPTPS_OK && ran) {}
    print_table(lg, "at the end:");
    if (cancelled != 4 || count(lg, 12, GPTPS_LEDGER_CANCELLED) != 4 || count(lg, 11, GPTPS_LEDGER_FINISHED) != 3) rc = 1;

    gptps_shutdown(e);
    gptps_ledger_close(lg);                           /* AFTER shutdown */
    printf("%s\n", rc ? "FAILED" : "ok");
    return rc;
}
