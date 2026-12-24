/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * recurring_jobs.c - a poll every so many ms and a report every weekday night, with no
 * cron daemon: gptps_timer.
 *
 * A sleep loop drifts by however long the work takes, and starts a second poll on top of
 * a slow first one, or stops polling while one hangs. A gptps_timer schedule keeps to
 * its grid (release k is start + k * period), says what to do when the previous run is
 * still going (here: SKIP that release), and submits ordinary items, so priorities,
 * retries, events and the dashboard apply to them. Cron schedules take the usual five
 * fields, in UTC plus a fixed offset.
 *
 *   sh tools/amalgamate.sh out --addons timer
 *   cc -std=c99 -Iout examples/recurring_jobs.c out/gptps.c out/gptps_timer.c -lpthread -ldl
 *   (macOS: drop -ldl. Windows, mingw: -std=gnu99 and neither library.)
 *
 * Prints when the report is due next, then six polls as they run, the third of them slow
 * enough that the releases it runs into are skipped, then the schedule's counters.
 */
#include "gptps.h"
#include "gptps_timer.h"
#include <stdio.h>
#include <string.h>

enum { POLLS = 6, PERIOD_MS = 40 };

static int g_polls, g_active, g_overlaps, g_wrong;    /* workers write these, so atomic */

static gptps_status poll_inbox(gptps_ctx *ctx, void *ud)
{
    /* the tag says which schedule, and which of its occurrences (from 1) */
    uint32_t seq = GPTPS_TIMER_TAG_SEQ(gptps_ctx_tag(ctx));
    uint64_t t0 = gptps_now_ms(ctx);
    size_t n;
    const char *box = (const char *)gptps_payload(ctx, &n);
    (void)ud;
    if (__atomic_add_fetch(&g_active, 1, __ATOMIC_SEQ_CST) != 1) __atomic_add_fetch(&g_overlaps, 1, __ATOMIC_SEQ_CST);
    if (n != 5 || memcmp(box, "inbox", 5) != 0) __atomic_add_fetch(&g_wrong, 1, __ATOMIC_SEQ_CST);
    if (seq <= POLLS) printf("  poll %lu of %.*s%s\n", (unsigned long)seq, (int)n, box, seq == 3 ? " (slow)" : "");
    while (seq == 3 && gptps_now_ms(ctx) - t0 < 3 * PERIOD_MS) {}   /* outlasts its period */
    __atomic_sub_fetch(&g_active, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_polls, 1, __ATOMIC_SEQ_CST);
    return GPTPS_OK;
}

static gptps_status report(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_OK; }

static gptps_status reg(gptps *e, const char *name, gptps_run_fn run)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = run; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    return gptps_register_task(e, &d);
}

int main(void)
{
    static const char NIGHTLY[] = "30 2 * * MON-FRI";      /* 02:30 */
    const int64_t friday_noon = 1767355200000;             /* 2026-01-02 12:00 UTC */
    gptps *e;
    gptps_timer *tm;
    gptps_timer_job job;
    gptps_timer_id poll_id, report_id;
    gptps_timer_info in;
    int64_t due = 0;
    uint64_t t0;
    int rc = 0;

    if (gptps_open(NULL, &e) != GPTPS_OK) { fprintf(stderr, "open failed\n"); return 1; }
    tm = gptps_timer_create(e, NULL);                 /* BEFORE submitting anything */
    if (!tm || reg(e, "poll", poll_inbox) != GPTPS_OK || reg(e, "report", report) != GPTPS_OK) {
        fprintf(stderr, "setup failed\n"); return 1;
    }

    memset(&job, 0, sizeof job);
    job.struct_size = sizeof job;
    job.task_name = "report";
    if (gptps_timer_add_cron(tm, &job, NIGHTLY, 0, &report_id) != GPTPS_OK) return 1;
    /* the same arithmetic without a timer: also how to check a spec a user typed */
    if (gptps_timer_cron_next(NIGHTLY, 0, friday_noon, &due) != GPTPS_OK) rc = 1;
    printf("report \"%s\": from Friday noon, due in %ld h %ld min\n", NIGHTLY,
           (long)((due - friday_noon) / 3600000), (long)((due - friday_noon) / 60000 % 60));
    if (due != 1767580200000) rc = 1;                 /* Monday 2026-01-05 02:30 UTC */

    job.task_name = "poll"; job.payload = "inbox"; job.len = 5;     /* copied */
    job.overlap = GPTPS_TIMER_OVERLAP_SKIP;           /* never two polls at once */
    if (gptps_timer_add_interval(tm, &job, PERIOD_MS, 0, &poll_id) != GPTPS_OK) return 1;
    if (gptps_timer_start(tm) != GPTPS_OK) return 1;  /* its own thread, as this engine is THREADED */

    /* a real host does its own work here */
    t0 = gptps_now_ms(NULL);
    while (__atomic_load_n(&g_polls, __ATOMIC_SEQ_CST) < POLLS && gptps_now_ms(NULL) - t0 < 10000) {}

    gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL);    /* BEFORE shutdown: nothing more is submitted */
    in.struct_size = sizeof in;
    if (gptps_timer_get_info(tm, poll_id, &in) != GPTPS_OK) rc = 1;
    gptps_shutdown(e);
    gptps_timer_close(tm);                            /* AFTER shutdown */

    printf("poll: %llu submitted, %llu releases skipped because one was still running\n",
           (unsigned long long)in.fired, (unsigned long long)in.skipped_overlap);
    if (g_polls < POLLS || g_overlaps || g_wrong || in.submit_errors) rc = 1;
    printf("%s\n", rc ? "FAILED" : "ok");
    return rc;
}
