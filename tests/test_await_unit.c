/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_await_unit.c - addons/gptps_await wakes the thread an event is for, and only it.
 *
 * Delivery used to walk one list of every blocked waiter and broadcast one shared
 * condvar, so every terminal event woke every blocked thread to re-check and sleep
 * again: W threads each awaiting its own item cost about W^2/2 needless wake-ups (here,
 * 32 threads, about 500). Now each waiter has its own condvar, found by
 * a bucket of its handle, and only it is signalled; quiesce waiters are looked at only
 * when the count reaches the lowest target.
 *
 * The add-on is compiled into this file with its condvar wait counted. Once every
 * thread is blocked, each further wait is a thread that woke, found its answer was not
 * there, and slept again: a needless wake-up. Expected 0; the bound, W, still fails the
 * broadcast design ~15x. Spurious wake-ups (POSIX permits them, at any rate, and the
 * simulation HAL takes that freedom often: one scheduling point in 16 on some seeds)
 * are not the add-on's doing, so they are told apart and left out: the add-on's
 * signals and broadcasts are counted too, per condvar, and a wait that returns early
 * with none sent to its condvar since it began woke spuriously.
 *
 *  1) W waits on W handles, answered one at a time: each gets its own result, with at
 *     most W needless wake-ups in all.
 *  2) W quiesce calls with targets 1..W past the count, one event at a time: each
 *     returns when its target is reached, with at most W needless wake-ups in all.
 *  3) Two waits on one handle: the later one gets the event (as with one list), the
 *     earlier times out; and a timed-out quiesce leaves nothing behind.
 *
 * POSIX threads; the observer is called directly with the events an engine would send.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "addon_compat.h"          /* first: the real apx_cond_wait_ms, then count it */
static int counted_wait(apx_cond *c, apx_mutex *m, unsigned ms);
static void counted_signal(apx_cond *c);
static APX_UNUSED void counted_broadcast(apx_cond *c);   /* the add-on has none now; one would count */
#define apx_cond_wait_ms   counted_wait
#define apx_cond_signal    counted_signal
#define apx_cond_broadcast counted_broadcast
#include "../addons/gptps_await.c"
#undef apx_cond_wait_ms
#undef apx_cond_signal
#undef apx_cond_broadcast
#include <pthread.h>
#include <stdio.h>

/* All of this is touched under the add-on's own mutex (it signals and waits holding
 * it): no atomics needed. */
static int g_waits;              /* waits begun */
static int g_spurious;           /* waits that returned early with no wake sent to them */
/* The condvars being waited on now, with a count of the wakes sent to each. */
#define NCV 128
static struct { apx_cond *c; int in; unsigned long sent; } g_cv[NCV];
static int cv_slot(apx_cond *c)
{
    int i, free_at = -1;
    for (i = 0; i < NCV; ++i) {
        if (g_cv[i].in && g_cv[i].c == c) return i;
        if (!g_cv[i].in && free_at < 0) free_at = i;
    }
    if (free_at >= 0) { g_cv[free_at].c = c; g_cv[free_at].sent = 0; }
    return free_at;
}
static void cv_sent(apx_cond *c)
{
    int i;
    for (i = 0; i < NCV; ++i) if (g_cv[i].in && g_cv[i].c == c) g_cv[i].sent += 1;
}
static int counted_wait(apx_cond *c, apx_mutex *m, unsigned ms)
{
    int k = cv_slot(c), rc;
    unsigned long sent0 = k >= 0 ? g_cv[k].sent : 0;
    g_waits += 1;
    if (k >= 0) g_cv[k].in += 1;
    rc = apx_cond_wait_ms(c, m, ms);
    if (k >= 0) {
        if (rc == 1 && g_cv[k].sent == sent0) g_spurious += 1;
        g_cv[k].in -= 1;
    }
    return rc;
}
static void counted_signal(apx_cond *c)    { cv_sent(c); apx_cond_signal(c); }
static APX_UNUSED void counted_broadcast(apx_cond *c) { cv_sent(c); apx_cond_broadcast(c); }

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define W 32
static gptps_await *g_aw;

typedef struct { gptps_handle h; unsigned long n; gptps_status rc, st; void *res; size_t len; } job;

static void *waiter_main(void *p)
{
    job *j = (job *)p;
    j->rc = gptps_await_wait(g_aw, j->h, 60000, &j->res, &j->len, &j->st);
    return NULL;
}
static void *quiesce_main(void *p)
{
    job *j = (job *)p;
    j->rc = gptps_await_quiesce(g_aw, j->n, 60000);
    return NULL;
}

/* blocked threads, read under the add-on's lock */
static int nwaiting(void)
{
    int n = 0; size_t b; waiter *w; qwaiter *q;
    apx_mutex_lock(&g_aw->mu);
    for (b = 0; b < AWAIT_BUCKETS; ++b) for (w = g_aw->wb[b]; w; w = w->next) if (!w->done) ++n;
    for (q = g_aw->qw; q; q = q->next) if (q->n > g_aw->seen) ++n;
    apx_mutex_unlock(&g_aw->mu);
    return n;
}
/* waits begun, less those that followed a spurious wake-up */
static int waits_now(void) { int n; apx_mutex_lock(&g_aw->mu); n = g_waits - g_spurious; apx_mutex_unlock(&g_aw->mu); return n; }
static int spurious_now(void) { int n; apx_mutex_lock(&g_aw->mu); n = g_spurious; apx_mutex_unlock(&g_aw->mu); return n; }
static void until_waiting(int n)
{ uint64_t t = gptps_now_ms(NULL); while (nwaiting() < n && gptps_now_ms(NULL) - t < 20000) { } }

static void finish(gptps_handle h, uint32_t v)
{
    gptps_event ev;
    memset(&ev, 0, sizeof ev);
    ev.struct_size = sizeof ev; ev.kind = GPTPS_EV_FINISHED; ev.handle = h; ev.task_name = "t";
    ev.status = GPTPS_OK; ev.result = &v; ev.result_len = sizeof v;
    await_obs(&ev, g_aw);
}

int main(void)
{
    gptps *e = NULL;
    gptps_config cfg;
    pthread_t th[W];
    job jobs[W];
    int i, base, sp0;

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1; cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK); if (!e) return 1;
    g_aw = gptps_await_install_ex(e, 16);
    CHECK(g_aw != NULL); if (!g_aw) return 1;

    /* 1) W waits, each on its own handle, answered in turn */
    for (i = 0; i < W; ++i) {
        memset(&jobs[i], 0, sizeof jobs[i]);
        jobs[i].h = (gptps_handle)(1000 + i);
        CHECK(pthread_create(&th[i], NULL, waiter_main, &jobs[i]) == 0);
    }
    until_waiting(W);
    CHECK(nwaiting() == W);
    base = waits_now(); sp0 = spurious_now();
    for (i = 0; i < W; ++i) {
        finish(jobs[i].h, 7u * (uint32_t)i);
        pthread_join(th[i], NULL);
        CHECK(jobs[i].rc == GPTPS_OK && jobs[i].st == GPTPS_OK);
        CHECK(jobs[i].len == sizeof(uint32_t) && jobs[i].res && *(uint32_t *)jobs[i].res == 7u * (uint32_t)i);
        free(jobs[i].res);
    }
    printf("%d waits, one event each: %d needless wake-ups (broadcast: ~%d), %d spurious\n",
           W, waits_now() - base, W * (W - 1) / 2, spurious_now() - sp0);
    CHECK(waits_now() - base <= W);
    CHECK(g_aw->n == 0);                             /* every one delivered, none to the ring */

    /* 2) quiesce targets seen+1 .. seen+W, one event at a time */
    {
        unsigned long s0 = gptps_await_count(g_aw);
        for (i = 0; i < W; ++i) {
            memset(&jobs[i], 0, sizeof jobs[i]);
            jobs[i].n = s0 + (unsigned long)i + 1u;
            CHECK(pthread_create(&th[i], NULL, quiesce_main, &jobs[i]) == 0);
        }
        until_waiting(W);
        CHECK(nwaiting() == W);
        base = waits_now(); sp0 = spurious_now();
        for (i = 0; i < W; ++i) {
            finish((gptps_handle)(5000 + i), 0);     /* nobody waits on these: ring */
            pthread_join(th[i], NULL);
            CHECK(jobs[i].rc == GPTPS_OK);
            CHECK(gptps_await_count(g_aw) == s0 + (unsigned long)i + 1u);
        }
        printf("%d quiesce calls, one event each: %d needless wake-ups, %d spurious\n", W,
               waits_now() - base, spurious_now() - sp0);
        CHECK(waits_now() - base <= W);
        CHECK(g_aw->qw == NULL && g_aw->qmin == (unsigned long)-1);
    }

    /* 3) two waits on one handle: the later one gets it; a quiesce that times out
     *    leaves nothing behind */
    {
        job a, b;
        memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
        a.h = b.h = 777;
        CHECK(pthread_create(&th[0], NULL, waiter_main, &a) == 0);
        until_waiting(1);
        CHECK(pthread_create(&th[1], NULL, waiter_main, &b) == 0);
        until_waiting(2);
        finish(777, 42);
        pthread_join(th[1], NULL);
        CHECK(b.rc == GPTPS_OK && b.res && *(uint32_t *)b.res == 42u);
        free(b.res);
        CHECK(nwaiting() == 1);                      /* a still waits */
        finish(777, 43);                             /* a SERVICE-like second run-end */
        pthread_join(th[0], NULL);
        CHECK(a.rc == GPTPS_OK && a.res && *(uint32_t *)a.res == 43u);
        free(a.res);
        CHECK(gptps_await_quiesce(g_aw, gptps_await_count(g_aw) + 5u, 20) == GPTPS_E_TIMEOUT);
        CHECK(g_aw->qw == NULL);
        CHECK(gptps_await_quiesce(g_aw, gptps_await_count(g_aw), 0) == GPTPS_OK);
        {
            size_t k; int empty = 1;
            for (k = 0; k < AWAIT_BUCKETS; ++k) if (g_aw->wb[k]) empty = 0;
            CHECK(empty);
        }
    }

    gptps_shutdown(e);
    gptps_await_close(g_aw);
    if (fails) { printf("%d await unit check(s) FAILED\n", fails); return 1; }
    printf("all await unit checks passed\n");
    return 0;
}
