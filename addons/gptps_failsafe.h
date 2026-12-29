/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_failsafe.h - feed a hardware watchdog only while the work gets done, and put
 *                    the machine in its safe state once when it does not (add-on).
 *
 * A hardware watchdog resets the machine unless software feeds ("kicks") it in time. A
 * timer interrupt that kicks it proves that the interrupt works and nothing else: the
 * jobs may have been stuck for an hour. This add-on kicks only after it has checked
 * that every critical job has finished recently and that every thread that promised a
 * sign of life has given one. The first time one has not, it TRIPS: it never kicks
 * again, and it calls your safe_state function, once. If safe_state cannot do its job
 * either, the hardware still resets the machine.
 *
 *   gptps_failsafe_config c = { 0 };
 *   c.kick = kick; c.safe_state = outputs_off; c.period_ms = 100;
 *   gptps_failsafe_install(e, &c, &fs);
 *   gptps_failsafe_watch_task(fs, "control", 250);        finishes every 250 ms or less
 *   gptps_failsafe_add_checkpoint(fs, "main loop", 1000, &cp);
 *   gptps_failsafe_start(fs);                             every window opens now
 *
 *   in the main loop:  gptps_failsafe_beat(fs, cp);
 *
 *   gptps_failsafe_stop(fs);       BEFORE gptps_shutdown: a draining engine finishes less
 *   gptps_shutdown(e);
 *   gptps_failsafe_close(fs);      AFTER it
 *
 * gptps_watchdog IS ANOTHER THING: it stops one silent run and the program goes on. This
 * is the last line, for when the program cannot be trusted to go on. They work together:
 * let gptps_watchdog cancel a hung job early enough for the retry to finish in time.
 *
 * WHAT IS CHECKED
 *   A TASK (watch_task): the type must have a run that ends with FINISHED at least every
 *     max_gap_ms. A run that fails, is cancelled or snoozes does not count, so a job
 *     that fails every time trips as one that hangs does. A finish needs admission, a
 *     worker, the body and event delivery to work, so one critical type watches the
 *     engine too. Something must submit it often enough (gptps_timer, or your loop):
 *     work that is not submitted, held or paused does not finish, and trips.
 *   A CHECKPOINT (add_checkpoint): gptps_failsafe_beat must be called for it at least
 *     every max_gap_ms. For your own threads and for bodies that run long.
 *   A REQUEST (gptps_failsafe_trip): your code found a fault itself.
 *   Nothing else is checked. A type that is not watched may be stuck for ever.
 *
 * INDEPENDENT OF THE ENGINE
 *   Once started it takes no lock and never calls the engine, only the clock. A frozen
 *   engine - a hook that never returns, with the engine lock held - cannot freeze the
 *   check, so safe_state is still called. There is no setting for the limits, on
 *   purpose: they cannot be changed after start, by a config file or by an operator.
 *
 * WHO CHECKS
 *   With period_ms > 0 a thread of the add-on does, that often. With 0 you call
 *   gptps_failsafe_poll, always from one thread. On a MANUAL engine that may be your
 *   main loop; a body that hangs then hangs the loop too, so nothing kicks and the
 *   hardware resets the machine WITHOUT safe_state. Poll from a timer interrupt, or from
 *   an RTOS task of its own, to have safe_state called then as well (kick and safe_state
 *   run in that context and must be fit for it).
 *
 * CHOOSING THE TIMES
 *   A fault is noticed at most max_gap_ms plus one period after the last sign of life.
 *   The hardware's timeout must be longer than the period, with room for a late thread;
 *   twice or three times the period is usual. The hardware runs from power-up or from
 *   when you arm it: kick it yourself until gptps_failsafe_start.
 *
 * WHAT IT CANNOT DO
 *   It shares the program's memory, so a wild write can break it: the hardware watchdog
 *   is what is left then, and the outputs must be safe across a reset. If the
 *   clock stops, no window ever ends: poll from something that clock drives, as the
 *   add-on's thread is, so that the kicks stop too. Code that runs in a forked child
 *   (GPTPS_EXEC_OOP) beats and trips a copy; watch such a type with watch_task. It is a
 *   building block and no safety certification (docs/SAFETY.md).
 *
 * COSTS
 *   A beat is one clock reading and one store. A FINISHED event compares its name with
 *   each watched type: O(checks). A poll is O(checks). Nothing is allocated after
 *   install.
 *
 * THREADS
 *   gptps_failsafe_beat, _trip and _state_get are safe from any thread, a body, an event
 *   callback, and an interrupt that may read the clock. The other calls are the host's,
 *   one at a time.
 *
 * Portable: public C99 API, addon_compat.h's atomics, mutex and condvar, and a thread
 * (pthreads, or the Win32 API). No core change.
 */
#ifndef GPTPS_FAILSAFE_H
#define GPTPS_FAILSAFE_H

#include "gptps.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gptps_failsafe gptps_failsafe;

/* The longest max_gap_ms: about 12 days. */
#define GPTPS_FAILSAFE_MAX_GAP_MS 0x3FFFFFFFu

typedef enum {
    GPTPS_FAILSAFE_TASK       = 1,  /* a watched type did not finish in time */
    GPTPS_FAILSAFE_CHECKPOINT = 2,  /* a checkpoint had no beat in time */
    GPTPS_FAILSAFE_REQUEST    = 3   /* gptps_failsafe_trip */
} gptps_failsafe_cause;

/* Why it tripped. `name` lives as long as the gptps_failsafe. */
typedef struct {
    gptps_failsafe_cause cause;
    const char          *name;       /* the type or checkpoint; "" for a request */
    uint32_t             silent_ms;  /* since its last sign of life; 0 for a request */
    uint32_t             max_gap_ms; /* what was allowed; 0 for a request */
    uint32_t             code;       /* gptps_failsafe_trip's code; 0 otherwise */
} gptps_failsafe_reason;

typedef struct {
    /* Feed the hardware. Required. Called after a check that passed, never after a trip. */
    void   (*kick)(void *user_data);
    /* Make the machine safe: outputs off, valves shut. Called once, at the trip, after the
     * last kick. Optional: without it the reset is all that happens. Do the essential
     * part first and with the least code - the engine may be frozen, so no call that
     * waits for it - and log last: a log can block. It may reset the machine itself, or
     * never return. */
    void   (*safe_state)(const gptps_failsafe_reason *why, void *user_data);
    void    *user_data;
    uint32_t period_ms;    /* > 0: a thread checks this often; 0: call gptps_failsafe_poll */
    uint32_t capacity;     /* watched types plus checkpoints; 0 = 16 */
} gptps_failsafe_config;

typedef struct {
    int                   started;
    int                   tripped;  /* for good: only a new install ends it */
    uint32_t              kicks;    /* wraps */
    gptps_failsafe_reason why;      /* zero until tripped; name is never NULL then */
} gptps_failsafe_state;

/* Install on an engine: registers one observer. Nothing is checked and nothing is
 * kicked before gptps_failsafe_start. GPTPS_E_INVAL for a bad argument, no kick or a
 * capacity over 65536; GPTPS_E_NOMEM; or what gptps_register_observer returned. */
gptps_status gptps_failsafe_install(gptps *e, const gptps_failsafe_config *cfg, gptps_failsafe **out);

/* Add a check, before start. max_gap_ms is 1 to GPTPS_FAILSAFE_MAX_GAP_MS. GPTPS_E_INVAL
 * for a bad argument or a NULL, empty or over-long name, GPTPS_E_DUP for a type watched
 * already, GPTPS_E_FULL past capacity, GPTPS_E_BUSY once started. */
gptps_status gptps_failsafe_watch_task(gptps_failsafe *fs, const char *task_name, uint32_t max_gap_ms);
gptps_status gptps_failsafe_add_checkpoint(gptps_failsafe *fs, const char *name, uint32_t max_gap_ms,
                                           uint32_t *out_id);

/* Open every window now and start checking. GPTPS_E_INVAL when nothing is watched - it
 * would feed the hardware and prove nothing - or when a watched type is a
 * GPTPS_TASK_SERVICE, which does not finish (use a checkpoint); GPTPS_E_NOTFOUND when a
 * watched type is not registered; GPTPS_E_BUSY when started already; GPTPS_E_SHUTDOWN
 * after stop; GPTPS_E_NOMEM when the thread cannot start. After an error it is not
 * started and does not kick. */
gptps_status gptps_failsafe_start(gptps_failsafe *fs);

/* One check: kicks and returns GPTPS_OK, or trips (first time only) and returns
 * GPTPS_E_DENIED, as every later call does. GPTPS_E_INVAL before start, GPTPS_E_SHUTDOWN
 * after stop, GPTPS_E_BUSY when the add-on's thread does this; none of them kicks. */
gptps_status gptps_failsafe_poll(gptps_failsafe *fs);

/* A sign of life for a checkpoint. GPTPS_E_INVAL for an id that is not one. */
gptps_status gptps_failsafe_beat(gptps_failsafe *fs, uint32_t id);

/* Trip at the next check; `code` is yours, for safe_state. It cannot be taken back.
 * Asked before start, it trips at the first check. */
void gptps_failsafe_trip(gptps_failsafe *fs, uint32_t code);

/* GPTPS_E_INVAL for a NULL. */
gptps_status gptps_failsafe_state_get(gptps_failsafe *fs, gptps_failsafe_state *out);

/* Stop checking AND kicking, for good, without safe_state; joins the thread. Idempotent.
 * An orderly exit: from here on feeding or disabling the hardware is yours, and hardware
 * that cannot be disabled will reset the machine. Not from kick or safe_state, and it
 * waits for one the thread is in: not for you if your safe_state never returns. */
void gptps_failsafe_stop(gptps_failsafe *fs);

/* Free (stops first). Call AFTER gptps_shutdown: the engine's observer points here. */
void gptps_failsafe_close(gptps_failsafe *fs);

#ifdef __cplusplus
}
#endif

#endif /* GPTPS_FAILSAFE_H */
