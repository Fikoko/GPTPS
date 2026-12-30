/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_tui_waits.c - what 1.17 added to the dashboard (addons/gptps_tui.c), with the add-on
 * compiled in and most of it seen as an operator sees it: through frames, keys and settings.
 *
 *  1) progress: a running item's gptps_progress on the "now:" line, gone when its run ends;
 *     without a total; more types than slots; not in the counts, the journals or the gauges
 *  2) waits: slot, memory, resource, held, start time, backoff, snoozed - each named; held /
 *     snoozed / external counted on the "waiting:" line at the tiers that know them; nothing
 *     of it on an ordinary frame, at OFF and MINIMAL, or with a source
 *  3) the tasks pane's hold: 'h' holds and releases; resuming a held type says it is still
 *     held; 'd' 'y' on a held type with queued work lets it drain, and the next one deletes;
 *     the question says that the held work will run, at every terminal size
 *  4) a hotkey keeps its gptps_submit_ext: the tag and the start; a flag whose field the
 *     caller's struct does not cover is ignored; the plain options as before
 *  5) RECENT's age limit: lines leave both journals in time, the totals and TASKS stay, none
 *     is counted lost - and what was overwritten unseen still is; 0 keeps them; health; a
 *     resize; the frame's own deadline; the setting saved, read back, refused out of range
 *  9) (1.18.1) 'm' steps what is shown and keeps what was collected; an empty RECENT says when
 *     its log started empty, not that nothing ran
 *  6) frames fit: progress and waits on many wide-named types, a grid of terminal sizes
 *  7) a last frame between gptps_shutdown and gptps_tui_close does not ask the engine; a body
 *     that turns pending long after its STARTED (no event) is still found
 *  8) all of it at once from threads (for TSan): a THREADED engine reporting and snoozing,
 *     frames made, types held and released, the age limit changed
 */
#if !defined(_WIN32)
#  define _XOPEN_SOURCE 700        /* as test_tui_term: what the add-on needs, before any header */
#  define _POSIX_C_SOURCE 200809L
#  define _DARWIN_C_SOURCE 1
#endif
#include "gptps.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <time.h>
#endif

static uint64_t tui_fake_ms;           /* the dashboard's clock, when set */
#define TUI_NOW_MS() (tui_fake_ms ? tui_fake_ms : gptps_now_ms(NULL))
#include "../addons/gptps_tui.c"

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)
static char frame[1 << 17];

static const char *render(gptps_tui *t)
{
#if defined(TUI_LOOKS)
    if (t->view) t->view->look_next_us = 0;      /* not held back: each frame here asks the engine */
#endif
    gptps_tui_render(t, frame, sizeof frame);
    return frame;
}
static int has(gptps_tui *t, const char *s)
{
    if (strstr(render(t), s)) return 1;
    printf("  no \"%s\" in:\n%s\n", s, frame);
    return 0;
}
static int hasnt(gptps_tui *t, const char *s)
{
    if (!strstr(render(t), s)) return 1;
    printf("  \"%s\" in:\n%s\n", s, frame);
    return 0;
}

static gptps *open_manual(uint32_t slots, uint64_t mem)
{
    gptps_config cfg; gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = slots; cfg.limits.max_memory_bytes = mem;
    cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    return e;
}
static gptps_tui *install(gptps *e, int kpi)
{
    gptps_tui_config c;
    gptps_tui *t;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.kpi = kpi; c.color = 0; c.unicode = 0; c.interactive = 0;
    c.clock = GPTPS_TUI_CLOCK_OFF;
    t = gptps_tui_install(e, &c);
    CHECK(t != NULL);
    if (!t) exit(1);
    t->cols = 100; t->rows = 50;
    return t;
}
static void deftask(gptps *e, const char *name, gptps_run_fn fn, uint64_t mem, double backoff)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = mem;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (backoff > 0) { d.default_policy.max_retries = 1; d.default_policy.retry_backoff_seconds = backoff; }
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}
static void steps(gptps *e, int n) { size_t k; while (n-- > 0) (void)gptps_step(e, &k); }
static void done(gptps *e, gptps_tui *t) { gptps_shutdown(e); gptps_tui_close(t); }

static int ran;
static uint64_t last_tag;
static gptps_status ok_task(gptps_ctx *c, void *u) { (void)u; ++ran; last_tag = gptps_ctx_tag(c); return GPTPS_OK; }
static gptps_status fail_task(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_E_TASK; }
static gptps_status snooze_task(gptps_ctx *c, void *u) { (void)u; return gptps_snooze(c, 3600000); }

/* a body that reports, then looks at the dashboard from inside its own run */
static gptps_tui *in_t;
static uint64_t in_done, in_total;
static const char *in_want;
static gptps_status report_task(gptps_ctx *c, void *u)
{
    (void)u;
    CHECK(gptps_progress(c, in_done, in_total) == GPTPS_OK);
    CHECK(has(in_t, in_want));
    return GPTPS_OK;
}
static gptps_completion token;
static gptps_status later_task(gptps_ctx *c, void *u)
{
    (void)u;
    CHECK(gptps_progress(c, 3, 4) == GPTPS_OK);
    CHECK(gptps_complete_later(c, &token) == GPTPS_OK);
    return GPTPS_PENDING;
}

static void emit_progress(gptps_tui *t, const char *task, gptps_handle h, uint64_t d, uint64_t n)
{
    gptps_event ev; gptps_measure m[2];
    memset(&ev, 0, sizeof ev); memset(m, 0, sizeof m);
    m[0].name = GPTPS_M_PROGRESS_DONE; m[0].value = d; m[1].name = GPTPS_M_PROGRESS_TOTAL; m[1].value = n;
    ev.struct_size = sizeof ev; ev.kind = GPTPS_EV_PROGRESS; ev.task_name = task; ev.handle = h;
    ev.measures = m; ev.n_measures = 2;
    tui_on_event(&ev, t);
}
static void emit(gptps_tui *t, int kind, const char *task, gptps_handle h, uint64_t ts)
{
    gptps_event ev;
    memset(&ev, 0, sizeof ev);
    ev.struct_size = sizeof ev; ev.kind = (gptps_event_kind)kind; ev.task_name = task; ev.handle = h;
    ev.status = kind == GPTPS_EV_FAILED ? GPTPS_E_TASK : GPTPS_OK; ev.ts_ms = ts;
    tui_on_event(&ev, t);
}

static gptps *in_e;
static gptps_status slot_task(gptps_ctx *c, void *u)
{
    (void)c; (void)u;
    CHECK(gptps_submit(in_e, "big", NULL, 0, NULL) == GPTPS_OK);
    CHECK(has(in_t, "now: big waits (slot)") && hasnt(in_t, "waiting:"));
    return GPTPS_OK;
}

/* 1) */
static void test_progress(void)
{
    gptps *e = open_manual(1, 1u << 20); gptps_tui *t = install(e, GPTPS_TUI_KPI_FULL);
    gptps_tui_health_info h0, h1;
    int k;
    in_t = t;
    deftask(e, "rep", report_task, 1, 0); deftask(e, "later", later_task, 1, 0);
    CHECK(hasnt(t, "now:"));
    in_done = 40; in_total = 100; in_want = "now: rep 40/100 (40%)";
    CHECK(gptps_submit(e, "rep", NULL, 0, NULL) == GPTPS_OK);
    steps(e, 3);
    CHECK(hasnt(t, "now:") && t->fin == 1);                     /* its run ended */
    in_done = 7; in_total = 0; in_want = "now: rep 7 done";     /* the body does not know the total */
    CHECK(gptps_submit(e, "rep", NULL, 0, NULL) == GPTPS_OK);
    steps(e, 3);
    in_done = 200; in_total = 100; in_want = "200/100 (100%)";
    CHECK(gptps_submit(e, "rep", NULL, 0, NULL) == GPTPS_OK);
    steps(e, 3);
    /* pending on gptps_complete: the report stands until the completion ends the attempt */
    CHECK(gptps_submit(e, "later", NULL, 0, NULL) == GPTPS_OK);
    steps(e, 3);
    CHECK(has(t, "now: later 3/4 (75%)") && has(t, "waiting: 1 external"));
    CHECK(gptps_complete(e, token, GPTPS_OK, NULL, 0) == GPTPS_OK);
    steps(e, 2);
    CHECK(hasnt(t, "now:") && hasnt(t, "waiting:") && t->fin == 4);

    /* it is in no count, no journal, no gauge */
    memset(&h0, 0, sizeof h0); h0.struct_size = sizeof h0; h1 = h0;
    CHECK(gptps_tui_health(t, &h0) == GPTPS_OK);
    for (k = 0; k < 50; ++k) emit_progress(t, "rep", (gptps_handle)(9000 + k), 1, 2);
    CHECK(gptps_tui_health(t, &h1) == GPTPS_OK);
    CHECK(h1.activity_held == h0.activity_held && h1.problems_held == h0.problems_held && h1.in_flight == h0.in_flight &&
          h1.handles_tracked == h0.handles_tracked && t->s == 4 && t->fin == 4);
    /* one a type, and more types than slots: bounded, the newest there, none stale after its end */
    for (k = 0; k < 40; ++k) {
        char nm[16]; snprintf(nm, sizeof nm, "p%02d", k);
        emit_progress(t, nm, (gptps_handle)(100 + k), (uint64_t)k, 40);
    }
    CHECK(has(t, "p39 39/40"));
    for (k = 0; k < 40; ++k) {
        char nm[16]; snprintf(nm, sizeof nm, "p%02d", k);
        emit(t, GPTPS_EV_FINISHED, nm, (gptps_handle)(100 + k), gptps_now_ms(NULL));
    }
    emit(t, GPTPS_EV_FINISHED, "rep", 9049, gptps_now_ms(NULL));
    CHECK(hasnt(t, "now:"));
    /* a tier that drops the table takes it along */
    emit_progress(t, "p01", 500, 1, 2);
    CHECK(gptps_tui_set_kpi(t, GPTPS_TUI_KPI_GAUGE) == GPTPS_OK && gptps_tui_set_kpi(t, GPTPS_TUI_KPI_FULL) == GPTPS_OK);
    CHECK(hasnt(t, "now:"));
    done(e, t);
}

static gptps_status src_read_fn(void *ctx, gptps_tui_source_totals *o, gptps_tui_source_row *rows, size_t rs, size_t cap, size_t *n)
{ (void)ctx; (void)rows; (void)rs; (void)cap; o->queued = 5; *n = 0; return GPTPS_OK; }

/* 2) */
static void test_waits(void)
{
    gptps *e = open_manual(1, 100); gptps_tui *t = install(e, GPTPS_TUI_KPI_FULL);
    gptps_submit_ext x;
    gptps_tui_source src;
    deftask(e, "small", ok_task, 1, 0); deftask(e, "big", ok_task, 60, 0); deftask(e, "retry", fail_task, 1, 3600.0);
    deftask(e, "nap", snooze_task, 1, 0); deftask(e, "later", later_task, 60, 0);
    deftask(e, "looker", slot_task, 1, 0);
    CHECK(hasnt(t, "now:") && hasnt(t, "waiting:"));

    /* the one slot is taken by the body that looks: the item it submitted waits for it */
    in_t = t; in_e = e;
    gptps_submit(e, "looker", NULL, 0, NULL);
    steps(e, 4);
    CHECK(hasnt(t, "now:"));                                   /* an ordinary frame again */

    /* external: it holds its memory, not its slot, so the next of its size waits for memory */
    gptps_submit(e, "later", NULL, 0, NULL); steps(e, 2);
    gptps_submit(e, "big", NULL, 0, NULL); steps(e, 1);
    CHECK(has(t, "big waits (memory)") && has(t, "waiting: 1 external"));
    CHECK(gptps_complete(e, token, GPTPS_OK, NULL, 0) == GPTPS_OK);
    steps(e, 4);
    CHECK(hasnt(t, "now:"));

    /* a time: a backoff, a snooze, a start */
    gptps_submit(e, "retry", NULL, 0, NULL); steps(e, 3);
    CHECK(has(t, "retry waits (backoff)") && hasnt(t, "waiting:"));
    gptps_submit(e, "nap", NULL, 0, NULL); steps(e, 3);
    CHECK(has(t, "nap waits (snoozed)") && has(t, "waiting: 1 snoozed\n"));
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_NOT_BEFORE; x.not_before_in_ms = 3600000;
    CHECK(gptps_submit_ex(e, "small", NULL, 0, &x.base, NULL) == GPTPS_OK); steps(e, 1);
    CHECK(has(t, "small waits (start time)"));

    /* held */
    CHECK(gptps_set_task_dispatch_paused(e, "big", 1) == GPTPS_OK);
    gptps_submit(e, "big", NULL, 0, NULL); gptps_submit(e, "big", NULL, 0, NULL); steps(e, 1);
    CHECK(has(t, "big waits (held)") && has(t, "waiting: 2 held, 1 snoozed\n"));

    /* the tiers: the engine's counts from GAUGE (a snooze then stands in "delayed"), the
     * reasons from TASKS, nothing below or with a source */
    CHECK(gptps_tui_set_kpi(t, GPTPS_TUI_KPI_NORMAL) == GPTPS_OK);
    CHECK(has(t, "waiting: 2 held, 3 delayed\n"));
    CHECK(gptps_tui_set_kpi(t, GPTPS_TUI_KPI_GAUGE) == GPTPS_OK);
    CHECK(has(t, "waiting: 2 held, 3 delayed\n") && hasnt(t, "now:"));
    CHECK(gptps_tui_set_kpi(t, GPTPS_TUI_KPI_MINIMAL) == GPTPS_OK && hasnt(t, "waiting:") && hasnt(t, "now:"));
    CHECK(gptps_tui_set_kpi(t, GPTPS_TUI_KPI_OFF) == GPTPS_OK && hasnt(t, "waiting:") && hasnt(t, "now:"));
    CHECK(gptps_tui_set_kpi(t, GPTPS_TUI_KPI_FULL) == GPTPS_OK && has(t, "waiting: 2 held"));
    memset(&src, 0, sizeof src); src.struct_size = sizeof src; src.read = src_read_fn;
    CHECK(gptps_tui_set_source(t, &src) == GPTPS_OK && hasnt(t, "waiting:") && hasnt(t, "now:"));
    CHECK(gptps_tui_set_source(t, NULL) == GPTPS_OK && has(t, "waiting: 2 held"));

    CHECK(gptps_set_task_dispatch_paused(e, "big", 0) == GPTPS_OK);
    steps(e, 4);
    CHECK(hasnt(t, " held"));
    done(e, t);
    e = open_manual(4, 1u << 20); t = install(e, GPTPS_TUI_KPI_FULL);
    {   /* a named resource */
        CHECK(gptps_define_resource(e, "gpu", 1) == GPTPS_OK);
        deftask(e, "gpujob", later_task, 1, 0);
        CHECK(gptps_set_task_resource_cost(e, "gpujob", "gpu", 1) == GPTPS_OK);
        gptps_submit(e, "gpujob", NULL, 0, NULL); steps(e, 2);
        gptps_submit(e, "gpujob", NULL, 0, NULL); steps(e, 1);
        CHECK(has(t, "now: gpujob 3/4 (75%), next waits (resource)"));
    }
    done(e, t);
}

static void select_task(gptps_tui *t, const char *name)
{
    int k; size_t i;
    render(t);
    for (k = 0; k < 20; ++k) gptps_tui_press(t, 'k');
    for (i = 0; i < t->pc.n && strcmp(t->pc.tasks[i].name, name); ++i) gptps_tui_press(t, 'j');
    CHECK(i < t->pc.n);
    render(t);
}

/* 3) */
static void test_hold(void)
{
    gptps *e = open_manual(1, 1u << 20); gptps_tui *t = install(e, GPTPS_TUI_KPI_FULL);
    deftask(e, "aa", ok_task, 1, 0); deftask(e, "bb", ok_task, 1, 0);
    ran = 0;
    gptps_tui_press(t, 't');
    select_task(t, "bb");
    CHECK(strstr(frame, "h hold") != NULL);
    CHECK(gptps_tui_press(t, 'h') == 4);
    CHECK(has(t, "held bb") && has(t, "h release"));
    gptps_submit(e, "bb", NULL, 0, NULL); gptps_submit(e, "aa", NULL, 0, NULL);
    steps(e, 5);
    CHECK(ran == 1);                                            /* aa's */
    /* paused and resumed while held: it does not say that it runs */
    gptps_tui_press(t, 'a');
    CHECK(has(t, "paused+held") && has(t, "paused bb"));
    gptps_tui_press(t, 'a');
    CHECK(hasnt(t, "resumed bb") && has(t, "still held"));
    steps(e, 5);
    CHECK(ran == 1);
    gptps_tui_press(t, 'h');
    CHECK(has(t, "released bb") && has(t, "h hold"));
    steps(e, 5);
    CHECK(ran == 2);
    gptps_tui_press(t, 'a'); render(t); gptps_tui_press(t, 'a');
    CHECK(has(t, "resumed bb"));

    /* 1.18: the question for a type not held names its answers, and the type, at every size */
    gptps_tui_press(t, 'd');
    CHECK(has(t, "Delete 'bb'?  0 queued, 0 in-flight.") && has(t, "keys: [y] remove bb (pause+drain)  [x] cancel-force  [n] no"));
    {
        int w, h;
        for (w = 20; w <= 130; ++w)
            for (h = 5; h <= 40; ++h) {
                const char *k;
                t->cols = w; t->rows = h;
                render(t);
                k = strstr(frame, "keys: [y] remove bb");
                if (!k || (h >= 14 && (!strstr(k, "[x]") || !strstr(k, "[n]") || !strstr(frame, "Delete 'bb'?"))))
                    { CHECK(!"the prompt says its answers"); printf("%dx%d\n%s\n", w, h, frame); }
            }
        t->cols = 100; t->rows = 50; render(t);
    }
    gptps_tui_press(t, 'n');
    CHECK(has(t, "delete cancelled") && has(t, "d delete"));

    /* deleting it while held with work: the hold is lifted, the work runs, then it goes */
    CHECK(gptps_set_task_dispatch_paused(e, "bb", 1) == GPTPS_OK);
    gptps_submit(e, "bb", NULL, 0, NULL); gptps_submit(e, "bb", NULL, 0, NULL);
    steps(e, 3);
    CHECK(ran == 2);
    gptps_tui_press(t, 'R');
    select_task(t, "bb");
    gptps_tui_press(t, 'd');
    CHECK(has(t, "Delete HELD 'bb'?  2 queued, 0 in-flight.") && has(t, "[y] RUNS the 2 queued (lifts the hold)"));
    CHECK(has(t, "[x] cancel-force") && has(t, "[n] no") && hasnt(t, "more lines"));
    {   /* said at every size, before the operator agrees */
        int w, h;
        for (w = 20; w <= 130; ++w)
            for (h = 5; h <= 40; ++h) {
                const char *k;
                t->cols = w; t->rows = h;
                render(t);
                k = strstr(frame, "keys: [y] RUNS the");
                if (!k || (h >= 14 && (!strstr(k, "[x]") || !strstr(k, "[n]") || !strstr(frame, "Delete HELD"))))
                    { CHECK(!"the prompt says it"); printf("%dx%d\n%s\n", w, h, frame); }
            }
        t->cols = 100; t->rows = 50; render(t);
    }
    gptps_tui_press(t, 'y');
    CHECK(has(t, "delete again when idle") && has(t, "released"));
    CHECK(gptps_submit(e, "bb", NULL, 0, NULL) != GPTPS_OK);    /* paused: no new work */
    steps(e, 6);
    CHECK(ran == 4);
    select_task(t, "bb");
    gptps_tui_press(t, 'd'); render(t); gptps_tui_press(t, 'y');
    CHECK(has(t, "deleted bb") && gptps_task_count(e) == 1);
    /* held with nothing queued: it goes at once */
    select_task(t, "aa");
    gptps_tui_press(t, 'h'); render(t);
    gptps_tui_press(t, 'd'); render(t); gptps_tui_press(t, 'y');
    CHECK(has(t, "deleted aa") && gptps_task_count(e) == 0);
    gptps_tui_press(t, '?'); gptps_tui_press(t, 27);
    done(e, t);
    e = open_manual(1, 1u << 20); t = install(e, GPTPS_TUI_KPI_FULL);
    gptps_tui_press(t, '?');
    CHECK(has(t, "hold / release"));
    done(e, t);
}

/* 4) */
static void test_submit_ext(void)
{
    gptps *e = open_manual(1, 1u << 20); gptps_tui *t = install(e, GPTPS_TUI_KPI_FULL);
    gptps_submit_ext x;
    gptps_engine_totals c;
    deftask(e, "job", ok_task, 1, 0);
    memset(&x, 0, sizeof x); memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_TAG; x.tag = 77;
    CHECK(gptps_tui_add_task_ex(t, "job", NULL, '1', NULL, 0, &x.base) == GPTPS_OK);
    ran = 0; last_tag = 0;
    CHECK(gptps_tui_press(t, '1') == 1);
    steps(e, 3);
    CHECK(ran == 1 && last_tag == 77);
    x.base.flags = GPTPS_SUBMIT_TAG | GPTPS_SUBMIT_NOT_BEFORE; x.not_before_in_ms = 600000;
    CHECK(gptps_tui_add_task_ex(t, "job", NULL, '1', NULL, 0, &x.base) == GPTPS_OK);
    CHECK(gptps_tui_press(t, '1') == 1);
    steps(e, 3);
    CHECK(ran == 1);                                            /* it starts in ten minutes */
    CHECK(gptps_engine_counts(e, &c) == GPTPS_OK && c.delayed == 1);
    /* a struct that ends before the tag: its bytes are not read, its flag is ignored */
    x.base.struct_size = offsetof(gptps_submit_ext, not_before_in_ms);
    x.tag = 99;
    CHECK(gptps_tui_add_task_ex(t, "job", NULL, '1', NULL, 0, &x.base) == GPTPS_OK);
    CHECK(gptps_tui_press(t, '1') == 1);
    steps(e, 3);
    CHECK(ran == 2 && last_tag == 0);
    x.base.struct_size = offsetof(gptps_submit_ext, tag);       /* the start, not the tag */
    CHECK(gptps_tui_add_task_ex(t, "job", NULL, '1', NULL, 0, &x.base) == GPTPS_OK);
    CHECK(gptps_tui_press(t, '1') == 1);
    CHECK(gptps_engine_counts(e, &c) == GPTPS_OK && c.delayed == 2);
    {   /* the plain options, as before */
        gptps_submit_options o;
        memset(&o, 0, sizeof o); o.struct_size = sizeof o;
        o.flags = GPTPS_SUBMIT_TAG;                             /* nothing here to back it */
        CHECK(gptps_tui_add_task_ex(t, "job", NULL, '1', NULL, 0, &o) == GPTPS_OK && gptps_tui_press(t, '1') == 1);
        steps(e, 3);
        CHECK(ran == 3 && last_tag == 0);
    }
    done(e, t);
}

/* 5) */
static gptps_tui_health_info health(gptps_tui *t)
{
    gptps_tui_health_info h;
    memset(&h, 0, sizeof h); h.struct_size = sizeof h;
    CHECK(gptps_tui_health(t, &h) == GPTPS_OK);
    return h;
}
/* no frame due by itself, once done/s and peak have settled (the clock is off) */
static int no_frame_due(gptps_tui *t)
{
    int k;
    for (k = 0; k < 3; ++k) { tui_fake_ms += 11000; render(t); }
    return t->view && t->view->next_change == 0;
}
static void test_age(void)
{
    uint64_t T0 = 5000000;
    gptps *e = open_manual(1, 1u << 20); gptps_tui *t;
    gptps_tui_health_info h;
    char v[64];
    int k;
    tui_fake_ms = T0;
    t = install(e, GPTPS_TUI_KPI_FULL);
    CHECK(gptps_settings_get(e, "tui.recent_keep_s", v, sizeof v) == GPTPS_OK && !strcmp(v, "0"));   /* the default: no limit */
    emit(t, GPTPS_EV_FINISHED, "old", 1, T0);
    tui_fake_ms = T0 + 100000000;
    CHECK(has(t, "FINISHED old"));                              /* a day later: still there */
    CHECK(no_frame_due(t));                                     /* and no frame due for it */
    T0 = tui_fake_ms;
    CHECK(gptps_settings_set(e, "tui.recent_keep_s", "60") == GPTPS_OK);
    CHECK(hasnt(t, "FINISHED old"));                            /* it applies to what is held now */
    CHECK(gptps_settings_get(e, "tui.recent_keep_s", v, sizeof v) == GPTPS_OK && !strcmp(v, "60"));
    CHECK(gptps_settings_set(e, "tui.recent_keep_s", "31536001") != GPTPS_OK);
    CHECK(gptps_settings_set(e, "tui.recent_keep_s", "-1") != GPTPS_OK);

    emit(t, GPTPS_EV_FINISHED, "old", 1, T0);
    emit(t, GPTPS_EV_FAILED, "bad", 2, T0 + 10000);
    emit(t, GPTPS_EV_FINISHED, "new", 3, T0 + 20000);
    tui_fake_ms = T0 + 30000;
    CHECK(has(t, "FINISHED old") && has(t, "FAILED   bad") && has(t, "FINISHED new"));
    for (k = 0; k < 2; ++k) { tui_fake_ms += 11000; render(t); }   /* done/s and peak settle first */
    CHECK(t->view->next_change == T0 + 60000);                  /* due when the oldest goes: a quiet loop wakes */
    tui_fake_ms = T0 + 60000;
    CHECK(hasnt(t, "FINISHED old") && has(t, "FAILED   bad") && has(t, "FINISHED new"));
    CHECK(t->view->next_change == T0 + 70000);
    tui_fake_ms = T0 + 69900;                                   /* never sooner than a second: a burst goes in one frame */
    render(t);
    CHECK(t->view->next_change == T0 + 70900);
    tui_fake_ms = T0 + 70000;
    CHECK(hasnt(t, "FAILED   bad") && has(t, "FINISHED new"));
    tui_fake_ms = T0 + 80000;
    CHECK(hasnt(t, "FINISHED new") && has(t, "nothing in the last 1 min"));
    CHECK(no_frame_due(t));
    CHECK(has(t, "finished 3") && has(t, "failed 1") && hasnt(t, "lost:") && hasnt(t, "not shown"));
    CHECK(has(t, "\n  bad ") && has(t, "\n  new "));            /* TASKS keeps its rows */
    h = health(t);
    CHECK(h.problems_held == 0 && h.activity_held == 0 && h.journal_not_shown == 0);

    /* gone before any frame, by age: not lost. By newer ones: lost, exactly, aged or not */
    for (k = 0; k < 8; ++k) emit(t, GPTPS_EV_FAILED, "bad", 10, T0 + 80000);
    tui_fake_ms = T0 + 200000;
    h = health(t);
    CHECK(h.problems_held == 0 && h.problems_not_shown == 0);
    for (k = 0; k < 8; ++k) emit(t, GPTPS_EV_FAILED, "bad", 11, T0 + 200000);
    CHECK(has(t, "FAILED   bad            #11") && hasnt(t, "lost:") && hasnt(t, "not shown"));
    CHECK(health(t).problems_not_shown == 0);
    for (k = 0; k < 11; ++k) emit(t, GPTPS_EV_FAILED, "bad", 12, T0 + 200000);   /* 3 overwritten */
    tui_fake_ms = T0 + 300000;
    CHECK(health(t).problems_not_shown == 3);
    CHECK(has(t, "3 not shown") && has(t, "lost: 3 problem events"));
    CHECK(health(t).problems_not_shown == 3 && hasnt(t, "3 not shown"));   /* once */
    /* a resize: the aged records it drops were not lost to it */
    for (k = 0; k < 5; ++k) emit(t, GPTPS_EV_FAILED, "bad", 13, T0 + 300000);
    tui_fake_ms = T0 + 400000;
    CHECK(gptps_tui_set_recent(t, 16, 16) == GPTPS_OK);
    CHECK(health(t).problems_not_shown == 3);
    /* the ring wraps many times over, some of it aged each time */
    for (k = 0; k < 300; ++k) {
        emit(t, k % 3 ? GPTPS_EV_FINISHED : GPTPS_EV_FAILED, "many", (gptps_handle)(1000 + k), tui_fake_ms);
        if (k % 4 == 0) {
            h = health(t); render(t);
            CHECK(h.problems_held <= 16 && h.activity_held <= 16 && h.problems_not_shown == 3);
        }
        tui_fake_ms += 7000;
    }
    CHECK(health(t).activity_held >= 4 && health(t).activity_held <= 7);   /* 60 s of one each 10.5 s */
    /* off again */
    CHECK(gptps_settings_set(e, "tui.recent_keep_s", "0") == GPTPS_OK);
    tui_fake_ms += 100000000;
    CHECK(has(t, "FINISHED many") && no_frame_due(t));
    tui_fake_ms = 0;
    done(e, t);
#if defined(TUI_KEEP_MAX)
    {   /* the config field and the setter */
        gptps_tui_config c;
        e = open_manual(1, 1u << 20);
        memset(&c, 0, sizeof c); c.struct_size = sizeof c; c.color = 0; c.interactive = 0; c.recent_keep_s = 600;
        t = gptps_tui_install(e, &c);
        CHECK(t && gptps_settings_get(e, "tui.recent_keep_s", v, sizeof v) == GPTPS_OK && !strcmp(v, "600"));
        CHECK(gptps_tui_set_recent_keep(t, 31536001u) == GPTPS_E_INVAL && gptps_tui_set_recent_keep(NULL, 1) == GPTPS_E_INVAL);
        CHECK(gptps_tui_set_recent_keep(t, 5) == GPTPS_OK && t->keep_ms == 5000);
        done(e, t);
        e = open_manual(1, 1u << 20);
        c.recent_keep_s = -1;
        CHECK(gptps_tui_install(e, &c) == NULL);
        c.struct_size = offsetof(gptps_tui_config, disarm_ms) + 2 * sizeof(int);   /* a 1.13 caller, its padding garbage */
        c.reserved2 = 12345; c.recent_keep_s = 777;
        t = gptps_tui_install(e, &c);
        CHECK(t && t->keep_ms == 0);
        done(e, t);
    }
#endif
}

/* 6) */
static void test_fit(void)
{
    static const int W[] = { 20, 24, 31, 40, 52, 60, 80, 100, 132, 240 }, H[] = { 5, 8, 10, 12, 16, 20, 24, 30, 45, 75 };
    gptps *e = open_manual(1, 1u << 20); gptps_tui *t = install(e, GPTPS_TUI_KPI_FULL);
    int i, j, k, u, seen = 0;
    deftask(e, "nap", snooze_task, 1, 0);
    for (k = 0; k < 20; ++k) {
        char nm[64];
        snprintf(nm, sizeof nm, "%s%02d", k % 3 == 0 ? "\xe4\xbd\x9c\xe4\xb8\x9a\xe4\xbd\x9c\xe4\xb8\x9a\xe4\xbd\x9c\xe4\xb8\x9a\xe4\xbd\x9c\xe4\xb8\x9a\xe4\xbd\x9c" : k % 3 == 1 ? "a-rather-long-task-name-" : "t", k);
        deftask(e, nm, ok_task, 1, 0);
        emit_progress(t, nm, (gptps_handle)(700 + k), 123456789u, 987654321u);
        CHECK(gptps_set_task_dispatch_paused(e, nm, k & 1) == GPTPS_OK);
        gptps_submit(e, nm, NULL, 0, NULL);
    }
    gptps_submit(e, "nap", NULL, 0, NULL);
    steps(e, 40);
    for (u = 0; u < 2; ++u) {
        t->cfg.unicode = t->cfg.color = u;
        for (i = 0; i < (int)(sizeof W / sizeof W[0]); ++i)
            for (j = 0; j < (int)(sizeof H / sizeof H[0]); ++j) {
                const char *p, *q; int rows = 0, keys;
                t->cols = W[i]; t->rows = H[j];
                render(t);
                keys = strstr(frame, "keys:") != NULL;
                for (p = frame; *p; p = q + 1, ++rows) {
                    char one[4096]; size_t n;
                    q = strchr(p, '\n');
                    if (!q) { CHECK(!"no newline"); break; }
                    n = (size_t)(q - p); if (n >= sizeof one) n = sizeof one - 1;
                    memcpy(one, p, n); one[n] = 0;
                    if (vis_cols(one) > W[i]) { CHECK(!"too wide"); printf("%dx%d: %s\n", W[i], H[j], one); }
                }
                if (rows >= H[j] || !keys || strstr(frame, "more lines")) {
                    CHECK(rows < H[j] && keys);
                    if (H[j] >= 24 && W[i] >= 80) { CHECK(!strstr(frame, "more lines")); printf("%dx%d\n%s\n", W[i], H[j], frame); }
                }
                if (H[j] >= 24 && W[i] >= 80) seen += strstr(frame, "now:") && strstr(frame, "waiting: 10 held, 1 snoozed");
            }
    }
    CHECK(seen == 2 * 4 * 4);
    done(e, t);
}

/* 7) */
static gptps_status slow_later_task(gptps_ctx *c, void *u)
{
    (void)u;
    render(in_t);                                               /* its STARTED: new */
    CHECK(in_t->view->look_at == tui_fake_ms + 2000);
    tui_fake_ms += 2000; in_t->view->look_next_us = 0; render(in_t);
    CHECK(in_t->view->look_at == tui_fake_ms + 2000);           /* only running, quiet for 2 s */
    tui_fake_ms += 6000; in_t->view->look_next_us = 0; render(in_t);
    CHECK(in_t->view->look_at == tui_fake_ms + 8000);           /* for 8 s: the waits double */
    CHECK(gptps_complete_later(c, &token) == GPTPS_OK);
    return GPTPS_PENDING;
}
static void test_look(void)
{
    static const int K[] = { GPTPS_TUI_KPI_GAUGE, GPTPS_TUI_KPI_NORMAL, GPTPS_TUI_KPI_FULL };
    gptps *e; gptps_tui *t; int k; uint64_t asked;
    for (k = 0; k < 6; ++k) {            /* the engine is freed: ASan sees a look at it */
        e = open_manual(1, 1u << 20); t = install(e, K[k % 3]);
        deftask(e, "aa", ok_task, 1, 0);
        if (k >= 3) CHECK(gptps_tui_set_kpi(t, GPTPS_TUI_KPI_OFF) == GPTPS_OK && gptps_tui_set_kpi(t, (gptps_tui_kpi)K[k % 3]) == GPTPS_OK);
        gptps_submit(e, "aa", NULL, 0, NULL); steps(e, 3);
        gptps_submit(e, "aa", NULL, 0, NULL); render(t);        /* one the shutdown ends */
        asked = t->view->look_next_us;
        CHECK(asked != 0);
        gptps_shutdown(e);
        t->view->look_next_us = 0;
        CHECK(has(t, "queued 2") && hasnt(t, "waiting:") && t->view->look_next_us == 0);
        gptps_tui_close(t);
    }
    /* held work queued while the dashboard counted nothing is still shown */
    e = open_manual(1, 1u << 20); t = install(e, GPTPS_TUI_KPI_OFF);
    deftask(e, "aa", ok_task, 1, 0);
    CHECK(gptps_set_task_dispatch_paused(e, "aa", 1) == GPTPS_OK);
    gptps_submit(e, "aa", NULL, 0, NULL); steps(e, 1);
    CHECK(gptps_tui_set_kpi(t, GPTPS_TUI_KPI_NORMAL) == GPTPS_OK && has(t, "waiting: 1 held"));
    done(e, t);

    tui_fake_ms = 9000000;
    e = open_manual(1, 1u << 20); t = install(e, GPTPS_TUI_KPI_FULL); in_t = t;
    deftask(e, "slow", slow_later_task, 1, 0);
    gptps_submit(e, "slow", NULL, 0, NULL); steps(e, 2);
    tui_fake_ms = t->view->look_at; t->view->look_next_us = 0;
    CHECK(has(t, "waiting: 1 external"));
    CHECK(gptps_complete(e, token, GPTPS_OK, NULL, 0) == GPTPS_OK);
    steps(e, 2);
    tui_fake_ms = 0;
    done(e, t);
}

/* 8) */
static void nap_1ms(void)
{
#if defined(_WIN32)
    Sleep(1);
#else
    struct timespec z;
    z.tv_sec = 0; z.tv_nsec = 1000000;
    nanosleep(&z, NULL);
#endif
}
static int th_ran;
static gptps_status th_task(gptps_ctx *c, void *u)
{
    uint64_t k;
    (void)u;
    for (k = 0; k < 200 && !gptps_is_cancelled(c); ++k) (void)gptps_progress(c, k, 200);
    if (gptps_ctx_snoozes(c) < 2) return gptps_snooze(c, 1);
    __atomic_add_fetch(&th_ran, 1, __ATOMIC_SEQ_CST);
    return GPTPS_OK;
}
static void test_threads(void)
{
    gptps_config cfg; gptps *e = NULL; gptps_tui *t;
    uint64_t end;
    int i, k, sent = 0;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 3; cfg.limits.max_memory_bytes = 1u << 20;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return;
    t = install(e, GPTPS_TUI_KPI_FULL);
    deftask(e, "a", th_task, 1, 0); deftask(e, "b", th_task, 1, 0); deftask(e, "c", th_task, 1, 0);
    for (i = 0; i < 150; ++i) {
        for (k = 0; k < 3; ++k) sent += gptps_submit(e, k == 0 ? "a" : k == 1 ? "b" : "c", NULL, 0, NULL) == GPTPS_OK;
        gptps_tui_render(t, frame, sizeof frame);
        (void)gptps_set_task_dispatch_paused(e, "b", i & 1);
        if (i % 10 == 0) { char v[16]; snprintf(v, sizeof v, "%d", i / 10); (void)gptps_settings_set(e, "tui.recent_keep_s", v); }
        if (i % 25 == 0) (void)gptps_tui_set_kpi(t, i % 50 ? GPTPS_TUI_KPI_FULL : GPTPS_TUI_KPI_GAUGE);
        (void)health(t);
    }
    (void)gptps_set_task_dispatch_paused(e, "b", 0);
    (void)gptps_tui_set_kpi(t, GPTPS_TUI_KPI_FULL);
    end = gptps_now_ms(NULL) + 60000;
    while (gptps_now_ms(NULL) < end && __atomic_load_n(&th_ran, __ATOMIC_SEQ_CST) < sent) {
        gptps_tui_render(t, frame, sizeof frame);
        nap_1ms();                       /* as a live loop waits: without it this starves the workers on the simulation HAL */
    }
    CHECK(th_ran == sent);
    gptps_shutdown(e);
    CHECK(t->g_pend == 0 && t->g_run == 0);
#if defined(TUI_LOOKS)
    CHECK(t->g_snz == 0);
#endif
    gptps_tui_close(t);
}

/* 9) */
static void test_m_key(void)
{
    static const char *const NM[] = { "minimal", "gauge", "problems", "tasks", "normal", "latency" };
    gptps *e = open_manual(1, 1u << 20); gptps_tui *t;
    static char before[sizeof frame];
    uint64_t T0 = 9000000;
    char want[64], v[32];
    int i, w, h;
    tui_fake_ms = T0;
    t = install(e, GPTPS_TUI_KPI_FULL);
    CHECK(gptps_settings_set(e, "tui.recent_keep_s", "600") == GPTPS_OK);
    CHECK(has(t, "nothing in the last 10 min") && hasnt(t, "started empty"));
    tui_fake_ms = T0 + 1000;
    emit(t, GPTPS_EV_QUEUED, "good", 1, T0); emit(t, GPTPS_EV_STARTED, "good", 1, T0);
    emit(t, GPTPS_EV_FINISHED, "good", 1, T0 + 40);
    emit(t, GPTPS_EV_FAILED, "bad", 2, T0 + 50);
    render(t); memcpy(before, frame, sizeof before);
    for (i = 0; i < 6; ++i) {
        CHECK(gptps_tui_press(t, 'm') == 3);
        t->status[0] = 0;                                     /* its toast */
        snprintf(want, sizeof want, "kpi:%s (collecting full) mode:", NM[i]);
        CHECK(has(t, want) && health(t).kpi == GPTPS_TUI_KPI_FULL && has(t, "finished 1"));
        CHECK((strstr(frame, " peak ") != NULL) == (i >= 1));
        CHECK((strstr(frame, "FAILED   bad") != NULL) == (i >= 2) && (strstr(frame, "problems only") != NULL) == (i == 2 || i == 3));
        CHECK((strstr(frame, "TASKS") != NULL) == (i >= 3));
        CHECK((strstr(frame, "FINISHED good") != NULL) == (i >= 4));
        CHECK((strstr(frame, "max ms") != NULL) == (i >= 5) && strstr(frame, "p50") == NULL && strstr(frame, "no memory") == NULL);
        CHECK((strstr(frame, "40.0") != NULL) == (i >= 5));   /* avg ms is LATENCY's */
        CHECK(gptps_settings_get(e, "tui.kpi", v, sizeof v) == GPTPS_OK && !strcmp(v, "full"));   /* what 'w' saves */
        for (w = 20; w <= 130; w += 11) for (h = 5; h <= 40; h += 5) {      /* it fits everywhere */
            const char *c; int rows = 0;
            t->cols = w; t->rows = h; render(t);
            for (c = frame; (c = strchr(c, '\n')) != NULL; ++c) ++rows;
            if (rows > h - 1) { CHECK(!"the frame fits"); printf("%s %dx%d: %d rows\n", NM[i], w, h, rows); }
        }
        t->cols = 120; t->rows = 50;
    }
    emit(t, GPTPS_EV_FINISHED, "later", 3, T0 + 1000);        /* collected while something less is shown */
    CHECK(gptps_tui_press(t, 'm') == 3); t->status[0] = 0;
    CHECK(has(t, "FINISHED later") && has(t, "FINISHED good") && has(t, "FAILED   bad") && hasnt(t, "collecting"));
    CHECK(strstr(before, "FINISHED good") != NULL && has(t, "p50") && has(t, "40.0"));
    /* a setting does lower what is collected, and ends the view; back up, RECENT says it is new */
    gptps_tui_press(t, 'm');
    CHECK(gptps_settings_set(e, "tui.kpi", "gauge") == GPTPS_OK);
    CHECK(has(t, "kpi:gauge mode:") && health(t).kpi == GPTPS_TUI_KPI_GAUGE && t->act == NULL && t->tasks == NULL);
    tui_fake_ms = T0 + 5000;
    for (i = 0; i < 5; ++i) gptps_tui_press(t, 'm');           /* above what runs: it is collected */
    CHECK(health(t).kpi == GPTPS_TUI_KPI_FULL);
    CHECK(has(t, "started empty when switched on or resized; nothing since") && hasnt(t, "nothing in the last"));
    tui_fake_ms = T0 + 6000 + 600000;                          /* now it is true */
    CHECK(has(t, "nothing in the last 10 min") && hasnt(t, "started empty"));
    CHECK(gptps_tui_set_kpi(t, GPTPS_TUI_KPI_OFF) == GPTPS_OK && gptps_tui_press(t, 'm') == 3);
    CHECK(health(t).kpi == GPTPS_TUI_KPI_MINIMAL);
    tui_fake_ms = 0;
    done(e, t);
}

int main(void)
{
    test_progress();
    test_waits();
    test_hold();
    test_submit_ext();
    test_age();
    test_m_key();
    test_fit();
    test_look();
    test_threads();
    if (fails) { printf("test_tui_waits: %d FAILED\n", fails); return 1; }
    printf("test_tui_waits: all passed\n");
    return 0;
}
