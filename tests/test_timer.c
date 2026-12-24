/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_timer.c - addons/gptps_timer: interval and cron schedules, deterministic.
 *
 * A MANUAL engine and the timer's injectable clocks, so every release, tick and run
 * happens at a time the test chose. With lead_ms = GPTPS_TIMER_ZERO an occurrence is
 * submitted at its release with no start delay, so gptps_step runs it at once; case 6
 * uses the real clock and the default lead to see an occurrence parked ahead.
 *
 *  1) cron arithmetic against fixed answers (UTC, an offset, Vixie's OR rule, leap
 *     days across 2100, the macros), and every malformed spec refused;
 *  2) cron against a brute-force oracle: random specs, the answer checked minute by
 *     minute with the test's own civil-date arithmetic;
 *  3) interval: one occurrence per release, tagged (schedule id, occurrence number),
 *     drift-free - a late tick does not move the grid;
 *  4) misfires: COALESCE submits one occurrence for ten missed releases and counts nine
 *     missed; SKIP submits none; neither submits per missed release;
 *  5) overlap: ALLOW overlaps, SKIP skips while the previous occurrence is pending
 *     (gptps_complete_later), QUEUE_ONE holds one and submits it the moment the
 *     previous ends (gptps_timer_next_ms says 0 at once);
 *  6b) a lead on the fake clock: ALLOW submits ahead, one at a time; SKIP does not while
 *     its previous run pends; a deadline is counted from the release; a remove from the
 *     timer's own QUEUED callback returns at once and cancels what was being submitted;
 *  6) ahead of time: with the real clock and the default lead an occurrence is DELAYED
 *     (NOT_BEFORE) right after the tick; remove cancels it, with one terminal event;
 *     with a longer lead (releases 30 s out, so no stall of the test makes them due) a
 *     step leaves them parked, remove cancels one, and stop with
 *     GPTPS_TIMER_STOP_CANCEL cancels the other; ticks and adds then refuse;
 *  7) the table: max_schedules, E_FULL, ids not reused at once, payload bounds;
 *  8) 300 schedules of different periods for 1000 ms: each fired exactly as its own
 *     grid says (the heap orders them right);
 *  9) cron on a fake wall clock: on time, then a wall-clock jump of an hour is noticed
 *     and coalesced;
 * 9b) the wall clock set back: by hours or years, a schedule goes on at the next match of
 *     the new time; by minutes, a release that ran is not repeated; small steps add up,
 *     both ways; a step seen while a tick is submitting is not lost;
 * 9c) MISFIRE_SKIP with more missed cron releases than are counted still runs the latest
 *     one when that is within its grace;
 * 9d) the settings: listed, checked, read back; a new lead re-keys every schedule at once,
 *     moves no release and leaves an occurrence submitted ahead alone, and does not hide
 *     a wall-clock step; a new grace holds for the schedules that named none; a config
 *     file wins over the host's config; saved and opened again; two timers on one engine;
 * 10) complexity gate: an idle tick is O(1) in the number of schedules (shape, not a
 *     rate): 256x the schedules may not cost 8x per tick.
 * Every handle the timer submits reaches exactly one terminal event (checked at the end
 * of each case that ends its items).
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include "gptps_timer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#include "addon_settings.h"

/* ---- clocks ---- */
static uint64_t g_mono;
static int64_t  g_wall;
static uint64_t fake_mono(void *u) { (void)u; return g_mono; }
static int64_t  fake_wall(void *u) { (void)u; return g_wall; }

/* ---- the task and its events ---- */
#define RUNS_MAX 4096
static uint64_t g_run_tag[RUNS_MAX];
static int      g_runs;
static int      g_pend_first;              /* the next run pends instead of finishing */
static gptps_completion g_tok;
static int      g_have_tok;

#define HMAX 8192
static gptps_handle g_h[HMAX];
static int          g_term[HMAX];
static int          g_nh;
static int          g_cancelled;

static gptps_timer_id g_pend_id;          /* only this schedule's run pends (0 = any) */
static uint64_t       g_last_due;         /* the last QUEUED's deadline_ms (0: none) */
static gptps_timer   *g_remove_tm;        /* remove this schedule from the next QUEUED */
static gptps_timer_id g_remove_id;
static gptps_status   g_remove_rc;

static gptps_status body(gptps_ctx *c, void *u)
{
    (void)u;
    if (g_runs < RUNS_MAX) g_run_tag[g_runs] = gptps_ctx_tag(c);
    g_runs += 1;
    if (g_pend_first && (!g_pend_id || GPTPS_TIMER_TAG_ID(gptps_ctx_tag(c)) == g_pend_id)) {
        g_pend_first = 0;
        if (gptps_complete_later(c, &g_tok) == GPTPS_OK) { g_have_tok = 1; return GPTPS_PENDING; }
    }
    return GPTPS_OK;
}

static int hslot(gptps_handle h)
{
    int i;
    for (i = 0; i < g_nh; ++i) if (g_h[i] == h) return i;
    if (g_nh == HMAX) return -1;
    g_h[g_nh] = h; g_term[g_nh] = 0;
    return g_nh++;
}

static void on_event(const gptps_event *ev, void *u)
{
    int i;
    (void)u;
    if (ev->kind == GPTPS_EV_QUEUED) {
        (void)hslot(ev->handle);
        g_last_due = ev->deadline_ms;
        /* a remove from inside the timer's own submit: must not wait, must take effect */
        if (g_remove_tm) {
            g_remove_rc = gptps_timer_remove(g_remove_tm, g_remove_id);
            g_remove_tm = NULL;
        }
        return;
    }
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DROPPED ||
        ev->kind == GPTPS_EV_DEAD_LETTERED ||
        (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED)) {
        i = hslot(ev->handle);
        if (i >= 0) g_term[i] += 1;
        if (ev->kind == GPTPS_EV_FAILED) g_cancelled += 1;
    }
}

static void reset_events(void)
{
    g_runs = 0; g_nh = 0; g_cancelled = 0; g_pend_first = 0; g_have_tok = 0; g_pend_id = 0;
}

/* each handle seen exactly once terminal */
static int all_terminal_once(void)
{
    int i;
    for (i = 0; i < g_nh; ++i) if (g_term[i] != 1) return 0;
    return 1;
}

static gptps *open_manual(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_task_def d;
    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 64;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK || !e) return NULL;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = "job"; d.run = body; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(e, &d) != GPTPS_OK) { gptps_shutdown(e); return NULL; }
    gptps_set_event_cb(e, on_event, NULL);
    reset_events();
    return e;
}

static gptps_timer *fake_timer(gptps *e, size_t cap)
{
    gptps_timer_config c;
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    c.max_schedules = cap;
    c.lead_ms = GPTPS_TIMER_ZERO;
    c.mono_ms = fake_mono; c.wall_ms = fake_wall;
    return gptps_timer_create(e, &c);
}

static void job_init(gptps_timer_job *j, gptps_timer_overlap ov, gptps_timer_misfire mf)
{
    memset(j, 0, sizeof *j); j->struct_size = sizeof *j;
    j->task_name = "job"; j->payload = "x"; j->len = 1;
    j->overlap = ov; j->misfire = mf;
}

/* tick then drain the engine */
static void pump(gptps *e, gptps_timer *tm)
{
    size_t n;
    CHECK(gptps_timer_tick(tm, NULL) == GPTPS_OK);
    while (gptps_step(e, &n) == GPTPS_OK && n) {}
}

static gptps_timer_info info_of(gptps_timer *tm, gptps_timer_id id)
{
    gptps_timer_info i;
    memset(&i, 0, sizeof i); i.struct_size = sizeof i;
    CHECK(gptps_timer_get_info(tm, id, &i) == GPTPS_OK);
    return i;
}

/* ---- 1: cron, fixed answers ---- */
#define MIN_MS  60000LL
#define HOUR_MS 3600000LL
#define DAY_MS  86400000LL

/* the test's own civil arithmetic: days since 1970 of y-m-d */
static int64_t ymd(int64_t y, int m, int d)
{
    static const int cum[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    int64_t days = 0, yy;
    for (yy = 1970; yy < y; ++yy) days += ((yy % 4 == 0 && yy % 100 != 0) || yy % 400 == 0) ? 366 : 365;
    days += cum[m - 1] + d - 1;
    if (m > 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) days += 1;
    return days;
}

static int64_t cn(const char *spec, int off, int64_t after)
{
    int64_t out = -1;
    if (gptps_timer_cron_next(spec, off, after, &out) != GPTPS_OK) return -999;
    return out;
}

static void case_cron_fixed(void)
{
    static const char *const bad[] = {
        "", "   ", "* * * *", "* * * * * *", "60 * * * *", "* 24 * * *", "* * 0 * *",
        "* * 32 * *", "* * * 0 *", "* * * 13 *", "* * * * 8", "5-1 * * * *",
        "*/0 * * * *", "*/61 * * * *", "0 0 30 2 *", "0 0 31 4,6,9,11 *", "1,,2 * * * *",
        "1, * * * *", ",1 * * * *", "abc", "@foo", "@hourly x", "0 0 * * FRI-MON",
        "0000 * * * *", "L * * * *", "? * * * *", "1-2-3 * * * *", "1/2/3 * * * *",
        "* * * JANU *", "* * * * MONDAY", "*/ * * * *", "- * * * *", "1- * * * *",
        "* * * * MON-", "*/1-2 * * * *", NULL
    };
    char longspec[400];
    int i;
    int64_t t;
    CHECK(cn("* * * * *", 0, 0) == MIN_MS);
    CHECK(cn("* * * * *", 0, -1) == 0);
    CHECK(cn("* * * * *", 0, 59999) == MIN_MS);
    CHECK(cn("30 2 * * *", 0, 0) == 2 * HOUR_MS + 30 * MIN_MS);
    CHECK(cn("  30   2\t* * *  ", 0, 0) == 2 * HOUR_MS + 30 * MIN_MS);
    CHECK(cn("0 0 29 2 *", 0, 0) == ymd(1972, 2, 29) * DAY_MS);
    CHECK(cn("0 0 29 2 *", 0, ymd(2096, 3, 1) * DAY_MS) == ymd(2104, 2, 29) * DAY_MS);
    CHECK(cn("0 0 29 2 *", 0, ymd(2000, 1, 1) * DAY_MS) == ymd(2000, 2, 29) * DAY_MS);
    CHECK(cn("0 0 * * MON", 0, 0) == 4 * DAY_MS);          /* 1970-01-01 was a Thursday */
    CHECK(cn("0 0 * * 1", 0, 0) == 4 * DAY_MS);
    CHECK(cn("0 0 * * 7", 0, 0) == 3 * DAY_MS);            /* 7 = Sunday */
    CHECK(cn("0 0 * * sun", 0, 0) == 3 * DAY_MS);
    CHECK(cn("0 0 13 * FRI", 0, 0) == 1 * DAY_MS);         /* OR: Fri 2 Jan */
    CHECK(cn("0 0 13 * *", 0, 0) == 12 * DAY_MS);
    CHECK(cn("0 0 */10 * *", 0, 0) == 10 * DAY_MS);        /* 1, 11, 21, 31 */
    CHECK(cn("0 0 5/10 * *", 0, 0) == 4 * DAY_MS);         /* 5, 15, 25 */
    CHECK(cn("15,45 * * * *", 0, 20 * MIN_MS) == 45 * MIN_MS);
    CHECK(cn("0 9 * * *", 120, 0) == 7 * HOUR_MS);         /* 09:00 at UTC+2 */
    CHECK(cn("0 9 * * *", -300, 0) == 14 * HOUR_MS);       /* 09:00 at UTC-5 */
    CHECK(cn("0 0 * * *", -1440, 0) == DAY_MS);            /* the offset's bounds */
    CHECK(cn("0 0 * * *", 1440, 0) == DAY_MS);
    CHECK(cn("007 * * * *", 0, 0) == 7 * MIN_MS);           /* 3 digits: the most allowed */
    CHECK(cn("0 0 1 MAR *", 0, 0) == ymd(1970, 3, 1) * DAY_MS);
    CHECK(cn("0 0 1 jan-mar/2 *", 0, 0) == ymd(1970, 3, 1) * DAY_MS);
    CHECK(cn("@hourly", 0, 0) == HOUR_MS);
    CHECK(cn("@daily", 0, 1) == DAY_MS);
    CHECK(cn("@midnight", 0, 1) == DAY_MS);
    CHECK(cn("@weekly", 0, 0) == 3 * DAY_MS);
    CHECK(cn("@monthly", 0, 0) == 31 * DAY_MS);
    CHECK(cn("@yearly", 0, 0) == 365 * DAY_MS);
    CHECK(cn("@annually", 0, 0) == 365 * DAY_MS);
    /* before 1970 too */
    CHECK(cn("0 0 1 1 *", 0, -DAY_MS) == 0);
    CHECK(cn("0 0 * * *", 0, -DAY_MS - 1) == -DAY_MS);
    /* 2026-12-20 is a Sunday */
    t = ymd(2026, 12, 20) * DAY_MS;
    CHECK(cn("0 0 * * 0", 0, t - 1) == t);
    CHECK(cn("59 23 31 12 *", 0, t) == ymd(2026, 12, 31) * DAY_MS + 23 * HOUR_MS + 59 * MIN_MS);
    for (i = 0; bad[i]; ++i) {
        int64_t o;
        if (gptps_timer_cron_next(bad[i], 0, 0, &o) == GPTPS_OK)
            printf("FAIL accepted bad spec '%s'\n", bad[i]), ++fails;
    }
    CHECK(gptps_timer_cron_next(NULL, 0, 0, &t) == GPTPS_E_INVAL);
    CHECK(gptps_timer_cron_next("* * * * *", 1441, 0, &t) == GPTPS_E_INVAL);
    CHECK(gptps_timer_cron_next("* * * * *", 0, (int64_t)1 << 60, &t) == GPTPS_E_INVAL);
    /* bounded: a long spec is refused, however it ends */
    memset(longspec, ' ', sizeof longspec);
    memcpy(longspec + 300, "* * * * *", 10);
    CHECK(gptps_timer_cron_next(longspec, 0, 0, &t) == GPTPS_E_INVAL);
    memset(longspec, '1', sizeof longspec - 1); longspec[sizeof longspec - 1] = '\0';
    CHECK(gptps_timer_cron_next(longspec, 0, 0, &t) == GPTPS_E_INVAL);
}

/* ---- 2: cron against an oracle ---- */
static unsigned g_rng = 12345u;
static unsigned rnd(unsigned n) { g_rng = g_rng * 1103515245u + 12345u; return (g_rng >> 16) % n; }

/* a random field: '*', a value, a range, a step, or a two-item list; its mask in *m */
static void gen_field(char *out, int lo, int hi, uint64_t *m, int *star)
{
    int k = (int)rnd(5), a, b, s, v;
    *m = 0; *star = 0;
    a = lo + (int)rnd((unsigned)(hi - lo + 1));
    b = a + (int)rnd((unsigned)(hi - a + 1));
    s = 1 + (int)rnd(4);
    switch (k) {
    case 0: sprintf(out, "*"); *star = 1; for (v = lo; v <= hi; ++v) *m |= (uint64_t)1 << v; break;
    case 1: sprintf(out, "%d", a); *m = (uint64_t)1 << a; break;
    case 2: sprintf(out, "%d-%d", a, b); for (v = a; v <= b; ++v) *m |= (uint64_t)1 << v; break;
    case 3: sprintf(out, "*/%d", s); *star = 1; for (v = lo; v <= hi; v += s) *m |= (uint64_t)1 << v; break;
    default:
        sprintf(out, "%d,%d-%d/%d", a, a, b, s);
        *m = (uint64_t)1 << a;
        for (v = a; v <= b; v += s) *m |= (uint64_t)1 << v;
        break;
    }
}

static void civil(int64_t days, int *y, int *mo, int *d)
{
    int64_t yy = 1970;
    static const int ml[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int m = 0;
    for (;;) {
        int64_t n = ((yy % 4 == 0 && yy % 100 != 0) || yy % 400 == 0) ? 366 : 365;
        if (days < n) break;
        days -= n; ++yy;
    }
    for (;;) {
        int n = ml[m] + (m == 1 && ((yy % 4 == 0 && yy % 100 != 0) || yy % 400 == 0));
        if (days < n) break;
        days -= n; ++m;
    }
    *y = (int)yy; *mo = m + 1; *d = (int)days + 1;
}

static void case_cron_oracle(void)
{
    int it, checked = 0;
    for (it = 0; it < 300; ++it) {
        char f[5][64], spec[400];
        uint64_t m[5];
        int st[5], i;
        int64_t after, got, t;
        int found = 0;
        gen_field(f[0], 0, 59, &m[0], &st[0]);
        gen_field(f[1], 0, 23, &m[1], &st[1]);
        gen_field(f[2], 1, 31, &m[2], &st[2]);
        gen_field(f[3], 1, 12, &m[3], &st[3]);
        gen_field(f[4], 0, 6, &m[4], &st[4]);
        sprintf(spec, "%s %s %s %s %s", f[0], f[1], f[2], f[3], f[4]);
        after = (int64_t)rnd(20000) * DAY_MS / 4 + (int64_t)rnd(100000) * 1000;
        if (gptps_timer_cron_next(spec, 0, after, &got) != GPTPS_OK) {
            /* only an impossible day-of-month/month combination may be refused */
            CHECK(!st[2] && st[4]);
            continue;
        }
        /* scan minute by minute for up to 400 days */
        t = (after / MIN_MS + 1) * MIN_MS;
        for (i = 0; i < 400 * 1440; ++i, t += MIN_MS) {
            int64_t days = t / DAY_MS, mod = (t % DAY_MS) / MIN_MS;
            int y, mo, d, wd, dok, wok, dayok;
            if (!((m[0] >> (mod % 60)) & 1u) || !((m[1] >> (mod / 60)) & 1u)) continue;
            civil(days, &y, &mo, &d);
            if (!((m[3] >> mo) & 1u)) continue;
            wd = (int)((days + 4) % 7);
            dok = (int)((m[2] >> d) & 1u); wok = (int)((m[4] >> wd) & 1u);
            dayok = (st[2] || st[4]) ? (dok && wok) : (dok || wok);
            if (!dayok) continue;
            found = 1;
            break;
        }
        if (found) {
            checked += 1;
            if (got != t) { printf("FAIL oracle '%s' after %lld: got %lld want %lld\n", spec,
                                   (long long)after, (long long)got, (long long)t); ++fails; }
        } else {
            CHECK(got > after + 399LL * DAY_MS);
        }
    }
    CHECK(checked > 150);
}

/* ---- 3: interval, tags, drift ---- */
static void case_interval(void)
{
    gptps *e = open_manual();
    gptps_timer *tm;
    gptps_timer_job j;
    gptps_timer_id id;
    gptps_timer_info in;
    uint64_t t0, nx;
    int k;
    CHECK(e != NULL);
    if (!e) return;
    g_mono = 1000000; g_wall = 0;
    tm = fake_timer(e, 8);
    CHECK(tm != NULL);
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &id) == GPTPS_OK);
    t0 = g_mono;
    for (k = 0; k < 5; ++k) {
        g_mono = t0 + (uint64_t)k * 100;
        pump(e, tm);
        CHECK(g_runs == k + 1);
        /* nothing more before the next release, however often ticked */
        g_mono += 99;
        pump(e, tm);
        CHECK(g_runs == k + 1);
    }
    for (k = 0; k < 5; ++k) {
        CHECK(GPTPS_TIMER_TAG_ID(g_run_tag[k]) == id);
        CHECK(GPTPS_TIMER_TAG_SEQ(g_run_tag[k]) == (uint32_t)k + 1);
    }
    /* a tick 50 ms late (within the grace) runs release 500 and keeps the grid */
    g_mono = t0 + 550;
    pump(e, tm);
    CHECK(g_runs == 6);
    in = info_of(tm, id);
    CHECK(in.next_mono_ms == t0 + 600);
    CHECK(in.fired == 6 && in.missed == 0 && in.misfires == 0);
    CHECK(!in.is_cron && in.next_wall_ms == 0);
    CHECK(gptps_timer_tick(tm, &nx) == GPTPS_OK && nx == 50);
    CHECK(gptps_timer_next_ms(tm, &nx) == GPTPS_OK && nx == 50);
    /* first_in */
    {
        gptps_timer_id id2;
        int before = g_runs;
        CHECK(gptps_timer_add_interval(tm, &j, 1000, 30, &id2) == GPTPS_OK);
        CHECK(gptps_timer_next_ms(tm, &nx) == GPTPS_OK && nx == 30);
        CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
        g_mono += 29; pump(e, tm); CHECK(g_runs == before);
        g_mono += 1;  pump(e, tm); CHECK(g_runs == before + 1);
        CHECK(gptps_timer_next_ms(tm, &nx) == GPTPS_OK && nx == 1000);
        CHECK(gptps_timer_remove(tm, id2) == GPTPS_OK);
        CHECK(gptps_timer_next_ms(tm, &nx) == GPTPS_OK && nx == GPTPS_WAKE_NONE);
        CHECK(gptps_timer_tick(tm, &nx) == GPTPS_OK && nx == GPTPS_WAKE_NONE);
    }
    CHECK(gptps_timer_stop(tm, 0) == GPTPS_OK);
    gptps_shutdown(e);
    CHECK(all_terminal_once());
    gptps_timer_close(tm);
}

/* ---- 4: misfires ---- */
static void case_misfire(void)
{
    gptps *e = open_manual();
    gptps_timer *tm;
    gptps_timer_job j;
    gptps_timer_id a, b;
    gptps_timer_info ia, ib;
    uint64_t t0;
    CHECK(e != NULL);
    if (!e) return;
    g_mono = 5000000;
    tm = fake_timer(e, 8);
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    CHECK(gptps_timer_add_interval(tm, &j, 100, 100, &a) == GPTPS_OK);
    j.misfire = GPTPS_TIMER_MISFIRE_SKIP;
    j.misfire_grace_ms = GPTPS_TIMER_ZERO;
    CHECK(gptps_timer_add_interval(tm, &j, 100, 100, &b) == GPTPS_OK);
    t0 = g_mono;
    /* the host does not tick for 10 releases: 100..1000 are past, 1050 is "now" */
    g_mono = t0 + 1050;
    pump(e, tm);
    ia = info_of(tm, a); ib = info_of(tm, b);
    CHECK(g_runs == 1);                       /* COALESCE: one run, not ten */
    CHECK(ia.fired == 1 && ia.missed == 9 && ia.misfires == 1);
    CHECK(ib.fired == 0 && ib.missed == 10 && ib.misfires == 1);
    CHECK(ia.next_mono_ms == t0 + 1100 && ib.next_mono_ms == t0 + 1100);
    /* back on the grid: both run at 1100 */
    g_mono = t0 + 1100;
    pump(e, tm);
    CHECK(g_runs == 3);
    /* SKIP: the latest missed release exactly grace late still runs (and the earlier
     * one is missed); a millisecond more and it does not */
    {
        gptps_timer_id c, d;
        gptps_timer_info ic, id_;
        int before = g_runs;
        j.misfire_grace_ms = 50;
        CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &c) == GPTPS_OK);
        CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &d) == GPTPS_OK);
        CHECK(gptps_timer_remove(tm, a) == GPTPS_OK);
        CHECK(gptps_timer_remove(tm, b) == GPTPS_OK);
        g_mono += 150;                         /* releases +0 and +100; +100 is 50 late */
        CHECK(gptps_timer_remove(tm, d) == GPTPS_OK);
        pump(e, tm);
        ic = info_of(tm, c);
        CHECK(g_runs == before + 1 && ic.fired == 1 && ic.missed == 1 && ic.misfires == 1);
        CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &d) == GPTPS_OK);
        g_mono += 151;                         /* d: +0 and +100, the latter 51 late */
        pump(e, tm);
        id_ = info_of(tm, d);
        CHECK(id_.fired == 0 && id_.missed == 2);
        CHECK(gptps_timer_remove(tm, c) == GPTPS_OK);
        CHECK(gptps_timer_remove(tm, d) == GPTPS_OK);
        a = b = 0;
    }
    /* SKIP with the default grace: a release 5 ms late still runs */
    {
        gptps_timer_id c;
        gptps_timer_info ic;
        j.misfire_grace_ms = 0;
        CHECK(gptps_timer_add_interval(tm, &j, 1000, 0, &c) == GPTPS_OK);
        g_mono += 5;
        pump(e, tm);
        ic = info_of(tm, c);
        CHECK(ic.fired == 1 && ic.missed == 0 && ic.misfires == 0);
    }
    gptps_timer_stop(tm, 0);
    gptps_shutdown(e);
    CHECK(all_terminal_once());
    gptps_timer_close(tm);
}

/* ---- 5: overlap ---- */
static void case_overlap(gptps_timer_overlap ov)
{
    gptps *e = open_manual();
    gptps_timer *tm;
    gptps_timer_job j;
    gptps_timer_id id;
    gptps_timer_info in;
    uint64_t t0, nx;
    CHECK(e != NULL);
    if (!e) return;
    g_mono = 9000000;
    tm = fake_timer(e, 4);
    job_init(&j, ov, GPTPS_TIMER_MISFIRE_COALESCE);
    CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &id) == GPTPS_OK);
    t0 = g_mono;
    g_pend_first = 1;
    pump(e, tm);                               /* occurrence 1 runs and pends */
    CHECK(g_runs == 1 && g_have_tok);
    in = info_of(tm, id);
    CHECK(in.outstanding == 1);
    g_mono = t0 + 100;
    pump(e, tm);
    in = info_of(tm, id);
    if (ov == GPTPS_TIMER_OVERLAP_ALLOW) {
        CHECK(g_runs == 2 && in.fired == 2 && in.skipped_overlap == 0);
    } else if (ov == GPTPS_TIMER_OVERLAP_SKIP) {
        CHECK(g_runs == 1 && in.fired == 1 && in.skipped_overlap == 1 && !in.held);
    } else {
        CHECK(g_runs == 1 && in.fired == 1 && in.skipped_overlap == 0 && in.held);
    }
    g_mono = t0 + 200;
    pump(e, tm);
    in = info_of(tm, id);
    if (ov == GPTPS_TIMER_OVERLAP_SKIP)      CHECK(g_runs == 1 && in.skipped_overlap == 2);
    if (ov == GPTPS_TIMER_OVERLAP_QUEUE_ONE) CHECK(g_runs == 1 && in.skipped_overlap == 1 && in.held);
    /* the pending occurrence ends at 250 */
    g_mono = t0 + 250;
    CHECK(gptps_complete(e, g_tok, GPTPS_OK, NULL, 0) == GPTPS_OK);
    {
        size_t n;
        while (gptps_step(e, &n) == GPTPS_OK && n) {}
    }
    CHECK(gptps_timer_next_ms(tm, &nx) == GPTPS_OK);
    if (ov == GPTPS_TIMER_OVERLAP_QUEUE_ONE) {
        CHECK(nx == 0);                         /* the held release is due at once */
        pump(e, tm);
        CHECK(g_runs == 2);
        in = info_of(tm, id);
        CHECK(!in.held && in.fired == 2);
        CHECK(GPTPS_TIMER_TAG_SEQ(g_run_tag[1]) == 2);
    } else if (ov == GPTPS_TIMER_OVERLAP_SKIP) {
        CHECK(nx == 50);
        pump(e, tm);
        CHECK(g_runs == 1);
    }
    g_mono = t0 + 300;
    {
        int before = g_runs;
        pump(e, tm);
        CHECK(g_runs == before + 1);
    }
    gptps_timer_stop(tm, 0);
    gptps_shutdown(e);
    CHECK(all_terminal_once());
    gptps_timer_close(tm);
}

/* ---- 6: ahead of time, on the real clock ----
 * Two engines, one after the other. The first timer keeps the default lead: its far
 * schedule says where that lead puts the next wake, and its near one (release 500 ms
 * out) is submitted ahead at the tick - checked without a step, which is the only thing
 * that could admit it. What a step and a remove do to a parked occurrence is checked
 * on the second, whose releases are 30 s out (lead 60 s): against the 500 ms one both
 * raced the real clock - a host that stalls the test for half a second (a loaded
 * runner, s390x under qemu; gptps_step alone has taken over 500 ms on one) rightly ran
 * it, or left it to run past the remove, as an occurrence already released is due
 * work. (Not two timers on one engine: their schedule ids would coincide.) */
static void case_ahead(void)
{
    gptps *e = open_manual();
    gptps_timer *tm;
    gptps_timer_config c;
    gptps_timer_job j;
    gptps_timer_id a, b, b2, far_id;
    gptps_timer_info ia, ib, ib2;
    gptps_item_phase ph;
    gptps_wait_reason why;
    uint64_t nx, t_add;
    CHECK(e != NULL);
    if (!e) return;
    tm = gptps_timer_create(e, NULL);          /* real clocks, lead 1000 */
    CHECK(tm != NULL);
    if (!tm) { gptps_shutdown(e); return; }
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    t_add = gptps_now_ms(NULL);                /* a's release is no earlier than t_add + 500 */
    CHECK(gptps_timer_add_interval(tm, &j, 3600000, 500, &a) == GPTPS_OK);
    CHECK(gptps_timer_add_interval(tm, &j, 3600000, 60000, &far_id) == GPTPS_OK);
    CHECK(gptps_timer_tick(tm, &nx) == GPTPS_OK);
    CHECK(nx > 50000 && nx <= 59000);          /* the far one, a lead before its release */
    ia = info_of(tm, a);
    CHECK(ia.fired == 1 && info_of(tm, far_id).fired == 0);
    /* submitted ahead: waiting in the engine for its release (no step has run, so
     * however long this took, nothing can have admitted it) */
    CHECK(gptps_item_state(e, ia.last_handle, &ph, &why) == GPTPS_OK);
    CHECK(ph == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_NOT_BEFORE);
    CHECK(ia.outstanding == 1);
    /* remove cancels the occurrence still waiting for its release (one terminal
     * event) - if the clock says it still is: one already released is due work */
    CHECK(gptps_timer_remove(tm, a) == GPTPS_OK);
    if (gptps_now_ms(NULL) < t_add + 500) {
        CHECK(gptps_item_state(e, ia.last_handle, &ph, &why) == GPTPS_E_NOTFOUND);
        CHECK(g_cancelled == 1);
    }
    CHECK(gptps_timer_remove(tm, a) == GPTPS_E_NOTFOUND);
    CHECK(gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL) == GPTPS_OK);
    gptps_shutdown(e);
    CHECK(g_runs == 0);                        /* nothing stepped it */
    CHECK(all_terminal_once());
    gptps_timer_close(tm);

    /* a longer lead: parked through a step; stop with CANCEL cancels it */
    e = open_manual();
    CHECK(e != NULL);
    if (!e) return;
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    c.lead_ms = 60000;                         /* real clocks, a lead past b's release */
    tm = gptps_timer_create(e, &c);
    CHECK(tm != NULL);
    if (!tm) { gptps_shutdown(e); return; }
    CHECK(gptps_timer_add_interval(tm, &j, 3600000, 30000, &b) == GPTPS_OK);
    CHECK(gptps_timer_add_interval(tm, &j, 3600000, 31000, &b2) == GPTPS_OK);
    CHECK(gptps_timer_tick(tm, &nx) == GPTPS_OK);
    CHECK(nx > 3560000 && nx <= 3570000);      /* b's next release, a lead before it */
    ib = info_of(tm, b); ib2 = info_of(tm, b2);
    CHECK(ib.fired == 1 && ib.outstanding == 1 && ib2.fired == 1 && ib2.outstanding == 1);
    {
        size_t n;
        CHECK(gptps_step(e, &n) == GPTPS_OK && n == 0);   /* parked: nothing runs */
    }
    CHECK(gptps_item_state(e, ib.last_handle, &ph, &why) == GPTPS_OK);
    CHECK(ph == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_NOT_BEFORE);
    /* remove cancels the occurrence waiting for its release: one terminal event */
    CHECK(gptps_timer_remove(tm, b) == GPTPS_OK);
    CHECK(gptps_item_state(e, ib.last_handle, &ph, &why) == GPTPS_E_NOTFOUND);
    CHECK(g_cancelled == 1);
    CHECK(gptps_timer_remove(tm, b) == GPTPS_E_NOTFOUND);
    /* stop with CANCEL cancels the other; then the timer refuses */
    CHECK(gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL) == GPTPS_OK);
    CHECK(gptps_item_state(e, ib2.last_handle, &ph, &why) == GPTPS_E_NOTFOUND);
    CHECK(g_cancelled == 2 && g_runs == 0);
    CHECK(gptps_timer_tick(tm, &nx) == GPTPS_E_SHUTDOWN);
    CHECK(gptps_timer_add_interval(tm, &j, 10, 0, &a) == GPTPS_E_SHUTDOWN);
    CHECK(gptps_timer_start(tm) == GPTPS_E_SHUTDOWN);
    CHECK(gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL) == GPTPS_OK);   /* idempotent */
    gptps_shutdown(e);
    CHECK(all_terminal_once());
    gptps_timer_close(tm);
}

/* ---- 6b: a lead on the fake clock: ahead submits, options, and a remove from the
 * timer's own QUEUED callback ---- */
static gptps_timer *lead_timer(gptps *e, uint64_t lead)
{
    gptps_timer_config c;
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    c.lead_ms = lead;
    c.mono_ms = fake_mono; c.wall_ms = fake_wall;
    return gptps_timer_create(e, &c);
}

static void case_lead(void)
{
    gptps *e = open_manual();
    gptps_timer *tm;
    gptps_timer_job j;
    gptps_timer_id al, sk, rm;
    gptps_timer_info ia, is;
    gptps_submit_options o;
    gptps_item_phase ph;
    gptps_wait_reason why;
    uint64_t t0, nx, tb, ta;
    CHECK(e != NULL);
    if (!e) return;
    g_mono = 50000000;
    tm = lead_timer(e, 5000);
    CHECK(tm != NULL);
    t0 = g_mono;
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    memset(&o, 0, sizeof o); o.struct_size = sizeof o;
    o.flags = GPTPS_SUBMIT_DEADLINE | GPTPS_SUBMIT_TAG;   /* TAG is the timer's: ignored */
    o.deadline_in_ms = 7000;
    j.opts = &o;
    CHECK(gptps_timer_add_interval(tm, &j, 100000, 0, &al) == GPTPS_OK);
    j.opts = NULL;
    j.overlap = GPTPS_TIMER_OVERLAP_SKIP;
    CHECK(gptps_timer_add_interval(tm, &j, 100000, 0, &sk) == GPTPS_OK);
    g_pend_first = 1; g_pend_id = sk;
    pump(e, tm);                               /* both release now; SKIP's run pends */
    CHECK(g_runs == 2 && g_have_tok);
    is = info_of(tm, sk);
    ia = info_of(tm, al);
    /* the deadline is counted from the release: due 7000 after it */
    {
        int i;
        for (i = 0; i < 2; ++i)
            if (GPTPS_TIMER_TAG_ID(g_run_tag[i]) == al) CHECK(GPTPS_TIMER_TAG_SEQ(g_run_tag[i]) == 1);
    }
    /* 95000: within the 5000 lead of release 2 (100000). ALLOW submits it ahead,
     * parked for 5000 ms; the schedule whose run is still pending does not. */
    g_mono = t0 + 95000;
    tb = gptps_now_ms(NULL);
    CHECK(gptps_timer_tick(tm, &nx) == GPTPS_OK);
    ta = gptps_now_ms(NULL);
    ia = info_of(tm, al); is = info_of(tm, sk);
    CHECK(ia.fired == 2);
    CHECK(is.fired == 1 && is.outstanding == 1);
    CHECK(gptps_item_state(e, ia.last_handle, &ph, &why) == GPTPS_OK);
    CHECK(ph == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_NOT_BEFORE);
    /* 5000 to its release + 7000, from the engine's clock at the submit - which the
     * tick made between tb and ta. (Not against the QUEUED's ts_ms: that is a second
     * reading, a 16 ms clock step or a stall later on a coarse or loaded host.) */
    CHECK(g_last_due >= tb + 12000 && g_last_due <= ta + 12000);
    /* one ahead at a time: nothing more for this schedule until its release passes */
    g_mono = t0 + 96000;
    CHECK(gptps_timer_tick(tm, &nx) == GPTPS_OK);
    CHECK(info_of(tm, al).fired == 2);
    /* a remove from inside the timer's own submit (the QUEUED it emits): it returns at
     * once, and the occurrence being submitted - parked ahead - is cancelled */
    j.overlap = GPTPS_TIMER_OVERLAP_ALLOW;
    CHECK(gptps_timer_add_interval(tm, &j, 100000, 1000, &rm) == GPTPS_OK);
    g_remove_tm = tm; g_remove_id = rm; g_remove_rc = GPTPS_E_INVAL;
    {
        int before = g_cancelled;
        CHECK(gptps_timer_tick(tm, &nx) == GPTPS_OK);
        CHECK(g_remove_rc == GPTPS_OK);
        CHECK(g_cancelled == before + 1);
        CHECK(gptps_timer_remove(tm, rm) == GPTPS_E_NOTFOUND);
    }
    CHECK(gptps_complete(e, g_tok, GPTPS_OK, NULL, 0) == GPTPS_OK);
    gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL);
    gptps_shutdown(e);
    CHECK(all_terminal_once());
    gptps_timer_close(tm);
}

/* ---- 7: the table ---- */
static void case_table(void)
{
    gptps *e = open_manual();
    gptps_timer *tm;
    gptps_timer_job j;
    gptps_timer_id ids[4], again, x;
    gptps_timer_config c;
    gptps_submit_options o;
    char big[5000];
    int i;
    CHECK(e != NULL);
    if (!e) return;
    tm = fake_timer(e, 4);
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    for (i = 0; i < 4; ++i) CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &ids[i]) == GPTPS_OK);
    for (i = 0; i < 4; ++i) CHECK(ids[i] != 0);
    CHECK(ids[0] != ids[1] && ids[1] != ids[2] && ids[2] != ids[3]);
    CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &x) == GPTPS_E_FULL);
    CHECK(gptps_timer_remove(tm, ids[2]) == GPTPS_OK);
    CHECK(gptps_timer_add_cron(tm, &j, "*/5 * * * *", 0, &again) == GPTPS_OK);
    CHECK(again != ids[2]);
    CHECK(gptps_timer_remove(tm, ids[2]) == GPTPS_E_NOTFOUND);
    CHECK(gptps_timer_remove(tm, 0) == GPTPS_E_NOTFOUND);
    CHECK(gptps_timer_remove(tm, 0xFFFFFFFFu) == GPTPS_E_NOTFOUND);
    CHECK(gptps_timer_remove(tm, again) == GPTPS_OK);
    /* argument checks */
    CHECK(gptps_timer_add_interval(tm, &j, 0, 0, &x) == GPTPS_E_INVAL);
    CHECK(gptps_timer_add_interval(tm, &j, ((uint64_t)1 << 53) + 1, 0, &x) == GPTPS_E_INVAL);
    CHECK(gptps_timer_add_interval(tm, &j, 100, ((uint64_t)1 << 53) + 1, &x) == GPTPS_E_INVAL);
    CHECK(gptps_timer_add_interval(tm, &j, (uint64_t)1 << 53, (uint64_t)1 << 53, &x) == GPTPS_OK);
    CHECK(gptps_timer_remove(tm, x) == GPTPS_OK);
    CHECK(gptps_timer_add_cron(tm, &j, "* * * *", 0, &x) == GPTPS_E_INVAL);
    CHECK(gptps_timer_add_cron(tm, &j, "* * * * *", 2000, &x) == GPTPS_E_INVAL);
    memset(big, 'b', sizeof big);
    j.payload = big; j.len = sizeof big;
    CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &x) == GPTPS_E_INVAL);   /* > 4096 */
    j.payload = NULL; j.len = 1;
    CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &x) == GPTPS_E_INVAL);
    j.payload = NULL; j.len = 0; j.task_name = "";
    CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &x) == GPTPS_E_INVAL);
    j.task_name = "job"; j.overlap = (gptps_timer_overlap)7;
    CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &x) == GPTPS_E_INVAL);
    j.overlap = GPTPS_TIMER_OVERLAP_ALLOW; j.struct_size = 4;
    CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &x) == GPTPS_E_INVAL);
    CHECK(gptps_timer_add_interval(NULL, &j, 100, 0, &x) == GPTPS_E_INVAL);
    /* a type registered later: the submit fails and is counted, nothing else */
    job_init(&j, GPTPS_TIMER_OVERLAP_SKIP, GPTPS_TIMER_MISFIRE_COALESCE);
    j.task_name = "nosuch";
    memset(&o, 0, sizeof o); o.struct_size = sizeof o;
    o.flags = GPTPS_SUBMIT_PRIORITY; o.priority = 5;
    j.opts = &o;
    CHECK(gptps_timer_remove(tm, ids[0]) == GPTPS_OK);
    CHECK(gptps_timer_add_interval(tm, &j, 100, 0, &x) == GPTPS_OK);
    pump(e, tm);
    {
        gptps_timer_info in = info_of(tm, x);
        CHECK(in.submit_errors == 1 && in.fired == 0 && !in.outstanding);
        CHECK(in.last_status == GPTPS_E_NOTFOUND);
    }
    /* config checks */
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    c.max_schedules = 70000;
    CHECK(gptps_timer_create(e, &c) == NULL);
    c.max_schedules = 0; c.struct_size = 8;
    CHECK(gptps_timer_create(e, &c) == NULL);
    CHECK(gptps_timer_create(NULL, NULL) == NULL);
    gptps_timer_stop(tm, 0);
    gptps_shutdown(e);
    gptps_timer_close(tm);
    gptps_timer_close(NULL);
}

/* ---- 8: many schedules ---- */
#define NS 300
static void case_many(void)
{
    gptps *e = open_manual();
    gptps_timer *tm;
    gptps_timer_job j;
    gptps_timer_id ids[NS];
    uint64_t t0, step;
    int i, total = 0;
    CHECK(e != NULL);
    if (!e) return;
    g_mono = 20000000;
    tm = fake_timer(e, NS);
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    t0 = g_mono;
    for (i = 0; i < NS; ++i)
        CHECK(gptps_timer_add_interval(tm, &j, (uint64_t)(7 + (i * 37) % 290), (uint64_t)(i % 13), &ids[i]) == GPTPS_OK);
    for (step = 0; step <= 1000; ++step) {
        g_mono = t0 + step;
        pump(e, tm);
    }
    for (i = 0; i < NS; ++i) {
        uint64_t p = (uint64_t)(7 + (i * 37) % 290), f = (uint64_t)(i % 13);
        uint64_t want = f > 1000 ? 0 : (1000 - f) / p + 1;
        gptps_timer_info in = info_of(tm, ids[i]);
        if (in.fired != want || in.missed != 0) {
            printf("FAIL schedule %d: fired %llu want %llu missed %llu\n", i,
                   (unsigned long long)in.fired, (unsigned long long)want, (unsigned long long)in.missed);
            ++fails;
        }
        total += (int)want;
    }
    CHECK(g_runs == total);
    gptps_timer_stop(tm, 0);
    gptps_shutdown(e);
    CHECK(all_terminal_once());
    gptps_timer_close(tm);
}

/* ---- 9: cron on a fake wall clock ---- */
static void case_cron_timer(void)
{
    gptps *e = open_manual();
    gptps_timer *tm, *first;
    gptps_timer_job j;
    gptps_timer_id id;
    gptps_timer_info in;
    uint64_t nx;
    int64_t w0;
    CHECK(e != NULL);
    if (!e) return;
    g_mono = 30000000;
    w0 = ymd(2026, 12, 20) * DAY_MS + 30500;    /* 00:00:30.5 UTC */
    g_wall = w0;
    tm = fake_timer(e, 4);
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    CHECK(gptps_timer_add_cron(tm, &j, "* * * * *", 0, &id) == GPTPS_OK);
    in = info_of(tm, id);
    CHECK(in.is_cron && in.next_wall_ms == w0 - 30500 + MIN_MS);
    CHECK(gptps_timer_next_ms(tm, &nx) == GPTPS_OK && nx == 29500);
    g_mono += 29499; g_wall += 29499;
    pump(e, tm);
    CHECK(g_runs == 0);
    g_mono += 1; g_wall += 1;
    pump(e, tm);
    CHECK(g_runs == 1);
    in = info_of(tm, id);
    CHECK(in.next_wall_ms == w0 - 30500 + 2 * MIN_MS);
    /* the wall clock jumps an hour ahead, the monotonic clock does not */
    g_wall += HOUR_MS;
    CHECK(gptps_timer_next_ms(tm, &nx) == GPTPS_OK && nx == 0);
    pump(e, tm);
    in = info_of(tm, id);
    CHECK(g_runs == 2 && in.misfires == 1 && in.missed == 59);
    CHECK(in.next_wall_ms == w0 - 30500 + 62 * MIN_MS);
    gptps_timer_stop(tm, 0);
    first = tm;                                 /* closed after the shutdown, as documented */
    /* with a lead: submitted 5 s ahead of the minute, and the schedule moves on */
    {
        gptps_timer_config c;
        gptps_item_phase ph;
        gptps_wait_reason why;
        memset(&c, 0, sizeof c); c.struct_size = sizeof c;
        c.lead_ms = 5000; c.mono_ms = fake_mono; c.wall_ms = fake_wall;
        tm = gptps_timer_create(e, &c);
        CHECK(tm != NULL);
        g_wall = w0;                            /* 00:00:30.5 again */
        CHECK(gptps_timer_add_cron(tm, &j, "* * * * *", 0, &id) == GPTPS_OK);
        CHECK(gptps_timer_next_ms(tm, &nx) == GPTPS_OK && nx == 24500);
        g_mono += 24500; g_wall += 24500;
        CHECK(gptps_timer_tick(tm, &nx) == GPTPS_OK);
        in = info_of(tm, id);
        CHECK(in.fired == 1 && in.next_wall_ms == w0 - 30500 + 2 * MIN_MS);
        CHECK(gptps_item_state(e, in.last_handle, &ph, &why) == GPTPS_OK && ph == GPTPS_ITEM_DELAYED);
        CHECK(nx == 60000);                     /* the next one, a lead before its minute */
        gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL);
    }
    gptps_shutdown(e);
    gptps_timer_close(first);
    CHECK(all_terminal_once());
    gptps_timer_close(tm);
}

/* ---- 9b: the wall clock set back ---- */
static void both(int64_t ms) { g_mono += (uint64_t)ms; g_wall += ms; }

/* minute by minute for n minutes; how many occurrences were submitted */
static int minutes(gptps *e, gptps_timer *tm, gptps_timer_id id, int n)
{
    uint64_t f0 = info_of(tm, id).fired;
    while (n-- > 0) { both(MIN_MS); pump(e, tm); }
    return (int)(info_of(tm, id).fired - f0);
}

static gptps_timer    *g_step_tm;          /* the QUEUED callback sets the clock back, once */
static gptps_timer_id  g_step_id;
static void step_in_submit(const gptps_event *ev, void *u)
{
    uint64_t nx;
    (void)u;
    if (ev->kind != GPTPS_EV_QUEUED || !g_step_tm) return;
    g_wall -= 30 * DAY_MS;
    CHECK(gptps_timer_next_ms(g_step_tm, &nx) == GPTPS_OK);   /* sees the step, mid-tick */
    g_step_tm = NULL;
}

static void case_cron_back(void)
{
    /* every minute, 10 runs, then back by `back`: it goes on every minute */
    static const int64_t back[] = { 3 * MIN_MS, HOUR_MS, 3 * HOUR_MS, 2000000 * MIN_MS };
    const int64_t day = ymd(2026, 12, 20) * DAY_MS;
    gptps *e = open_manual();
    gptps_timer *tm, *first;
    gptps_timer_job j;
    gptps_timer_id id, id2;
    gptps_timer_info in;
    uint64_t f0;
    size_t i;
    int k;
    CHECK(e != NULL);
    if (!e) return;
    g_mono = 50000000; g_wall = day;
    tm = fake_timer(e, 4);
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    for (i = 0; i < sizeof back / sizeof back[0]; ++i) {
        g_wall = day + 12 * HOUR_MS + 30500;
        CHECK(gptps_timer_add_cron(tm, &j, "* * * * *", 0, &id) == GPTPS_OK);
        pump(e, tm);                               /* sees this loop's own setting */
        CHECK(minutes(e, tm, id, 10) == 10);
        g_wall -= back[i];
        pump(e, tm);                               /* the look that sees the step */
        CHECK(minutes(e, tm, id, 10) == 10);
        in = info_of(tm, id);
        CHECK(in.next_wall_ms > g_wall && in.next_wall_ms <= g_wall + MIN_MS);
        CHECK(in.missed == 0);
        /* less than its period: the minute that ran is not run again */
        g_wall -= 40000;                           /* hh:mm:30.5 -> the minute before :50.5 */
        pump(e, tm);
        CHECK(minutes(e, tm, id, 1) == 0);
        CHECK(minutes(e, tm, id, 5) == 5);
        CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
    }
    /* never run: a clock booted ahead, corrected before the first release */
    g_wall = day + 400 * DAY_MS;
    CHECK(gptps_timer_add_cron(tm, &j, "30 2 * * *", 0, &id) == GPTPS_OK);
    g_wall = day;
    pump(e, tm);
    CHECK(info_of(tm, id).next_wall_ms == day + 2 * HOUR_MS + 30 * MIN_MS);
    CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
    /* daily at 02:30, run, back half an hour: once. Back 5 hours: repeated, even when a
     * further small step comes after. */
    g_wall = day + 2 * HOUR_MS + 15 * MIN_MS;
    CHECK(gptps_timer_add_cron(tm, &j, "30 2 * * *", 0, &id) == GPTPS_OK);
    CHECK(minutes(e, tm, id, 30) == 1);
    g_wall -= 30 * MIN_MS;                         /* 02:45 -> 02:15 */
    CHECK(minutes(e, tm, id, 60) == 0);
    CHECK(info_of(tm, id).next_wall_ms == day + DAY_MS + 2 * HOUR_MS + 30 * MIN_MS);
    g_wall -= 5 * HOUR_MS;                         /* 03:15 -> 22:15 the day before */
    CHECK(minutes(e, tm, id, 180) == 0);           /* 01:15 */
    g_wall -= 5000;
    CHECK(minutes(e, tm, id, 120) == 1);           /* 02:30 again */
    CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
    /* the clock goes back to just before the release, which passes before the next look:
     * late, not lost */
    g_wall = day + 12 * HOUR_MS;
    CHECK(gptps_timer_add_cron(tm, &j, "30 2 * * *", 0, &id) == GPTPS_OK);
    pump(e, tm);
    g_wall = day + 2 * HOUR_MS + 30 * MIN_MS - 300;
    both(800);
    pump(e, tm);
    CHECK(info_of(tm, id).fired == 1);
    CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
    /* already due when a small step is seen, and still due after it: late, not lost */
    g_wall = day + 2 * HOUR_MS + 29 * MIN_MS;
    CHECK(gptps_timer_add_cron(tm, &j, "30 2 * * *", 0, &id) == GPTPS_OK);
    pump(e, tm);
    both(MIN_MS + 20000);
    g_wall -= 5000;
    pump(e, tm);
    CHECK(info_of(tm, id).fired == 1);
    CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
    /* a step back nobody looked at before the add: a release from before the add is not
     * the new schedule's to run late */
    g_wall = day + 12 * HOUR_MS + 4100;
    CHECK(gptps_timer_add_cron(tm, &j, "0 0 1 1 *", 0, &id2) == GPTPS_OK);
    pump(e, tm);
    both(900);
    g_wall -= 4900;                                /* 12:00:05 -> 12:00:00.1 */
    CHECK(gptps_timer_add_cron(tm, &j, "0 12 * * *", 0, &id) == GPTPS_OK);
    both(10);
    pump(e, tm);
    CHECK(info_of(tm, id).fired == 0);
    CHECK(info_of(tm, id).next_wall_ms == day + DAY_MS + 12 * HOUR_MS);
    CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
    CHECK(gptps_timer_remove(tm, id2) == GPTPS_OK);
    /* a long lead is not a step: submitted 4 hours ahead, then 5 s back, once only */
    {
        gptps_timer *tl;
        gptps_timer_config c;
        memset(&c, 0, sizeof c); c.struct_size = sizeof c;
        c.lead_ms = 4 * (uint64_t)HOUR_MS; c.mono_ms = fake_mono; c.wall_ms = fake_wall;
        g_wall = day + 23 * HOUR_MS;
        tl = gptps_timer_create(e, &c);
        CHECK(tl != NULL);
        CHECK(gptps_timer_add_cron(tl, &j, "30 2 * * *", 0, &id) == GPTPS_OK);
        pump(e, tl);
        CHECK(info_of(tl, id).fired == 1);
        both(10000); g_wall -= 15000;
        pump(e, tl);
        CHECK(info_of(tl, id).next_wall_ms == day + 2 * DAY_MS + 2 * HOUR_MS + 30 * MIN_MS);
        CHECK(minutes(e, tl, id, 300) == 0);
        gptps_timer_stop(tl, GPTPS_TIMER_STOP_CANCEL);
        first = tl;
    }
    /* steps under a second add up. Forward: 20 of 900 ms do not make the job late; back:
     * 100 of them are a step of 90 s, and the next release is still a minute's. */
    j.misfire = GPTPS_TIMER_MISFIRE_SKIP;
    g_wall = day;
    CHECK(gptps_timer_add_cron(tm, &j, "0 1 * * *", 0, &id) == GPTPS_OK);
    for (k = 0; k < 20; ++k) { both(MIN_MS); g_wall += 900; pump(e, tm); }
    for (k = 0; k < 3600 && !info_of(tm, id).fired && !info_of(tm, id).missed; ++k) {
        uint64_t nx;
        CHECK(gptps_timer_next_ms(tm, &nx) == GPTPS_OK);
        both(nx < 1000 ? (int64_t)nx : 1000);
        pump(e, tm);
    }
    in = info_of(tm, id);
    CHECK(in.fired == 1 && in.missed == 0 && in.misfires == 0);
    CHECK(g_wall >= day + HOUR_MS && g_wall <= day + HOUR_MS + 1000);
    for (k = 0; k < 100; ++k) { g_wall -= 900; pump(e, tm); }
    CHECK(info_of(tm, id).fired == 1);             /* 01:00 is not run twice */
    CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
    /* Two due in one tick; the first one's submit sees the clock go back a month. The
     * second, popped but not yet decided, must follow it too. */
    j.misfire = GPTPS_TIMER_MISFIRE_COALESCE;
    g_wall = day + 59000;
    CHECK(gptps_timer_add_cron(tm, &j, "* * * * *", 0, &id) == GPTPS_OK);
    CHECK(gptps_timer_add_cron(tm, &j, "* * * * *", 0, &id2) == GPTPS_OK);
    CHECK(gptps_timer_tick(tm, NULL) == GPTPS_OK);
    both(1000);
    gptps_set_event_cb(e, step_in_submit, NULL);
    g_step_tm = tm; g_step_id = id2;
    CHECK(gptps_timer_tick(tm, NULL) == GPTPS_OK);
    CHECK(g_step_tm == NULL);
    f0 = info_of(tm, g_step_id).fired;
    both(MIN_MS); CHECK(gptps_timer_tick(tm, NULL) == GPTPS_OK);
    both(MIN_MS); CHECK(gptps_timer_tick(tm, NULL) == GPTPS_OK);
    CHECK(info_of(tm, g_step_id).fired >= f0 + 1);
    CHECK(info_of(tm, id).next_wall_ms <= g_wall + MIN_MS);
    CHECK(info_of(tm, id2).next_wall_ms <= g_wall + MIN_MS);
    gptps_timer_stop(tm, 0);
    gptps_shutdown(e);
    gptps_timer_close(first);
    gptps_timer_close(tm);
}

/* ---- 9c: more missed cron releases than are counted ---- */
static void case_cron_cap(void)
{
    static const int gap[] = { 1000, 1030, 5000 };   /* minutes asleep; 1024 are counted */
    size_t i;
    for (i = 0; i < sizeof gap / sizeof gap[0]; ++i) {
        gptps *e = open_manual();
        gptps_timer *tm;
        gptps_timer_job j;
        gptps_timer_id id;
        gptps_timer_info in;
        CHECK(e != NULL);
        if (!e) return;
        g_mono = 60000000; g_wall = ymd(2026, 12, 20) * DAY_MS + 30000;
        tm = fake_timer(e, 1);
        job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_SKIP);
        j.misfire_grace_ms = 60000;
        CHECK(gptps_timer_add_cron(tm, &j, "* * * * *", 0, &id) == GPTPS_OK);
        both(gap[i] * MIN_MS);
        pump(e, tm);
        in = info_of(tm, id);
        CHECK(in.fired == 1 && in.misfires == 1);
        CHECK(in.missed == (uint64_t)(gap[i] < 1024 ? gap[i] : 1024) - 1);
        CHECK(in.next_wall_ms == g_wall + 30000);
        /* and none when the latest one is past the grace */
        CHECK(gptps_timer_remove(tm, id) == GPTPS_OK);
        CHECK(gptps_timer_add_cron(tm, &j, "0-29 * * * *", 0, &id) == GPTPS_OK);
        both(100 * HOUR_MS);
        both((45 * MIN_MS - g_wall % HOUR_MS + HOUR_MS) % HOUR_MS);     /* hh:45 */
        pump(e, tm);
        CHECK(info_of(tm, id).fired == 0);
        gptps_timer_stop(tm, 0);
        gptps_shutdown(e);
        CHECK(all_terminal_once());
        gptps_timer_close(tm);
    }
}

/* ---- 10: complexity gate ---- */
static double idle_tick_ns(size_t S)
{
    gptps *e = open_manual();
    gptps_timer *tm;
    gptps_timer_job j;
    gptps_timer_id id;
    clock_t c0, c1;
    size_t i;
    long k, reps = 200000;
    double best = 1e300;
    int r;
    if (!e) return -1;
    g_mono = 40000000;
    tm = fake_timer(e, S);
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    for (i = 0; i < S; ++i) (void)gptps_timer_add_interval(tm, &j, 3600000, 1000000 + i, &id);
    for (r = 0; r < 3; ++r) {
        double ns;
        c0 = clock();
        for (k = 0; k < reps; ++k) (void)gptps_timer_tick(tm, NULL);
        c1 = clock();
        ns = (double)(c1 - c0) * 1e9 / CLOCKS_PER_SEC / (double)reps;
        if (ns < best) best = ns;
    }
    gptps_timer_stop(tm, 0);
    gptps_shutdown(e);
    gptps_timer_close(tm);
    return best;
}

static void case_perf(void)
{
    double small = idle_tick_ns(64), large = idle_tick_ns(16384);
    printf("idle tick: %.1f ns at 64 schedules, %.1f ns at 16384\n", small, large);
    /* A scan would be 256x; the heap is flat. 8x leaves room for cache effects. */
    CHECK(small > 0 && large < 8 * small + 50);
}

/* ---- 9d: the settings ---- */
static uint64_t next_of(gptps_timer *tm)
{
    uint64_t ms = 0;
    CHECK(gptps_timer_next_ms(tm, &ms) == GPTPS_OK);
    return ms;
}

static void case_settings(void)
{
    static const char PATH[] = "test_timer_settings.toml", SAVED[] = "test_timer_saved.toml";
    gptps *e = open_manual();
    gptps_timer *tm, *t2;
    gptps_timer_job j;
    gptps_timer_config c;
    gptps_timer_id a, b, sk, many[20], own, none;
    gptps_item_phase ph;
    gptps_wait_reason why;
    uint64_t t0;
    int64_t w0;
    int i;
    CHECK(e != NULL);
    if (!e) return;
    gptps_set_log_sink(as_sink, NULL);
    as_warns = 0;

    /* --- nothing set: they say what the config said --- */
    g_mono = 70000000; g_wall = ymd(2026, 3, 10) * DAY_MS + 30000;
    CHECK(as_absent(e, "timer.lead_ms"));
    tm = fake_timer(e, 0);
    CHECK(tm != NULL && as_warns == 0);
    CHECK(as_listed(e, "timer.lead_ms", GPTPS_SETTING_UINT, "0"));           /* GPTPS_TIMER_ZERO */
    CHECK(as_listed(e, "timer.misfire_grace_ms", GPTPS_SETTING_UINT, "1000"));
    CHECK(as_refused(e, "timer.lead_ms", "-1") && as_refused(e, "timer.lead_ms", "1.5"));
    CHECK(as_refused(e, "timer.lead_ms", "18446744073709551615"));
    CHECK(as_refused(e, "timer.lead_ms", "9007199254740993"));               /* 2^53 + 1: past a double */
    CHECK(as_refused(e, "timer.misfire_grace_ms", "9007199254740993"));
    CHECK(as_refused(e, "timer.misfire_grace_ms", "later"));

    /* --- the lead: every schedule is keyed again, in order, and no release moves --- */
    t0 = g_mono;
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    CHECK(gptps_timer_add_interval(tm, &j, 1000000, 100000, &a) == GPTPS_OK);
    for (i = 0; i < 20; ++i)
        CHECK(gptps_timer_add_interval(tm, &j, 1000000, 200000u + (unsigned)((i * 7) % 20) * 1000u, &many[i]) == GPTPS_OK);
    CHECK(next_of(tm) == 100000);
    CHECK(as_set(e, "timer.lead_ms", "9007199254740992"));                   /* due now, whenever it is */
    CHECK(next_of(tm) == 0);
    CHECK(as_set(e, "timer.lead_ms", "5000"));
    CHECK(next_of(tm) == 95000);
    CHECK(info_of(tm, a).next_mono_ms == t0 + 100000);
    g_mono = t0 + 95000;
    pump(e, tm);
    CHECK(info_of(tm, a).fired == 1 && g_runs == 0);                         /* ahead, parked */
    CHECK(gptps_item_state(e, info_of(tm, a).last_handle, &ph, &why) == GPTPS_OK);
    CHECK(ph == GPTPS_ITEM_DELAYED && why == GPTPS_WAIT_NOT_BEFORE);
    /* shorter again: the one submitted keeps its place, and is not submitted twice */
    CHECK(as_set(e, "timer.lead_ms", "0"));
    CHECK(gptps_item_state(e, info_of(tm, a).last_handle, &ph, &why) == GPTPS_OK && ph == GPTPS_ITEM_DELAYED);
    g_mono = t0 + 100000;
    CHECK(gptps_timer_tick(tm, NULL) == GPTPS_OK && info_of(tm, a).fired == 1);
    CHECK(info_of(tm, a).next_mono_ms == t0 + 1100000);
    CHECK(next_of(tm) == 100000);
    /* and with the new lead the others go in their own order */
    CHECK(as_set(e, "timer.lead_ms", "3000"));
    for (i = 0; i < 20; ++i) {
        int k, n = 0;
        g_mono = t0 + 197000 + (uint64_t)i * 1000;
        CHECK(next_of(tm) == 0);
        CHECK(gptps_timer_tick(tm, NULL) == GPTPS_OK);
        for (k = 0; k < 20; ++k) n += (int)info_of(tm, many[k]).fired;
        CHECK(n == i + 1);
    }
    for (i = 0; i < 20; ++i) CHECK(gptps_timer_remove(tm, many[i]) == GPTPS_OK);
    CHECK(gptps_timer_remove(tm, a) == GPTPS_OK);
    /* a schedule that waits for its run to end is still decided at its release */
    CHECK(as_set(e, "timer.lead_ms", "0"));
    job_init(&j, GPTPS_TIMER_OVERLAP_SKIP, GPTPS_TIMER_MISFIRE_COALESCE);
    CHECK(gptps_timer_add_interval(tm, &j, 10000, 0, &sk) == GPTPS_OK);
    g_pend_first = 1; g_pend_id = sk;
    pump(e, tm);
    CHECK(g_have_tok && next_of(tm) == 10000);
    CHECK(as_set(e, "timer.lead_ms", "4000"));
    CHECK(next_of(tm) == 10000);
    CHECK(gptps_complete(e, g_tok, GPTPS_OK, NULL, 0) == GPTPS_OK);
    CHECK(next_of(tm) == 6000);
    CHECK(gptps_timer_remove(tm, sk) == GPTPS_OK);

    /* --- a wall-clock step nobody has looked at yet is seen through a new lead --- */
    CHECK(as_set(e, "timer.lead_ms", "0"));
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    w0 = g_wall;
    CHECK(gptps_timer_add_cron(tm, &j, "* * * * *", 0, &b) == GPTPS_OK);
    CHECK(next_of(tm) == 30000);
    g_wall = w0 - 5 * DAY_MS;
    CHECK(as_set(e, "timer.lead_ms", "10000"));
    CHECK(info_of(tm, b).next_wall_ms == w0 - 5 * DAY_MS + 30000);
    CHECK(next_of(tm) == 20000);
    CHECK(gptps_timer_remove(tm, b) == GPTPS_OK);

    /* --- the grace: for the schedules that named none --- */
    CHECK(as_set(e, "timer.lead_ms", "0"));
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_SKIP);
    CHECK(gptps_timer_add_interval(tm, &j, 100000, 10000, &a) == GPTPS_OK);
    j.misfire_grace_ms = 1000;
    CHECK(gptps_timer_add_interval(tm, &j, 100000, 10000, &own) == GPTPS_OK);
    j.misfire_grace_ms = GPTPS_TIMER_ZERO;
    CHECK(gptps_timer_add_interval(tm, &j, 100000, 10000, &none) == GPTPS_OK);
    g_mono += 11000; pump(e, tm);                                            /* 1000 late: the default grace */
    CHECK(info_of(tm, a).fired == 1 && info_of(tm, own).fired == 1 && info_of(tm, none).missed == 1);
    CHECK(as_set(e, "timer.misfire_grace_ms", "5000"));
    g_mono += 104000; pump(e, tm);                                           /* 5000 late */
    CHECK(info_of(tm, a).fired == 2 && info_of(tm, a).misfires == 0);
    CHECK(info_of(tm, own).fired == 1 && info_of(tm, own).missed == 1 && info_of(tm, none).missed == 2);
    CHECK(as_set(e, "timer.misfire_grace_ms", "0"));
    g_mono += 95001; pump(e, tm);                                            /* 1 late */
    CHECK(info_of(tm, a).fired == 2 && info_of(tm, a).missed == 1);
    CHECK(info_of(tm, own).fired == 2 && info_of(tm, none).missed == 3);
    CHECK(as_warns == 0);

    /* --- a second timer: its own config, one WARN --- */
    t2 = lead_timer(e, 7000);
    CHECK(t2 != NULL && as_warns == 1 && strstr(as_last_warn, "timer.lead_ms") != NULL);
    CHECK(as_is(e, "timer.lead_ms", "0"));
    CHECK(as_set(e, "timer.lead_ms", "1"));
    job_init(&j, GPTPS_TIMER_OVERLAP_ALLOW, GPTPS_TIMER_MISFIRE_COALESCE);
    CHECK(gptps_timer_add_interval(t2, &j, 100000, 100000, &b) == GPTPS_OK);
    CHECK(next_of(t2) == 93000);
    gptps_timer_stop(t2, GPTPS_TIMER_STOP_CANCEL);
    gptps_timer_stop(tm, GPTPS_TIMER_STOP_CANCEL);
    CHECK(as_set(e, "timer.lead_ms", "2"));                                  /* stopped: kept, and harmless */
    gptps_shutdown(e);
    CHECK(all_terminal_once());
    gptps_timer_close(t2);
    gptps_timer_close(tm);

    /* --- a config file, read before the timer is there; saved, and opened again --- */
    memset(&c, 0, sizeof c); c.struct_size = sizeof c;
    c.lead_ms = 9; c.mono_ms = fake_mono; c.wall_ms = fake_wall;
    e = as_open(PATH, "[timer]\nlead_ms = 250\nmisfire_grace_ms = 0\n", GPTPS_RUN_MANUAL, 1);
    if (!e) return;
    tm = gptps_timer_create(e, &c);
    CHECK(as_is(e, "timer.lead_ms", "250") && as_is(e, "timer.misfire_grace_ms", "0"));
    CHECK(gptps_config_check(e) == GPTPS_OK && as_warns == 0);
    CHECK(gptps_timer_add_interval(tm, &j, 1000, 1000, &a) == GPTPS_OK && next_of(tm) == 750);
    CHECK(as_set(e, "timer.lead_ms", "300") && as_set(e, "timer.misfire_grace_ms", "40"));
    CHECK(gptps_settings_save(e, SAVED) == GPTPS_OK);
    gptps_shutdown(e); gptps_timer_close(tm);
    e = as_open(SAVED, NULL, GPTPS_RUN_MANUAL, 1);
    if (!e) return;
    tm = gptps_timer_create(e, &c);
    CHECK(as_is(e, "timer.lead_ms", "300") && as_is(e, "timer.misfire_grace_ms", "40"));
    gptps_shutdown(e); gptps_timer_close(tm);
    remove(PATH); remove(SAVED);
    gptps_set_log_sink(NULL, NULL);
}

int main(int argc, char **argv)
{
    /* the gate runs alone, as timer_perf, so the runs that skip timing-shape tests
     * ('_perf$') still run every functional case */
    if (argc > 1 && strcmp(argv[1], "--perf") == 0) {
        case_perf();
        if (fails) { printf("test_timer --perf: %d failure(s)\n", fails); return 1; }
        printf("test_timer --perf: OK\n");
        return 0;
    }
    case_cron_fixed();
    case_cron_oracle();
    case_interval();
    case_misfire();
    case_overlap(GPTPS_TIMER_OVERLAP_ALLOW);
    case_overlap(GPTPS_TIMER_OVERLAP_SKIP);
    case_overlap(GPTPS_TIMER_OVERLAP_QUEUE_ONE);
    case_ahead();
    case_lead();
    case_table();
    case_many();
    case_cron_timer();
    case_cron_back();
    case_cron_cap();
    case_settings();
    if (fails) { printf("test_timer: %d failure(s)\n", fails); return 1; }
    printf("test_timer: OK\n");
    return 0;
}
