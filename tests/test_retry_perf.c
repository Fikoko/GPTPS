/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_retry_perf.c - complexity gate for addons/gptps_retry's pending verdicts.
 *
 * During a failure storm every admission of every item asks the add-on's constraint
 * whether a verdict is waiting for that handle, and every FAILED stores or replaces
 * one. With the verdicts in a list that was a scan of up to 4096 entries per call;
 * they are now in a hash table, O(1) expected. This times the same number of lookups
 * (a held retry's re-check, the constraint's hot path) and replacements (a FAILED of
 * an item that already has a verdict) with 256 and with 4096 verdicts pending, and
 * asserts the SHAPE: the cost per call must not grow with the table. A linear table
 * shows a ratio near 16 (4096 / 256); a hash shows ~1, a little more for cache misses.
 *
 * It includes the add-on's source to drive the observer and constraint directly: no
 * engine, no threads, nothing else in the timed loop.
 *
 * Timed in this thread's CPU time (now_ms). It used the engine's millisecond clock,
 * wall time, and sized the work by one run of the small table: on a loaded runner a
 * run that lost the core reached the 60 ms mark at 40,000 calls, 3 ms of work, and
 * the gate then compared 3 ms against a 4096-table run that met a preemption in each
 * of its five tries - ratios of 13-16 from a hash, a fifth of runs failed (8 jobs on
 * 2 cores here). On Windows the same clock moves in ~15.6 ms ticks.
 */
#include "../addons/gptps_retry.c"   /* defines _POSIX_C_SOURCE for clock_gettime */
#include <stdio.h>
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <time.h>
#endif

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define MAX_RATIO 4.0

/* This thread's CPU time in ms, on a fine clock. Wall time counts every preemption
 * on a loaded runner, and the two runs a ratio compares meet different ones (see
 * above). CPU time leaves the wait out and counts what the code did. Windows has no
 * fine thread CPU clock (GetThreadTimes moves in ~15.6 ms ticks): the performance
 * counter there. */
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

static void failed(gptps_retry *r, gptps_handle h)
{
    gptps_event ev;
    memset(&ev, 0, sizeof ev);
    ev.struct_size = sizeof ev; ev.kind = GPTPS_EV_FAILED; ev.handle = h; ev.task_name = "t";
    ev.attempt = 1; ev.status = GPTPS_E_IO;
    retry_obs(&ev, r);
}

/* ms for `calls` lookups and replacements spread over n pending verdicts */
static double run(size_t n, long calls)
{
    gptps_retry *r = (gptps_retry *)calloc(1, sizeof *r);
    gptps_constraint_input in;
    uint64_t lcg = 99;
    uint32_t after;
    long i;
    double ms, t0;
    if (!r) return -1.0;
    apx_mutex_init(&r->mu);
    if (gptps_retry_on_status(r, NULL, GPTPS_E_IO, 1000000) != GPTPS_OK) { ++fails; return -1.0; }
    /* handles 1000 apart: an engine's are sequential, but interleaved across types */
    for (i = 0; i < (long)n; ++i) failed(r, (gptps_handle)(i + 1) * 1000u);
    memset(&in, 0, sizeof in);
    in.struct_size = sizeof in; in.task_name = "t"; in.now_ms = 1;
    t0 = now_ms();
    for (i = 0; i < calls; ++i) {
        gptps_handle h;
        lcg = lcg * 6364136223846793005ull + 1442695040888963407ull;
        h = (gptps_handle)((lcg >> 33) % n + 1) * 1000u;
        if (i & 1) failed(r, h);                       /* a replacement */
        else { in.handle = h; (void)retry_fn(&in, &after, r); }   /* held: DEFER, kept */
    }
    ms = now_ms() - t0;
    CHECK(r->npend == n);
    gptps_retry_close(r);
    return ms;
}

static double best(size_t n, long calls)
{
    double b = -1.0, t;
    int k;
    for (k = 0; k < 5; ++k) { t = run(n, calls); if (b < 0.0 || t < b) b = t; }
    return b;
}

int main(void)
{
    long calls = 20000;
    double a, b, ratio;
    int i;
    /* grow the work until the small table's run is long enough to time */
    while (calls < 40000000L && run(256, calls) < 60.0) calls *= 2;
    a = best(256, calls);
    b = best(4096, calls);
    ratio = a > 0.0 ? b / a : 0.0;
    /* a loaded runner can stall one side: measure again while the ratio is over the
     * bar but nowhere near what a linear table shows */
    for (i = 0; i < 4 && ratio >= MAX_RATIO && ratio < 3.0 * MAX_RATIO; ++i) {
        double a2, b2;
        printf("  over the bar (%.2f): measuring again\n", ratio);
        fflush(stdout);
        a2 = best(256, calls);
        b2 = best(4096, calls);
        if (a2 < a) a = a2;                    /* a stall only adds: keep the best */
        if (b2 < b) b = b2;
        ratio = a > 0.0 ? b / a : 0.0;
    }
    printf("verdicts 256: %.0fms | verdicts 4096: %.0fms | %ld calls each | ratio %.2f "
           "(hash ~1, linear ~16)\n", a, b, calls, ratio);
    CHECK(ratio < MAX_RATIO);
    if (fails) { printf("%d retry-perf check(s) FAILED\n", fails); return 1; }
    printf("retry perf: all checks passed\n");
    return 0;
}
