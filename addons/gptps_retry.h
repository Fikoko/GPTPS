/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_retry.h - retry rules by exit code, by status, by attempt, with exponential
 * backoff and jitter (add-on).
 *
 * A program's exit code often says whether trying again can help. A vendor's
 * convention might be: 0 ok, 1 a lock or a runtime error (retry), 2 bad input
 * (retrying will not help), 3 the licence server (retry, but much later). An
 * in-process body says the same with the status it returns: GPTPS_E_INVAL (bad input,
 * final), GPTPS_E_IO (an upstream hiccup, back off and retry). The core retries every
 * failure the same way, after a constant retry_backoff_seconds - which failures are
 * worth retrying, and how long to wait, is policy, and policy is an add-on's. This is
 * that add-on.
 *
 *   gptps_retry *r;
 *   gptps_retry_install(e, &r);                          // setup time
 *   gptps_retry_on_exit(r, NULL, 2, GPTPS_RETRY_NEVER);  // any task: 2 is final
 *   gptps_retry_on_exit(r, "mrp", 3, 3600000);           // "mrp": 3 waits an hour
 *   gptps_retry_on_status(r, NULL, GPTPS_E_INVAL, GPTPS_RETRY_NEVER); // any kind: final
 *
 *   gptps_retry_rule x;                                  // "fetch": 100 ms, 200, 400 ...
 *   memset(&x, 0, sizeof x);                             //   up to 30 s, full jitter
 *   x.struct_size = sizeof x; x.task_name = "fetch"; x.match = GPTPS_RETRY_MATCH_ANY;
 *   x.wait_ms = 100; x.multiplier_pct = 200; x.max_wait_ms = 30000;
 *   x.jitter = GPTPS_RETRY_JITTER_FULL;
 *   gptps_retry_set(r, &x);
 *   ...
 *   gptps_shutdown(e);
 *   gptps_retry_close(r);                                // AFTER shutdown
 *
 * HOW. It reads each attempt's FAILED event (observer seam) - its status, its attempt
 * number, and for a GPTPS_EXEC_PROGRAM job the exit.code (ABI 2.7) or start.error (ABI
 * 2.8) measurement - picks the rule that matches, works out a wait, and applies it to
 * that item's NEXT attempt when it comes up for admission (constraint seam):
 *
 *   GPTPS_RETRY_NEVER  the retry is refused: the item is dead-lettered at once with
 *                      GPTPS_E_DENIED - its retries are not spent on work that cannot
 *                      succeed. The dead letter keeps its stderr tail, if the task
 *                      captures one (gptps_task_def.stderr_tail_bytes).
 *   N > 0              the retry waits N ms more, on top of the policy's backoff
 *                      (returned to the engine as a constraint DEFER, so the item
 *                      waits without a slot and without a busy-spin).
 *   0                  retried as the policy says - an explicit "normal", for a task
 *                      that must not follow an all-tasks rule.
 *
 * BACKOFF. A rule's wait may grow with the attempt: the retry after failed attempt k
 * waits wait_ms * (multiplier_pct/100)^(k - s), s being the first attempt the rule
 * applies to, capped at max_wait_ms, then jittered:
 *   GPTPS_RETRY_JITTER_FULL   a uniform draw from [0, w]   - spreads a herd the most;
 *   GPTPS_RETRY_JITTER_EQUAL  w/2 plus a draw from [0, w/2] - never less than half.
 * The draws come from the add-on's own PRNG (splitmix64), seeded by gptps_retry_seed:
 * the same seed and the same sequence of failures give the same waits, so a test or a
 * replay is reproducible. A jittered draw of 0 is "as the policy says".
 *
 * WITH THE CORE'S BACKOFF. The total wait before a retry is the policy's
 * retry_backoff_seconds (the core's delayed queue) PLUS this add-on's wait: the core
 * parks the item first, and this add-on's DEFER starts when it comes up for admission.
 * For the waits above to be the whole story, set the task's retry_backoff_seconds to 0;
 * that also makes a NEVER dead-letter the item on the next dispatcher pass instead of
 * after the policy's backoff. The core's backoff still counts whole seconds and does
 * not grow - this add-on is where growth and jitter live.
 *
 * WHICH RULE. Several rules can match one failure. The order is:
 *   1. a rule for this task type wins over one for every task (task_name NULL) - so one
 *      task can opt out of an all-tasks rule;
 *   2. then the most specific match: an exit code or a start error, then a status, then
 *      GPTPS_RETRY_MATCH_ANY;
 *   3. then, among rules of that kind, the one with the highest from_attempt not above
 *      the failed attempt - so "the first two retries quickly, then never" is two
 *      rules, from_attempt 1 and 3.
 * A failure no rule matches changes nothing, and so does a FAILED / GPTPS_E_CANCELLED,
 * which ends the handle (there is no retry to decide). A program that never started
 * has no exit code; it has start.error, which gptps_retry_on_start_error gives a rule
 * of its own.
 *
 * SETTINGS. The plainest rule - GPTPS_RETRY_MATCH_ANY from the first attempt - is also
 * four settings, so a config file, a dashboard or gptps_settings_set can change it while
 * the engine runs. Install registers them for the rule of every task type (task_name
 * NULL), and the first gptps_retry_set of such a rule for a task type those of its own:
 *   retry.wait_ms          tasks.<name>.retry.wait_ms          -1 = GPTPS_RETRY_NEVER, 0 =
 *                                                              as the policy says
 *   retry.multiplier_pct   tasks.<name>.retry.multiplier_pct   100 (constant) or more
 *   retry.max_wait_ms      tasks.<name>.retry.max_wait_ms      0 = no cap
 *   retry.jitter           tasks.<name>.retry.jitter           "none", "full", "equal"
 * They are the rule, not a layer over it: gptps_retry_set of it changes them, and they
 * stand in WHICH RULE where it does. retry.wait_ms 0, as with no rule set at all, changes
 * nothing. A change applies to the failures after it: a retry waiting already keeps the
 * wait it was given, a refused one stays refused.
 *   A config file's value wins over the host's first gptps_retry_set of that rule, field
 * by field; after that the latest change does. (Installed inside a gptps_settings_hold of
 * the host's, the file's values are such a change, at the let-go.) A task's settings go
 * away with its type (gptps_unregister_task); its rule stays, and a later gptps_retry_set
 * of it registers them again. With two gptps_retry on one engine the first has the
 * settings, per-task ones too; the second runs on the rules the host sets, and a WARN says
 * so.
 *   Not settings: rules by exit code, start error, status or a later from_attempt. What a
 * code means is the program's contract with the host, and their number is open-ended -
 * and since they win over a MATCH_ANY rule of the same task type or of every type, one the
 * operator sets cannot undo a "this is final" set the same way. Nor is the PRNG's seed.
 *
 * It decides only WHEN or WHETHER a retry the policy already allows happens: it
 * never adds one. A task with max_retries = 0 is never retried, whatever its failure;
 * give "retry much later" a max_retries of at least 1.
 *
 * COST. The decisions waiting for their item's retry are kept in a hash table by
 * handle, at most 4096 of them, with their age order beside it for eviction: a FAILED
 * event, an admission and a terminal event each cost O(1) expected, however many items
 * are failing at once. Choosing the rule is O(R) in the number of rules, which is
 * small and set by the host.
 *
 * LIFETIME. Install at setup time, while the engine is quiescent, as the seams
 * require; rules may be added later. Close AFTER gptps_shutdown: the engine calls
 * into the add-on until it is gone, and gptps_retry_close does not call the engine.
 *
 * Portable: public C99 API plus addon_compat.h's mutex. No core change.
 */
#ifndef GPTPS_RETRY_H
#define GPTPS_RETRY_H

#include "gptps.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GPTPS_RETRY_NEVER 0xFFFFFFFFu   /* wait_ms: never retry */

typedef struct gptps_retry gptps_retry;

/* What a rule matches on a FAILED event. */
typedef enum {
    GPTPS_RETRY_MATCH_ANY = 0,  /* every failure (but a FAILED / GPTPS_E_CANCELLED) */
    GPTPS_RETRY_MATCH_STATUS,   /* the event's status is `status` - any exec kind */
    GPTPS_RETRY_MATCH_EXIT,     /* a PROGRAM that exited with `exit_code` */
    GPTPS_RETRY_MATCH_START     /* a PROGRAM that never started (start.error) */
} gptps_retry_match;

/* How a rule's computed wait is spread (see BACKOFF). */
typedef enum {
    GPTPS_RETRY_JITTER_NONE = 0,  /* the wait as computed */
    GPTPS_RETRY_JITTER_FULL,      /* uniform in [0, w] */
    GPTPS_RETRY_JITTER_EQUAL      /* w/2 + uniform in [0, w/2] */
} gptps_retry_jitter;

/* One rule. Zero it, set struct_size, fill what you need: a zeroed rule (with a
 * match) is "constant wait 0, every attempt". struct_size is first so a later field can
 * be appended; a struct shorter than this version's is GPTPS_E_INVAL. */
typedef struct {
    size_t             struct_size;     /* = sizeof(gptps_retry_rule) */
    const char        *task_name;       /* NULL = every task type; copied */
    gptps_retry_match  match;
    gptps_status       status;          /* MATCH_STATUS: not GPTPS_OK, not GPTPS_E_CANCELLED */
    uint32_t           exit_code;       /* MATCH_EXIT */
    uint32_t           from_attempt;    /* applies to failures of this attempt on (0 = 1 =
                                         * every attempt); see WHICH RULE */
    uint32_t           wait_ms;         /* GPTPS_RETRY_NEVER, or the first wait (0 = as
                                         * the policy says) */
    uint32_t           multiplier_pct;  /* growth per further attempt, in percent: 200
                                         * doubles; 0 or 100 = constant, 1..99 invalid */
    uint32_t           max_wait_ms;     /* cap on the grown wait, before jitter; 0 = none
                                         * (it saturates below GPTPS_RETRY_NEVER) */
    gptps_retry_jitter jitter;
} gptps_retry_rule;

/* Register the observer, the constraint and the settings (SETTINGS) on `e`. */
gptps_status gptps_retry_install(gptps *e, gptps_retry **out);

/* Add a rule, or replace the one with the same task_name, match, status or exit_code
 * (as the match reads), and from_attempt. GPTPS_E_INVAL for a NULL argument, a short
 * struct_size, an over-long name (over 128 bytes), an unknown match or jitter, a
 * multiplier of 1..99, or a MATCH_STATUS rule for GPTPS_OK or GPTPS_E_CANCELLED;
 * GPTPS_E_NOMEM when out of memory. A task type's first MATCH_ANY rule from attempt 1
 * registers its settings (SETTINGS), so do not call it after gptps_shutdown, nor from a
 * hook that runs under the engine lock (gptps.h, THREADING). If registering fails - it
 * does in a setting's write accessor, when the type has none yet - the rule holds all
 * the same and a WARN says so. */
gptps_status gptps_retry_set(gptps_retry *r, const gptps_retry_rule *rule);

/* What a retry does after an attempt that exited with `exit_code`, for the task type
 * `task_name` (NULL = every task type): wait_ms as above, constant, every attempt.
 * Setting a rule again replaces it. GPTPS_E_INVAL for a NULL `r` or an over-long name
 * (over 128 bytes), GPTPS_E_NOMEM when out of memory. A gptps_retry_set rule with
 * GPTPS_RETRY_MATCH_EXIT and from_attempt 0. */
gptps_status gptps_retry_on_exit(gptps_retry *r, const char *task_name, uint32_t exit_code,
                                 uint32_t wait_ms);

/* What a retry does after an attempt whose program NEVER STARTED - work_dir missing,
 * program not found: the start.error measurement (ABI 2.8) - for `task_name` (NULL =
 * every type). Usually GPTPS_RETRY_NEVER: a setup mistake does not fix itself. Same
 * rules and precedence as gptps_retry_on_exit. */
gptps_status gptps_retry_on_start_error(gptps_retry *r, const char *task_name, uint32_t wait_ms);

/* What a retry does after an attempt of ANY exec kind - in-process, OOP, program - that
 * failed with `status` (the FAILED event's status: what the body returned,
 * GPTPS_E_TIMEOUT, GPTPS_E_TASK for a program's non-zero exit ...), for `task_name`
 * (NULL = every type): wait_ms as above, constant, every attempt. So an in-process body
 * marks a failure final by returning a status with a NEVER rule. A gptps_retry_set rule
 * with GPTPS_RETRY_MATCH_STATUS and from_attempt 0; the same errors. */
gptps_status gptps_retry_on_status(gptps_retry *r, const char *task_name, gptps_status status,
                                   uint32_t wait_ms);

/* Seed the jitter PRNG. The same seed and the same failures give the same waits; the
 * default (never seeded) is seed 0. Seed from a clock for waits that differ between
 * processes - the point of jitter across a fleet. NULL is a no-op. */
void gptps_retry_seed(gptps_retry *r, uint64_t seed);

/* How many retries it refused, and how many it held back. */
uint64_t gptps_retry_refused(const gptps_retry *r);
uint64_t gptps_retry_delayed(const gptps_retry *r);

/* How many decisions it had to drop because more failed items were waiting for one
 * than it keeps (4096): those items retried as their policy says. Never silent: the
 * first one also logs a WARN. */
uint64_t gptps_retry_forgotten(const gptps_retry *r);

/* Free it. Call AFTER gptps_shutdown (see LIFETIME). NULL is a no-op. */
void gptps_retry_close(gptps_retry *r);

#ifdef __cplusplus
}
#endif
#endif /* GPTPS_RETRY_H */
