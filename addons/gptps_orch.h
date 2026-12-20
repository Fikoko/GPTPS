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
 * Contract: deps are engine handles; a gate must be created before its deps can
 * terminate OR while the orchestrator is still tracking them (it remembers
 * completed handles for the process lifetime - prune in a long-running host).
 * Deps within one gate must be distinct.
 *
 * Memory: a held gate keeps a copy of its task name, payload and dependencies until it
 * is submitted, and frees them then - the orchestrator holds only the gates still
 * waiting, and the abandoned ones (see STALLED GATES and
 * gptps_orch_discard_stalled). The completed-handle set is the other thing that
 * grows; see gptps_orch_install_ex.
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
 * from the observer, so its handle is not returned here). ndeps == 0 submits now.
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

/* Free the orchestrator. Call AFTER gptps_shutdown(e) so no observer fires. */
void gptps_orch_close(gptps_orch *o);

#ifdef __cplusplus
}
#endif
#endif /* GPTPS_ORCH_H */
