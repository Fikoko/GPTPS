/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_adapt.c - addons/gptps_adapt: declarations from measured peaks.
 *
 *  1) No suggestion before min_samples measured attempts (apply says GPTPS_E_BUSY);
 *     then largest peak + headroom, rounded up to a MiB, and apply writes it to
 *     tasks.<t>.mem_bytes.
 *  2) A job that hits its cap is grown from the declaration it hit, at once.
 *  3) auto_apply writes the suggestion without being asked.
 *  4) An in-process task is never adapted: it has no measurements - and with
 *     measure.inproc_cpu on, when it carries its CPU time, it still is not, even when
 *     its body returns GPTPS_E_NOMEM and auto_apply is set.
 *  5) The settings: listed, checked, read back; a change works the suggestion out again
 *     at once, from the evidence kept, and writes nothing until the next measured attempt
 *     - and only with auto_apply on; a config file over the host's config; saved and
 *     opened again; two gptps_adapt on one engine.
 *
 * The jobs declare 8 MiB: below the executor's 16 MiB cap floor, so no RLIMIT_AS
 * meets a sanitizer runtime's address-space reservations, as in test_measure. POSIX
 * only (GPTPS_EXEC_OOP).
 */
#define _POSIX_C_SOURCE 200809L
#include "gptps.h"
#include "gptps_adapt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#include "addon_settings.h"

#define MiB (1024ull * 1024ull)

static gptps_status take40(gptps_ctx *ctx, void *ud)
{
    size_t n = (size_t)(40 * MiB);
    volatile char *p = (volatile char *)malloc(n);
    size_t i;
    (void)ctx; (void)ud;
    if (!p) return GPTPS_E_NOMEM;
    for (i = 0; i < n; i += 4096) p[i] = 1;     /* resident, not just reserved */
    free((void *)p);
    return GPTPS_OK;
}
static gptps_status oom(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_E_NOMEM; }
static gptps_status quick(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_OK; }

static gptps *open_manual(void)
{
    gptps_config cfg; gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.limits.max_memory_bytes = 64ull * 1024 * MiB;  /* room for whatever is suggested */
    cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    return e;
}

static void reg(gptps *e, const char *name, gptps_run_fn fn, gptps_exec_kind k)
{
    gptps_task_def d; memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = k;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 8 * MiB;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.timeout_seconds = 30;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static void run(gptps *e, const char *task, int n)
{
    size_t ran; int i;
    for (i = 0; i < n; ++i) CHECK(gptps_submit(e, task, NULL, 0, NULL) == GPTPS_OK);
    while (gptps_step(e, &ran) == GPTPS_OK && ran) { }
}

static uint64_t setting(gptps *e, const char *key)
{
    char buf[64];
    if (gptps_settings_get(e, key, buf, sizeof buf) != GPTPS_OK) return 0;
    return strtoull(buf, NULL, 10);
}

static uint64_t suggested(gptps_adapt *a, const char *task)
{
    gptps_adapt_report r;
    memset(&r, 0, sizeof r); r.struct_size = sizeof r;
    CHECK(gptps_adapt_get(a, task, &r) == GPTPS_OK);
    return r.suggested;
}

/* rounded up to a MiB, as the header says */
static uint64_t up(uint64_t x) { return (x + MiB - 1) / MiB * MiB; }

static void case_settings(void)
{
    static const char PATH[] = "test_adapt_settings.toml", SAVED[] = "test_adapt_saved.toml";
    static const char *const PCT[] = { "adapt.headroom_pct", "adapt.min_samples", "adapt.grow_pct" };
    gptps *e = open_manual();
    gptps_adapt *a, *b;
    gptps_adapt_config c;
    gptps_adapt_report r;
    size_t i;

    gptps_set_log_sink(as_sink, NULL);
    as_warns = 0;
    CHECK(as_absent(e, "adapt.auto_apply"));
    a = gptps_adapt_open(e, NULL);
    CHECK(a != NULL && as_warns == 0);
    CHECK(as_listed(e, "adapt.headroom_pct", GPTPS_SETTING_UINT, "25"));
    CHECK(as_listed(e, "adapt.min_samples", GPTPS_SETTING_UINT, "5"));
    CHECK(as_listed(e, "adapt.grow_pct", GPTPS_SETTING_UINT, "50"));
    CHECK(as_listed(e, "adapt.floor_bytes", GPTPS_SETTING_UINT, "0"));
    CHECK(as_listed(e, "adapt.auto_apply", GPTPS_SETTING_BOOL, "false"));
    for (i = 0; i < 3; ++i) {
        CHECK(as_refused(e, PCT[i], "0") && as_refused(e, PCT[i], "4294967296") && as_refused(e, PCT[i], "10%"));
    }
    CHECK(as_refused(e, "adapt.floor_bytes", "-1") && as_refused(e, "adapt.auto_apply", "1"));

    reg(e, "work", take40, GPTPS_EXEC_OOP);
    reg(e, "oom", oom, GPTPS_EXEC_OOP);
    run(e, "work", 2);
    run(e, "oom", 1);
    memset(&r, 0, sizeof r); r.struct_size = sizeof r;
    CHECK(gptps_adapt_get(a, "work", &r) == GPTPS_OK && r.peak >= 40 * MiB);
    CHECK(r.suggested == 0);                                 /* 2 of 5 */
    /* each knob answers at once, from what was measured already */
    CHECK(as_set(e, "adapt.min_samples", "2"));
    CHECK(suggested(a, "work") == up(r.peak / 100 * 125 + r.peak % 100 * 125 / 100));
    CHECK(as_set(e, "adapt.headroom_pct", "100"));
    CHECK(suggested(a, "work") == up(r.peak * 2));
    CHECK(as_set(e, "adapt.headroom_pct", "4294967295"));    /* and does not wrap round to less */
    CHECK(suggested(a, "work") > r.peak * 1000);
    CHECK(as_set(e, "adapt.headroom_pct", "4294967196"));    /* 100 more is 2^32 */
    CHECK(suggested(a, "work") > r.peak * 1000);
    CHECK(as_set(e, "adapt.headroom_pct", "1"));
    CHECK(as_set(e, "adapt.grow_pct", "300"));
    CHECK(suggested(a, "oom") >= 32 * MiB);                  /* hit 8 MiB */
    CHECK(as_set(e, "adapt.floor_bytes", "209715200"));
    CHECK(suggested(a, "work") == 200 * MiB && suggested(a, "oom") == 200 * MiB);
    CHECK(as_set(e, "adapt.min_samples", "3"));
    CHECK(suggested(a, "work") == 0 && suggested(a, "oom") == 200 * MiB);
    CHECK(as_set(e, "adapt.min_samples", "1"));
    CHECK(setting(e, "tasks.work.mem_bytes") == 8 * MiB);    /* none of it wrote anything */

    /* auto_apply: written at the next measured attempt, not by the set */
    CHECK(as_set(e, "adapt.auto_apply", "true"));
    CHECK(setting(e, "tasks.work.mem_bytes") == 8 * MiB);
    run(e, "work", 1);
    CHECK(setting(e, "tasks.work.mem_bytes") == 200 * MiB);
    CHECK(as_set(e, "adapt.floor_bytes", "314572800"));
    CHECK(as_set(e, "adapt.auto_apply", "false"));
    run(e, "work", 1);
    CHECK(setting(e, "tasks.work.mem_bytes") == 200 * MiB);  /* off again: left in place */
    CHECK(suggested(a, "work") == 300 * MiB);
    CHECK(as_warns == 0);

    /* a second one on the engine: its own config, one WARN */
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    c.min_samples = 1; c.floor_bytes = 400 * MiB;
    b = gptps_adapt_open(e, &c);
    CHECK(b != NULL && as_warns == 1 && strstr(as_last_warn, "adapt.auto_apply") != NULL);
    CHECK(as_is(e, "adapt.floor_bytes", "314572800"));
    CHECK(as_set(e, "adapt.floor_bytes", "0"));
    run(e, "work", 1);
    CHECK(suggested(b, "work") == 400 * MiB);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_adapt_close(b);
    gptps_adapt_close(a);

    /* a config file, read before the add-on is there; saved, and opened again */
    e = as_open(PATH, "[adapt]\nauto_apply = true\nheadroom_pct = 40\nmin_samples = 2\ngrow_pct = 60\n"
                      "floor_bytes = 1048576\n", GPTPS_RUN_MANUAL, 1);
    if (!e) return;
    a = gptps_adapt_open(e, &c);
    CHECK(as_is(e, "adapt.auto_apply", "true") && as_is(e, "adapt.headroom_pct", "40"));
    CHECK(as_is(e, "adapt.min_samples", "2") && as_is(e, "adapt.grow_pct", "60"));   /* over the config's 1 */
    CHECK(as_is(e, "adapt.floor_bytes", "1048576"));
    CHECK(gptps_config_check(e) == GPTPS_OK && as_warns == 0);
    CHECK(as_set(e, "adapt.auto_apply", "false") && as_set(e, "adapt.headroom_pct", "41"));
    CHECK(as_set(e, "adapt.min_samples", "4294967295") && as_set(e, "adapt.grow_pct", "61"));
    CHECK(as_set(e, "adapt.floor_bytes", "18446744073709551615"));
    CHECK(gptps_settings_save(e, SAVED) == GPTPS_OK);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_adapt_close(a);
    e = as_open(SAVED, NULL, GPTPS_RUN_MANUAL, 1);
    if (!e) return;
    a = gptps_adapt_open(e, &c);
    CHECK(as_is(e, "adapt.auto_apply", "false") && as_is(e, "adapt.headroom_pct", "41"));
    CHECK(as_is(e, "adapt.min_samples", "4294967295") && as_is(e, "adapt.grow_pct", "61"));
    CHECK(as_is(e, "adapt.floor_bytes", "18446744073709551615"));
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_adapt_close(a);
    remove(PATH); remove(SAVED);
    gptps_set_log_sink(NULL, NULL);
}

/* The settings changed by this thread while process jobs run and are measured. */
static void case_settings_threaded(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_adapt *a;
    gptps_adapt_report r;
    uint64_t t0;
    int i;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 2;
    cfg.limits.max_memory_bytes = 64ull * 1024 * MiB;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return;
    a = gptps_adapt_open(e, NULL);
    reg(e, "quick", quick, GPTPS_EXEC_OOP);
    for (i = 0; i < 20; ++i) CHECK(gptps_submit(e, "quick", NULL, 0, NULL) == GPTPS_OK);
    memset(&r, 0, sizeof r); r.struct_size = sizeof r;
    t0 = gptps_now_ms(NULL);
    for (i = 0; r.samples < 20 && gptps_now_ms(NULL) - t0 < 30000; ++i) {
        CHECK(gptps_settings_set(e, "adapt.auto_apply", i & 1 ? "true" : "false") == GPTPS_OK);
        CHECK(gptps_settings_set(e, "adapt.min_samples", i & 1 ? "1" : "3") == GPTPS_OK);
        CHECK(gptps_settings_set(e, "adapt.headroom_pct", i & 1 ? "30" : "60") == GPTPS_OK);
        CHECK(gptps_settings_set(e, "adapt.floor_bytes", i & 1 ? "8388608" : "33554432") == GPTPS_OK);
        (void)gptps_adapt_get(a, "quick", &r);
    }
    CHECK(r.samples == 20);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_adapt_close(a);
}

int main(void)
{
    gptps *e;
    gptps_adapt *a;
    gptps_adapt_config c;
    gptps_adapt_report r;

    /* 1) on request, after enough evidence */
    e = open_manual();
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.min_samples = 3;            /* headroom 25%, by default */
    a = gptps_adapt_open(e, &c);
    CHECK(a != NULL);
    reg(e, "work", take40, GPTPS_EXEC_OOP);
    reg(e, "oom", oom, GPTPS_EXEC_OOP);
    reg(e, "inproc", quick, GPTPS_EXEC_INPROC);

    memset(&r, 0, sizeof r); r.struct_size = sizeof r;
    CHECK(gptps_adapt_get(a, "work", &r) == GPTPS_E_NOTFOUND);
    run(e, "work", 2);
    CHECK(gptps_adapt_get(a, "work", &r) == GPTPS_OK);
    CHECK(r.samples == 2);
    CHECK(r.peak >= 40 * MiB);
    CHECK(r.method[0] != 0);
    CHECK(r.suggested == 0);
    CHECK(gptps_adapt_apply(a, "work") == GPTPS_E_BUSY);
    CHECK(setting(e, "tasks.work.mem_bytes") == 8 * MiB);

    run(e, "work", 1);
    CHECK(gptps_adapt_get(a, "work", &r) == GPTPS_OK);
    CHECK(r.samples == 3 && r.cap_hits == 0 && r.declared == 8 * MiB);
    CHECK(r.suggested >= r.peak + r.peak / 4);              /* the headroom */
    CHECK(r.suggested < r.peak + r.peak / 4 + MiB);         /* ...rounded up to a MiB, no more */
    CHECK(r.suggested % MiB == 0);
    CHECK(gptps_adapt_apply(a, "work") == GPTPS_OK);
    CHECK(setting(e, "tasks.work.mem_bytes") == r.suggested);
    CHECK(gptps_adapt_get(a, "work", &r) == GPTPS_OK && r.applied == 1);
    run(e, "work", 1);                                      /* the next run declares it */
    CHECK(gptps_adapt_get(a, "work", &r) == GPTPS_OK && r.declared == setting(e, "tasks.work.mem_bytes"));

    /* 2) a cap hit grows from what was hit, without waiting for min_samples */
    run(e, "oom", 1);
    CHECK(gptps_adapt_get(a, "oom", &r) == GPTPS_OK);
    CHECK(r.cap_hits == 1 && r.hit_declared == 8 * MiB);
    CHECK(r.suggested >= 12 * MiB);                         /* 8 MiB + 50% */
    CHECK(r.suggested % MiB == 0);

    /* 4) never an in-process task */
    run(e, "inproc", 3);
    CHECK(gptps_adapt_get(a, "inproc", &r) == GPTPS_E_NOTFOUND);

    /* bad arguments */
    r.struct_size = sizeof r - 1;
    CHECK(gptps_adapt_get(a, "work", &r) == GPTPS_E_INVAL);
    CHECK(gptps_adapt_apply(a, "nope") == GPTPS_E_NOTFOUND);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_adapt_close(a);

    /* 3) auto_apply */
    e = open_manual();
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.min_samples = 1; c.auto_apply = 1; c.floor_bytes = 64 * MiB;
    a = gptps_adapt_open(e, &c);
    CHECK(a != NULL);
    reg(e, "work", take40, GPTPS_EXEC_OOP);
    run(e, "work", 1);
    r.struct_size = sizeof r;
    CHECK(gptps_adapt_get(a, "work", &r) == GPTPS_OK);
    CHECK(r.applied == 1);
    CHECK(r.suggested >= 64 * MiB);                         /* the floor */
    CHECK(setting(e, "tasks.work.mem_bytes") == r.suggested);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_adapt_close(a);

    /* 4) with measure.inproc_cpu an in-process attempt carries measurements, and a body's
     * own GPTPS_E_NOMEM is no cap hit: its declaration grew by half each time, until no
     * submit fitted the budget */
    e = open_manual();
    CHECK(gptps_settings_set(e, "measure.inproc_cpu", "true") == GPTPS_OK);
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.min_samples = 1; c.auto_apply = 1;
    a = gptps_adapt_open(e, &c);
    CHECK(a != NULL);
    reg(e, "inproc", oom, GPTPS_EXEC_INPROC);
    reg(e, "oom", oom, GPTPS_EXEC_OOP);
    run(e, "inproc", 3);
    CHECK(gptps_adapt_get(a, "inproc", &r) == GPTPS_E_NOTFOUND);
    CHECK(setting(e, "tasks.inproc.mem_bytes") == 8 * MiB);
    run(e, "oom", 1);                                       /* a process job still is */
    CHECK(gptps_adapt_get(a, "oom", &r) == GPTPS_OK && r.cap_hits == 1);
    CHECK(setting(e, "tasks.oom.mem_bytes") == 12 * MiB || r.suggested > 12 * MiB);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_adapt_close(a);
    gptps_adapt_close(NULL);

    /* 5) the settings */
    case_settings();
    case_settings_threaded();

    if (fails) { printf("%d adapt check(s) FAILED\n", fails); return 1; }
    printf("adapt: all checks passed\n");
    return 0;
}
