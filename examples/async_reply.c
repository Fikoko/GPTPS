/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * async_reply.c - tasks that wait without a thread: gptps_complete_later for a reply
 * that someone else brings, gptps_snooze for "not yet, ask me again" (ABI 2.12). Core
 * only, no add-on.
 *
 * A task that sends a request and blocks for the answer holds a worker for nothing. Here
 * "ask" sends the request, keeps a completion token and returns GPTPS_PENDING: the slot
 * is free at once, and the host's I/O loop ends the attempt with gptps_complete when the
 * reply arrives. A named resource, "connections", limits how many requests are out at
 * once, since the slots no longer do. "publish" needs all the answers: until they are
 * there it snoozes, which spends no retry, and it gives up by itself after a while.
 *
 * The engine is MANUAL and one loop does everything, as in an event-loop server; the
 * remote service is a table that answers the oldest request each time round. On a
 * THREADED engine gptps_complete may be called from any thread: guard the table then.
 *
 *   sh tools/amalgamate.sh out
 *   cc -std=c99 -Iout examples/async_reply.c out/gptps.c -lpthread -ldl
 *   (macOS: drop -ldl. Windows, mingw: -std=gnu99 and neither library.)
 *
 * Prints the five replies, never more than two requests out at once though there is one
 * slot, and the total "publish" found on its first and only attempt.
 */
#include "gptps.h"
#include <stdio.h>
#include <string.h>

enum { QUESTIONS = 5, CONNECTIONS = 2 };

/* ---- the remote service, and the replies so far --------------------------- */
typedef struct { gptps_completion token; int question; } request;
static request g_out[QUESTIONS];                      /* requests in flight, oldest first */
static int g_out_n, g_out_peak;
static int g_replies, g_sum;                          /* what the FINISHED callback collected */
static int g_published = -1;
static uint32_t g_publish_attempt;

static gptps_status ask(gptps_ctx *ctx, void *ud)
{
    request r;
    size_t n;
    const void *p = gptps_payload(ctx, &n);
    gptps_status st;
    (void)ud;
    if (n != sizeof r.question || g_out_n == QUESTIONS) return GPTPS_E_INVAL;
    memcpy(&r.question, p, sizeof r.question);
    st = gptps_complete_later(ctx, &r.token);         /* the token first, then send */
    if (st != GPTPS_OK) return st;
    g_out[g_out_n++] = r;
    if (g_out_n > g_out_peak) g_out_peak = g_out_n;
    return GPTPS_PENDING;                             /* the attempt stays open, the slot does not */
}

static gptps_status publish(gptps_ctx *ctx, void *ud)
{
    (void)ud;
    if (g_replies < QUESTIONS) {
        /* the engine never gives up on a snoozing item, so the body does */
        if (gptps_ctx_snoozes(ctx) >= 5000) return GPTPS_E_TIMEOUT;
        return gptps_snooze(ctx, 2);
    }
    return gptps_result_set(ctx, &g_sum, sizeof g_sum);
}

/* the I/O loop's part: one reply has come in for the oldest request */
static gptps_status deliver_reply(gptps *e)
{
    request r = g_out[0];
    int answer = r.question * r.question;
    memmove(g_out, g_out + 1, (size_t)--g_out_n * sizeof g_out[0]);
    /* A failed request would pass a status here instead, and the task's retries apply.
     * GPTPS_E_NOTFOUND: the attempt timed out or was cancelled meanwhile; drop the reply. */
    return gptps_complete(e, r.token, GPTPS_OK, &answer, sizeof answer);
}

static void on_event(const gptps_event *ev, void *ud)
{
    int v;
    (void)ud;
    if (ev->kind != GPTPS_EV_FINISHED || ev->result_len != sizeof v) return;
    memcpy(&v, ev->result, sizeof v);
    if (strcmp(ev->task_name, "ask") == 0) { printf("reply: %d\n", v); g_sum += v; ++g_replies; }
    else { g_published = v; g_publish_attempt = ev->attempt; }
}

static gptps_status reg(gptps *e, const char *name, gptps_run_fn run)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = run; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.timeout_seconds = 30;            /* covers a pending attempt too: a lost reply */
    return gptps_register_task(e, &d);
}

int main(void)
{
    gptps *e;
    gptps_config cfg;
    uint64_t t0, wake;
    size_t ran;
    int q, rc = 0;

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) { fprintf(stderr, "open failed\n"); return 1; }
    gptps_set_event_cb(e, on_event, NULL);
    if (reg(e, "ask", ask) != GPTPS_OK || reg(e, "publish", publish) != GPTPS_OK) return 1;
    if (gptps_define_resource(e, "connections", CONNECTIONS) != GPTPS_OK
        || gptps_set_task_resource_cost(e, "ask", "connections", 1) != GPTPS_OK) return 1;

    if (gptps_submit(e, "publish", NULL, 0, NULL) != GPTPS_OK) rc = 1;    /* before its inputs: it will wait */
    for (q = 1; q <= QUESTIONS; ++q) if (gptps_submit(e, "ask", &q, sizeof q, NULL) != GPTPS_OK) rc = 1;

    t0 = gptps_now_ms(NULL);
    while (g_published < 0 && gptps_now_ms(NULL) - t0 < 10000) {
        do { if (gptps_step(e, &ran) != GPTPS_OK) { ran = 0; rc = 1; } } while (ran);
        if (g_out_n && deliver_reply(e) != GPTPS_OK) rc = 1;
        /* a real loop blocks in poll() for this long, or until a socket is ready */
        if (gptps_next_wake_ms(e, &wake) != GPTPS_OK) rc = 1;
    }
    gptps_shutdown(e);

    printf("at most %d requests out at once\npublished: %d, on attempt %lu\n",
           g_out_peak, g_published, (unsigned long)g_publish_attempt);
    if (g_replies != QUESTIONS || g_published != 55 || g_out_peak != CONNECTIONS || g_publish_attempt != 1) rc = 1;
    printf("%s\n", rc ? "FAILED" : "ok");
    return rc;
}
