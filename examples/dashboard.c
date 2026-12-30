/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * dashboard.c - a live terminal dashboard over a running GPTPS engine, using the
 * tui add-on. On a real terminal it redraws continuously and takes hotkeys:
 *   [w] submit 'work'  [f] submit 'flaky'  [e] submit 'export'  [c] submit 'check'
 *   [k]/[j] scroll  [m] KPI level  [p] pause  [s] settings editor  [t] tasks  [?] help
 *   [q] quit
 * 'export' reports how far it is (gptps_progress) and 'check' waits for something outside
 * the engine by snoozing: the "now:" line under TASKS shows both. In the tasks pane, [h]
 * holds a type's queued work and releases it. RECENT forgets lines after ten minutes.
 * `m` steps how much is shown up the KPI ladder (minimal, gauge, problems, tasks,
 * normal, latency, full, then minimal again) and keeps what was collected; the setting
 * tui.kpi sets how much is collected, and so its own CPU/RAM cost; `s` opens a live editor over the unified
 * settings registry (navigate with j/k, Enter to edit, w to save).
 *
 * On a terminal it also keeps a statistics history, one JSON line every few seconds, in
 * ./gptps-demo-stats: a new file every hour, deleted after a week. Those limits are the
 * settings statslog.rotate, statslog.keep and statslog.keep_files - edit them with [s].
 * Run it headless (no TTY) and gptps_tui_run() simply returns - the engine still drains
 * the work, and no file is written.
 *
 *   cc dashboard.c gptps.c addons/gptps_tui.c addons/gptps_stats.c addons/gptps_statslog.c \
 *      -lpthread -ldl                               (amalgamation; Win: drop -lpthread -ldl)
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include "gptps_stats.h"
#include "gptps_statslog.h"
#include "gptps_tui.h"
#include <stdio.h>
#include <string.h>
#if defined(_WIN32)
#  include <windows.h>
#  include <direct.h>
#  include <io.h>
#  define mkdir_one(p) _mkdir(p)
#  define is_terminal() (_isatty(0) && _isatty(1))
#else
#  include <pthread.h>
#  include <sys/stat.h>
#  include <time.h>
#  include <unistd.h>
#  define mkdir_one(p) mkdir((p), 0755)
#  define is_terminal() (isatty(0) && isatty(1))
#endif
#define STATS_DIR     "gptps-demo-stats"
#define STATS_EVERY_S 5

/* a task that does ~120 ms of (cancellable) work, so activity is visible */
static gptps_status work(gptps_ctx *ctx, void *ud)
{
    uint64_t start = gptps_now_ms(ctx);
    (void)ud;
    while (!gptps_is_cancelled(ctx))
        if (gptps_now_ms(ctx) - start > 120) break;
    return GPTPS_OK;
}
/* a task that fails about half its attempts, so retries and dead-letters show. Each
 * attempt flips its own coin: a hash of the time and an attempt counter. The time's
 * parity alone was one coin for the whole run - the items start in the same millisecond
 * and a retry follows at once (no backoff) - so every attempt passed, or every one
 * failed. The counter is bumped on worker threads: atomically. */
static int g_attempts;
static gptps_status flaky(gptps_ctx *ctx, void *ud)
{
    uint64_t x = gptps_now_ms(ctx);
    (void)ud;
    x ^= (uint64_t)(unsigned)__atomic_add_fetch(&g_attempts, 1, __ATOMIC_SEQ_CST) * 0x9E3779B97F4A7C15u;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9u;       /* splitmix64's finalizer */
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBu;
    x ^= x >> 31;
    return (x & 1) ? GPTPS_OK : GPTPS_E_TASK;
}

static void nap(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000; ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

/* a longer job that says how far it has got. The call may sit in an inner loop: the engine
 * passes on at most one report every 100 ms. */
static gptps_status export_rows(gptps_ctx *ctx, void *ud)
{
    uint64_t row, rows = 400;
    (void)ud;
    for (row = 0; row < rows; ++row) {
        if (gptps_is_cancelled(ctx)) return GPTPS_E_CANCELLED;
        gptps_progress(ctx, row, rows);
        nap(20);                         /* one row's work */
    }
    return GPTPS_OK;
}

/* a job that waits for something outside the engine (here: it is ready at the sixth look).
 * It snoozes between looks, so while it waits it holds no slot and no memory. */
static gptps_status check(gptps_ctx *ctx, void *ud)
{
    (void)ud;
    return gptps_ctx_snoozes(ctx) < 5 ? gptps_snooze(ctx, 3000) : GPTPS_OK;
}

/* The host's statistics writer: a thread of its own, since gptps_tui_run has the main one
 * and a slow disk must not hold the dashboard up. */
static int g_log_stop;
static void log_loop(gptps_statslog *lg)
{
    int tenths = 0;
    while (!__atomic_load_n(&g_log_stop, __ATOMIC_ACQUIRE)) {
        if (tenths++ % (STATS_EVERY_S * 10) == 0) (void)gptps_statslog_write(lg);   /* a failure is logged and counted */
        nap(100);
    }
}
#if defined(_WIN32)
typedef HANDLE log_thread;
static DWORD WINAPI log_main(LPVOID p) { log_loop((gptps_statslog *)p); return 0; }
static int  log_start(log_thread *th, gptps_statslog *lg) { *th = CreateThread(NULL, 0, log_main, lg, 0, NULL); return *th != NULL; }
static void log_join(log_thread th) { WaitForSingleObject(th, INFINITE); CloseHandle(th); }
#else
typedef pthread_t log_thread;
static void *log_main(void *p) { log_loop((gptps_statslog *)p); return NULL; }
static int  log_start(log_thread *th, gptps_statslog *lg) { return pthread_create(th, NULL, log_main, lg) == 0; }
static void log_join(log_thread th) { pthread_join(th, NULL); }
#endif

/* The history's file and its limits. NULL without it: the demo runs on. */
static gptps_statslog *open_log(gptps *e, gptps_stats *st)
{
    gptps_statslog_config c;
    (void)mkdir_one(STATS_DIR);          /* the host owns the directory; statslog never creates it */
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c;
    c.dir = STATS_DIR;
    c.rotate = "1h";                     /* a new file every hour ... */
    c.keep = "7d";                       /* ... deleted a week after it ended ... */
    c.keep_files = 48;                   /* ... and never more than these */
    return gptps_statslog_open(e, st, &c);   /* NULL: a WARN has said why */
}

static void reg(gptps *e, const char *name, gptps_run_fn fn, uint32_t retries)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1u << 20;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = retries;
    gptps_register_task(e, &d);
}

int main(void)
{
    gptps *engine;
    gptps_tui *tui;
    gptps_tui_config cfg;
    gptps_stats *stats = NULL;
    gptps_statslog *slog = NULL;
    log_thread th;
    gptps_handle h;
    int i, live = is_terminal(), logging = 0;

    /* the library's own warnings: on the dashboard's status line, not across its frame */
    gptps_set_log_sink(gptps_tui_log_sink, NULL);
    if (gptps_open(NULL, &engine) != GPTPS_OK) { fprintf(stderr, "open failed\n"); return 1; }

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.title = "GPTPS live demo";
    cfg.refresh_ms = 120;
    cfg.settings_path = "gptps_settings.toml";   /* where the [s] pane's save writes */
    cfg.color = -1; cfg.interactive = -1;        /* auto: on when attached to a terminal */
    cfg.unicode = -1;                            /* auto: box rules + block gauge with color */
    cfg.recent_lines = 40;                       /* problems kept: all that 6 flaky jobs can report at once */
    cfg.recent_keep_s = 600;                     /* RECENT forgets a line after ten minutes (0: never) */
    tui = gptps_tui_install(engine, &cfg);
    if (!tui) { gptps_shutdown(engine); return 1; }
    if (live && (stats = gptps_stats_install(engine)) != NULL &&       /* before the first submit */
        (slog = open_log(engine, stats)) != NULL)
        logging = log_start(&th, slog);

    reg(engine, "work",  work,  0);
    reg(engine, "flaky", flaky, 2);
    reg(engine, "export", export_rows, 0);
    reg(engine, "check",  check, 0);
    gptps_tui_add_task(tui, "work",  "Work",  'w', NULL, 0);   /* [w] submits work  */
    gptps_tui_add_task(tui, "flaky", "Flaky", 'f', NULL, 0);   /* [f] submits flaky */
    gptps_tui_add_task(tui, "export", "Export", 'e', NULL, 0);
    gptps_tui_add_task(tui, "check",  "Check",  'c', NULL, 0);

    for (i = 0; i < 12; ++i) gptps_submit(engine, "work",  NULL, 0, &h);
    for (i = 0; i < 6;  ++i) gptps_submit(engine, "flaky", NULL, 0, &h);

    if (live) {                          /* the two slow ones: only when someone watches */
        gptps_submit(engine, "export", NULL, 0, &h);
        gptps_submit(engine, "check",  NULL, 0, &h);
    }

    gptps_tui_run(tui);     /* live on a TTY; returns at once headless */

    /* [q]: stop the slow ones rather than wait for them */
    gptps_cancel_task_items(engine, "export", GPTPS_CANCEL_RUNNING, NULL);
    gptps_cancel_task_items(engine, "check",  GPTPS_CANCEL_RUNNING, NULL);
    gptps_shutdown(engine); /* drains remaining work */
    if (logging) { __atomic_store_n(&g_log_stop, 1, __ATOMIC_RELEASE); log_join(th); }
    if (slog) {             /* after shutdown: the final totals, then the log, then what it reads */
        gptps_statslog_health_info lh;
        gptps_statslog_write(slog);
        memset(&lh, 0, sizeof lh);
        lh.struct_size = sizeof lh;
        if (gptps_statslog_health(slog, &lh) == GPTPS_OK)
            printf("statistics history: %s/%s (%llu lines this run)\n", STATS_DIR, lh.current_file,
                   (unsigned long long)lh.lines);
        gptps_statslog_close(slog);
    }
    gptps_tui_close(tui);   /* after shutdown */
    if (stats) gptps_stats_close(stats);
    printf("dashboard demo done.\n");
    return 0;
}
