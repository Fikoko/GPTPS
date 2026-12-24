/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_ledger.h - what became of each handle: a bounded handle -> state table kept
 * on the observer seam (add-on).
 *
 * The core pushes state as events and answers gptps_item_state only while an item is
 * still inside it. A host that wants to ask "what happened to handle 4711?" after the
 * fact, list everything of tenant 7 that is still waiting, or cancel every queued item
 * whose tag says "batch 12" had to write the table examples/item_ledger.c writes, and
 * get its races right. This is that table, generalised:
 *
 *   gptps_ledger *lg;
 *   gptps_ledger_install(e, 4096, &lg);            BEFORE you submit anything
 *   gptps_submit_ex(e, "resize", buf, len, &x.base, &h);   x.tag = tenant
 *   gptps_ledger_get(lg, h, &row);                 row.state, row.attempt, row.tag ...
 *   gptps_ledger_find(lg, is_tenant7, &t, rows, 64, &n);   predicate search
 *   gptps_ledger_cancel_where(lg, is_tenant7, &t, 0, &n);  bulk cancel
 *   ... gptps_shutdown(e); gptps_ledger_close(lg);  close AFTER shutdown
 *
 * Each row holds the handle, its task type, its tag (ABI 2.12 GPTPS_SUBMIT_TAG; 0 when
 * none), its state, the latest attempt number, how many runs started and how many
 * snoozed, the last status an event carried, the body's last progress report, and
 * the times it was queued, last started, ended and last touched (gptps_now_ms's clock).
 *
 * RACE-SAFE WITHOUT A HOST LOCK AROUND SUBMIT
 *   In THREADED mode an item can start, and even end, before its QUEUED is delivered
 *   and before gptps_submit returns its handle. examples/item_ledger.c closes that race
 *   by holding a host lock from before the submit until the row has its handle. Here
 *   no such lock is needed, because rows are made by whichever event arrives first, and
 *   a row's state is never moved BACKWARDS by a late one: a QUEUED that arrives after
 *   STARTED only fills in the queue time, a RETRIED that arrives after the cancel that
 *   ended the item changes nothing, and an ended row stays ended. Install the ledger
 *   before you submit, as for any observer.
 *
 * SERVICES
 *   A GPTPS_TASK_SERVICE handle is a supervised lifetime: a run that returns GPTPS_OK
 *   emits a FINISHED and the engine starts another after its backoff. Between runs the
 *   row is WAITING, and live - cancel_where selects it, and eviction spares it as it
 *   does other live rows - until the service is stopped: CANCELLED then, by the FAILED /
 *   GPTPS_E_CANCELLED its stop produces. With GPTPS_TASK_RETIRE_ON_OK a FINISHED does
 *   end the handle, and the row. (A run that ends OK while its type is being unregistered
 *   can show FINISHED until that stop's event arrives.)
 *
 * BOUNDED, AND THE EVICTION ORDER IS THE CONTRACT
 *   `capacity` rows, all allocated at install; nothing is allocated per event. When a
 *   new handle needs a row and the table is full, the row that ENDED longest ago is
 *   dropped first. Only when no row has ended is the OLDEST LIVE row dropped - counted
 *   in gptps_ledger_stats.evicted_live; that handle's next event makes it a row again,
 *   with what that event says. So size `capacity` for your in-flight work (queued plus
 *   running plus waiting to retry) plus the history you want to be able to ask about;
 *   evicted_live staying 0 is the proof it is big enough. About 240 bytes a row on a
 *   64-bit build, plus 16 for the index.
 *     A row dropped soon after it ended can meet a late event of its handle (the QUEUED
 *   that its end outran, or a RETRIED delivered after the cancel that ended it). Such an
 *   event must not bring the handle back as a live row nobody will ever close, so a
 *   QUEUED for an unknown handle is checked against the handles dropped before their
 *   QUEUED arrived, and any other non-start event for an unknown handle against the
 *   engine (gptps_item_state): one it no longer holds makes no row.
 *
 * COSTS
 *   Every event, get and the late-event check: O(1) expected (an open-addressed index by
 *   handle); a FINISHED also looks its type's flags up (gptps_task_flags, one engine
 *   lock) to tell a service's run from an item's end. find, count and cancel_where:
 *   O(rows held) - they visit every row once, live rows first, oldest first, then ended
 *   rows in the order they ended.
 *
 * THREADS
 *   Every call may be made from any thread, including an event callback or a task body,
 *   except that a predicate must not call into this ledger (it runs under its lock).
 *   cancel_where calls the engine with that lock released, so the FAILED/E_CANCELLED a
 *   cancel delivers at once reaches this ledger like any other event.
 *
 * Portable: public C99 API plus addon_compat.h's mutex. No core change.
 */
#ifndef GPTPS_LEDGER_H
#define GPTPS_LEDGER_H

#include "gptps.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gptps_ledger gptps_ledger;

typedef enum {
    GPTPS_LEDGER_QUEUED = 1,      /* submitted, no run started yet */
    GPTPS_LEDGER_RUNNING,         /* a run started and has not ended */
    GPTPS_LEDGER_WAITING,         /* a run ended without ending the handle: a failed
                                   * attempt before its retry or requeue, a snooze or
                                   * preempt (GPTPS_EV_SNOOZED), or a service between
                                   * two runs */
    /* ended - gptps_ledger_ended() is true from here on */
    GPTPS_LEDGER_FINISHED,        /* GPTPS_EV_FINISHED */
    GPTPS_LEDGER_CANCELLED,       /* GPTPS_EV_FAILED carrying GPTPS_E_CANCELLED */
    GPTPS_LEDGER_DEAD_LETTERED,   /* GPTPS_EV_DEAD_LETTERED */
    GPTPS_LEDGER_DROPPED          /* GPTPS_EV_DROPPED */
} gptps_ledger_state;

/* 1 for the states that end a handle (FINISHED and after), 0 otherwise. */
#define gptps_ledger_ended(s) ((s) >= GPTPS_LEDGER_FINISHED)

typedef struct {
    gptps_handle       handle;
    uint64_t           tag;            /* GPTPS_SUBMIT_TAG's value; 0 when none */
    gptps_ledger_state state;
    gptps_status       last_status;    /* of the latest FINISHED / FAILED / SNOOZED or end */
    uint32_t           attempt;        /* the attempt it has reached: 1 for the first, the
                                        * next one's once a retry is announced. A requeue
                                        * cycle's first run starts it at 1 again */
    uint32_t           runs;           /* STARTED events seen */
    uint32_t           snoozes;        /* SNOOZED events seen (snoozes and preempts) */
    uint64_t           queued_ms;      /* QUEUED's time; 0 when it has not arrived */
    uint64_t           started_ms;     /* the latest STARTED's time; 0 = none yet */
    uint64_t           ended_ms;       /* the end's time; 0 while not ended */
    uint64_t           updated_ms;     /* the latest event's time */
    uint64_t           progress_done;  /* the body's last gptps_progress report */
    uint64_t           progress_total; /* (0 / 0 when it made none) */
    char               task[GPTPS_TASK_NAME_MAX + 1];
} gptps_ledger_entry;

/* A predicate for find / count / cancel_where: nonzero selects the row. It runs under
 * the ledger's lock: it must not call into this ledger. NULL selects every row. */
typedef int (*gptps_ledger_pred)(const gptps_ledger_entry *row, void *user_data);

typedef struct {
    size_t   live;          /* rows not ended */
    size_t   ended;         /* rows ended, kept as history */
    size_t   capacity;
    uint64_t evicted_ended; /* ended rows dropped to make room: the normal case */
    uint64_t evicted_live;  /* live rows dropped: capacity is too small for the load */
    uint64_t late_ignored;  /* late events for dropped handles that made no row */
} gptps_ledger_stats;

/* Install on an engine: registers one observer. capacity 0 = 1024. Call BEFORE
 * submitting work. GPTPS_E_INVAL for a NULL argument, GPTPS_E_NOMEM, or what
 * gptps_register_observer returned. */
gptps_status gptps_ledger_install(gptps *e, size_t capacity, gptps_ledger **out);

/* Copy handle h's row into *out. GPTPS_E_NOTFOUND if the ledger holds no row for it
 * (never seen, or dropped). */
gptps_status gptps_ledger_get(gptps_ledger *lg, gptps_handle h, gptps_ledger_entry *out);

/* Copy up to `max` rows the predicate selects into out[] (out may be NULL when max is
 * 0, to only count); *out_total (may be NULL) gets how many it selected in all, which
 * can be more than max. Live rows first, oldest first, then ended rows, the earliest
 * ended first. A snapshot: rows change as events arrive. */
gptps_status gptps_ledger_find(gptps_ledger *lg, gptps_ledger_pred pred, void *user_data,
                               gptps_ledger_entry *out, size_t max, size_t *out_total);

/* Cancel every LIVE row the predicate selects: gptps_cancel_ex(e, h, flags) for each
 * (flags 0 is gptps_cancel; GPTPS_CANCEL_REQUEUE preempts the running ones instead).
 * *out_count (may be NULL) gets how many the engine accepted. The handles are chosen
 * under the ledger's lock and cancelled after it is released, so an item that ends in
 * between is simply not counted (GPTPS_E_NOTFOUND from the engine). Each cancelled
 * handle still reaches exactly one terminal event - the engine's, not the ledger's.
 * GPTPS_E_NOMEM if the handle list could not be allocated (nothing was cancelled). */
gptps_status gptps_ledger_cancel_where(gptps_ledger *lg, gptps_ledger_pred pred, void *user_data,
                                       unsigned flags, size_t *out_count);

/* Counts and the eviction counters. */
gptps_status gptps_ledger_stats_get(gptps_ledger *lg, gptps_ledger_stats *out);

/* A name for a state ("queued", "running", ...); "?" for any other value. */
const char *gptps_ledger_state_name(gptps_ledger_state s);

/* Free. Call AFTER gptps_shutdown (the registration goes with the engine), like the
 * other observer add-ons. */
void gptps_ledger_close(gptps_ledger *lg);

#ifdef __cplusplus
}
#endif

#endif /* GPTPS_LEDGER_H */
