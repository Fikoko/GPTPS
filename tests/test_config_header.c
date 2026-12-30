/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_config_header.c - an engine set up from the header tools/gptps_config_header
 * makes is the engine gptps_open makes from the file itself: every setting of the
 * registry reads the same in both. config_header_gen.h is the tool's output for
 * tests/config_header.toml; the config_header_current test holds it to that.
 */
#include "gptps.h"
#include "config_header_gen.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static int ran;
static gptps_status body(gptps_ctx *ctx, void *u) { (void)ctx; (void)u; ++ran; return GPTPS_OK; }
static void quiet(gptps_log_level l, const char *m, void *u) { (void)l; (void)m; (void)u; }

typedef struct { unsigned limit, high; } app;      /* high may not pass limit */
static size_t rd_limit(void *u, char *b, size_t n) { return (size_t)snprintf(b, n, "%u", ((app *)u)->limit); }
static size_t rd_high(void *u, char *b, size_t n) { return (size_t)snprintf(b, n, "%u", ((app *)u)->high); }
static gptps_status wr_limit(void *u, const char *v) { ((app *)u)->limit = (unsigned)atoi(v); return GPTPS_OK; }
static gptps_status wr_high(void *u, const char *v)
{
    app *a = (app *)u;
    if ((unsigned)atoi(v) > a->limit) return GPTPS_E_INVAL;
    a->high = (unsigned)atoi(v);
    return GPTPS_OK;
}

static void reg(gptps *e, const char *name)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = body; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 4096;
    d.default_policy.struct_size = sizeof d.default_policy; d.default_policy.max_retries = 2;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static void setup(gptps *e, app *a, int all)
{
    gptps_setting_def s;
    a->limit = 50; a->high = 10;
    memset(&s, 0, sizeof s);
    s.struct_size = sizeof s; s.type = GPTPS_SETTING_UINT; s.hot = 1; s.target = a;
    s.key = "app.limit"; s.read = rd_limit; s.write = wr_limit;
    CHECK(gptps_register_setting(e, &s) == GPTPS_OK);
    s.key = "app.high"; s.read = rd_high; s.write = wr_high;
    CHECK(gptps_register_setting(e, &s) == GPTPS_OK);
    CHECK(gptps_define_global(e, "app.ratio", GPTPS_SETTING_DOUBLE, "1", NULL, 0) == GPTPS_OK);
    CHECK(gptps_define_global(e, "app.text", GPTPS_SETTING_STRING, "", NULL, 0) == GPTPS_OK);
    reg(e, "alpha");
    if (all) reg(e, "resize v2");
    reg(e, "plain");
}

int main(void)
{
    gptps *f = NULL, *h = NULL;
    gptps_config cf, ch;
    app af, ah;
    size_t i, n, ranq;
    const char *bad = "unset";
    char vf[1024], vh[1024];
    gptps_handle hd;

    gptps_set_log_sink(quiet, NULL);

    /* from the file, as the PC runs it */
    memset(&cf, 0, sizeof cf);
    cf.struct_size = sizeof cf; cf.limits.struct_size = sizeof cf.limits;
    cf.mode = GPTPS_RUN_MANUAL;
    cf.config_path = CONFIG_HEADER_TOML;
    if (gptps_open_ex(&cf, &f) != GPTPS_OK) { printf("FAIL open the file\n"); return 1; }
    setup(f, &af, 1);

    /* from the header, as the device does */
    dev_config(&ch);
    ch.mode = GPTPS_RUN_MANUAL;
    CHECK(ch.config_path == NULL);
    CHECK(ch.max_items == 16);
    CHECK(ch.limits.max_memory_bytes == (uint64_t)5905580032ull);
    if (gptps_open_ex(&ch, &h) != GPTPS_OK) { printf("FAIL open from the header\n"); return 1; }
    setup(h, &ah, 1);
    CHECK(dev_apply(h, &bad) == GPTPS_OK);
    CHECK(bad == NULL);

    n = gptps_settings_count(f);
    CHECK(n > 40 && n == gptps_settings_count(h));
    for (i = 0; i < n; ++i) {
        gptps_setting_info si;
        memset(&si, 0, sizeof si); si.struct_size = sizeof si;
        CHECK(gptps_settings_get_info(f, i, &si) == GPTPS_OK);
        CHECK(gptps_settings_get(f, si.key, vf, sizeof vf) == GPTPS_OK);
        if (gptps_settings_get(h, si.key, vh, sizeof vh) != GPTPS_OK) strcpy(vh, "(no such setting)");
        if (strcmp(vf, vh)) { printf("FAIL %s: file %s, header %s\n", si.key, vf, vh); ++fails; }
    }
    /* that the values are the file's, not two engines' equal defaults */
#define IS(k, v) CHECK(gptps_settings_get(h, k, vh, sizeof vh) == GPTPS_OK && !strcmp(vh, v))
    IS("limits.max_dead_letters", "0");
    IS("resources.gpu", "5000000000");
    IS("tasks.alpha.priority", "12");
    IS("tasks.alpha.max_retries", "4");
    IS("tasks.plain.priority", "-7");
    IS("tasks.resize v2.max_retries", "1");
    IS("tasks.resize v2.resources.gpu", "3");
    IS("app.high", "90");
    IS("app.text", "a \"quoted\" back\\slash, a trigraph ?" "?/ and \303\274" "1");

    /* it runs, and is bounded */
    CHECK(gptps_submit(h, "alpha", NULL, 0, &hd) == GPTPS_OK);
    for (i = 0; i < 10 && !ran; ++i) CHECK(gptps_step(h, &ranq) == GPTPS_OK);
    CHECK(ran == 1);
    gptps_shutdown(h);

    /* a key nothing defines is named, and the rest still applies */
    if (gptps_open_ex(&ch, &h) != GPTPS_OK) { printf("FAIL reopen\n"); return 1; }
    setup(h, &ah, 0);
    CHECK(dev_apply(h, &bad) == GPTPS_E_NOTFOUND);
    CHECK(bad && !strcmp(bad, "tasks.resize v2.max_retries"));
    CHECK(dev_apply(h, NULL) == GPTPS_E_NOTFOUND);
    IS("app.limit", "100");
    gptps_shutdown(h);
    gptps_shutdown(f);

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("config header: %lu settings the same from the file and from the header\n", (unsigned long)n);
    return 0;
}
