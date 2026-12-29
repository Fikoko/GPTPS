/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * safe_state.c - a hardware watchdog that knows whether the work is done: gptps_failsafe.
 *
 * A heater is controlled by a job that reads a sensor every 20 ms. The sensor breaks:
 * the program still runs, its loop still turns, and a watchdog kicked from that loop
 * would be content while the heater stays on. Here the kick depends on the control job
 * FINISHING. When it has not for 200 ms the heater is switched off, the kicks end, and
 * the hardware resets the board.
 *
 *   sh tools/amalgamate.sh out --addons failsafe
 *   cc -std=c99 -Iout examples/safe_state.c out/gptps.c out/gptps_failsafe.c -lpthread -ldl
 *   (macOS: drop -ldl. Windows, mingw: -std=gnu99 and neither library.)
 *
 * The hardware is simulated: nothing here can reset your machine. Prints that the heater
 * is switched off and that the board is reset. Takes about 0.8 s.
 */
#include "gptps.h"
#include "gptps_failsafe.h"
#include <stdio.h>
#include <string.h>

enum { CONTROL_EVERY_MS = 20, CONTROL_MAX_GAP_MS = 200, HARDWARE_TIMEOUT_MS = 300, SENSOR_BREAKS_MS = 300 };

/* --- the board ------------------------------------------------------------ */
static uint64_t g_t0, g_last_kick;
static int      g_heater_on = 1, g_safe_calls;

static uint64_t up_ms(void) { return gptps_now_ms(NULL) - g_t0; }

/* On a real board, one register write (an STM32's: IWDG->KR = 0xAAAA;). On Linux, a byte
 * written to /dev/watchdog, which resets the machine once nobody writes. */
static void kick(void *ud) { (void)ud; g_last_kick = gptps_now_ms(NULL); }

/* The essential part first; the log last. */
static void heater_off(const gptps_failsafe_reason *why, void *ud)
{
    (void)ud;
    g_heater_on = 0;
    ++g_safe_calls;
    printf("%s: no finished run for %lu ms (allowed %lu): heater off\n", why->name,
           (unsigned long)why->silent_ms, (unsigned long)why->max_gap_ms);
}

static gptps_status control(gptps_ctx *ctx, void *ud)
{
    (void)ctx; (void)ud;
    if (up_ms() >= SENSOR_BREAKS_MS) return GPTPS_E_TASK;     /* no reading: cannot control */
    return GPTPS_OK;                                          /* ... sets the heater */
}

int main(void)
{
    gptps *e;
    gptps_config cfg;
    gptps_task_def d;
    gptps_failsafe *fs;
    gptps_failsafe_config fc;
    uint64_t next = 0;
    int reset = 0;

    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.mode = GPTPS_RUN_MANUAL;                              /* one loop, as on a small board */
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) { fprintf(stderr, "open failed\n"); return 1; }

    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "control"; d.run = control; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    if (gptps_register_task(e, &d) != GPTPS_OK) return 1;

    memset(&fc, 0, sizeof fc);
    fc.kick = kick; fc.safe_state = heater_off;
    /* fc.period_ms = 50 would let a thread check, and so see a hung loop too; here the
     * loop checks, and if it hangs the hardware does the rest. */
    if (gptps_failsafe_install(e, &fc, &fs) != GPTPS_OK) return 1;
    if (gptps_failsafe_watch_task(fs, "control", CONTROL_MAX_GAP_MS) != GPTPS_OK) return 1;

    g_t0 = g_last_kick = gptps_now_ms(NULL);
    if (gptps_failsafe_start(fs) != GPTPS_OK) return 1;       /* after the task is registered */

    while (!reset && up_ms() < 10000) {
        if (up_ms() >= next) {
            next += CONTROL_EVERY_MS;
            (void)gptps_submit(e, "control", NULL, 0, NULL);
        }
        (void)gptps_step(e, NULL);
        (void)gptps_failsafe_poll(fs);                        /* kicks, or trips once */
        reset = gptps_now_ms(NULL) - g_last_kick > HARDWARE_TIMEOUT_MS;
    }
    printf(reset ? "no kick for %d ms: the hardware resets the board\n" : "not reset within the time (%d)\n",
           HARDWARE_TIMEOUT_MS);

    gptps_failsafe_stop(fs);                                  /* before the shutdown */
    gptps_shutdown(e);
    gptps_failsafe_close(fs);                                 /* after it */
    return reset && !g_heater_on && g_safe_calls == 1 ? 0 : 1;
}
