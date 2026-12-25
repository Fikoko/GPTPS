/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * api_rate_limit.c - stay under a remote API's rate limit, with a default in the code
 * that the operator can change in the config file: gptps_ratelimit.
 *
 * The API allows so many calls a second and answers 429 past that. The program ships
 * with a careful rule for its "fetch" tasks, 2 a second; the operator here has bought a
 * bigger plan and says so in the TOML file - 100 a second, bursts of 3 - with no
 * recompile. Calls over the rate wait in the engine, holding no worker, and "parse"
 * tasks, which have no rule, are not held up by them.
 *
 *   sh tools/amalgamate.sh out --addons ratelimit
 *   cc -std=c99 -Iout examples/api_rate_limit.c out/gptps.c out/gptps_ratelimit.c -lpthread -ldl
 *   (macOS: drop -ldl. Windows, mingw: -std=gnu99 and neither library.)
 *
 * Prints the rule in force (the file's), and how long 12 calls took: at least 90 ms, for
 * 3 may start at once and the other 9 follow 10 ms apart. The rule in the code would
 * have taken 5.5 s.
 */
#include "gptps.h"
#include "gptps_ratelimit.h"
#include <stdio.h>
#include <string.h>

#define CFG_PATH "api_rate_limit.toml"
enum { CALLS = 12 };

static int g_fetched, g_parsed;                       /* workers count here, so atomic */

static gptps_status fetch(gptps_ctx *ctx, void *ud)
{
    (void)ctx; (void)ud;                              /* the HTTP call goes here */
    __atomic_add_fetch(&g_fetched, 1, __ATOMIC_SEQ_CST);
    return GPTPS_OK;
}

static gptps_status parse(gptps_ctx *ctx, void *ud)
{
    (void)ctx; (void)ud;
    __atomic_add_fetch(&g_parsed, 1, __ATOMIC_SEQ_CST);
    return GPTPS_OK;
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
    gptps_ratelimit *rl;
    gptps_ratelimit_stats st;
    char rate[GPTPS_SETTINGS_VALUE_MAX] = "", burst[GPTPS_SETTINGS_VALUE_MAX] = "";
    uint64_t t0, took;
    FILE *f;
    int i, rc = 0;

    /* the operator's file (you'd normally ship one beside your program) */
    f = fopen(CFG_PATH, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", CFG_PATH); return 1; }
    fputs("[tasks.fetch.ratelimit]\n"
          "rate  = \"100/s\"      # our plan since May\n"
          "burst = 3\n", f);
    fclose(f);

    if (gptps_open(CFG_PATH, &e) != GPTPS_OK) { fprintf(stderr, "open(%s) failed\n", CFG_PATH); return 1; }
    if (reg(e, "fetch", fetch) != GPTPS_OK || reg(e, "parse", parse) != GPTPS_OK) return 1;
    if (gptps_ratelimit_install(e, NULL, &rl) != GPTPS_OK) { fprintf(stderr, "ratelimit install failed\n"); return 1; }
    /* The compiled-in rule. This call also makes tasks.fetch.ratelimit.rate and .burst
     * settings, and the file's values for them win. (To leave the limit to the operator
     * alone, set count 0: unlimited until the file says otherwise.) */
    if (gptps_ratelimit_set(rl, "fetch", 2, 1000, 1) != GPTPS_OK) return 1;
    /* setup is done: a key in the file that nothing claimed is a typo */
    if (gptps_config_check(e) != GPTPS_OK) { fprintf(stderr, "%s has a key nothing uses\n", CFG_PATH); rc = 1; }

    gptps_settings_get(e, "tasks.fetch.ratelimit.rate", rate, sizeof rate);
    gptps_settings_get(e, "tasks.fetch.ratelimit.burst", burst, sizeof burst);
    printf("fetch: %s, bursts of %s\n", rate, burst);

    t0 = gptps_now_ms(NULL);
    for (i = 0; i < CALLS; ++i)
        if (gptps_submit(e, "fetch", NULL, 0, NULL) != GPTPS_OK || gptps_submit(e, "parse", NULL, 0, NULL) != GPTPS_OK) rc = 1;
    gptps_shutdown(e);                                /* finishes what is queued, then returns */
    took = gptps_now_ms(NULL) - t0;
    remove(CFG_PATH);

    st.struct_size = sizeof st;
    if (gptps_ratelimit_get_stats(rl, &st) != GPTPS_OK) rc = 1;
    gptps_ratelimit_close(rl);                        /* AFTER shutdown */

    printf("%d fetches and %d parses in %lu ms; a fetch was told to wait %llu times\n",
           g_fetched, g_parsed, (unsigned long)took, (unsigned long long)st.deferred);
    /* only a lower bound is checked: a busy machine may take longer, never less */
    if (g_fetched != CALLS || g_parsed != CALLS || took < 90 || st.deferred == 0
        || strcmp(rate, "100/s") != 0 || strcmp(burst, "3") != 0) rc = 1;
    printf("%s\n", rc ? "FAILED" : "ok");
    return rc;
}
