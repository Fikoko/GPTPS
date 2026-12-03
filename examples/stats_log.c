/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * stats_log.c - statistics history on disk with gptps_statslog (1.15).
 *
 * gptps_stats keeps the counters in memory; gptps_statslog appends a snapshot of them as
 * one JSON line each time the host asks. Here: a new file every day (at midnight UTC),
 * files older than 30 days deleted. The host decides when a point of history is taken -
 * typically from a timer it already has, once a minute; this example takes one after each
 * batch of work, so it finishes at once.
 *
 *   example_stats_log [DIR]     DIR must exist or be creatable (default: ./stats_history)
 *
 * It checks what it wrote and, run by ctest (a DIR argument), removes it again.
 *
 *   cc stats_log.c gptps.c gptps_stats.c gptps_statslog.c -lpthread -ldl
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include "gptps_stats.h"
#include "gptps_statslog.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#  include <direct.h>
#  define mkdir_one(p) _mkdir(p)
#  define rmdir_one(p) _rmdir(p)
#else
#  include <sys/stat.h>
#  include <unistd.h>
#  define mkdir_one(p) mkdir((p), 0755)
#  define rmdir_one(p) rmdir(p)
#endif

static gptps_status resize(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_OK; }
static gptps_status upload(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_E_TASK; }

static int reg(gptps *e, const char *name, gptps_run_fn fn)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1;
    d.default_policy.struct_size = sizeof d.default_policy;
    return gptps_register_task(e, &d) == GPTPS_OK;
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "stats_history";
    gptps_config cfg;
    gptps *e = NULL;
    gptps_stats *st;
    gptps_statslog_config lc;
    gptps_statslog *lg;
    gptps_statslog_health_info h;
    char path[2048], line[8192];
    FILE *f;
    int round, lines = 0, rc = 0;

    (void)mkdir_one(dir);                       /* the host owns the directory; statslog never creates it */

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.mode = GPTPS_RUN_MANUAL;                /* this example drives the engine itself */
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) { fprintf(stderr, "cannot open the engine\n"); return 1; }
    st = gptps_stats_install(e);                /* BEFORE submitting work */
    if (!st || !reg(e, "resize", resize) || !reg(e, "upload", upload)) { fprintf(stderr, "setup failed\n"); return 1; }

    memset(&lc, 0, sizeof lc);
    lc.struct_size = sizeof lc;
    lc.dir = dir;
    lc.rotate = "1d";                           /* a file a day, from midnight UTC */
    lc.keep = "30d";                            /* delete files that ended more than 30 days ago */
    lg = gptps_statslog_open(e, st, &lc);       /* NULL (and a WARN saying why) on a bad value */
    if (!lg) { fprintf(stderr, "gptps_statslog_open refused the config (see the WARN)\n"); return 1; }

    for (round = 0; round < 3; ++round) {
        gptps_handle hd;
        size_t n;
        int i;
        for (i = 0; i < 4; ++i) (void)gptps_submit(e, "resize", NULL, 0, &hd);
        (void)gptps_submit(e, "upload", NULL, 0, &hd);
        do { gptps_step(e, &n); } while (n);
        /* a real host: from its own timer, e.g. once a minute */
        if (gptps_statslog_write(lg) != GPTPS_OK) rc = 1;
    }

    gptps_shutdown(e);
    if (gptps_statslog_write(lg) != GPTPS_OK) rc = 1;   /* the final totals, after shutdown */
    h.struct_size = sizeof h;
    gptps_statslog_health(lg, &h);
    printf("statslog: %llu lines, %llu bytes in %s/%s; %llu lost, %llu files deleted\n",
           (unsigned long long)h.lines, (unsigned long long)h.bytes, dir, h.current_file,
           (unsigned long long)h.lines_lost, (unsigned long long)h.files_deleted);
    snprintf(path, sizeof path, "%s/%s", dir, h.current_file);
    gptps_statslog_close(lg);                   /* after shutdown, before the stats object */
    gptps_stats_close(st);

    f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot read %s\n", path); return 1; }
    while (fgets(line, sizeof line, f)) {
        ++lines;
        if (lines == 4) printf("last line: %.200s...\n", line);
        if (strncmp(line, "{\"v\":1,\"ts\":\"", 13) != 0) rc = 1;
    }
    fclose(f);
    if (lines < 4 || h.lines != 4 || h.lines_lost != 0) rc = 1;
    if (strstr(line, "\"totals\":{\"queued\":15,") == NULL) rc = 1;   /* 3 rounds of 5 */
    if (argc > 1) { remove(path); rmdir_one(dir); }    /* ctest: leave nothing behind */
    printf("%s\n", rc ? "FAILED" : "ok");
    return rc;
}
