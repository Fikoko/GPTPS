/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_durable_opts.c - addons/gptps_durable_queue: submit options survive a restart.
 *
 * A restart without a fork: work a MANUAL host never steps stays pending at shutdown,
 * so a fresh engine and queue on the same journal is the next run. Portable for that
 * reason - Windows runs it too.
 *
 *  1) gptps_dq_submit_ex journals priority, policy and due time; after a restart a
 *     recovered record comes back with them - the due time as what was left of it on
 *     the wall clock, the policy by how often a failing body runs.
 *  2) A due time that passed while the host was down comes back as "due now".
 *  3) The options outlive compaction (every gptps_dq_open compacts), restart after
 *     restart.
 *  4) A record journaled without options - as gptps_dq_submit and every older build
 *     write it - recovers with none.
 *  5) gptps_dq_submit_batch_ex journals the batch's options for every item.
 *  6) An undersized options struct is refused before anything is written.
 *  7) A start time (GPTPS_SUBMIT_NOT_BEFORE, ABI 2.12, from a gptps_submit_ext) is
 *     journaled on the wall clock: a record recovered before its start waits for what
 *     is left of it - restart after restart - and one whose start passed while the
 *     host was down runs at once.
 *  8) A tag (GPTPS_SUBMIT_TAG, ABI 2.12) is journaled as given: the recovered item
 *     carries the same one, through compaction. Journals written before it - an 'O'
 *     body of 40 bytes (no start, no tag) or 48 (a start, no tag), as the scheduler
 *     sees them - still recover, untagged, their flag for a tag they cannot back
 *     masked.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps.h"
#include "gptps_durable_queue.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#  include <windows.h>
#endif

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define JOURNAL "test_durable_opts.journal"
#define MAXH 64

/* what the scheduler saw, by the payload's first byte (the record's tag) */
static uint64_t g_dl[256], g_enq[256];
static int32_t  g_prio[256];
static int      g_seen[256], g_runs[256];
static uint64_t g_tag[256];
static uint64_t g_p_start;   /* case 7: the 1 ms start, on wall_ms(), at least the queue's */
static uint64_t g_w_first;   /* wall_ms() before run 1's first submit */
static uint64_t g_w_span;    /* from g_w_first to a wall_ms() after run 3's recovery */

static int64_t spy(const gptps_sched_input *in, void *ud)
{
    unsigned char t;
    (void)ud;
    if (!in->payload_len) return 0;
    t = ((const unsigned char *)in->payload)[0];
    g_seen[t] = 1;
    g_prio[t] = in->priority;
    g_enq[t]  = in->enqueue_ms;
    g_dl[t]   = in->struct_size >= offsetof(gptps_sched_input, deadline_ms) + sizeof in->deadline_ms
              ? in->deadline_ms : 0;
    g_tag[t]  = in->struct_size >= offsetof(gptps_sched_input, tag) + sizeof in->tag ? in->tag : 0;
    return in->priority;
}

static gptps_status ok_body(gptps_ctx *ctx, void *ud)
{
    size_t n; const unsigned char *p = (const unsigned char *)gptps_payload(ctx, &n);
    (void)ud;
    if (n) g_runs[p[0]]++;
    return GPTPS_OK;
}
static gptps_status bad_body(gptps_ctx *ctx, void *ud)
{
    size_t n; const unsigned char *p = (const unsigned char *)gptps_payload(ctx, &n);
    (void)ud;
    if (n) g_runs[p[0]]++;
    return GPTPS_E_TASK;
}

static gptps *open_engine(void)
{
    gptps_config cfg; gptps *e = NULL; gptps_task_def d;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1;
    cfg.limits.max_memory_bytes = 1u << 20;
    cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "ok"; d.run = ok_body;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;   /* no retries by default */
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    d.name = "bad"; d.run = bad_body;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    CHECK(gptps_set_scheduler(e, spy, NULL) == GPTPS_OK);
    return e;
}

static gptps_submit_ext start_in(uint64_t ms)
{
    gptps_submit_ext x;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x;
    x.base.flags = GPTPS_SUBMIT_NOT_BEFORE;
    x.not_before_in_ms = ms;
    return x;
}

/* The clock the queue journals a start on (dq_wall_ms in gptps_durable_queue.c). On
 * Windows it moves in ~15.6 ms ticks, so "one ms later" can take a tick to show. */
static uint64_t wall_ms(void)
{
#if defined(_WIN32)
    FILETIME ft;
    uint64_t t;
    GetSystemTimeAsFileTime(&ft);
    t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return t / 10000u - 11644473600000ull;
#elif defined(CLOCK_REALTIME)
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    return (uint64_t)time(NULL) * 1000u;
#else
    return (uint64_t)time(NULL) * 1000u;
#endif
}

static uint64_t parked(gptps *e)
{
    gptps_engine_totals t;
    memset(&t, 0, sizeof t); t.struct_size = sizeof t;
    CHECK(gptps_engine_counts(e, &t) == GPTPS_OK);
    return t.delayed;
}

static void reset_seen(void)
{
    memset(g_dl, 0, sizeof g_dl); memset(g_enq, 0, sizeof g_enq);
    memset(g_prio, 0, sizeof g_prio); memset(g_seen, 0, sizeof g_seen); memset(g_runs, 0, sizeof g_runs);
    memset(g_tag, 0, sizeof g_tag);
}

/* 8) A journal as an older build wrote it, by hand: the record format of
 * addons/gptps_durable_queue.c ("record I/O"), as tests/test_durable.c writes it. */
static uint32_t jfnv(const unsigned char *p, size_t n, uint32_t h) { while (n--) { h ^= *p++; h *= 16777619u; } return h; }
static void jrec(FILE *f, char type, uint64_t seq, const char *name, const void *payload, uint32_t plen)
{
    unsigned char hdr[20], crc[4];
    size_t nl = strlen(name);
    uint32_t h;
    int i;
    hdr[0] = 0x31; hdr[1] = 0x52; hdr[2] = 0x51; hdr[3] = 0x44;
    hdr[4] = (unsigned char)type; hdr[5] = 0;
    hdr[6] = (unsigned char)nl; hdr[7] = (unsigned char)(nl >> 8);
    for (i = 0; i < 4; ++i) hdr[8 + i]  = (unsigned char)(plen >> (8 * i));
    for (i = 0; i < 8; ++i) hdr[12 + i] = (unsigned char)(seq >> (8 * i));
    h = jfnv(hdr, sizeof hdr, 2166136261u);
    h = jfnv((const unsigned char *)name, nl, h);
    h = jfnv((const unsigned char *)payload, plen, h);
    for (i = 0; i < 4; ++i) crc[i] = (unsigned char)(h >> (8 * i));
    fwrite(hdr, 1, sizeof hdr, f);
    if (nl) fwrite(name, 1, nl, f);
    if (plen) fwrite(payload, 1, plen, f);
    fwrite(crc, 1, sizeof crc, f);
}
/* An 'O' body of `len` bytes: flags and a priority, the rest 0 - and, from byte 48,
 * a tag that must not be read when the body is shorter. */
static void obody(unsigned char *b, size_t len, uint32_t flags, int32_t prio, uint64_t tag)
{
    int i;
    memset(b, 0, len);
    for (i = 0; i < 4; ++i) { b[i] = (unsigned char)(flags >> (8 * i)); b[4 + i] = (unsigned char)((uint32_t)prio >> (8 * i)); }
    if (len >= 56) for (i = 0; i < 8; ++i) b[48 + i] = (unsigned char)(tag >> (8 * i));
}

static void drain(gptps *e) { size_t n; while (gptps_step(e, &n) == GPTPS_OK && n) { } }

static gptps_submit_options due_in(uint64_t ms, int32_t prio)
{
    gptps_submit_options o;
    memset(&o, 0, sizeof o);
    o.struct_size = sizeof o;
    o.flags = GPTPS_SUBMIT_DEADLINE | GPTPS_SUBMIT_PRIORITY;
    o.deadline_in_ms = ms; o.priority = prio;
    return o;
}

/* "due in about `ms`" after a restart: what was left - never more than was given, and
 * short of it by no more than the wall-clock time from the submit to the recovery. The
 * queue journals the due time on the wall clock and gives back what is left of it on
 * the same clock, so the test bounds that time with its own reads of it, around both,
 * rather than with a fixed allowance: runs 1 to 3 journal and compact, and on a slow
 * disk or under emulation they can take seconds. */
static int left_about(unsigned char t, uint64_t ms)
{
    uint64_t left;
    if (!g_seen[t] || !g_dl[t] || g_dl[t] < g_enq[t]) return 0;
    left = g_dl[t] - g_enq[t];
    if (!(left <= ms && left + g_w_span >= ms))
        printf("  '%c': %llu ms left of %llu, %llu ms from the submit to the recovery\n", t,
               (unsigned long long)left, (unsigned long long)ms, (unsigned long long)g_w_span);
    return left <= ms && left + g_w_span >= ms;
}

int main(void)
{
    gptps *e;
    gptps_dq *dq;
    gptps_submit_options o;
    unsigned char t;
    remove(JOURNAL);

    /* run 1: journal, never step - all of it is still pending at shutdown */
    e = open_engine();
    dq = gptps_dq_open(e, JOURNAL); CHECK(dq != NULL);
    g_w_first = wall_ms();
    t = 'a'; o = due_in(600000, 7);                     /* due in ten minutes, priority 7 */
    CHECK(gptps_dq_submit_ex(dq, "ok", &t, 1, &o, NULL) == GPTPS_OK);
    t = 'l'; o = due_in(0, 0);                          /* due now: late by the next run */
    CHECK(gptps_dq_submit_ex(dq, "ok", &t, 1, &o, NULL) == GPTPS_OK);
    t = 'n';                                            /* no options at all */
    CHECK(gptps_dq_submit(dq, "ok", &t, 1, NULL) == GPTPS_OK);
    t = 'r';                                            /* a policy: two retries, so three runs */
    memset(&o, 0, sizeof o);
    o.struct_size = sizeof o; o.flags = GPTPS_SUBMIT_POLICY;
    o.policy.struct_size = sizeof o.policy; o.policy.max_retries = 2;
    o.policy.on_failure = GPTPS_ON_FAILURE_DROP;
    CHECK(gptps_dq_submit_ex(dq, "bad", &t, 1, &o, NULL) == GPTPS_OK);
    {   /* a batch: both items take the batch's options */
        gptps_dq_item it[2];
        unsigned char b1 = 'x', b2 = 'y';
        memset(it, 0, sizeof it);
        it[0].task_name = "ok"; it[0].payload = &b1; it[0].len = 1;
        it[1].task_name = "ok"; it[1].payload = &b2; it[1].len = 1;
        o = due_in(300000, -3);
        CHECK(gptps_dq_submit_batch_ex(dq, it, 2, &o) == GPTPS_OK);
        CHECK(it[0].status == GPTPS_OK && it[1].status == GPTPS_OK);
    }
    /* 6) refused before anything is written */
    {
        gptps_submit_options small = due_in(1000, 1);
        size_t before = gptps_dq_pending(dq);
        small.struct_size = offsetof(gptps_submit_options, timeout_ms);   /* ends before timeout_ms */
        t = 'z';
        CHECK(gptps_dq_submit_ex(dq, "ok", &t, 1, &small, NULL) == GPTPS_E_INVAL);
        CHECK(gptps_dq_pending(dq) == before);
    }
    {   /* a 1.7 caller's struct, ending before deadline_in_ms, with the flag set: the
         * priority is journaled, and no due time is read from bytes it does not have */
        gptps_submit_options old = due_in(1000, 2);
        old.struct_size = offsetof(gptps_submit_options, deadline_in_ms);
        t = 'o';
        CHECK(gptps_dq_submit_ex(dq, "ok", &t, 1, &old, NULL) == GPTPS_OK);
    }
    {   /* 7) one starts in ten minutes, one in a millisecond - long gone by run 3 */
        gptps_submit_ext x = start_in(600000);
        t = 's';
        CHECK(gptps_dq_submit_ex(dq, "ok", &t, 1, &x.base, NULL) == GPTPS_OK);
        x = start_in(1);
        t = 'p';
        CHECK(gptps_dq_submit_ex(dq, "ok", &t, 1, &x.base, NULL) == GPTPS_OK);
        g_p_start = wall_ms() + 1;                     /* read after: no earlier than the queue's */
    }
    {   /* 8) a tag, with a priority beside it */
        gptps_submit_ext x;
        memset(&x, 0, sizeof x);
        x.base.struct_size = sizeof x;
        x.base.flags = GPTPS_SUBMIT_TAG | GPTPS_SUBMIT_PRIORITY;
        x.base.priority = 4; x.tag = 0x8877665544332211ull;
        t = 'g';
        CHECK(gptps_dq_submit_ex(dq, "ok", &t, 1, &x.base, NULL) == GPTPS_OK);
    }
    CHECK(gptps_dq_pending(dq) == 10);
    CHECK(gptps_shutdown(e) == GPTPS_OK);               /* unstepped: stays pending */
    gptps_dq_close(dq);

    /* run 2 opens (and compacts), and does not step either: the options must outlive
     * the compaction for run 3 to see them */
    e = open_engine();
    dq = gptps_dq_open(e, JOURNAL); CHECK(dq != NULL);
    CHECK(gptps_dq_pending(dq) == 10);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_dq_close(dq);

    /* "long gone by run 3" must hold on the clock the start was journaled on: on
     * Windows that clock moves in ~15.6 ms ticks, and runs 1 to 3 can all fit in one.
     * Wait (bounded) until it has passed the 1 ms start. */
    {
        uint64_t t0 = gptps_now_ms(NULL);
        while (wall_ms() < g_p_start && gptps_now_ms(NULL) - t0 < 5000u) { }
        CHECK(wall_ms() >= g_p_start);
    }

    /* run 3: recover, and see what came back */
    reset_seen();
    e = open_engine();
    dq = gptps_dq_open(e, JOURNAL); CHECK(dq != NULL);
    CHECK(gptps_dq_recover(dq) == 10);
    g_w_span = wall_ms() - g_w_first;
    drain(e);

    /* 1) and 3): priority and what is left of the due time */
    CHECK(g_seen['a'] && g_prio['a'] == 7);
    CHECK(left_about('a', 600000));
    /* 2) due while the host was down: due now */
    CHECK(g_seen['l'] && g_dl['l'] != 0 && g_dl['l'] - g_enq['l'] == 0);
    /* 4) journaled without options: none come back */
    CHECK(g_seen['n'] && g_dl['n'] == 0 && g_prio['n'] == 0);
    /* 1) the policy: a failing body ran its first attempt and both retries */
    CHECK(g_runs['r'] == 3);
    /* 5) the batch */
    CHECK(g_prio['x'] == -3 && g_prio['y'] == -3);
    CHECK(left_about('x', 300000) && left_about('y', 300000));
    CHECK(g_seen['o'] && g_prio['o'] == 2 && g_dl['o'] == 0);
    CHECK(g_runs['a'] == 1 && g_runs['l'] == 1 && g_runs['n'] == 1 && g_runs['x'] == 1 && g_runs['y'] == 1);
    /* 7) the start: the passed one ran, the other still waits, holding nothing */
    CHECK(g_runs['p'] == 1);
    /* 8) the tag came back as given, through run 2's compaction */
    CHECK(g_seen['g'] && g_tag['g'] == 0x8877665544332211ull && g_prio['g'] == 4 && g_runs['g'] == 1);
    CHECK(g_tag['a'] == 0 && g_tag['n'] == 0);
    CHECK(g_runs['s'] == 0 && !g_seen['s']);
    CHECK(parked(e) == 1);
    CHECK(gptps_dq_pending(dq) == 1);
    CHECK(gptps_shutdown(e) == GPTPS_OK);               /* ends it GPTPS_E_SHUTDOWN: kept */
    gptps_dq_close(dq);

    /* run 4: still before its start, it waits again */
    reset_seen();
    e = open_engine();
    dq = gptps_dq_open(e, JOURNAL); CHECK(dq != NULL);
    CHECK(gptps_dq_recover(dq) == 1);
    drain(e);
    CHECK(g_runs['s'] == 0 && parked(e) == 1);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    gptps_dq_close(dq);
    remove(JOURNAL);

    /* 8) journals from before the tag: a 40-byte and a 48-byte 'O', each claiming a tag
     * it has no bytes for, and a 56-byte one that has them */
    {
        static const unsigned char H[8] = { 0x31, 0x51, 0x44, 0x47, 0x01, 0x00, 0x00, 0x00 };
        unsigned char ob[56], b;
        FILE *f = fopen(JOURNAL, "wb");
        CHECK(f != NULL);
        if (f) {
            fwrite(H, 1, sizeof H, f);
            b = 'u'; jrec(f, 'P', 1, "ok", &b, 1);
            obody(ob, 40, GPTPS_SUBMIT_PRIORITY | GPTPS_SUBMIT_TAG, 6, 0); jrec(f, 'O', 1, "", ob, 40);
            b = 'v'; jrec(f, 'P', 2, "ok", &b, 1);
            obody(ob, 48, GPTPS_SUBMIT_PRIORITY | GPTPS_SUBMIT_TAG, 8, 0); jrec(f, 'O', 2, "", ob, 48);
            b = 'w'; jrec(f, 'P', 3, "ok", &b, 1);
            obody(ob, 56, GPTPS_SUBMIT_PRIORITY | GPTPS_SUBMIT_TAG, 9, 99); jrec(f, 'O', 3, "", ob, 56);
            fclose(f);
        }
        reset_seen();
        e = open_engine();
        dq = gptps_dq_open(e, JOURNAL); CHECK(dq != NULL);
        if (dq) {
            CHECK(gptps_dq_recover(dq) == 3);
            drain(e);
            CHECK(g_runs['u'] == 1 && g_prio['u'] == 6 && g_tag['u'] == 0);
            CHECK(g_runs['v'] == 1 && g_prio['v'] == 8 && g_tag['v'] == 0);
            CHECK(g_runs['w'] == 1 && g_prio['w'] == 9 && g_tag['w'] == 99);
        }
        CHECK(gptps_shutdown(e) == GPTPS_OK);
        gptps_dq_close(dq);
        remove(JOURNAL);
    }

    if (fails) { printf("%d durable-options check(s) FAILED\n", fails); return 1; }
    printf("durable options: all checks passed\n");
    return 0;
}
