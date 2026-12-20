/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_orch.h - task orchestration (run-after / fan-in join) as a pure add-on.
 *
 * Built ENTIRELY on the public seams - an observer for terminal events plus
 * gptps_submit - with no core changes. It is the proof that runtime task
 * dependencies are buildable on top of GPTPS rather than baked into the engine:
 * gate a submission on a set of handles, and release it (submit it) once they
 * have all reached a terminal state.
 *
 *   o = gptps_orch_install(e);
 *   gptps_submit(e, "A", ..., &hA);
 *   gptps_submit(e, "B", ..., &hB);
 *   gptps_handle deps[2] = { hA, hB };
 *   gptps_orch_after(o, "C", ..., deps, 2, NULL);   // C runs after A and B finish
 *   ... gptps_shutdown(e); gptps_orch_close(o);      // close AFTER shutdown
 *
 * Contract: deps are engine handles or gate ids (see GRAPHS below); a gate must be
 * created before its deps can terminate OR while the orchestrator is still tracking
 * them (it remembers completed handles for the process lifetime - prune in a
 * long-running host).
 *
 * Memory: a held gate keeps a copy of its task name, payload and dependencies until it
 * is submitted, and frees them then - the orchestrator holds only the gates still
 * waiting, the abandoned ones (see STALLED GATES and gptps_orch_discard_stalled), and
 * for a gate made by gptps_orch_gate a small record while its task runs, so the
 * gates after it learn how it ended. The completed-handle set is the other thing that
 * grows; see gptps_orch_install_ex.
 *
 * Cost: a terminal event costs O(1 + k) expected, k = the gates waiting on that
 * handle (plus the gates whose release is being retried, at most
 * GPTPS_ORCH_RELEASE_ATTEMPTS times each) - not O(every gate held). A gate costs
 * O(d) to create for d dependencies, and pending() / stalled() are O(1).
 *
 * WHAT COUNTS AS "TERMINAL" - and what never gets there:
 *   A dependency is satisfied by the LAST event its handle will ever produce:
 *   FINISHED, DROPPED, DEAD_LETTERED, or FAILED carrying GPTPS_E_CANCELLED.
 *   A plain FAILED is NOT terminal - it is emitted after every failed ATTEMPT, and
 *   the engine then decides retry / drop / dead-letter. A dep that merely retries
 *   must not release your gate, and a FAILED carrying GPTPS_E_TIMEOUT is a failed
 *   attempt like any other.
 *
 *   Two dependency shapes do not reach a terminal state the way a one-shot does,
 *   and each is surprising in a DIFFERENT direction:
 *     - a task type with on_failure = GPTPS_ON_FAILURE_REQUEUE never terminates
 *       while it keeps failing, because it is re-admitted instead of ending, so a
 *       gate on it waits - correctly - until shutdown finally dead-letters it;
 *     - a GPTPS_TASK_SERVICE instance terminates too OFTEN, not too rarely. It is
 *       supervised to stay up, and under the default always-up policy every clean
 *       exit emits a FINISHED before the restart - a handle up for a second can
 *       emit a dozen. A gate on one therefore releases on the FIRST run to end,
 *       which is almost never what "wait for the service" was meant to mean.
 *   Depend on the first only if you will cancel it, which IS terminal. Do not
 *   depend on the second at all unless you want exactly that first-run edge.
 */
#ifndef GPTPS_ORCH_H
#define GPTPS_ORCH_H

#include "gptps.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gptps_orch gptps_orch;

/* Install the orchestrator on an engine (registers one observer). NULL on OOM.
 * Remembers completed handles for the process lifetime; see gptps_orch_install_ex
 * and gptps_orch_prune if that is too much for your host. */
gptps_orch *gptps_orch_install(gptps *e);

/* Install with a ceiling on how many completed handles are remembered.
 * done_cap == 0 is exactly gptps_orch_install.
 *
 * The remembered set exists to answer one question: "had this handle already
 * terminated when gptps_orch_after named it?" Nothing else reads it, so it can be
 * dropped wholesale at any time - the ONLY consequence is that a gate created
 * afterwards which names a handle that finished before the drop will wait forever,
 * which is the same outcome this header already documents for a gate created too
 * late. Past done_cap entries the set is dropped automatically, so memory is
 * bounded and the cost is that contract, applied on a schedule you did not pick.
 *
 * Use it when gates are created promptly after their dependencies are submitted -
 * the normal pattern. If your host creates gates long after the fact, leave it
 * unbounded and call gptps_orch_prune() at a point where YOU know no future gate
 * will name an older handle. */
gptps_orch *gptps_orch_install_ex(gptps *e, size_t done_cap);

/* Forget every remembered completed handle; returns how many were forgotten.
 * Safe at any time - no unreleased gate depends on the set (a dependency present
 * when the gate was created was resolved immediately, and one that terminates later
 * is resolved in the same call that records it). See gptps_orch_install_ex for the
 * one consequence. */
size_t gptps_orch_prune(gptps_orch *o);

/* Submit `task` to run only after EVERY handle in deps[0..ndeps) reaches a
 * terminal state (see WHAT COUNTS AS "TERMINAL" above: finished, dropped,
 * dead-lettered, or cancelled - not a plain failed attempt). If all deps are
 * already terminal, submits immediately and *out (may be NULL) gets the engine
 * handle; otherwise the gate is held and *out is set to 0 (it is submitted later
 * from the observer, so its handle is not returned here; use gptps_orch_gate for a
 * gate later gates can name). ndeps == 0 submits now. A dependency may be a gate id
 * (see GRAPHS below), and is then satisfied when that gate resolves, however.
 * A dependency handle of 0 - which no submit ever returns, but a held gate's
 * *out is - is refused with GPTPS_E_INVAL: nothing would ever release it. */
gptps_status gptps_orch_after(gptps_orch *o, const char *task,
                              const void *payload, size_t len,
                              const gptps_handle *deps, size_t ndeps,
                              gptps_handle *out);

/* gptps_orch_after with gptps_submit_ex's per-item options (NULL: identical to it):
 * priority, failure policy, timeout, and a due time (GPTPS_SUBMIT_DEADLINE). A held
 * gate keeps them until it is released. The due time counts from THIS call, not from
 * the release: it is held as an absolute time and handed over as what is left of it,
 * so work that waited for its dependencies past its due time is submitted due now -
 * where a deadline-first scheduler puts it first, and a shed-late constraint
 * (addons/gptps_sched) may refuse it. A tag (GPTPS_SUBMIT_TAG, ABI 2.12: pass a
 * gptps_submit_ext's &base) is held with the gate and given to the item it releases.
 * A start time (GPTPS_SUBMIT_NOT_BEFORE) applies only to work submitted at once: a
 * held gate's item starts as it is released. GPTPS_E_INVAL for an `opts` smaller than
 * gptps_submit_ex accepts. */
gptps_status gptps_orch_after_ex(gptps_orch *o, const char *task,
                                 const void *payload, size_t len,
                                 const gptps_handle *deps, size_t ndeps,
                                 const gptps_submit_options *opts, gptps_handle *out);

/* Number of gates not yet released: still waiting on a dependency, or waiting on a
 * retry of a submission the engine transiently rejected.
 *
 * This converges to 0 - which is what makes it usable as a drain predicate - as
 * long as every gate keeps the Contract above: each dependency is a handle this
 * engine issued, and the gate was created before it terminated or while it is
 * still remembered. A handle it never issued, or one that finished before the gate
 * and was then forgotten (pruned, dropped by done_cap, or finished before install),
 * is never seen to terminate, so its gate is never released - not even by
 * shutdown. A
 * gate whose dependencies are all terminal is submitted immediately; if the engine
 * rejects that submit transiently (the task type is PAUSED, or the intake queue is
 * full) the gate is retried on each subsequent terminal event, a bounded number of
 * times, and then abandoned. A permanent rejection - an unregistered task name, a
 * cost that can never fit the budget, a cost hook that refuses - ends the gate at
 * once. In both of those cases the task never runs and no event is emitted for it,
 * so do not treat pending() reaching 0 as proof every gated task ran. */
size_t gptps_orch_pending(gptps_orch *o);

/* STALLED GATES.
 *
 * A gate whose dependencies are all satisfied is submitted immediately. That submit
 * can be refused - the task type is paused, the intake queue is full, the name was
 * never registered, the cost can never fit - and the orchestrator will not retry
 * forever (see gptps_orch_pending). A gate it gives up on is ABANDONED: it stops
 * being pending, and its task never ran and never emitted an event. Without these,
 * that outcome is indistinguishable from success and a host has no way to notice.
 *
 * gptps_orch_stalled() counts them. gptps_orch_stalled_at() reports one by index
 * (0..count-1): `buf` receives a COPY of the task name, truncated to `cap`, and
 * *out_last (may be NULL) receives the status the engine last refused it with -
 * GPTPS_E_NOTFOUND for a paused or unregistered type, GPTPS_E_FULL for a full
 * intake, GPTPS_E_BUDGET for a cost that can never fit. GPTPS_E_NOTFOUND is
 * returned for an index past the end. The index is only stable while you hold no
 * other orchestrator call in flight. */
size_t       gptps_orch_stalled(gptps_orch *o);
gptps_status gptps_orch_stalled_at(gptps_orch *o, size_t index,
                                   char *buf, size_t cap, gptps_status *out_last);

/* Re-arm and immediately re-submit every abandoned gate; returns how many were
 * accepted this time. Call it after fixing the condition that caused the refusal -
 * resuming a paused task type, draining the intake queue, registering the missing
 * name. It submits at once rather than waiting for the next terminal event, because
 * on an idle engine there may never be another one. Gates that are refused again
 * are simply abandoned again. */
size_t gptps_orch_retry(gptps_orch *o);

/* Free every abandoned gate - its task name, payload copy and dependencies - without
 * submitting it; returns how many. Abandoned gates are kept, payload and all, until
 * this, gptps_orch_retry submits them, or gptps_orch_close: they are what
 * gptps_orch_stalled_at reports. Call it once you have read them and decided they are
 * not to run. */
size_t gptps_orch_discard_stalled(gptps_orch *o);

/* ==========================================================================
 * GRAPHS: gate ids, trigger rules, data passing (gptps_orch_gate).
 *
 * gptps_orch_after's held gate has no handle until it is released, so a chain
 * A -> B -> C could not be declared up front: C had nothing to name. A gate made by
 * gptps_orch_gate gets an ID at once, and an id is accepted anywhere a dependency
 * handle is - by gptps_orch_gate and by gptps_orch_after(_ex) alike - so a graph of
 * any depth is declared before any of it runs:
 *
 *   gptps_orch_latch(o, &go);                       // a start switch, opened below
 *   spec.task = "A"; spec.deps = &go; spec.ndeps = 1;  gptps_orch_gate(o, &spec, &a);
 *   spec.task = "B"; spec.deps = &a;  spec.ndeps = 1;  gptps_orch_gate(o, &spec, &b);
 *   spec.task = "C"; spec.deps = ab;  spec.ndeps = 2;  gptps_orch_gate(o, &spec, &c);
 *   gptps_orch_open(o, go, GPTPS_OK);               // now A runs, then B, then C
 *
 * An id has GPTPS_ORCH_ID_BIT set, which no engine handle has (the engine numbers
 * items from 1 up), so the two never collide. A gate's dependency on a gate is
 * satisfied when that gate RESOLVES: its task reached its terminal event, it was
 * skipped (its trigger rule can no longer be met), it was cancelled, or its abandoned
 * submit was discarded.
 *
 * Cycles cannot be declared: a dependency must name an id issued BEFORE the gate is
 * made (a later or never-issued id is refused with GPTPS_E_INVAL), so every edge
 * points to an older gate and creation order is a topological order. An id the
 * orchestrator no longer remembers (pruned - see gptps_orch_install_ex) is refused
 * with GPTPS_E_NOTFOUND, rather than held forever as a forgotten handle is.
 * ========================================================================== */

#define GPTPS_ORCH_ID_BIT ((gptps_handle)1 << 63)
#define GPTPS_ORCH_IS_ID(h) ((((gptps_handle)(h)) >> 63) != 0)

/* How a dependency ended, as a trigger rule sees it. */
typedef enum {
    GPTPS_ORCH_SUCCESS = 1,   /* FINISHED; or a latch opened with GPTPS_OK */
    GPTPS_ORCH_FAILED  = 2,   /* DROPPED, DEAD_LETTERED, cancelled; a gate cancelled, whose
                               * combine refused, or whose abandoned submit was discarded;
                               * a latch opened with any other status */
    GPTPS_ORCH_SKIPPED = 3    /* a gate whose trigger rule could not be met: it never ran */
} gptps_orch_outcome;

/* When a gate fires. Every rule decides as early as the outcomes allow - ALL_SUCCESS
 * skips on the first dependency that did not succeed, without waiting for the rest -
 * and a gate that cannot fire is SKIPPED, which its own dependents see as an outcome
 * in turn (that is how a failure propagates down a graph). With no dependencies the
 * ALL_* and NONE_FAILED rules fire at once and the ANY_* rules skip. */
typedef enum {
    GPTPS_ORCH_ALL_DONE    = 0, /* every dep ended, however (gptps_orch_after's rule) */
    GPTPS_ORCH_ALL_SUCCESS = 1, /* every dep succeeded; skipped on the first that did not */
    GPTPS_ORCH_ANY_FAILED  = 2, /* fires on the first FAILED dep; skipped if none failed */
    GPTPS_ORCH_ANY_DONE    = 3, /* fires on the first dep that succeeded or failed;
                                 * skipped if every dep was skipped */
    GPTPS_ORCH_ANY_SUCCESS = 4, /* fires on the first success; skipped if none succeeded */
    GPTPS_ORCH_NONE_FAILED = 5, /* every dep succeeded or was skipped; skipped on a failure */
    GPTPS_ORCH_ALL_FAILED  = 6  /* every dep failed; skipped on the first that did not */
} gptps_orch_trigger;

/* One dependency as the combine callback sees it, in the gate's deps[] order. */
typedef struct {
    gptps_handle       dep;        /* as named in deps[] */
    gptps_orch_outcome outcome;    /* 0 when it has not ended (an ANY_* rule fired first) */
    gptps_status       status;     /* the terminal event's status; GPTPS_OK for a success */
    const void        *result;     /* captured FINISHED result bytes, or NULL */
    size_t             result_len; /* bytes captured: at most the spec's capture_max */
    size_t             full_len;   /* the result's whole length: more than result_len when it
                                    * was cut, or when the copy could not be allocated */
} gptps_orch_parent;

/* Build the released task's payload from its parents' results. Called once, when the
 * gate fires, with the orchestrator's lock HELD: it must not call gptps_orch_*, nor
 * anything that can end an item on this thread (gptps_cancel, gptps_step). It writes
 * at most `cap` bytes to `out` and sets *out_len; the bytes it writes are the payload
 * (the gate's own payload is passed in, to combine with). Any status but GPTPS_OK
 * ends the gate unrun, FAILED with that status, which its dependents see.
 *
 * Only results captured while the gate was waiting are passed: a parent that had
 * already finished when the gate was made shows its outcome and status, with no
 * result. Declare the graph behind a latch (gptps_orch_latch) to capture every one. */
typedef gptps_status (*gptps_orch_combine_fn)(const gptps_orch_parent *parents, size_t nparents,
                                              const void *payload, size_t len,
                                              void *out, size_t cap, size_t *out_len, void *ud);

/* What happened to a gate, for its notify callback. */
typedef enum {
    GPTPS_ORCH_EV_RELEASED = 1,   /* submitted: `handle` is the engine item it became */
    GPTPS_ORCH_EV_RESOLVED = 2    /* ended: `outcome`/`status` as its dependents see them;
                                   * `handle` is its item's, or 0 if it never ran */
} gptps_orch_event_kind;

typedef struct {
    gptps_orch_event_kind kind;
    gptps_handle          id;
    gptps_handle          handle;
    gptps_orch_outcome    outcome;   /* RESOLVED only */
    gptps_status          status;    /* RESOLVED only */
} gptps_orch_note;

/* Called with NO orchestrator lock held, on the thread that caused it: the observer's
 * (an engine thread, which must not wait on the engine - see gptps.h's observer
 * rules) or the caller of the orch function that did. It may call gptps_orch_* and the
 * engine. RELEASED and RESOLVED of one gate are each delivered once; caused on two
 * threads (submitted on one, ended on a worker) they can arrive in either order. */
typedef void (*gptps_orch_notify_fn)(const gptps_orch_note *note, void *ud);

/* Default capture_max when a combine is given and capture_max is 0. */
#define GPTPS_ORCH_CAPTURE_DEFAULT 4096u

typedef struct {
    size_t                      struct_size;  /* = sizeof(gptps_orch_spec) */
    const char                 *task;
    const void                 *payload;
    size_t                      len;
    const gptps_handle         *deps;         /* engine handles and/or gate ids */
    size_t                      ndeps;
    const gptps_submit_options *opts;         /* as gptps_orch_after_ex; NULL for none */
    gptps_orch_trigger          trigger;      /* 0 = GPTPS_ORCH_ALL_DONE */
    /* Data passing. capture_max bounds the bytes kept of EACH parent's result (0 with
     * a combine: GPTPS_ORCH_CAPTURE_DEFAULT; nothing is captured without a combine);
     * combine_cap bounds what the combine may write (0: len + ndeps * capture_max).
     * So a gate holds at most ndeps * capture_max + combine_cap bytes for it. */
    gptps_orch_combine_fn       combine;
    void                       *combine_ud;
    size_t                      capture_max;
    size_t                      combine_cap;
    gptps_orch_notify_fn        notify;       /* NULL for none */
    void                       *notify_ud;
} gptps_orch_spec;

/* Make a gate and give back its id in *out_id (may be NULL). If the trigger rule
 * already fires, the task is submitted now (the RELEASED note carries its handle); if
 * it can never fire, the gate is SKIPPED now. Either way the id is valid and can be
 * named by gates made later. A submit the engine refuses leaves the gate READY or
 * ABANDONED like any other (see STALLED GATES): this still returns GPTPS_OK. The
 * options are held as gptps_orch_after_ex holds them; a start time
 * (GPTPS_SUBMIT_NOT_BEFORE) is never applied - the item starts as it is released. GPTPS_E_INVAL for a bad spec (NULL task, a trigger out of
 * range, a dependency of 0 or an id not yet issued, an `opts` too small);
 * GPTPS_E_NOTFOUND for an id no longer remembered; GPTPS_E_NOMEM. Deps may repeat. */
gptps_status gptps_orch_gate(gptps_orch *o, const gptps_orch_spec *spec, gptps_handle *out_id);

/* A latch: a gate with no task and no dependencies, which resolves when the host
 * opens it - SUCCESS for GPTPS_OK, FAILED with the status for anything else. Use it to
 * declare a whole graph before any of it can start, or as a dependency on something
 * outside the engine (a file arriving, an operator's go-ahead). An unopened latch is
 * counted by gptps_orch_pending, so it must be opened or cancelled for that to reach
 * 0. gptps_orch_open: GPTPS_E_NOTFOUND for an id that is not a waiting latch. */
gptps_status gptps_orch_latch(gptps_orch *o, gptps_handle *out_id);
gptps_status gptps_orch_open(gptps_orch *o, gptps_handle id, gptps_status status);

/* Cancel a gate. One still waiting (or retrying, abandoned, or a latch) resolves at
 * once FAILED with GPTPS_E_CANCELLED, and its dependents react by their rules - an
 * ALL_SUCCESS gate after it is skipped, an ANY_FAILED one fires. One already released
 * is cancelled in the engine (gptps_cancel; this returns what that does), and
 * resolves on its item's terminal event. GPTPS_E_NOTFOUND for a gate that has already
 * resolved, or an id never issued. */
gptps_status gptps_orch_cancel(gptps_orch *o, gptps_handle id);

typedef enum {
    GPTPS_ORCH_GONE      = 0,  /* never issued, or resolved and no longer remembered */
    GPTPS_ORCH_WAITING   = 1,  /* waiting on its dependencies (or, a latch, on the host) */
    GPTPS_ORCH_READY     = 2,  /* fired; its submit was refused transiently and is retried */
    GPTPS_ORCH_ABANDONED = 3,  /* see STALLED GATES */
    GPTPS_ORCH_RUNNING   = 4,  /* submitted; its item has not reached its terminal event */
    GPTPS_ORCH_RESOLVED  = 5   /* ended: *outcome and *status say how */
} gptps_orch_state;

/* Where gate `id` is. Every out pointer may be NULL; *handle is its item's handle once
 * RUNNING (0 otherwise), *outcome / *status are set for RESOLVED. GPTPS_E_INVAL for an
 * id without GPTPS_ORCH_ID_BIT; otherwise GPTPS_OK, with GPTPS_ORCH_GONE for an id it
 * does not know. */
gptps_status gptps_orch_gate_state(gptps_orch *o, gptps_handle id, gptps_orch_state *state,
                                   gptps_handle *handle, gptps_orch_outcome *outcome,
                                   gptps_status *status);

/* Free the orchestrator. Call AFTER gptps_shutdown(e) so no observer fires. Gates
 * still waiting are freed unrun and get no RESOLVED note. */
void gptps_orch_close(gptps_orch *o);

#ifdef __cplusplus
}
#endif
#endif /* GPTPS_ORCH_H */
