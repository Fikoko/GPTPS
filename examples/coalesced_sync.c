/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * coalesced_sync.c - many change notifications, one sync at a time per customer, and no
 * change ever missed: gptps_dedup, with a resubmit from the FINISHED callback.
 *
 * A CRM sends a webhook for every edit. Twenty edits to one customer need no twenty
 * syncs: while a sync is queued, the next one would copy the same data. But an edit that
 * arrives while the sync is RUNNING may come after it read the record, so that customer
 * needs one more sync once this one ends. gptps_dedup does the first half (one item per
 * key); the callback below does the second. It must pass the event to
 * gptps_dedup_on_event first: the host's callback runs before the add-on's own
 * observer, so without that the resubmit would be answered INFLIGHT with the very item
 * that has just finished, and the last edit would never be copied.
 *
 *   sh tools/amalgamate.sh out --addons dedup
 *   cc -std=c99 -Iout examples/coalesced_sync.c out/gptps.c out/gptps_dedup.c -lpthread -ldl
 *   (macOS: drop -ldl. Windows, mingw: -std=gnu99 and neither library.)
 *
 * Prints, per customer, how many edits there were and which one the last sync copied
 * (always the last), then how many syncs that took - a number that varies from run to
 * run, and is at most the number of edits.
 */
#include "gptps.h"
#include "gptps_dedup.h"
#include <stdio.h>
#include <string.h>

enum { CUSTOMERS = 3, WEBHOOKS = 60 };

static gptps_dedup *g_dedup;
/* Per customer (ids 1..CUSTOMERS): the newest edit, and the newest one a sync copied.
 * Touched by the webhook thread and the workers, so atomic. */
static int g_edited[CUSTOMERS + 1], g_copied[CUSTOMERS + 1];
static int g_syncs, g_again, g_errors;

static int load(int *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }

/* The customer's id is the key, and the item's tag: the callback reads it back. (With a
 * string key instead, gptps_dedup_submit(dd, "customer-42", ...).) */
static gptps_dedup_outcome request_sync(int customer)
{
    gptps_dedup_outcome how = GPTPS_DEDUP_NEW;
    if (gptps_dedup_submit_tag(g_dedup, (uint64_t)customer, "sync", NULL, 0, NULL, NULL, &how) != GPTPS_OK)
        __atomic_add_fetch(&g_errors, 1, __ATOMIC_SEQ_CST);
    return how;
}

/* A webhook. The edit is counted BEFORE the submit: if the answer is INFLIGHT, that
 * item's FINISHED callback has yet to run, and it will see the new number. */
static gptps_dedup_outcome on_webhook(int customer)
{
    __atomic_add_fetch(&g_edited[customer], 1, __ATOMIC_SEQ_CST);
    return request_sync(customer);
}

static gptps_status sync_customer(gptps_ctx *ctx, void *ud)
{
    int customer = (int)gptps_ctx_tag(ctx);
    int edit = load(&g_edited[customer]);             /* read the record ... */
    uint64_t t0 = gptps_now_ms(ctx);
    (void)ud;
    if (__atomic_add_fetch(&g_syncs, 1, __ATOMIC_SEQ_CST) == 1) {
        /* ... and, once, an edit lands just after: this run cannot have copied it */
        if (on_webhook(customer) != GPTPS_DEDUP_INFLIGHT) __atomic_add_fetch(&g_errors, 1, __ATOMIC_SEQ_CST);
    }
    while (gptps_now_ms(ctx) - t0 < 3) {}             /* stands in for the upload */
    __atomic_store_n(&g_copied[customer], edit, __ATOMIC_SEQ_CST);
    return GPTPS_OK;
}

static void on_event(const gptps_event *ev, void *ud)
{
    int customer = (int)ev->tag;
    (void)ud;
    gptps_dedup_on_event(g_dedup, ev);                /* first: the key is free from here */
    if (ev->kind == GPTPS_EV_FINISHED && load(&g_edited[customer]) != load(&g_copied[customer])) {
        __atomic_add_fetch(&g_again, 1, __ATOMIC_SEQ_CST);
        (void)request_sync(customer);
    }
}

int main(void)
{
    gptps *e;
    gptps_task_def d;
    gptps_dedup_counts n;
    uint64_t t0;
    int i, c, behind, rc = 0;

    if (gptps_open(NULL, &e) != GPTPS_OK) { fprintf(stderr, "open failed\n"); return 1; }
    g_dedup = gptps_dedup_install(e, NULL);           /* BEFORE submitting anything */
    if (!g_dedup) { fprintf(stderr, "dedup install failed\n"); return 1; }
    gptps_set_event_cb(e, on_event, NULL);
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "sync"; d.run = sync_customer; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(e, &d) != GPTPS_OK) { fprintf(stderr, "register failed\n"); return 1; }

    for (i = 0; i < WEBHOOKS; ++i) (void)on_webhook(1 + i % CUSTOMERS);

    /* a real host just goes on; this one waits until every customer is up to date */
    t0 = gptps_now_ms(NULL);
    do {
        for (behind = 0, c = 1; c <= CUSTOMERS; ++c) behind += load(&g_edited[c]) != load(&g_copied[c]);
    } while (behind && gptps_now_ms(NULL) - t0 < 10000);

    gptps_shutdown(e);
    n.struct_size = sizeof n;
    if (gptps_dedup_get_counts(g_dedup, &n) != GPTPS_OK) rc = 1;
    gptps_dedup_close(g_dedup);                       /* AFTER shutdown */

    for (c = 1; c <= CUSTOMERS; ++c) printf("customer %d: %d edits, last copied: %d\n", c, g_edited[c], g_copied[c]);
    printf("%d edits took %d syncs (%lu coalesced, %d resubmitted on FINISHED)\n",
           WEBHOOKS + 1, g_syncs, n.coalesced, g_again);
    if (behind || g_errors || g_again < 1 || g_syncs > WEBHOOKS + 1 || n.in_flight != 0
        || (unsigned long)g_syncs != n.submitted) rc = 1;
    printf("%s\n", rc ? "FAILED" : "ok");
    return rc;
}
