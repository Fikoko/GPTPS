/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * ring_isr.c - interrupt handlers feeding a MANUAL-mode main loop through
 * addons/gptps_ring.
 *
 * The shape of a bare-metal or RTOS firmware: two interrupt sources (an ADC that
 * fires on every conversion and a UART that fires per received line) hand work to the
 * main loop, which owns the engine. An interrupt must not call gptps_submit - it takes
 * a mutex and may allocate - so each handler pushes a fixed-size record into its own
 * lane of a ring, wait-free, and the main loop drains the ring into the engine before
 * each gptps_step.
 *
 * Here the "hardware" is a loop that calls the handlers, so the example runs anywhere
 * and the same way every time. On a target, adc_isr and uart_isr are the vector table
 * entries, the ring lives in a static array (no heap), and the loop sleeps (WFI) until
 * an interrupt or the time gptps_next_wake_ms gives.
 *
 * It also shows the overflow policy: a burst the main loop does not keep up with
 * fills the UART lane, the handler's pushes are dropped and counted, and the counter
 * says how many - nothing blocks, in the handler or in the loop.
 */
#include "gptps.h"
#include "gptps_ring.h"
#include <stdio.h>
#include <string.h>

/* Lanes: one per interrupt source - a lane takes one producer at a time. */
enum { LANE_ADC = 0, LANE_UART = 1, LANES = 2 };
/* Task indices: a handler names its task by index, not by string. */
enum { T_SAMPLE = 0, T_LINE = 1 };
static const char *const TASKS[] = { "sample", "line" };

static gptps_ring *g_ring;

/* ---- interrupt handlers: no lock, no allocation, no engine call ---------- */
static void adc_isr(uint16_t reading)
{
    /* the reading travels in the record; the tag says which channel */
    (void)gptps_ring_push_ex(g_ring, LANE_ADC, T_SAMPLE, &reading, sizeof reading,
                             GPTPS_RING_TAG, 0, 3u /* channel */);
}

static void uart_isr(const char *line)
{
    /* a received command outranks the sampling backlog */
    if (gptps_ring_push_ex(g_ring, LANE_UART, T_LINE, line, strlen(line),
                           GPTPS_RING_PRIORITY, 10, 0u) != GPTPS_OK) {
        /* GPTPS_E_FULL: dropped and counted by the ring. Nothing else to do here -
         * an interrupt that waited for room would hang the firmware. */
    }
}

/* ---- the tasks, run by the main loop through gptps_step ------------------ */
static unsigned long g_sum;
static unsigned      g_samples, g_lines;

static gptps_status sample(gptps_ctx *ctx, void *u)
{
    size_t n;
    uint16_t v;
    const void *p = gptps_payload(ctx, &n);
    (void)u;
    if (n != sizeof v) return GPTPS_E_INVAL;
    memcpy(&v, p, sizeof v);
    g_sum += v;
    ++g_samples;
    return GPTPS_OK;
}

static gptps_status line(gptps_ctx *ctx, void *u)
{
    size_t n;
    const char *p = (const char *)gptps_payload(ctx, &n);
    (void)u;
    printf("  command: %.*s\n", (int)n, p);
    ++g_lines;
    return GPTPS_OK;
}

static gptps_status reg(gptps *e, const char *name, gptps_status (*run)(gptps_ctx *, void *))
{
    gptps_task_def d;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.name = name; d.run = run; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    return gptps_register_task(e, &d);
}

/* The main loop's work for one wake-up: drain the ring, then step until idle. */
static void service(gptps *e)
{
    size_t ran;
    (void)gptps_ring_drain(g_ring, e, 0, NULL);
    do { if (gptps_step(e, &ran) != GPTPS_OK) return; } while (ran);
}

/* the ring's memory: static, as it would be on a target with no heap */
static union { unsigned char b[8 * 1024]; uint64_t align_; } g_mem;

int main(void)
{
    gptps_config cfg;
    gptps_ring_config rc;
    gptps_ring_stats st;
    gptps *e = NULL;
    uint64_t wake;
    int i;

    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return 1;
    if (reg(e, "sample", sample) != GPTPS_OK || reg(e, "line", line) != GPTPS_OK) return 1;

    memset(&rc, 0, sizeof rc); rc.struct_size = sizeof rc;
    rc.lanes = LANES; rc.capacity = 16;
    rc.tasks = TASKS; rc.task_count = 2;
    if (gptps_ring_bytes(&rc) > sizeof g_mem.b) return 1;
    if (gptps_ring_init(g_mem.b, sizeof g_mem.b, &rc, &g_ring) != GPTPS_OK) return 1;

    /* steady state: interrupts arrive between wake-ups, the loop keeps up */
    printf("steady:\n");
    for (i = 0; i < 40; ++i) {
        adc_isr((uint16_t)(100 + i));
        if (i % 10 == 9) uart_isr(i == 39 ? "STOP" : "STATUS");
        if (i % 4 == 3) service(e);           /* the main loop wakes every 4th tick */
    }
    service(e);

    /* a burst: 24 lines before the loop wakes, into a lane of 16 */
    printf("burst:\n");
    for (i = 0; i < 24; ++i) uart_isr("BURST");
    service(e);

    memset(&st, 0, sizeof st); st.struct_size = sizeof st;
    (void)gptps_ring_get_stats(g_ring, &st);
    if (gptps_next_wake_ms(e, &wake) != GPTPS_OK) return 1;
    printf("samples %u (sum %lu), commands %u\n", g_samples, g_sum, g_lines);
    printf("ring: pushed %llu, submitted %llu, dropped %llu, queued %llu; engine idle: %s\n",
           (unsigned long long)st.pushed, (unsigned long long)st.submitted,
           (unsigned long long)st.dropped, (unsigned long long)st.queued,
           wake == GPTPS_WAKE_NONE ? "yes" : "no");
    gptps_shutdown(e);

    /* 40 samples summing 100..139, 4 + 16 commands ran, 8 burst lines dropped */
    return (g_samples == 40 && g_sum == 4780ul && g_lines == 20 && st.dropped == 8
            && st.queued == 0 && wake == GPTPS_WAKE_NONE) ? 0 : 1;
}
