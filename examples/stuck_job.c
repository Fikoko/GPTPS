/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * stuck_job.c - stop the job that hangs, not the one that is only slow: gptps_watchdog.
 *
 * An import may honestly take hours, and a download may hang on a dead connection. One
 * timeout cannot serve both: long enough for the import, it leaves the hung download on
 * its worker for hours. The watchdog goes by silence instead of by run time. The import
 * reports its progress, which a progress bar wants anyway, and each report is a sign of
 * life; the download says nothing, so it is stopped after its interval.
 *
 *   sh tools/amalgamate.sh out --addons watchdog
 *   cc -std=c99 -Iout examples/stuck_job.c out/gptps.c out/gptps_watchdog.c -lpthread -ldl
 *   (macOS: drop -ldl. Windows, mingw: -std=gnu99 and neither library.)
 *
 * Prints that the download was silent and is stopped, and that the import, which ran
 * longer than any silence allowed it, finished. Takes about 1.3 s.
 */
#include "gptps.h"
#include "gptps_watchdog.h"
#include <stdio.h>
#include <string.h>

enum { IMPORT_STALE_MS = 1000, DOWNLOAD_STALE_MS = 200, IMPORT_MS = 1300 };

/* The outcome of each task: written on worker threads, so atomic. */
static int g_import_ok, g_download_cancelled, g_other, g_reports;

static gptps_status import_rows(gptps_ctx *ctx, void *ud)
{
    uint64_t t0 = gptps_now_ms(ctx), t;
    (void)ud;
    while ((t = gptps_now_ms(ctx) - t0) < IMPORT_MS) {   /* a row at a time ... */
        if (gptps_is_cancelled(ctx)) return GPTPS_E_CANCELLED;
        /* From the inner loop: the engine lets one report through per 100 ms and
         * answers the others GPTPS_E_BUSY, which is nothing to act on. A body with no
         * progress to report calls gptps_watchdog_beat(wd, ctx) instead. */
        (void)gptps_progress(ctx, t, IMPORT_MS);
    }
    return GPTPS_OK;
}

static gptps_status download(gptps_ctx *ctx, void *ud)
{
    (void)ud;
    /* The server went away. A stop is cooperative in-process: the body has to look. (A
     * PROGRAM task needs no such help: it is killed.) */
    while (!gptps_is_cancelled(ctx)) (void)gptps_now_ms(ctx);
    return GPTPS_E_CANCELLED;
}

/* Called once per silent run, on the watchdog's thread: log it, and choose. */
static gptps_watchdog_action on_stale(gptps_handle h, const char *task, uint64_t tag, uint64_t idle_ms, void *ud)
{
    (void)h; (void)tag; (void)ud;
    printf("%s: silent for %lu ms, stopping it\n", task, (unsigned long)idle_ms);
    return GPTPS_WATCHDOG_CANCEL;                     /* or _REQUEUE to run it again, or _SPARE */
}

static void on_event(const gptps_event *ev, void *ud)
{
    int *hit = NULL;
    (void)ud;
    if (ev->kind == GPTPS_EV_PROGRESS) hit = &g_reports;
    else if (ev->kind == GPTPS_EV_FINISHED) hit = strcmp(ev->task_name, "import") == 0 ? &g_import_ok : &g_other;
    else if (ev->kind == GPTPS_EV_FAILED)
        hit = strcmp(ev->task_name, "download") == 0 && ev->status == GPTPS_E_CANCELLED ? &g_download_cancelled : &g_other;
    if (hit) __atomic_add_fetch(hit, 1, __ATOMIC_SEQ_CST);
}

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
    gptps *e;
    gptps_config cfg;
    gptps_watchdog *wd;
    gptps_watchdog_config wc;
    gptps_watchdog_stats st;
    uint64_t t0;
    int rc = 0;

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 2;              /* one each, also on a one-CPU machine */
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) { fprintf(stderr, "open failed\n"); return 1; }
    gptps_set_event_cb(e, on_event, NULL);

    memset(&wc, 0, sizeof wc);
    wc.default_stale_ms = IMPORT_STALE_MS;            /* real ones: tens of seconds */
    wc.period_ms = 50;                                /* its own thread looks this often */
    wc.on_stale = on_stale;                           /* leave it out to just cancel */
    if (gptps_watchdog_install(e, &wc, &wd) != GPTPS_OK) return 1;    /* BEFORE submitting */
    if (gptps_watchdog_set_task(wd, "download", DOWNLOAD_STALE_MS) != GPTPS_OK) return 1;
    if (reg(e, "import", import_rows) != GPTPS_OK || reg(e, "download", download) != GPTPS_OK) return 1;

    if (gptps_submit(e, "import", NULL, 0, NULL) != GPTPS_OK) rc = 1;
    if (gptps_submit(e, "download", NULL, 0, NULL) != GPTPS_OK) rc = 1;

    t0 = gptps_now_ms(NULL);                          /* a real host does its own work here */
    while (__atomic_load_n(&g_import_ok, __ATOMIC_SEQ_CST) + __atomic_load_n(&g_download_cancelled, __ATOMIC_SEQ_CST)
           + __atomic_load_n(&g_other, __ATOMIC_SEQ_CST) < 2 && gptps_now_ms(NULL) - t0 < 10000) {}

    gptps_watchdog_stop(wd);                          /* BEFORE shutdown: its thread calls the engine */
    gptps_shutdown(e);
    if (gptps_watchdog_stats_get(wd, &st) != GPTPS_OK) rc = 1;
    gptps_watchdog_close(wd);                         /* AFTER shutdown */

    printf("import: %s after %d ms, with %s\n", g_import_ok ? "finished" : "did not finish", IMPORT_MS,
           g_reports ? "progress reports" : "NO REPORTS");
    if (g_import_ok != 1 || g_download_cancelled != 1 || g_other || st.cancelled != 1 || !g_reports) rc = 1;
    printf("%s\n", rc ? "FAILED" : "ok");
    return rc;
}
