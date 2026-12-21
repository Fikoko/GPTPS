/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_settings_perf.c - the settings registry and the config file stay LINEAR in
 * their size.
 *
 * A complexity gate, as test_admission_perf.c is: it asserts on the SHAPE of a curve
 * (does doubling the size double the time?), never on a rate, so it means the same
 * thing on a laptop and a loaded runner. Linear is a ratio of ~2, quadratic ~4.
 *
 * What it holds in place, each of which was quadratic:
 *  - registering t task types: each of a type's k settings was checked for a
 *    duplicate by walking all k*t before it - 1,600 types took 8 s;
 *  - listing every setting by index (gptps_settings_get_info walked to the index);
 *  - unregistering every type, one by one (each walked all s settings);
 *  - saving to a new file, where every changed setting is an addition placed by
 *    scanning the others and grouped into its table by scanning them again;
 *  - parsing a config file of E keys (each key was checked against all before it).
 * MANUAL mode: no threads, so nothing but the work measured runs.
 */
#include "gptps.h"
#include "gptps_hal.h"
#include "gptps_internal.h"   /* gptps_toml_parse_text: the parser alone, with no engine */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

/* Between linear (2.0) and quadratic (4.0), with room for a noisy runner. */
#define MAX_RATIO 3.0
#define PHASES 6

static const char *const PHASE[PHASES] = { "register", "lookup", "list", "save", "unregister", "parse" };

static size_t rd(void *t, char *buf, size_t cap) { return (size_t)snprintf(buf, cap, "%d", *(int *)t); }
static gptps_status wr(void *t, const char *v) { *(int *)t = atoi(v); return GPTPS_OK; }

#define K 12                  /* settings a task type has: about what the engine makes */
static int  g_val;
static char g_path[512];

/* Run every phase for t owners of K settings each; ms[] gets each phase's ms. */
static void run(int t, double *ms)
{
    gptps_settings *r = gptps_settings_create();
    char *owner = (char *)malloc((size_t)t);  /* t owners: their addresses, nothing reads them */
    gptps_setting_def d;
    gptps_setting_info info;
    char key[64], buf[64], prefix[32], *text;
    size_t i, n, len, cap;
    uint64_t t0;
    int k, j;
    gptps_toml *toml;

    if (!r || !owner) { ++fails; gptps_settings_destroy(r); free(owner); return; }
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.type = GPTPS_SETTING_INT; d.desc = "a knob"; d.hot = 1;
    d.target = &g_val; d.read = rd; d.write = wr;

    /* what registering t task types does to the registry: each adds its K keys, each
     * checked for a duplicate */
    t0 = gptps_hal_monotonic_ms();
    for (k = 0; k < t && !fails; ++k)
        for (j = 0; j < K; ++j) {
            snprintf(key, sizeof key, "tasks.t%d.k%d", k, j);
            d.key = key;
            if (gptps_settings_add_owned(r, &d, owner + k) != GPTPS_OK) { ++fails; break; }
        }
    ms[0] = (double)(gptps_hal_monotonic_ms() - t0);

    /* every key read once, and one of each type's set live (it is saved below) */
    t0 = gptps_hal_monotonic_ms();
    for (k = 0; k < t && !fails; ++k)
        for (j = 0; j < K; ++j) {
            snprintf(key, sizeof key, "tasks.t%d.k%d", k, j);
            if (gptps_settings_get_by(r, key, buf, sizeof buf) != GPTPS_OK) { ++fails; break; }
            if (j == 0 && gptps_settings_set_by(r, key, "3") != GPTPS_OK) { ++fails; break; }
        }
    ms[1] = (double)(gptps_hal_monotonic_ms() - t0);

    t0 = gptps_hal_monotonic_ms();
    n = gptps_settings_size(r);
    CHECK(n == (size_t)t * K);
    for (i = 0; i < n && !fails; ++i) {
        memset(&info, 0, sizeof info); info.struct_size = sizeof info;
        if (gptps_settings_info_at(r, i, &info) != GPTPS_OK) { ++fails; break; }
    }
    ms[2] = (double)(gptps_hal_monotonic_ms() - t0);

    /* a new file: t tables, each an addition the file does not have */
    remove(g_path);
    t0 = gptps_hal_monotonic_ms();
    CHECK(gptps_settings_save_to(r, g_path, NULL, NULL, NULL, NULL) == GPTPS_OK);
    ms[3] = (double)(gptps_hal_monotonic_ms() - t0);

    /* each type unregistered in turn: its own K settings go */
    t0 = gptps_hal_monotonic_ms();
    for (k = 0; k < t && !fails; ++k) {
        snprintf(prefix, sizeof prefix, "tasks.t%d.", k);
        if (gptps_settings_remove_task(r, owner + k, prefix, NULL, 0) != K) { ++fails; break; }
    }
    ms[4] = (double)(gptps_hal_monotonic_ms() - t0);
    CHECK(gptps_settings_size(r) == 0);
    gptps_settings_destroy(r);
    free(owner);

    /* A file of 4t keys, a table each and some at the top level, parsed alone */
    cap = (size_t)t * 96 + 64; len = 0;
    if (!(text = (char *)malloc(cap))) { ++fails; return; }
    for (k = 0; k < t; ++k)
        len += (size_t)snprintf(text + len, cap - len, "top%d = %d\n[tasks.t%d]\npriority = 1\nmax_retries = 2\n"
                                "\"q.x\" = \"y\"\n", k, k, k);
    t0 = gptps_hal_monotonic_ms();
    toml = gptps_toml_parse_text("perf.toml", text, NULL, 0, NULL);
    ms[5] = (double)(gptps_hal_monotonic_ms() - t0);
    CHECK(toml != NULL);
    if (toml) {
        CHECK(gptps_toml_count(toml) == (size_t)t * 4);
        CHECK(gptps_toml_find_dotted(toml, "tasks.t0.q.x") >= 0);
        CHECK(gptps_toml_find_dotted(toml, "tasks.t0.q") < 0);
    }
    gptps_toml_free(toml);
    free(text);
}

/* run() `reps` times, each phase's milliseconds summed */
static void measure(int t, int reps, double *ms)
{
    double one[PHASES];
    int i, p;
    for (p = 0; p < PHASES; ++p) ms[p] = 0.0;
    for (i = 0; i < reps && !fails; ++i) {
        run(t, one);
        for (p = 0; p < PHASES; ++p) ms[p] += one[p];
    }
}

int main(void)
{
    double a[PHASES], b[PHASES], x[PHASES], y[PHASES];
    int t = 1000, reps = 1, i, p;

    snprintf(g_path, sizeof g_path, "settings_perf_%lu.toml", (unsigned long)gptps_hal_monotonic_ms());
    /* Grow t until the slowest phase takes long enough for the clock (a ~16 ms tick on
     * Windows) not to decide its ratio - a quadratic path stops it at the first size.
     * Past 2000 types (24,000 settings), repeat instead: a bigger registry measures the
     * caches as much as the code. Then repeat until the quickest phase is timed too. */
    for (;;) {
        double slow = 0.0, quick = 1e300;
        measure(t, reps, a);
        if (fails) break;
        for (p = 0; p < PHASES; ++p) { if (a[p] > slow) slow = a[p]; if (a[p] < quick) quick = a[p]; }
        if (slow < 100.0 && t < 2000) t *= 2;
        else if (quick < 40.0 && reps < 32 && slow < 2000.0) reps *= 2;
        else break;
    }
    if (!fails) measure(2 * t, reps, b);
    /* Best of three per size, then up to four more pairs for a phase still over the
     * bar - a stall on a shared runner does not repeat, a quadratic path is slow in
     * every run. Not past twice the bar: that is no stall. */
    for (i = 0; i < 6 && !fails; ++i) {
        int over = 0, too_far = 0;
        if (i >= 2) {
            for (p = 0; p < PHASES; ++p) {
                double r = a[p] > 0.0 ? b[p] / a[p] : 0.0;
                if (a[p] >= 10.0 && r >= MAX_RATIO) { if (r < 2.0 * MAX_RATIO) over = 1; else too_far = 1; }
            }
            if (!over || too_far) break;
            printf("  over the bar: measuring again\n");
            fflush(stdout);
        }
        measure(t, reps, x);
        if (fails) break;
        measure(2 * t, reps, y);
        for (p = 0; p < PHASES; ++p) { if (x[p] < a[p]) a[p] = x[p]; if (y[p] < b[p]) b[p] = y[p]; }
    }
    remove(g_path);
    if (fails) { printf("test_settings_perf: FAILED (engine error)\n"); return 1; }
    for (p = 0; p < PHASES; ++p) {
        double r = a[p] > 0.0 ? b[p] / a[p] : 0.0;
        printf("%-10s t=%d x%d: %.0fms | t=%d x%d: %.0fms | ratio %.2f (linear ~2.0, quadratic ~4.0)\n",
               PHASE[p], t, reps, a[p], 2 * t, reps, b[p], r);
        /* A phase still too quick to time is linear enough: a quadratic one would not
         * be, at the size the slowest phase needed. */
        if (a[p] >= 10.0) CHECK(r < MAX_RATIO);
    }
    printf("test_settings_perf: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
