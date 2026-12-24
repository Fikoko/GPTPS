/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_dedup.h - coalescing submit: one item per key at a time (add-on).
 *
 * The core has no notion of "the same work twice": two submits are two items. A
 * constraint hook can refuse the second (gptps_constraint_input carries the handle and
 * payload for exactly that), but a refusal is DENY, and DENY dead-letters with
 * GPTPS_E_DENIED - the duplicate becomes noise in the dead-letter store and a FAILED
 * the submitter never asked for, and the submitter still does not learn which handle
 * is doing the work. This add-on answers at submit time instead:
 *
 *   dd = gptps_dedup_install(e, NULL);               // BEFORE you submit anything
 *   gptps_dedup_submit(dd, "invoice-4711", "render", buf, len, NULL, &h, &how);
 *   // how == GPTPS_DEDUP_NEW:      a new item was submitted, h is its handle
 *   // how == GPTPS_DEDUP_INFLIGHT: an item with this key is queued or running; h is
 *   //                              ITS handle and nothing was submitted
 *   // how == GPTPS_DEDUP_RECENT:   an item with this key ended within the recent
 *   //                              window (recent_ttl_ms); h is the handle it ran under
 *   ... gptps_shutdown(e); gptps_dedup_close(dd);    // close AFTER shutdown
 *
 * A key is free again once its item reaches its terminal event - FINISHED, DROPPED,
 * DEAD_LETTERED, or FAILED with GPTPS_E_CANCELLED, the same predicate
 * tests/test_reconcile.c holds the engine to. A plain FAILED is one attempt and a
 * GPTPS_EV_SNOOZED one run: an item retrying, backing off, requeued, snoozed,
 * preempted or pending keeps its key, because it is still the work the key names.
 *
 * SUBMITTING A KEY AGAIN AS ITS ITEM ENDS
 *   "Reaches" means the event has been delivered HERE, and the engine calls the host's
 *   event callback (gptps_set_event_cb) and every observer registered after this
 *   add-on before it. A host that submits the key again from such a callback, or from a
 *   thread one of them woke (gptps_await_wait), can come first. An item that was
 *   dropped, dead-lettered or cancelled before it ran the engine has already let go of,
 *   so the submit sees that it is gone and makes a new one (with
 *   GPTPS_DEDUP_REMEMBER_FAILED it waits for the event instead, and answers INFLIGHT).
 *   A FINISHED, and the FAILED of an item cancelled while it ran, is delivered while
 *   the engine still holds the item, and nothing tells it from one still running: the
 *   submit would coalesce onto the item that has just ended, and the new work would
 *   never run. So pass the event on first, from the engine's event callback, which runs
 *   before every observer:
 *
 *     static void on_event(const gptps_event *ev, void *ud) {
 *         gptps_dedup_on_event(dd, ev);     // the key is free (or RECENT) from here on
 *         ... gptps_dedup_submit(dd, "sync-42", ...) ...
 *     }
 *
 * TWO KINDS OF KEY, ONE TABLE
 *   gptps_dedup_submit takes a string (at most max_key_len bytes; hash a longer one
 *   yourself) and leaves the item's tag alone. gptps_dedup_submit_tag takes the ABI
 *   2.12 per-item tag as the key, and submits the item WITH that tag
 *   (GPTPS_SUBMIT_TAG), so the key also shows on every event, on the dead letter and
 *   in gptps_ctx_tag. String keys and tag keys never match each other.
 *
 * THE RACE IT CLOSES
 *   In THREADED mode an item can finish before gptps_submit returns its handle, so an
 *   observer that only learns "key -> handle" from the submit's return can see the
 *   terminal event first and not know whose it is - and the key would then stay
 *   "in flight" for ever. The lock is NOT held across gptps_submit (its QUEUED event
 *   runs every observer on the submitting thread, and an observer that called back in
 *   here would deadlock on it). Instead a terminal event for a handle nobody has
 *   claimed yet is kept while a submit is in progress, in a small bounded ring, and
 *   the submit claims it when it returns. If that ring overflowed in the meantime,
 *   the submit asks the engine (gptps_item_state): an item already GONE has ended, so
 *   the key is freed then - with the outcome unknown, so it is not remembered in the
 *   recent window. Either way no key is ever stranded.
 *   While one thread is inside a submit for a key, another submitting the same key
 *   waits for it (it takes microseconds) and then coalesces onto its handle. The wait
 *   is bounded by GPTPS_DEDUP_BUSY_WAIT_MS: past it the call returns GPTPS_E_BUSY -
 *   which in practice only a submit of the same key from inside an event callback of
 *   that very submit can cause (or a `submit` function of yours that blocks that long,
 *   a durable submit's fsync on a very slow disk), and which must not hang the host.
 *
 * BOUNDED MEMORY, AND WHAT HAPPENS WHEN IT RUNS OUT
 *   Everything is allocated by install: max_keys entries (default 1024) and their key
 *   storage, nothing after. When every entry is taken, a NEW key first evicts an
 *   expired recent entry, then the OLDEST recent entry (so the recent window shrinks
 *   under pressure before anything else gives); only when every entry is a key in
 *   flight is the submit refused with GPTPS_E_FULL - nothing is submitted untracked,
 *   since a duplicate admitted silently is exactly what this add-on exists to stop.
 *   A key that is already present never needs an entry, so coalescing always works.
 *
 * THE RECENT WINDOW
 *   recent_ttl_ms > 0 keeps a key for that long after its item ends, so a retried
 *   request within the window is answered GPTPS_DEDUP_RECENT instead of running again
 *   (idempotency for a time, not for ever). By default only a FINISHED item is
 *   remembered - work that failed, was dropped, dead-lettered or cancelled is free to
 *   be submitted again at once; GPTPS_DEDUP_REMEMBER_FAILED remembers every ending.
 *   gptps_dedup_lookup reports how the remembered item ended.
 *
 * SETTINGS
 *   Install registers two settings, so a config file, a dashboard or gptps_settings_set
 *   can change them while the engine runs:
 *     dedup.recent_ttl_ms    the config's; 0 = no recent window. Applies at once to the
 *                            keys in the window too, each counted from when its item
 *                            ended: a longer window keeps them longer, a shorter one lets
 *                            go of those past it, 0 of all. A key whose time was up
 *                            before the change does not come back.
 *     dedup.remember_failed  true / false: GPTPS_DEDUP_REMEMBER_FAILED. Applies to
 *                            items that end after the change; keys remembered stay.
 *   Neither touches a key in flight. A config file's value wins over the config's as the
 *   settings are registered; after that the latest change does. With two gptps_dedup on
 *   one engine the first has the settings; the second runs on its config, and a WARN says
 *   so.
 *   Not settings: max_keys and max_key_len size the tables install allocates once;
 *   `submit` and `clock` are code; the wait for another thread's submit is
 *   GPTPS_DEDUP_BUSY_WAIT_MS, set when this file is compiled.
 *
 * DURABILITY
 *   The table is in memory and does not survive the process. Two hooks make it work
 *   beside addons/gptps_durable_queue: `submit` in the config routes every new submit
 *   through a function of yours (gptps_dq_submit_ex, behind a three-line adapter), and
 *   gptps_dedup_adopt / _adopt_tag put an item that is already in the engine - one
 *   gptps_dq_recover re-submitted after a restart, from its resubmit callback - back
 *   under its key. A key whose item completed before the crash is not remembered
 *   across it: the recent window is not journaled.
 *
 * NOT FOR SERVICES. A GPTPS_TASK_SERVICE handle emits a terminal event per run, so a
 * key would be freed while the instance lives on; gptps_dedup_submit refuses a service
 * type with GPTPS_E_INVAL.
 *
 * Cost: every call is O(1) expected (one hash lookup), plus one gptps_item_state call
 * when the key is in flight, and on the rare path above. One observer; a terminal event
 * is one lookup by handle.
 * Thread-safe; the add-on's lock is a leaf (nothing calls into the engine under it).
 * Portable: public C99 API plus addon_compat.h's mutex/condvar. No core change.
 */
#ifndef GPTPS_DEDUP_H
#define GPTPS_DEDUP_H

#include "gptps.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gptps_dedup gptps_dedup;

/* How long a submit waits for another thread's submit of the same key to return
 * before it gives up with GPTPS_E_BUSY (see THE RACE IT CLOSES). */
#ifndef GPTPS_DEDUP_BUSY_WAIT_MS
#define GPTPS_DEDUP_BUSY_WAIT_MS 1000u
#endif

/* Remember every ending in the recent window, not only FINISHED. */
#define GPTPS_DEDUP_REMEMBER_FAILED 0x1u

/* The submit to route new items through (NULL in the config: gptps_submit_ex on the
 * installed engine). Same contract as gptps_submit_ex, with your user pointer first;
 * the handle it returns must belong to the installed engine. */
typedef gptps_status (*gptps_dedup_submit_fn)(void *user, const char *task_name,
                                              const void *payload, size_t len,
                                              const gptps_submit_options *opts,
                                              gptps_handle *out_handle);

typedef struct {
    size_t   struct_size;      /* = sizeof(gptps_dedup_config) */
    size_t   max_keys;         /* entries, in flight plus recent (0 = 1024) */
    size_t   max_key_len;      /* longest string key, in bytes (0 = 64) */
    uint64_t recent_ttl_ms;    /* keep a key this long after its item ends (0 = not at all) */
    unsigned flags;            /* GPTPS_DEDUP_* */
    gptps_dedup_submit_fn submit;   /* NULL = gptps_submit_ex */
    void    *submit_user;
    /* The clock the recent window runs on, in ms (NULL = gptps_now_ms(NULL), the
     * engine's monotonic clock). For a test, or a host with its own time base. Called
     * with the add-on's lock held, and from the settings under the engine's settings lock
     * as well: it must call neither this add-on nor the settings API. */
    uint64_t (*clock)(void *user);
    void    *clock_user;
} gptps_dedup_config;

typedef enum {
    GPTPS_DEDUP_NEW = 0,       /* submitted now; the handle is the new item's */
    GPTPS_DEDUP_INFLIGHT,      /* an item with the key is in the engine; its handle */
    GPTPS_DEDUP_RECENT         /* an item with the key ended within the window; its handle */
} gptps_dedup_outcome;

typedef struct {
    size_t        struct_size;  /* = sizeof(gptps_dedup_counts) */
    unsigned long submitted;    /* GPTPS_DEDUP_NEW answers */
    unsigned long coalesced;    /* GPTPS_DEDUP_INFLIGHT answers */
    unsigned long recent_hits;  /* GPTPS_DEDUP_RECENT answers */
    unsigned long evicted;      /* recent entries given up early to make room */
    unsigned long full;         /* submits refused with GPTPS_E_FULL */
    unsigned long unknown_end;  /* keys freed by gptps_item_state, outcome unknown */
    size_t        in_flight;    /* keys in flight now */
    size_t        recent;       /* keys in the recent window now (expired ones included
                                 * until something looks at them) */
} gptps_dedup_counts;

/* Install on an engine: one observer; call BEFORE submitting work through it. cfg may
 * be NULL (every default). Returns NULL on bad arguments (struct_size too small), on
 * allocation failure, or if the observer could not be registered. Registers the
 * settings (SETTINGS). */
gptps_dedup *gptps_dedup_install(gptps *e, const gptps_dedup_config *cfg);

/* Tell the add-on of an event before the engine does: call it first in the callback you
 * gave gptps_set_event_cb if you submit a key again when its item ends (see SUBMITTING A
 * KEY AGAIN AS ITS ITEM ENDS). A terminal event frees its item's key now, or moves it to
 * the recent window; any other event, and one for a handle under no key, is ignored,
 * and so is the same event when the engine delivers it. NULL arguments are a no-op. */
void gptps_dedup_on_event(gptps_dedup *dd, const gptps_event *ev);

/* Submit `task_name` under the string `key`, unless an item with that key is in flight
 * or within the recent window - then submit nothing and answer with that item's
 * handle. `opts` as for gptps_submit_ex (NULL for none), passed through unchanged.
 * *out_how (may be NULL) says which of the three happened. Returns GPTPS_OK for all
 * three; otherwise what the submit returned (nothing is tracked then),
 * GPTPS_E_INVAL (NULL argument, empty key, key longer than max_key_len, a service
 * type), GPTPS_E_NOTFOUND (no such type), GPTPS_E_FULL (every entry is a key in
 * flight), or GPTPS_E_BUSY (see GPTPS_DEDUP_BUSY_WAIT_MS). A coalesced call does not
 * look at task_name, payload or opts: the key alone decides. */
gptps_status gptps_dedup_submit(gptps_dedup *dd, const char *key, const char *task_name,
                                const void *payload, size_t len,
                                const gptps_submit_options *opts,
                                gptps_handle *out_handle, gptps_dedup_outcome *out_how);

/* As gptps_dedup_submit, keyed by `tag`, and the new item carries it as its ABI 2.12
 * tag. `opts` may be a gptps_submit_options or the &base of a gptps_submit_ext (a
 * not-before start is kept); a tag it carries is replaced by `tag`. */
gptps_status gptps_dedup_submit_tag(gptps_dedup *dd, uint64_t tag, const char *task_name,
                                    const void *payload, size_t len,
                                    const gptps_submit_options *opts,
                                    gptps_handle *out_handle, gptps_dedup_outcome *out_how);

/* What the table holds for a key: GPTPS_OK with the handle, *out_how (INFLIGHT or
 * RECENT) and, for RECENT, the terminal event's kind and status (*out_kind /
 * *out_status; GPTPS_EV_FINISHED / GPTPS_OK unless GPTPS_DEDUP_REMEMBER_FAILED);
 * GPTPS_E_NOTFOUND if the key is free. Any out-pointer may be NULL. */
gptps_status gptps_dedup_lookup(gptps_dedup *dd, const char *key, gptps_handle *out_handle,
                                gptps_dedup_outcome *out_how, gptps_event_kind *out_kind,
                                gptps_status *out_status);
gptps_status gptps_dedup_lookup_tag(gptps_dedup *dd, uint64_t tag, gptps_handle *out_handle,
                                    gptps_dedup_outcome *out_how, gptps_event_kind *out_kind,
                                    gptps_status *out_status);

/* Free a key now: a recent one leaves the window, an in-flight one stops being
 * tracked (its item runs on; the next submit of the key makes a new one - use it
 * after gptps_cancel only if you will not wait for the cancel's terminal event).
 * GPTPS_E_NOTFOUND if the key was free, GPTPS_E_BUSY while a submit of it has not
 * returned yet. */
gptps_status gptps_dedup_forget(gptps_dedup *dd, const char *key);
gptps_status gptps_dedup_forget_tag(gptps_dedup *dd, uint64_t tag);

/* Put an item that is already in the engine under a key - one gptps_dq_recover
 * re-submitted, from its resubmit callback, or one you submitted yourself. GPTPS_OK;
 * GPTPS_E_DUP if the key is taken (by another handle - the same handle again is
 * GPTPS_OK); GPTPS_E_FULL as for a submit. If the item has already ended,
 * GPTPS_E_NOTFOUND: it is not adopted (unless its terminal event arrived after the
 * entry was linked, in which case the key is remembered like any other ending). */
gptps_status gptps_dedup_adopt(gptps_dedup *dd, const char *key, gptps_handle h);
gptps_status gptps_dedup_adopt_tag(gptps_dedup *dd, uint64_t tag, gptps_handle h);

/* A snapshot of the counters. GPTPS_E_INVAL if out is NULL or its struct_size is
 * below sizeof(gptps_dedup_counts). */
gptps_status gptps_dedup_get_counts(gptps_dedup *dd, gptps_dedup_counts *out);

/* Free. Call AFTER gptps_shutdown, as with the other observer add-ons: the engine's
 * free takes the observer registration with it, and no thread may still be inside a
 * gptps_dedup_* call. */
void gptps_dedup_close(gptps_dedup *dd);

#ifdef __cplusplus
}
#endif

#endif /* GPTPS_DEDUP_H */
