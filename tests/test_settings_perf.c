/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_settings_perf.c - the settings registry and the config file stay LINEAR in
 * their size.
 *
 * A complexity gate, as test_admission_perf.c is: it asserts on the SHAPE of a curve,
 * never on a rate, so it means the same thing on a laptop and a loaded runner. Each
 * phase runs over t task types twice: all of them in one registry, and the same t
 * dealt round-robin over PARTS registries, t/PARTS in each. A phase linear in its
 * registry's size reads ~1.0 (the same work, split); a quadratic one ~PARTS.
 *
 * Why the same t split two ways and not t against 2t: what t types cost depends on
 * where they live as well as on the code. Doubling t doubles the memory each phase
 * reaches at random (the key index, the entries), and a phase that fit a runner's
 * cache at t no longer fits at 2t: unregistering read 3.4 on a Windows runner, and
 * lookup, list and parse 2.7-2.9, while the instructions each phase runs exactly
 * doubled (callgrind: 9.6M and 19.2M for unregister; a simulated 2 MB cache missed
 * 2.4-2.7x as often a doubling). Split PARTS ways the same t types are in memory, so
 * a cache costs both runs alike - every phase but save and parse also touches them in
 * the same interleaved order; those two take one registry or file at a time - and the
 * ratio is left with what the code does with the size of the registry it works on.
 *
 * What it holds in place, each of which was quadratic:
 *  - registering t task types: each of a type's k settings was checked for a
 *    duplicate by walking all k*t before it - 1,600 types took 8 s;
 *  - listing every setting by index (gptps_settings_get_info walked to the index);
 *  - unregistering every type, one by one (each walked all s settings);
 *  - saving to a new file, where every changed setting is an addition placed by
 *    scanning the others and grouped into its table by scanning them again (timed
 *    in thread CPU time where the HAL has it: the disk sync a save waits for is the
 *    runner's storage, not the code - see save_clock_ms);
 *  - parsing a config file of E keys (each key was checked against all before it).
 * MANUAL mode: no threads, so nothing but the work measured runs.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include "gptps_hal.h"
#include "gptps_internal.h"   /* gptps_toml_parse_text: the parser alone, with no engine */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <time.h>
#endif

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

/* One registry of t types against PARTS of t/PARTS: linear reads ~1.0, quadratic
 * ~PARTS. The bar sits between, with room either side. */
#define PARTS 16
#define MAX_RATIO 3.0
#define PHASES 6

static double save_clock_ms(int *cpu);

/* This thread's CPU time in ms, on a fine clock. Wall time counts every preemption
 * on a loaded runner, and the two runs a ratio compares meet different ones; the
 * engine's millisecond clock this used is wall time, and on Windows moves in ~15.6 ms
 * ticks - one tick is more than the 10 ms a phase is checked from. CPU time leaves the
 * wait out and counts what the code did. Windows has no fine thread CPU clock
 * (GetThreadTimes moves in the same ticks): the performance counter there, and save
 * (see save_clock_ms) the HAL's thread CPU time. */
static double now_ms(void)
{
#if defined(_WIN32)
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec t;
#  if defined(CLOCK_THREAD_CPUTIME_ID)
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0)
        return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#  endif
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}

static const char *const PHASE[PHASES] = { "register", "lookup", "list", "save", "unregister", "parse" };

static size_t rd(void *t, char *buf, size_t cap) { return (size_t)snprintf(buf, cap, "%d", *(int *)t); }
static gptps_status wr(void *t, const char *v) { *(int *)t = atoi(v); return GPTPS_OK; }

#define K 12                  /* settings a task type has: about what the engine makes */
static int  g_val;
static char g_path[512];

/* Run every phase for t owners of K settings each, the owners dealt round-robin over
 * the first `parts` of PARTS registries; ms[] gets each phase's ms. Both runs have
 * PARTS registries, and save and parse PARTS files, the unused ones empty: what a file
 * costs to create or a parse to set up is the same in both, and only how the settings
 * are spread over them differs. */
static void run(int t, int parts, double *ms)
{
    gptps_settings *r[PARTS];
    char *owner = (char *)malloc((size_t)t);  /* t owners: their addresses, nothing reads them */
    gptps_setting_def d;
    gptps_setting_info info;
    char key[64], buf[64], prefix[32], path[600], *text[PARTS];
    size_t i, n, total, len[PARTS], cap;
    double t0, s0;
    int k, j, p, cpu = -1;
    gptps_toml *toml[PARTS];

    for (p = 0; p < PHASES; ++p) ms[p] = 0.0;
    for (p = 0; p < PARTS; ++p) r[p] = gptps_settings_create();
    for (p = 0; p < PARTS; ++p) if (!r[p]) ++fails;
    if (fails || !owner) {
        ++fails;
        for (p = 0; p < PARTS; ++p) gptps_settings_destroy(r[p]);
        free(owner);
        return;
    }
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.type = GPTPS_SETTING_INT; d.desc = "a knob"; d.hot = 1;
    d.target = &g_val; d.read = rd; d.write = wr;

    /* what registering t task types does to the registry: each adds its K keys, each
     * checked for a duplicate */
    t0 = now_ms();
    for (k = 0; k < t && !fails; ++k)
        for (j = 0; j < K; ++j) {
            snprintf(key, sizeof key, "tasks.t%d.k%d", k, j);
            d.key = key;
            if (gptps_settings_add_owned(r[k % parts], &d, owner + k) != GPTPS_OK) { ++fails; break; }
        }
    ms[0] = now_ms() - t0;

    /* every key read once, and one of each type's set live (it is saved below) */
    t0 = now_ms();
    for (k = 0; k < t && !fails; ++k)
        for (j = 0; j < K; ++j) {
            snprintf(key, sizeof key, "tasks.t%d.k%d", k, j);
            if (gptps_settings_get_by(r[k % parts], key, buf, sizeof buf) != GPTPS_OK) { ++fails; break; }
            if (j == 0 && gptps_settings_set_by(r[k % parts], key, "3") != GPTPS_OK) { ++fails; break; }
        }
    ms[1] = now_ms() - t0;

    /* every index of every registry, the registries in turn at each index */
    t0 = now_ms();
    n = gptps_settings_size(r[0]);
    for (p = 0, total = 0; p < PARTS; ++p) total += gptps_settings_size(r[p]);
    CHECK(total == (size_t)t * K);
    for (i = 0; i < n && !fails; ++i)
        for (p = 0; p < parts; ++p) {
            memset(&info, 0, sizeof info); info.struct_size = sizeof info;
            if (gptps_settings_info_at(r[p], i, &info) != GPTPS_OK) { ++fails; break; }
        }
    ms[2] = now_ms() - t0;

    /* a new file a registry: its tables, each an addition the file does not have */
    for (p = 0; p < PARTS; ++p) { snprintf(path, sizeof path, "%s.%d", g_path, p); remove(path); }
    s0 = save_clock_ms(&cpu);
    for (p = 0; p < PARTS; ++p) {
        snprintf(path, sizeof path, "%s.%d", g_path, p);
        CHECK(gptps_settings_save_to(r[p], path, NULL, NULL, NULL, NULL) == GPTPS_OK);
    }
    ms[3] = save_clock_ms(&cpu) - s0;
    for (p = 0; p < PARTS; ++p) { snprintf(path, sizeof path, "%s.%d", g_path, p); remove(path); }

    /* each type unregistered in turn: its own K settings go */
    t0 = now_ms();
    for (k = 0; k < t && !fails; ++k) {
        snprintf(prefix, sizeof prefix, "tasks.t%d.", k);
        if (gptps_settings_remove_task(r[k % parts], owner + k, prefix, NULL, 0) != K) { ++fails; break; }
    }
    ms[4] = now_ms() - t0;
    for (p = 0; p < PARTS; ++p) {
        CHECK(gptps_settings_size(r[p]) == 0);
        gptps_settings_destroy(r[p]);
    }
    free(owner);

    /* A file of 4t keys, a table each and some at the top level, parsed alone: one
     * file a registry, its types in it */
    cap = (size_t)t * 96 + 64;
    for (p = 0; p < PARTS; ++p) {
        len[p] = 0; toml[p] = NULL;
        if ((text[p] = (char *)malloc(cap)) != NULL) text[p][0] = '\0'; else ++fails;
    }
    for (k = 0; k < t && !fails; ++k) {
        p = k % parts;
        len[p] += (size_t)snprintf(text[p] + len[p], cap - len[p], "top%d = %d\n[tasks.t%d]\npriority = 1\n"
                                   "max_retries = 2\n\"q.x\" = \"y\"\n", k, k, k);
    }
    if (!fails) {
        t0 = now_ms();
        for (p = 0; p < PARTS; ++p) toml[p] = gptps_toml_parse_text("perf.toml", text[p], NULL, 0, NULL);
        ms[5] = now_ms() - t0;
        for (p = 0, total = 0; p < PARTS; ++p) { CHECK(toml[p] != NULL); if (toml[p]) total += gptps_toml_count(toml[p]); }
        CHECK(total == (size_t)t * 4);
        if (toml[0]) {
            CHECK(gptps_toml_find_dotted(toml[0], "tasks.t0.q.x") >= 0);
            CHECK(gptps_toml_find_dotted(toml[0], "tasks.t0.q") < 0);
        }
    }
    for (p = 0; p < PARTS; ++p) { gptps_toml_free(toml[p]); free(text[p]); }
}

/* What save costs, in this thread's CPU time. A save syncs the new file and its
 * directory to disk (gptps_hal_atomic_replace), and how long a disk takes to say
 * "done" is the runner's storage, not the code: on CI runners the one big file's sync
 * waited ten times as long as the sixteen small ones' (1991 against 194 ms), with the
 * CPU work equal. CPU time counts every byte formatted and written, and leaves the
 * wait out. now_ms is that clock where the system has a fine one; elsewhere
 * (Windows) the HAL's, coarse, where it can tell, and the monotonic clock otherwise. *cpu: -1 unknown yet,
 * then 1 or 0 for the run - both reads of a phase on the same clock. */
static double save_clock_ms(int *cpu)
{
#if !defined(_WIN32) && defined(CLOCK_THREAD_CPUTIME_ID)
    *cpu = 1;
    return now_ms();
#else
    uint64_t u = 0, sy = 0;
    if (*cpu != 0 && gptps_hal_thread_cpu(&u, &sy)) { *cpu = 1; return (double)(u + sy) / 1000.0; }
    *cpu = 0;
    return (double)gptps_hal_monotonic_ms();
#endif
}

/* run() `reps` times, each phase's milliseconds summed */
static void measure(int t, int parts, int reps, double *ms)
{
    double one[PHASES];
    int i, p;
    for (p = 0; p < PHASES; ++p) ms[p] = 0.0;
    for (i = 0; i < reps && !fails; ++i) {
        run(t, parts, one);
        for (p = 0; p < PHASES; ++p) ms[p] += one[p];
    }
}

int main(void)
{
    double a[PHASES], b[PHASES], x[PHASES], y[PHASES];
    int t = 64 * PARTS, reps = 1, i, p;

    snprintf(g_path, sizeof g_path, "settings_perf_%lu.toml", (unsigned long)gptps_hal_monotonic_ms());
    /* Grow t until the slowest phase of the split run (a) takes long enough for the
     * clock (a ~16 ms tick on Windows) not to decide its ratio - a quadratic path stops
     * it early. Past 4096 types (49,152 settings), repeat instead. Then repeat until
     * the quickest phase is timed too. b is the one registry. */
    for (;;) {
        double slow = 0.0;
        measure(t, PARTS, 1, a);
        if (fails) break;
        for (p = 0; p < PHASES; ++p) if (a[p] > slow) slow = a[p];
        if (slow < 100.0 && t < 4096) t *= 2;
        else break;
    }
    /* A probe of the one registry at a single repetition first: a phase gone
     * quadratic is PARTS times slower there, and repeating it 32 times over would take
     * minutes - past the test's timeout, with no ratio printed. Past twice the bar it
     * fails now - if three probes say so: one can meet a stall on a shared runner
     * (a 250 ms write stall gave save a ratio of 24 once), three in a row do not. */
    for (i = 0; i < 3 && !fails; ++i) {
        int too_far = 0;
        if (i == 0) measure(t, 1, 1, b);
        else {
            measure(t, 1, 1, y);
            for (p = 0; p < PHASES; ++p) if (y[p] < b[p]) b[p] = y[p];
        }
        for (p = 0; p < PHASES; ++p)
            if (a[p] >= 10.0 && b[p] >= 2.0 * MAX_RATIO * a[p]) too_far = 1;
        if (!too_far) break;
        if (i == 2) reps = 0;
    }
    /* Healthy: repeat until the quickest phase is timed too. */
    while (!fails && reps) {
        double slow = 0.0, quick = 1e300;
        for (p = 0; p < PHASES; ++p) { if (a[p] > slow) slow = a[p]; if (a[p] < quick) quick = a[p]; }
        if (!(quick < 40.0 && reps < 32 && slow < 2000.0)) break;
        reps *= 2;
        measure(t, PARTS, reps, a);
        if (fails) break;
    }
    if (!fails && reps > 1) measure(t, 1, reps, b);
    if (!reps) reps = 1;                               /* a and b stand at one repetition */
    /* Best of three each, then up to four more pairs for a phase still over the bar -
     * a stall on a shared runner does not repeat, a quadratic path is slow in every
     * run. Not past twice the bar, at any point: that is no stall. */
    for (i = 0; i < 6 && !fails; ++i) {
        int over = 0, too_far = 0;
        for (p = 0; p < PHASES; ++p) {
            double r = a[p] > 0.0 ? b[p] / a[p] : 0.0;
            if (a[p] >= 10.0 && r >= MAX_RATIO) { if (r < 2.0 * MAX_RATIO) over = 1; else too_far = 1; }
        }
        if (too_far || (i >= 2 && !over)) break;
        if (i >= 2) {
            printf("  over the bar: measuring again\n");
            fflush(stdout);
        }
        measure(t, PARTS, reps, x);
        if (fails) break;
        measure(t, 1, reps, y);
        for (p = 0; p < PHASES; ++p) { if (x[p] < a[p]) a[p] = x[p]; if (y[p] < b[p]) b[p] = y[p]; }
    }
    if (fails) { printf("test_settings_perf: FAILED (engine error)\n"); return 1; }
    for (p = 0; p < PHASES; ++p) {
        double r = a[p] > 0.0 ? b[p] / a[p] : 0.0;
        printf("%-10s t=%d x%d in %d registries: %.0fms | in one: %.0fms | ratio %.2f (linear ~1.0, quadratic ~%d)\n",
               PHASE[p], t, reps, PARTS, a[p], b[p], r, PARTS);
        /* A phase still too quick to time is linear enough: a quadratic one would not
         * be, at the size the slowest phase needed. */
        if (a[p] >= 10.0) CHECK(r < MAX_RATIO);
    }
    printf("test_settings_perf: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
