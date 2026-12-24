/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_keyed.h - per-key concurrency limits and per-key ordered (strand) processing
 * (add-on).
 *
 * "At most two jobs per customer at once", "one job per account", "this device's
 * commands in the order they were sent". The core limits concurrency per task TYPE
 * (slots, memory, named resources); a limit per KEY - a tenant, an account, a file -
 * is policy over the item, and so an add-on's. This is that add-on:
 *
 *   gptps_keyed *k;
 *   gptps_keyed_config c;
 *   memset(&c, 0, sizeof c); c.struct_size = sizeof c;
 *   c.limit = 2;                                   // per key; the keyed.limit setting
 *   gptps_keyed_install(e, &c, &k);                // setup time
 *
 *   // LIMIT: plain submits, keyed by their tag (ABI 2.12) - at most 2 per tenant
 *   x.base.flags |= GPTPS_SUBMIT_TAG; x.tag = tenant_id;
 *   gptps_submit_ex(e, "job", p, n, &x.base, &h);
 *
 *   // STRAND: one at a time per key, strictly in the order submitted
 *   gptps_keyed_submit(k, device_id, "cmd", p, n, NULL, &h);
 *   ...
 *   gptps_shutdown(e);
 *   gptps_keyed_close(k);                          // AFTER shutdown
 *
 * TWO MODES, one key space.
 *
 *  LIMIT. Every item the engine admits is given a key: by the key function
 *  (gptps_keyed_config.key_fn), or else by the keyed.key setting - "tag" (the item's
 *  tag; tag 0 = no key), "task" (its task type) or "task+tag" (both; tag 0 = no key).
 *  An item with no key is not limited. An item whose key already has `limit` attempts
 *  in flight is DEFERred (constraint seam) and asked again keyed.recheck_ms later;
 *  others are admitted and counted. The count is per ATTEMPT IN FLIGHT: taken when the
 *  item is admitted and given back when that attempt ends - FINISHED, FAILED, SNOOZED
 *  (a snooze or a preempt), DEAD_LETTERED or DROPPED. So an item waiting to retry, or
 *  snoozing, holds no count; one whose attempt is pending (gptps_complete_later) does,
 *  because its work is still in flight. An item is asked about twice before a retry: the
 *  first ask after a FAILED attempt never admits it (it comes back 1 ms later, or when
 *  every other constraint's wait is over), so an item waiting out a gptps_retry delay
 *  holds no count either, whichever of the two was installed first.
 *
 *  STRAND. gptps_keyed_submit(k, key, ...) submits an item that is ordered with every
 *  other item submitted through it with the same key. THE GUARANTEE: such an item is
 *  not admitted until every item gptps_keyed_submit accepted earlier for the same key
 *  has reached its terminal event (FINISHED, DEAD_LETTERED, DROPPED, or FAILED with
 *  GPTPS_E_CANCELLED) - not just ended an attempt. One strand item per key runs at a
 *  time, in the order the calls to gptps_keyed_submit took the add-on's lock (from one
 *  thread: call order). A head that fails and retries, snoozes, waits for a start time
 *  (GPTPS_SUBMIT_NOT_BEFORE) or is DEFERred by another constraint keeps every later
 *  item of its key waiting: the order is strict, so a key's strand is only as fast as
 *  its slowest item, and an item that never ends (a GPTPS_ON_FAILURE_REQUEUE item, a
 *  service) blocks its key until it does - do not strand those. A cancelled item that
 *  is still waiting leaves the line at once. A strand item also counts toward its
 *  key's `limit` while it runs, so plain items of the same key share the limit with it;
 *  strand items themselves never run two at a time per key, whatever the limit.
 *  Priorities, deadlines and the scheduler order work ACROSS keys; within a strand the
 *  order above wins. A strand item carries the add-on's own tag (GPTPS_SUBMIT_TAG, with
 *  the top bit set) - that is how the add-on tells it apart at admission - so do not
 *  tag such an item yourself (GPTPS_E_INVAL), and do not give your own items tags with
 *  the top bit set while strands are in use. A strand item that is dead-lettered is
 *  submitted again with gptps_keyed_redrive, which gives it a new place in its key's
 *  line; gptps_submit_ex would run it outside the line.
 *
 * WHAT IT COSTS. Each admission: the key function plus one or two hash lookups, O(1)
 * expected, under the add-on's lock. Each attempt's end: one lookup. A waiting item -
 * DEFERred at a full key, or behind its strand's head - is asked again every
 * keyed.recheck_ms (default 10 ms): one O(1) call each time, and a key that frees up is
 * taken up within that interval, not at once. That is the constraint seam's shape (a
 * DEFER is a wait in time; nothing can wake one early), and it is why a strand's
 * throughput is at most about one item per recheck_ms when its items are short. Many
 * thousands waiting on one key cost thousands of re-checks per interval: keep
 * recheck_ms longer for deep backlogs, shorter for latency.
 *
 * BOUNDED. Every table is allocated at install from the config's capacities and never
 * grows: max_keys keys with attempts in flight (default 1024; keys with a strand line
 * are budgeted on top, one per strand item, so waiting strands never use up the keys
 * plain admissions have), max_running
 * counted attempts (default 4096), max_strand strand items not yet ended (default
 * 4096). When a table is full it fails SAFE: an item that would need a new key or a new
 * count is DEFERred, never admitted over its limit (gptps_keyed_stats.overflow counts
 * them, and the first logs a WARN), and gptps_keyed_submit returns GPTPS_E_FULL.
 *
 * ACCOUNTING IS EXACTLY ONCE. The count is held per handle, not per event, so the
 * paths that admit an item more than once for one attempt - another constraint
 * DEFERring it after this one admitted it, a preempt that gives back an admitted item
 * before it started - re-admit without counting it twice (it keeps its count while it
 * waits; that errs on the side of the limit - a wait that begins at a retry's first ask,
 * as gptps_retry's does, is not one of these: see LIMIT), and an end with no count (an item
 * cancelled while it waited) gives nothing back. The engine emits an attempt's end
 * before the item can be admitted again, so an end is never mistaken for the next
 * attempt's.
 *
 * THREADS. Install at setup time, while the engine is quiescent, as the seams
 * require; one gptps_keyed per engine. The constraint runs on the dispatcher (or in
 * gptps_step) with the engine lock held, the observer on whichever thread emits; both
 * take the add-on's own lock, a LEAF - it never calls the engine while holding it.
 * gptps_keyed_submit and the getters are safe from any thread, including a task body
 * or an event callback. MANUAL and THREADED engines alike.
 *
 * LIFETIME. Close AFTER gptps_shutdown: the engine calls into the add-on, and its
 * settings read the add-on, until the engine is gone.
 *
 * Portable: public C99 API plus addon_compat.h's mutex. No core change.
 */
#ifndef GPTPS_KEYED_H
#define GPTPS_KEYED_H

#include "gptps.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The top bit of a tag: set on every item gptps_keyed_submit submits. */
#define GPTPS_KEYED_TAG_BIT ((uint64_t)1 << 63)

typedef struct gptps_keyed gptps_keyed;

/* Give the item `in` a key. Return 1 and set *key to limit it, 0 to leave it
 * unlimited. *limit arrives holding the keyed.limit setting's value; set it to give
 * this item's key another (a tenant's plan, say) - an item is admitted while its key
 * has fewer than *limit attempts in flight, so items of one key that report different
 * limits are each held to their own. 0 counts as 1. Runs at admission with the engine
 * lock and the add-on's lock held: it must be fast, must not block, and must not call
 * the engine or gptps_keyed_*. Keys are 64-bit: a function that hashes a string to one
 * makes two strings that collide share a limit. */
typedef int (*gptps_keyed_key_fn)(const gptps_constraint_input *in, uint64_t *key, uint32_t *limit,
                                  void *user);

typedef struct {
    size_t             struct_size;  /* = sizeof(gptps_keyed_config) */
    uint32_t           limit;        /* attempts in flight per key; 0 = 1. The keyed.limit setting */
    uint32_t           recheck_ms;   /* a waiting item is asked again after this; 0 = 10. keyed.recheck_ms */
    uint32_t           max_keys;     /* keys in flight with no strand line, past which a plain
                                      * item on a new key waits; 0 = 1024. Keys with a line
                                      * are budgeted on top, by max_strand */
    uint32_t           max_running;  /* counted attempts in flight; 0 = 4096. As many failed
                                      * items are remembered on top until asked again (LIMIT) */
    uint32_t           max_strand;   /* strand items not yet ended; 0 = 4096, at most 1 << 24 */
    gptps_keyed_key_fn key_fn;       /* NULL = by the keyed.key setting ("tag", the default) */
    void              *key_user;
} gptps_keyed_config;

/* What it holds now, and what it has done. */
typedef struct {
    size_t   struct_size;      /* = sizeof(gptps_keyed_stats) */
    uint64_t keys;             /* keys with anything in flight or in line */
    uint64_t running;          /* counted attempts in flight */
    uint64_t strand_items;     /* strand items not yet ended (running or in line) */
    uint64_t admitted;         /* keyed admissions counted */
    uint64_t deferred_limit;   /* DEFERs: the key was at its limit */
    uint64_t deferred_strand;  /* DEFERs: not its strand's head */
    uint64_t overflow;         /* DEFERs: a table was full (see BOUNDED) */
} gptps_keyed_stats;

/* Allocate the tables, register the observer, the constraint and the settings
 * keyed.limit, keyed.key and keyed.recheck_ms on `e`. `cfg` may be NULL (every
 * default). GPTPS_E_INVAL for a NULL `e`/`out`, a short cfg->struct_size or max_strand
 * over 1 << 24; GPTPS_E_NOMEM; or what the engine returned. A setting another module
 * already registered is left to it (a WARN says so): the add-on runs on its config. */
gptps_status gptps_keyed_install(gptps *e, const gptps_keyed_config *cfg, gptps_keyed **out);

/* Submit a strand item of `key` (see STRAND): as gptps_submit_ex, with `opts` (NULL,
 * a gptps_submit_options or the base of a gptps_submit_ext) applied as it would be,
 * except the tag, which is the add-on's. GPTPS_E_INVAL for a NULL `k` or task name, a
 * short opts->struct_size, or GPTPS_SUBMIT_TAG in opts->flags; GPTPS_E_FULL when
 * max_strand strand items have not ended; or whatever gptps_submit_ex returned,
 * and then nothing was submitted and the item takes no place in line. */
gptps_status gptps_keyed_submit(gptps_keyed *k, uint64_t key, const char *task_name,
                                const void *payload, size_t len, const gptps_submit_options *opts,
                                gptps_handle *out_handle);

/* Attempts of `key` in flight now (counted), and strand items of `key` not yet ended
 * (the one running, if any, and those in line). 0 for an unknown key or a NULL `k`. */
uint32_t gptps_keyed_running(gptps_keyed *k, uint64_t key);
uint32_t gptps_keyed_strand_depth(gptps_keyed *k, uint64_t key);

/* The key of a strand item from its tag (an event's or a dead letter's): 1 and *key
 * while the item has not ended, or once it was dead-lettered, else 0. A dead-lettered
 * item's key is kept in the strand entry it used, which is reused last, the oldest
 * first: after D strand items were dead-lettered (re-driven since or not) and with S
 * not yet ended, none is forgotten while D + S is at most max_strand. So give
 * max_strand room for the engine's retained dead letters (limits.max_dead_letters, 1024
 * by default) beside the strand items in line, or drain them often. */
int gptps_keyed_key_of_tag(gptps_keyed *k, uint64_t tag, uint64_t *key);

/* Submit a dead-lettered strand item again, as a new item at the END of its key's line:
 * its payload and the options it had (dl->options; what is left of its start time),
 * under its old key. For a gptps_dead_letter_drain callback:
 *
 *   static void on_dl(const gptps_dead_letter *dl, void *k)
 *   {
 *       if (gptps_keyed_redrive((gptps_keyed *)k, dl, NULL) == GPTPS_E_NOTFOUND)
 *           ...                                  // not a strand item: gptps_submit_ex
 *   }
 *
 * Do not re-drive a strand item with gptps_submit_ex and dl->options, as gptps.h shows
 * for other work: that submits a plain item, in no line, which can run beside the one
 * its key has running. The items that were behind it in line have moved on by now, so
 * a host whose order must survive a failure gives those types retries, not a re-drive.
 * To change an option first (drop a due time that has passed), pass an edited copy of
 * *dl. GPTPS_E_NOTFOUND when dl->tag is no strand item's, or its key is forgotten (see
 * gptps_keyed_key_of_tag); GPTPS_E_INVAL for a NULL `k` or `dl`, or a `dl` from an engine
 * older than ABI 2.12; else as gptps_keyed_submit. */
gptps_status gptps_keyed_redrive(gptps_keyed *k, const gptps_dead_letter *dl, gptps_handle *out_handle);

/* Fill *out (set out->struct_size first; fields past it are left alone). */
gptps_status gptps_keyed_get_stats(gptps_keyed *k, gptps_keyed_stats *out);

/* Free it. Call AFTER gptps_shutdown (see LIFETIME). NULL is a no-op. */
void gptps_keyed_close(gptps_keyed *k);

#ifdef __cplusplus
}
#endif
#endif /* GPTPS_KEYED_H */
