/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_addon_settings.c - the settings of gptps_watchdog, gptps_timer, gptps_dedup,
 * gptps_retry and gptps_adapt, together on one engine, as the dashboard shows them.
 *
 *  1) each is in the enumeration the settings pane is made from, and nothing else under
 *     those names is: a new one must be added here;
 *  2) each is on a frame of the real settings pane, with its value;
 *  3) typed into the pane, a value takes effect, and one out of range is refused there.
 *
 * What each one does is the add-on's own test's. The dashboard is compiled in, for the
 * pane's selection.
 */
#include "../addons/gptps_tui.c"   /* first: it sets the feature macros */
#include "gptps_watchdog.h"
#include "gptps_timer.h"
#include "gptps_dedup.h"
#include "gptps_retry.h"
#include "gptps_adapt.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

/* key, the value it has here, a value to type, one to be refused (NULL: it takes any) */
static const struct { const char *key, *value, *typed, *bad; } K[] = {
    { "watchdog.default_stale_ms",   "30000", "45000",   "-1" },
    { "watchdog.action",             "cancel", "requeue", "spare" },
    { "watchdog.period_ms",          "500",   "600",     "0" },
    { "tasks.job.watchdog.stale_ms", "2500",  "-1",      "-2" },
    { "timer.lead_ms",               "1000",  "0",       "-1" },
    { "timer.misfire_grace_ms",      "1000",  "2000",    "x" },
    { "dedup.recent_ttl_ms",         "0",     "60000",   "-1" },
    { "dedup.remember_failed",       "false", "true",    "maybe" },
    { "retry.wait_ms",               "0",     "-1",      "-2" },
    { "retry.multiplier_pct",        "100",   "200",     "99" },
    { "retry.max_wait_ms",           "0",     "30000",   "-1" },
    { "retry.jitter",                "none",  "full",    "some" },
    { "tasks.job.retry.wait_ms",     "250",   "300",     "-2" },
    { "tasks.job.retry.multiplier_pct", "150", "100",    "0" },
    { "tasks.job.retry.max_wait_ms", "0",     "9000",    "-1" },
    { "tasks.job.retry.jitter",      "none",  "equal",   "FULL" },
    { "adapt.auto_apply",            "false", "true",    "on" },
    { "adapt.headroom_pct",          "25",    "40",      "0" },
    { "adapt.min_samples",           "5",     "3",       "0" },
    { "adapt.grow_pct",              "50",    "75",      "0" },
    { "adapt.floor_bytes",           "0",     "1048576", "-1" }
};
#define NK (sizeof K / sizeof K[0])

static gptps_status job(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }

static int ours(const char *key)
{
    return strncmp(key, "watchdog.", 9) == 0 || strncmp(key, "timer.", 6) == 0 || strncmp(key, "dedup.", 6) == 0 ||
           strncmp(key, "retry.", 6) == 0 || strncmp(key, "adapt.", 6) == 0 ||
           strstr(key, ".watchdog.") != NULL || strstr(key, ".retry.") != NULL;
}

static int is(gptps *e, const char *key, const char *want)
{
    char v[GPTPS_SETTINGS_VALUE_MAX];
    if (gptps_settings_get(e, key, v, sizeof v) == GPTPS_OK && strcmp(v, want) == 0) return 1;
    printf("%s is not %s\n", key, want);
    return 0;
}

/* the frame's line that holds `key` also holds `value` */
static int on_frame(const char *frame, const char *key, const char *value)
{
    const char *l = strstr(frame, key), *end, *v;
    if (!l) return 0;
    end = strchr(l, '\n');
    v = strstr(l + strlen(key), value);
    return v != NULL && (!end || v < end);
}

static void type_in(gptps_tui *t, const char *s)
{
    int i;
    CHECK(gptps_tui_press(t, '\r') == 4);                    /* opens the editor */
    for (i = 0; i < 40; ++i) gptps_tui_press(t, 127);        /* over what it starts with */
    while (*s) gptps_tui_press(t, (unsigned char)*s++);
    gptps_tui_press(t, '\r');
}

/* 4) A host's own setting whose write accessor calls an add-on's setter, as hosts could
 * before the setters registered settings: it returns, applies, and registers nothing
 * from there; the first call from outside registers the type's setting. */
static gptps_watchdog *h_wd;
static gptps_retry *h_rt;
static unsigned h_ms = 100;
static gptps_status h_get;
static gptps *h_e;
static size_t h_read(void *t, char *b, size_t c) { (void)t; return (size_t)snprintf(b, c, "%u", h_ms); }
static gptps_status h_set(void)
{
    gptps_retry_rule x;
    gptps_status st = gptps_watchdog_set_task(h_wd, "mine", h_ms);
    memset(&x, 0, sizeof x);
    x.struct_size = sizeof x; x.task_name = "mine"; x.match = GPTPS_RETRY_MATCH_ANY; x.wait_ms = h_ms;
    return st != GPTPS_OK ? st : gptps_retry_set(h_rt, &x);
}
static gptps_status h_write(void *t, const char *v)
{
    char b[GPTPS_SETTINGS_VALUE_MAX];
    (void)t;
    h_ms = (unsigned)strtoul(v, NULL, 10);
    h_get = gptps_settings_get(h_e, "limits.max_dead_letters", b, sizeof b);
    return h_set();
}
static void setter_in_accessor(void)
{
    gptps_config cfg;
    gptps_setting_def d;
    char b[GPTPS_SETTINGS_VALUE_MAX];
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits; cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &h_e) == GPTPS_OK);
    if (!h_e) return;
    CHECK(gptps_watchdog_install(h_e, NULL, &h_wd) == GPTPS_OK && gptps_retry_install(h_e, &h_rt) == GPTPS_OK);
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.key = "myapp.ms"; d.type = GPTPS_SETTING_UINT; d.hot = 1; d.desc = "x";
    d.read = h_read; d.write = h_write;
    CHECK(gptps_register_setting(h_e, &d) == GPTPS_OK);
    CHECK(gptps_settings_set(h_e, "myapp.ms", "250") == GPTPS_OK && h_ms == 250);
    CHECK(h_get == GPTPS_E_BUSY);
    CHECK(gptps_settings_get(h_e, "tasks.mine.watchdog.stale_ms", b, sizeof b) == GPTPS_E_NOTFOUND);
    CHECK(h_set() == GPTPS_OK);                 /* from outside: now they exist */
    CHECK(gptps_settings_set(h_e, "myapp.ms", "300") == GPTPS_OK);
    CHECK(gptps_settings_get(h_e, "tasks.mine.watchdog.stale_ms", b, sizeof b) == GPTPS_OK && strcmp(b, "300") == 0);
    CHECK(gptps_settings_get(h_e, "tasks.mine.retry.wait_ms", b, sizeof b) == GPTPS_OK && strcmp(b, "300") == 0);
    gptps_shutdown(h_e);
    gptps_watchdog_close(h_wd);
    gptps_retry_close(h_rt);
}

int main(void)
{
    static char frame[131072];
    gptps_config cfg;
    gptps_tui_config tc;
    gptps_task_def d;
    gptps_watchdog_config wc;
    gptps_retry_rule x;
    gptps *e = NULL;
    gptps_tui *t;
    gptps_watchdog *wd = NULL;
    gptps_timer *tm;
    gptps_dedup *dd;
    gptps_retry *r = NULL;
    gptps_adapt *a;
    size_t i, j, n, found = 0;

    setter_in_accessor();
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1; cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return 1;
    memset(&tc, 0, sizeof tc);
    tc.struct_size = sizeof tc; tc.interactive = 1;
    t = gptps_tui_install(e, &tc);
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "job"; d.run = job;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    memset(&wc, 0, sizeof wc);
    wc.default_stale_ms = 30000; wc.period_ms = 500;
    CHECK(gptps_watchdog_install(e, &wc, &wd) == GPTPS_OK);
    CHECK(gptps_watchdog_set_task(wd, "job", 2500) == GPTPS_OK);
    tm = gptps_timer_create(e, NULL);
    dd = gptps_dedup_install(e, NULL);
    CHECK(gptps_retry_install(e, &r) == GPTPS_OK);
    memset(&x, 0, sizeof x);
    x.struct_size = sizeof x; x.task_name = "job"; x.match = GPTPS_RETRY_MATCH_ANY;
    x.wait_ms = 250; x.multiplier_pct = 150;
    CHECK(gptps_retry_set(r, &x) == GPTPS_OK);
    a = gptps_adapt_open(e, NULL);
    CHECK(t && wd && tm && dd && r && a);
    if (!(t && wd && tm && dd && r && a)) return 1;

    /* 1) */
    n = gptps_settings_count(e);
    for (i = 0; i < n; ++i) {
        gptps_setting_info in;
        memset(&in, 0, sizeof in); in.struct_size = sizeof in;
        CHECK(gptps_settings_get_info(e, i, &in) == GPTPS_OK);
        if (!ours(in.key_copy)) continue;
        for (j = 0; j < NK && strcmp(K[j].key, in.key_copy) != 0; ++j) {}
        if (j == NK) { printf("%s is not in this test's table\n", in.key_copy); ++fails; continue; }
        ++found;
        CHECK(in.hot && in.desc_copy[0]);
        CHECK(is(e, K[j].key, K[j].value));

        /* 2) */
        if (gptps_tui_press(t, 's') != 4) gptps_tui_press(t, 's');
        t->sel = (int)i;
        t->cols = 160; t->rows = 50;
        CHECK(gptps_tui_render(t, frame, sizeof frame) > 0);
        if (!on_frame(frame, K[j].key, K[j].value)) {
            printf("%s = %s is not on the settings pane\n", K[j].key, K[j].value);
            ++fails;
        }

        /* 3) */
        type_in(t, K[j].typed);
        CHECK(is(e, K[j].key, K[j].typed));
        CHECK(gptps_tui_render(t, frame, sizeof frame) > 0 && on_frame(frame, K[j].key, K[j].typed));
        type_in(t, K[j].bad);
        gptps_tui_press(t, 27);                              /* out of the editor, if it stayed */
        CHECK(is(e, K[j].key, K[j].typed));
    }
    CHECK(found == NK);

    gptps_watchdog_stop(wd);
    CHECK(gptps_timer_stop(tm, 0) == GPTPS_OK);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_adapt_close(a);
    gptps_retry_close(r);
    gptps_dedup_close(dd);
    gptps_timer_close(tm);
    gptps_watchdog_close(wd);
    gptps_tui_close(t);
    if (fails) { printf("test_addon_settings: %d failure(s)\n", fails); return 1; }
    printf("test_addon_settings: %u settings, all on the dashboard\n", (unsigned)found);
    return 0;
}
