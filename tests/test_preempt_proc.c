/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_preempt_proc.c - ABI 2.12's preemption (gptps_cancel_ex with
 * GPTPS_CANCEL_REQUEUE) of process jobs, and the in-process-only rule of snooze and
 * external completion (POSIX: fork).
 *
 *  1) a GPTPS_EXEC_PROGRAM job that is running is stopped and run again: one
 *     GPTPS_EV_SNOOZED (GPTPS_SNOOZE, GPTPS_EV_FLAG_PREEMPTED, attempt 1) in place of
 *     a FAILED, then a second STARTED - attempt 1 still - and FINISHED with the second
 *     run's output; no RETRIED, though the type has no retries to spend;
 *  2) the same for a GPTPS_EXEC_OOP job (the forked child is killed);
 *  3) in an OOP child gptps_snooze, gptps_complete_later and gptps_progress return
 *     GPTPS_E_INVAL (the child's one channel is its result: no event to report on), and
 *     an OOP body that returns GPTPS_SNOOZE or GPTPS_PENDING fails its attempt with
 *     GPTPS_E_INVAL.
 * Every handle reaches exactly one terminal event. Each first run marks a file so the
 * second can tell it is the second (the child has no memory of the first).
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define LD(x)   __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define ST(x,v) __atomic_store_n(&(x), (v), __ATOMIC_SEQ_CST)
#define INC(x)  __atomic_add_fetch(&(x), 1, __ATOMIC_SEQ_CST)

static void sleep_ms(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u); ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0) { }
}

#define HMAX 64
static int g_term[HMAX], g_kind[HMAX], g_status[HMAX], g_started[HMAX], g_snoozed[HMAX];
static int g_preempted[HMAX], g_failed[HMAX], g_retried[HMAX], g_finished[HMAX], g_bad_attempt;
static int g_fail_status[HMAX];
static char g_result[HMAX][64];

static void on_event(const gptps_event *ev, void *ud)
{
    int terminal = 0;
    gptps_handle h = ev->handle;
    (void)ud;
    if (h >= HMAX) return;
    switch (ev->kind) {
    case GPTPS_EV_STARTED: INC(g_started[h]); if (ev->attempt != 1) INC(g_bad_attempt); break;
    case GPTPS_EV_SNOOZED:
        INC(g_snoozed[h]);
        if (ev->status == GPTPS_SNOOZE && (ev->flags & GPTPS_EV_FLAG_PREEMPTED) && ev->attempt == 1)
            INC(g_preempted[h]);
        break;
    case GPTPS_EV_RETRIED: INC(g_retried[h]); break;
    case GPTPS_EV_FINISHED: {
        size_t n = ev->result_len < sizeof g_result[h] - 1 ? ev->result_len : sizeof g_result[h] - 1;
        if (n) memcpy(g_result[h], ev->result, n);
        g_result[h][n] = '\0';
        INC(g_finished[h]); terminal = 1;
        break;
    }
    case GPTPS_EV_DROPPED: case GPTPS_EV_DEAD_LETTERED: terminal = 1; break;
    case GPTPS_EV_FAILED:
        INC(g_failed[h]); ST(g_fail_status[h], (int)ev->status);
        terminal = (ev->status == GPTPS_E_CANCELLED);
        break;
    default: break;
    }
    if (terminal) { ST(g_kind[h], (int)ev->kind); ST(g_status[h], (int)ev->status); INC(g_term[h]); }
}

static char g_mark[256];

static int exists(const char *p) { return access(p, F_OK) == 0; }

static void wait_for(int *v, int want, unsigned ms)
{
    unsigned w = 0;
    while (LD(*v) < want && w < ms) { sleep_ms(2); w += 2; }
}

/* OOP: the first run marks the file and runs until it is killed; the next one finds
 * the mark and finishes. */
static gptps_status oop_body(gptps_ctx *c, void *u)
{
    int fd;
    (void)u;
    fd = open(g_mark, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) { gptps_result_set(c, "again", 5); return GPTPS_OK; }
    close(fd);
    for (;;) sleep_ms(10);
}

/* OOP: what snooze, complete_later and progress say in a child. */
static gptps_status oop_probe(gptps_ctx *c, void *u)
{
    gptps_completion t;
    char buf[48];
    int a, b, p;
    (void)u;
    a = (int)gptps_snooze(c, 10);
    b = (int)gptps_complete_later(c, &t);
    p = (int)gptps_progress(c, 1, 2);
    snprintf(buf, sizeof buf, "%d,%d,%d", a, b, p);
    gptps_result_set(c, buf, strlen(buf));
    return GPTPS_OK;
}

static gptps_status oop_snooze(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_SNOOZE; }
static gptps_status oop_pend(gptps_ctx *c, void *u)   { (void)c; (void)u; return GPTPS_PENDING; }

static void reg(gptps *e, const char *name, gptps_exec_kind ex, gptps_run_fn fn, const char *const *argv)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d;
    d.name = name; d.exec = ex; d.run = fn; d.argv = argv;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = 0;
    d.default_policy.on_failure = GPTPS_ON_FAILURE_DEAD_LETTER;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static gptps *open_eng(void)
{
    gptps *e = NULL;
    if (gptps_open(NULL, &e) != GPTPS_OK) return NULL;
    gptps_set_event_cb(e, on_event, NULL);
    return e;
}

static void preempt_case(gptps *e, const char *type, const char *want)
{
    gptps_handle h = 0;
    unsigned w = 0;
    CHECK(gptps_submit(e, type, NULL, 0, &h) == GPTPS_OK);
    if (h >= HMAX) { CHECK(h < HMAX); return; }
    while (!exists(g_mark) && w < 10000) { sleep_ms(2); w += 2; }
    CHECK(exists(g_mark));
    CHECK(gptps_cancel_ex(e, h, GPTPS_CANCEL_REQUEUE) == GPTPS_OK);
    wait_for(&g_term[h], 1, 15000);
    CHECK(LD(g_preempted[h]) == 1 && LD(g_snoozed[h]) == 1);
    CHECK(LD(g_started[h]) == 2 && LD(g_finished[h]) == 1 && LD(g_term[h]) == 1);
    CHECK(LD(g_failed[h]) == 0 && LD(g_retried[h]) == 0);
    CHECK(strcmp(g_result[h], want) == 0);
    unlink(g_mark);
}

int main(void)
{
    gptps *e;
    gptps_handle a = 0, b = 0, c = 0;
    char script[512];
    const char *argv[6];

    snprintf(g_mark, sizeof g_mark, "preempt_proc_mark.%ld", (long)getpid());
    unlink(g_mark);
    /* the mark is the script's $1: first run marks and sleeps, the next prints "again" */
    snprintf(script, sizeof script,
             "if [ -e \"$1\" ]; then printf again; exit 0; fi; : > \"$1\"; exec sleep 30");
    argv[0] = "/bin/sh"; argv[1] = "-c"; argv[2] = script; argv[3] = "sh"; argv[4] = g_mark; argv[5] = NULL;

    e = open_eng();
    CHECK(e != NULL); if (!e) return 1;
    reg(e, "prog", GPTPS_EXEC_PROGRAM, NULL, argv);
    reg(e, "oop", GPTPS_EXEC_OOP, oop_body, NULL);
    reg(e, "probe", GPTPS_EXEC_OOP, oop_probe, NULL);
    reg(e, "snz", GPTPS_EXEC_OOP, oop_snooze, NULL);
    reg(e, "pnd", GPTPS_EXEC_OOP, oop_pend, NULL);

    preempt_case(e, "prog", "again");
    preempt_case(e, "oop", "again");

    CHECK(gptps_submit(e, "probe", NULL, 0, &a) == GPTPS_OK);
    CHECK(gptps_submit(e, "snz", NULL, 0, &b) == GPTPS_OK);
    CHECK(gptps_submit(e, "pnd", NULL, 0, &c) == GPTPS_OK);
    wait_for(&g_term[a], 1, 10000);
    wait_for(&g_term[b], 1, 10000);
    wait_for(&g_term[c], 1, 10000);
    {
        char want[32];
        snprintf(want, sizeof want, "%d,%d,%d", (int)GPTPS_E_INVAL, (int)GPTPS_E_INVAL, (int)GPTPS_E_INVAL);
        CHECK(LD(g_finished[a]) == 1 && strcmp(g_result[a], want) == 0);
    }
    CHECK(LD(g_term[b]) == 1 && LD(g_snoozed[b]) == 0 && LD(g_fail_status[b]) == GPTPS_E_INVAL);
    CHECK(LD(g_term[c]) == 1 && LD(g_fail_status[c]) == GPTPS_E_INVAL);
    CHECK(LD(g_bad_attempt) == 0);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    unlink(g_mark);
    if (fails) { printf("%d process preempt check(s) FAILED\n", fails); return 1; }
    printf("all process preempt checks passed\n");
    return 0;
}
