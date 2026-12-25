/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_balance.h - load-balanced routing above gptps_pool, by LATE BINDING.
 *
 * gptps_pool routes each submit to a shard as it arrives (round-robin or by key).
 * That is the right default for uniform work and the wrong one for mixed sizes: one
 * shard can end up holding three long items while its neighbours idle, and nothing
 * can move them, because an item inside an engine's queue belongs to that engine.
 *
 * This module keeps the queue where it can be re-routed: in the router. Work waits
 * HERE, in one priority queue, and each shard is handed only what it can run right
 * now plus a small prefetch depth. When a shard finishes something (observer seam),
 * the next item goes to whichever shard has the least outstanding. That is
 * join-shortest-queue with late binding - in effect work-stealing, since idle shards
 * pull and busy ones stop winning the comparison - and it adapts to any task size
 * without knowing sizes in advance: a shard running one long item simply stops being
 * the shortest queue.
 *
 * Why not steal from the engine? The public API deliberately has no "give me back a
 * queued item", and it should not: an engine's queue is its admission ledger. The
 * queue you want to steal from has to be yours. This one is. No core change.
 *
 * The contract (the same shape as pool):
 *
 *   p = gptps_pool_open(4, &cfg); gptps_pool_register_task(p, &def);
 *   b = gptps_balance_open(p, NULL);              // BEFORE submitting anything
 *   gptps_balance_set_event_cb(b, on_event, ud);  // events carry BALANCE handles
 *   gptps_balance_submit(b, "resize", buf, len, &h);
 *   ... gptps_pool_close(p); gptps_balance_close(b);   // close AFTER the pool
 *
 * Close: once gptps_pool_close begins, nothing more is handed to a shard. Work still
 * queued here then ends DROPPED with GPTPS_E_SHUTDOWN at gptps_balance_close, and
 * work a shard already holds drains as that shard's own.
 *
 * Events: the host's callback sees the engine's lifecycle events for balanced work
 * with `handle` rewritten to the balance handle - plus a QUEUED emitted by this
 * module at submit time (the item queued HERE), and a terminal DEAD_LETTERED /
 * DROPPED for an item this module could not dispatch (unknown task, shard refused
 * the submit, close with work still queued); those that teardown caused carry
 * GPTPS_E_SHUTDOWN and GPTPS_EV_FLAG_SHUTDOWN, like the shards'. Every balance
 * handle reaches exactly one terminal event, the same guarantee the core gives. Work
 * submitted straight to a shard (gptps_pool_submit, gptps_submit) is not seen here
 * and not counted.
 *
 * What it costs: one lock and one hash lookup per event, and a copy of the payload
 * while the item waits in the router (the engine copies again at dispatch). With work
 * queued here and a shard full, an event of that shard, or a submit, also reads that
 * shard's counts (one O(1) gptps_engine_counts); a submit into an empty router reads
 * those of every full shard.
 *
 * What it is not: not cross-process (that is xport's job; xport in engine mode is a
 * fine thing to put behind a shard) and not a scheduler for the shards' own queues -
 * the engine's admission order still applies to what has been handed over, which is
 * why shard_depth exists: deep enough that skip-to-fit and the starvation guard have
 * something to work with, shallow enough that a late-arriving long item cannot bury
 * a shard. THREADED shards only (dispatch is driven from their
 * dispatcher threads).
 */
#ifndef GPTPS_BALANCE_H
#define GPTPS_BALANCE_H

#include "gptps.h"
#include "gptps_pool.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gptps_balance gptps_balance;
typedef uint64_t gptps_balance_handle;

typedef struct {
    size_t   struct_size;      /* = sizeof(gptps_balance_config) */
    uint32_t shard_depth;      /* how many items may occupy a shard at once (running +
                                * waiting in ITS queue). A shard is offered work while
                                * fewer do. An item that snoozed (gptps_snooze), that
                                * failed and waits out its retry_backoff_seconds, or
                                * whose attempt is pending (gptps_complete_later),
                                * does neither and
                                * gives its place up meanwhile; see
                                * "Parked and pending items" below. 0 => 2x that shard's
                                * limits.max_concurrent_tasks, as the setting reads at
                                * open - after a live write, the value for the shard's
                                * NEXT open, so pass the depth explicitly then. Set it
                                * to exactly max_concurrent_tasks for no prefetch. */
    /* 1.8: OR of GPTPS_BALANCE_* (0 = as before). Read only when struct_size covers it.
     * uint64_t so that it grows the struct: a uint32_t would sit in the 64-bit tail
     * padding after shard_depth, where an older caller's struct_size already reaches. */
    uint64_t flags;
} gptps_balance_config;

/* Parked and pending items. A shard then holds more than shard_depth: those occupying
 * it, and beside them any number asleep, waiting out the backoff of a retry or a requeue,
 * or waiting for a gptps_complete. Bound the latter where the engine does - by memory or
 * a named resource for pending attempts, by the type's max_queued for the others. A
 * shard that refuses an item with
 * GPTPS_E_FULL while it holds such items is full only for now: the item keeps its place
 * in the router's queue, and that shard is offered nothing until something happens to
 * an item it holds (one starts, ends or is cancelled). When sleepers wake, the shard
 * can be over its depth until it catches up. A preempted item keeps its place, and so
 * does a failed one with retry_backoff_seconds 0 (the default): its retry is due at once,
 * or when a gptps_retry rule lets it go, which the router is not told. Give a type with
 * long gptps_retry waits a backoff of a second or more, and its place is free meanwhile.
 *   No event says that an attempt went pending. The router sees it at the next event of
 * that shard (its next item starting is one) or at a submit. With a shard_depth of no
 * more than max_concurrent_tasks (no prefetch) there may be no next item: work already
 * queued here can then wait until something in the shard ends, or the next submit. Give
 * shards whose items pend a deeper shard_depth; the default is. */

/* Order the router's own queue by DUE TIME (gptps_balance_submit_opts with
 * GPTPS_SUBMIT_DEADLINE), earliest first, ahead of work with none, and only then by
 * priority - the order addons/gptps_sched's EDF gives the shards. Without it the
 * router orders by priority alone, and under a backlog that is the order that counts:
 * a shard holds only its shard_depth, so most work waits HERE, where an EDF scheduler
 * on the shards cannot see it. Set it whenever the shards run deadline-first. */
#define GPTPS_BALANCE_BY_DEADLINE 0x1u

/* Open above a pool. Registers one observer on every shard and reads each shard's
 * limits.max_concurrent_tasks. Call BEFORE submitting work to the pool (observer
 * registration is a setup-time operation in the core). NULL on failure. */
gptps_balance *gptps_balance_open(gptps_pool *p, const gptps_balance_config *cfg);

/* Lifecycle events for balanced work, handles rewritten (see header). Optional. */
gptps_status gptps_balance_set_event_cb(gptps_balance *b, gptps_event_cb cb, void *user_data);

/* Queue work. GPTPS_E_NOTFOUND if the task is not registered on the pool, or is
 * disabled there (gptps_set_task_enabled); GPTPS_E_INVAL for a GPTPS_TASK_SERVICE.
 * Both are judged on shard 0, with one gptps_task_lookup. */
gptps_status gptps_balance_submit(gptps_balance *b, const char *task,
                                  const void *payload, size_t len, gptps_balance_handle *out);

/* Same, with a priority (higher dispatches first; equal => FIFO). The priority is
 * also passed to the shard on dispatch, so the engine's ordering agrees. */
gptps_status gptps_balance_submit_ex(gptps_balance *b, const char *task,
                                     const void *payload, size_t len, int32_t priority,
                                     gptps_balance_handle *out);

/* With gptps_submit_ex's full per-item options (NULL: identical to
 * gptps_balance_submit): priority (GPTPS_SUBMIT_PRIORITY orders the router's queue, as
 * _ex's argument does), failure policy, timeout and due time, all handed to the shard
 * the item is dispatched to. A due time counts from THIS call: it is held as an
 * absolute time while the item waits here, and the shard gets what is left of it (0,
 * "due now", once it has passed). To have the router order by it too, open with
 * GPTPS_BALANCE_BY_DEADLINE. A tag (GPTPS_SUBMIT_TAG, ABI 2.12: pass a
 * gptps_submit_ext's &base) goes to the shard's item as well, and the events this
 * module emits itself for the item - its QUEUED, a cancel while it waits here, a
 * refusal - carry it as the shard's do. A start time (GPTPS_SUBMIT_NOT_BEFORE) is not
 * forwarded: the item is handed over to start at once. GPTPS_E_INVAL for an `opts`
 * smaller than gptps_submit_ex accepts. */
gptps_status gptps_balance_submit_opts(gptps_balance *b, const char *task,
                                       const void *payload, size_t len,
                                       const gptps_submit_options *opts,
                                       gptps_balance_handle *out);

/* Cancel. Still queued here => removed, one terminal FAILED/E_CANCELLED event: taken
 * out of the router's queue in O(log n), and its payload copy freed then, not when a
 * dispatch would have reached it. Already dispatched => forwarded to the shard
 * (gptps_cancel). */
gptps_status gptps_balance_cancel(gptps_balance *b, gptps_balance_handle h);

/* Items waiting in the router (not yet handed to any shard). */
size_t gptps_balance_queued(gptps_balance *b);

/* Items handed to shard i and not yet terminal, those asleep or pending included. */
size_t gptps_balance_shard_load(gptps_balance *b, size_t i);

/* Free. Call AFTER gptps_pool_close: shutting the shards down takes the observer
 * registrations with it (see gptps_await.h for the reasoning). Anything still
 * queued here gets its terminal DROPPED / E_SHUTDOWN event, then everything is freed. */
void gptps_balance_close(gptps_balance *b);

#ifdef __cplusplus
}
#endif
#endif /* GPTPS_BALANCE_H */
