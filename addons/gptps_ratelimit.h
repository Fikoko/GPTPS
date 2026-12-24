/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_ratelimit.h - token-bucket rate limiting at admission (add-on).
 *
 * "At most N starts per period, with bursts of up to B" - per task type, per item
 * tag, for the whole engine, or per a key the host computes. The core has the
 * mechanism (a constraint may DEFER an item for a time); the budget of starts over
 * time is policy, and policy is an add-on's. This is that add-on.
 *
 *   gptps_ratelimit *rl;
 *   gptps_ratelimit_install(e, NULL, &rl);            // setup time; limits nothing yet
 *   gptps_ratelimit_set(rl, "fetch", 10, 1000, 5);    // "fetch": 10 a second, bursts of 5
 *   gptps_ratelimit_set(rl, NULL, 1, 60000, 1);       // every other type: one a minute
 *   ...
 *   gptps_shutdown(e);
 *   gptps_ratelimit_close(rl);                        // AFTER shutdown
 *
 * WHAT IS COUNTED. Each START of a run takes one token: a first attempt, a retry, a
 * service restart, a run after a snooze or a preempt. A token is taken when the item
 * is admitted; an item with no token is answered GPTPS_DEFER with retry_after_ms set
 * to exactly when the next token is due (ms granularity, rounded up), so it waits in
 * the engine's delayed queue - holding no slot, no memory and no resource budget - and
 * comes back the moment it can start. Nothing polls.
 *
 * EXACT. A rule is a whole count over a whole period ("10 per 1000 ms"), and the
 * bucket is kept as GCRA (the "virtual scheduling" form of a token bucket: one
 * theoretical arrival time per key) in integer units of 1/count ms, so 3 per second
 * is 3 per second, not 2.999... Starts over any window of length t never exceed
 * burst + floor(t * count / period). Admissions happen at whole ms, so with a burst
 * of 1 and an interval that is not a whole number of ms, a start a fraction of a ms
 * after its token was due begins the next interval there (3 a second starts 0, 334,
 * 668 ms ...: never early, at most one ms late per token); from a burst of 2 the
 * bucket carries the fraction and the long-run rate is the rule's exactly.
 *   The bound is on the starts as they happen, not on the admissions. A token taken for
 * an item that then does not start is given back. That happens when ANOTHER constraint
 * defers or denies the same item (every constraint is asked, in either install order,
 * and an admit here is not the last word), or when the item is cancelled or ends
 * between admission and its start. The token is held for the item by handle (a
 * "charge") until it STARTS. If the item ends first (FINISHED, FAILED, DEAD_LETTERED,
 * DROPPED with no STARTED before it), the token goes back to its bucket - unless the
 * bucket has been full since it was taken: the refill, capped at the burst, has then
 * already given it back, and giving it back twice would let one start more than the
 * limit. Such a token is forfeited and counted (`forfeited`). When the bucket was within
 * one token of full, the refill has returned a part of it, and the rest goes back; a
 * token taken before the bucket was last there twice is forfeited, the safe side. If
 * the item comes back to admission first, the token goes back in the same way and the
 * item needs one for that moment: tokens are not saved up for items another constraint
 * holds back, so when it lets go - an outage ends, a quota opens - they start at the
 * rule's rate, not all at once. A start later than its admission (MANUAL mode runs one
 * body after another; a worker was slow to pick it up) counts from when it happened, for
 * every admission after it. One made in between, while that start is still to come,
 * cannot know of it, and the two can then start together: when a worker is held up
 * between the two, or a MANUAL host waits before its next gptps_step with an item
 * admitted at the end of the last one (step again while gptps_next_wake_ms says 0).
 *   An item that another constraint holds back does not keep the tokens from the others
 * of its key for long: once it has been held back for an interval (period / count) while
 * another item waits for a token, it is asked again only after an eighth of the time it
 * has been held back so far, at least an interval. So it costs the others a token or
 * more, growing with the logarithm of the wait, and it may start that much later than
 * the other constraint alone would have let it. With many items held back one by one
 * (a deep backlog behind gptps_keyed, say) the starts can stay well under the rule's
 * rate: this constraint cannot see that another one is about to defer. Prefer
 * GPTPS_RATELIMIT_BOOK there: its line gives each item one turn.
 *
 * KEYS (gptps_ratelimit_config.key).
 *   GPTPS_RATELIMIT_KEY_TASK    one bucket per task type (the default).
 *   GPTPS_RATELIMIT_KEY_GLOBAL  one bucket for every item.
 *   GPTPS_RATELIMIT_KEY_TAG     one bucket per item tag (GPTPS_SUBMIT_TAG, ABI 2.12):
 *                               per tenant, per customer, per API key. An untagged
 *                               item has tag 0 and shares bucket 0.
 *   GPTPS_RATELIMIT_KEY_FN      key_fn decides, from the constraint input (task name,
 *                               payload, tag ...); it may also exempt an item.
 * A key with no rule of its own takes the DEFAULT rule (gptps_ratelimit_set with task_name
 * NULL, or the config). A rule with count 0 is "unlimited": its keys take no
 * bucket at all.
 *
 * BOUNDED. Everything is allocated by gptps_ratelimit_install and nothing after, so
 * it also suits a bounded engine. At most max_keys buckets exist at once. A bucket
 * that is full (its key has not been limited for a whole burst) holds nothing a fresh
 * bucket would not, so it is recycled first and that loses nothing. When every bucket
 * is in use and none is full, a new key is OVERFLOW: by default it is deferred until
 * the soonest bucket fills (fail closed: the limit is never exceeded, a new key just
 * waits); with GPTPS_RATELIMIT_FAIL_OPEN it is admitted without a limit instead. Each
 * overflow is counted (gptps_ratelimit_get_stats). At most max_charges tokens are
 * held for items not yet started (an item asked again and waiting without one still
 * counts); past that a token is taken without being held, and
 * is lost if that item then does not start - the safe direction: the limit is kept,
 * a token is wasted - and counted as `untracked` (such an item's start counts from its
 * admission, however late it is, so size max_charges for the items that may be waiting).
 *
 * SETTINGS. The default rule is the "ratelimit.rate" and "ratelimit.burst" settings;
 * a task type's rule (KEY_TASK) is "tasks.<name>.ratelimit.rate" and
 * "tasks.<name>.ratelimit.burst", registered by the first gptps_ratelimit_set for that
 * name. A rate is written "<count>/<period>": "10/s", "5/250ms", "100/2m", "1/h",
 * "3/d" ("0" or "off": unlimited). All of them change live through
 * gptps_settings_set, and take a config file's values like any other setting - a
 * file's value for a setting wins over the one the host passed when the setting is
 * registered. One rate limiter per engine (a second install meets its own settings:
 * GPTPS_E_DUP). A per-task setting goes away with its task type
 * (gptps_unregister_task); the rule stays, and a later gptps_ratelimit_set for that
 * name registers the settings again.
 *
 * COST. An admission is O(L) expected for a task name of L bytes (O(1) for the other
 * keys): one hash lookup for the bucket, one for a held token. An event is one hash
 * lookup. Recycling buckets scans the table, O(max_keys), and only when a new key
 * meets a full table and some bucket can have filled since the last scan, so it is
 * amortised over the keys it frees.
 *   d items deferred on ONE key all come back when the next token is due, and all
 * but the one that takes it are deferred again: O(d) constraint calls per token, so
 * the engine keeps its priority order among them. With GPTPS_RATELIMIT_BOOK the
 * token is instead taken (booked) for the deferred item at the time it will be due,
 * and the item comes back exactly then: O(1) per token. The price is the order: among
 * items waiting on one key, the first deferred is the first served, whatever their
 * priority. The booking says when to come back; whether the item may start then is
 * still the limit's to say. An item asked after its time (the engine was busy, a start
 * before it was late) waits for the next token, or, when that is an interval or more
 * away, goes to the end of the line (`late` counts both), so a line whose slots passed
 * while every worker was busy is spread out again, not started at once.
 *   A booked item that ends before its slot gives its token back only if no
 * later booking was made on that key (it is lost otherwise, and counted as
 * `forfeited`: giving it back could let two later items start inside one interval).
 * A deep backlog on one key is best kept short anyway: a type's max_queued
 * (tasks.<name>.max_queued), gptps_set_task_dispatch_paused, or
 * GPTPS_SUBMIT_NOT_BEFORE to space submissions.
 *
 * THREADS. Thread-safe: the constraint (dispatcher, engine lock held), the observer
 * (any thread, engine lock released), the settings accessors and the calls below all
 * take one mutex of the add-on's, a LEAF - nothing is called while it is held - so it
 * works in MANUAL and THREADED mode alike. Rules may change at any time; a changed
 * rate applies to each bucket from its next use, keeping what it had used up
 * (rounded up to the new unit); an item already deferred, booked or not, comes back at
 * the time it was given - a faster rule does not call it back early, a slower one may
 * then have it wait again.
 *
 * LIFETIME. Install at setup time, while the engine is quiescent, as the seams
 * require. Close AFTER gptps_shutdown: the engine calls into the add-on (and its
 * settings point at it) until it is gone, and gptps_ratelimit_close does not call
 * the engine.
 *
 * Portable: public C99 API plus addon_compat.h's mutex. No core change.
 */
#ifndef GPTPS_RATELIMIT_H
#define GPTPS_RATELIMIT_H

#include "gptps.h"

#ifdef __cplusplus
extern "C" {
#endif

/* gptps_ratelimit_config.key */
#define GPTPS_RATELIMIT_KEY_TASK   0u
#define GPTPS_RATELIMIT_KEY_GLOBAL 1u
#define GPTPS_RATELIMIT_KEY_TAG    2u
#define GPTPS_RATELIMIT_KEY_FN     3u

/* gptps_ratelimit_config.flags */
#define GPTPS_RATELIMIT_FAIL_OPEN  0x1u   /* overflow (no free bucket): admit, unlimited */
#define GPTPS_RATELIMIT_BOOK       0x2u   /* book the next token for a deferred item (COST) */

/* Bounds of a rule. A count over a period, both whole: */
#define GPTPS_RATELIMIT_MAX_COUNT  1000000u    /* tokens per period */
#define GPTPS_RATELIMIT_MAX_PERIOD 86400000u   /* ms: one day */
#define GPTPS_RATELIMIT_MAX_BURST  1000000u

/* KEY_FN: set *key and return 1 to limit the item under that key, or return 0 to
 * exempt it. Runs on the dispatcher with the engine lock held, like any constraint:
 * fast, non-blocking, and it must not call the engine. `in` is borrowed for the call;
 * check in->struct_size before reading a field appended after ABI 2.0. */
typedef int (*gptps_ratelimit_key_fn)(const gptps_constraint_input *in, uint64_t *key, void *user);

typedef struct {
    size_t                 struct_size;   /* = sizeof(gptps_ratelimit_config) */
    unsigned               key;           /* GPTPS_RATELIMIT_KEY_*; default TASK */
    gptps_ratelimit_key_fn key_fn;        /* KEY_FN only */
    void                  *key_user;
    /* The default rule, for keys with no rule of their own; count 0 = unlimited. */
    uint32_t               count;
    uint32_t               period_ms;
    uint32_t               burst;         /* 0 = 1 */
    uint32_t               max_keys;      /* buckets at once; 0 = 1024, at most 1048576 */
    uint32_t               max_rules;     /* rules of own (per name / key); 0 = 64, at most 4096 */
    uint32_t               max_charges;   /* unstarted items it holds tokens for; 0 = 1024, at most 1048576 */
    unsigned               flags;         /* GPTPS_RATELIMIT_FAIL_OPEN | GPTPS_RATELIMIT_BOOK */
} gptps_ratelimit_config;

typedef struct gptps_ratelimit gptps_ratelimit;

/* Register the constraint, the observer and the settings on `e`. `cfg` NULL: one
 * bucket per task type, no rule yet (limits nothing until one is set). GPTPS_E_INVAL
 * for a bad argument (an unknown key, KEY_FN without key_fn, a bound over its
 * maximum, a default rule out of bounds), GPTPS_E_NOMEM, GPTPS_E_DUP if the engine
 * already has the settings (a second rate limiter), or what a registration returned.
 * On failure *out is NULL if nothing was registered; if the settings had been, it is
 * set to a handle that limits nothing, to close after gptps_shutdown like any other
 * (the settings point at it until the engine is gone). */
gptps_status gptps_ratelimit_install(gptps *e, const gptps_ratelimit_config *cfg,
                                     gptps_ratelimit **out);

/* The rule for task type `task_name` (KEY_TASK), or, with NULL, the default rule (any
 * key mode): `count` tokens per `period_ms`, bursts of up to `burst` (0 = 1). count 0
 * = unlimited (period and burst are then ignored). Setting a rule again replaces it.
 * Registers the task's two settings the first time (see SETTINGS); a config file's
 * values for them then apply over these. GPTPS_E_INVAL for a NULL `r`, a name in
 * another key mode, an over-long name or a value out of bounds; GPTPS_E_FULL past
 * max_rules (the rule is not set); otherwise what registering the settings returned -
 * the rule is set either way. */
gptps_status gptps_ratelimit_set(gptps_ratelimit *r, const char *task_name,
                                 uint32_t count, uint32_t period_ms, uint32_t burst);

/* The rule for key `key` (KEY_TAG, KEY_FN). Same values and errors as above; there
 * are no per-key settings (keys are the host's, not the operator's). */
gptps_status gptps_ratelimit_set_key(gptps_ratelimit *r, uint64_t key,
                                     uint32_t count, uint32_t period_ms, uint32_t burst);

typedef struct {
    size_t   struct_size;   /* = sizeof(gptps_ratelimit_stats) */
    uint64_t admitted;      /* admissions it gave a token to (a booked one when its slot comes) */
    uint64_t deferred;      /* GPTPS_DEFER answers for want of a token */
    uint64_t booked;        /* tokens booked for a deferred item (GPTPS_RATELIMIT_BOOK) */
    uint64_t refunded;      /* tokens given back, whole or in part: their item did not start */
    uint64_t forfeited;     /* held tokens not given back: under a later booking (COST),
                             * or already returned by the capped refill (EXACT) */
    uint64_t overflowed;    /* admissions that found no free bucket (BOUNDED) */
    uint64_t untracked;     /* tokens taken without being held (BOUNDED) */
    uint32_t keys;          /* buckets in use now */
    uint32_t charges;       /* unstarted items kept account of now: each holds a token, or gave
                             * it back and waits for another (EXACT) */
    uint64_t late;          /* DEFER answers to a booked item asked after its time, whose token
                             * was not there any more (COST); not in `deferred` */
} gptps_ratelimit_stats;

/* Snapshot the counters. GPTPS_E_INVAL for NULL or a struct_size below this one. */
gptps_status gptps_ratelimit_get_stats(const gptps_ratelimit *r, gptps_ratelimit_stats *out);

/* Free it. Call AFTER gptps_shutdown (see LIFETIME). NULL is a no-op. */
void gptps_ratelimit_close(gptps_ratelimit *r);

#ifdef __cplusplus
}
#endif
#endif /* GPTPS_RATELIMIT_H */
