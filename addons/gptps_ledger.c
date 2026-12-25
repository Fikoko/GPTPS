/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_ledger.c - a bounded handle -> state table on the observer seam (see
 * gptps_ledger.h).
 *
 * Structure: `cap` rows allocated at install, each on exactly one of three lists -
 * free, live (in the order rows were made) and ended (in the order they ended) - and
 * an open-addressed index from handle to row. The lists ARE the eviction order: the
 * ended list's head is the row that ended longest ago, the live list's head the oldest
 * live one. So making room is O(1), and so is every event, with no allocation after
 * install - a ledger at capacity costs the same per event as an empty one.
 *
 * Lock order: lg->mu is a LEAF. It is never held across a call into the engine
 * (gptps_item_state, gptps_cancel_ex): a cancel can deliver its terminal event on the
 * calling thread, straight back into this observer, and the mutex is not recursive.
 * gptps_task_flags likewise: asked before the lock is taken.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps_ledger.h"
#include "addon_compat.h"   /* portable mutex */

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define LEDGER_DEFAULT_CAP 1024u
#define LEDGER_NIL         0xFFFFFFFFu
/* Handles of rows dropped after they ended but before their QUEUED arrived. QUEUED is
 * emitted by the submitting thread just after it drops the engine lock, so such a
 * handle's QUEUED is at most one emit away: the set only ever holds about as many
 * handles as threads submit at once. 64 covers that; past it the oldest is forgotten
 * and counted in tomb_lost, which makes later unknown QUEUEDs ask the engine instead. */
#define LEDGER_TOMBS       64u

enum { L_FREE = 0, L_LIVE = 1, L_ENDED = 2 };

typedef struct {
    gptps_ledger_entry en;
    uint32_t           prev, next;  /* links on the list `on` names */
    unsigned char      on;          /* L_FREE / L_LIVE / L_ENDED */
    unsigned char      seen_queued; /* its QUEUED has arrived (see LEDGER_TOMBS) */
} row;

typedef struct { uint32_t head, tail; size_t n; } rlist;

struct gptps_ledger {
    gptps        *e;
    apx_mutex     mu;
    row          *rows;
    size_t        cap;
    uint32_t     *idx;              /* row index + 1; 0 = empty slot */
    size_t        mask;             /* idx has mask + 1 slots, a power of two >= 2 * cap */
    rlist         lists[3];         /* by L_* */
    gptps_handle  tomb[LEDGER_TOMBS];
    size_t        ntomb, tomb_w;
    uint64_t      tomb_lost;
    uint64_t      evicted_ended, evicted_live, late_ignored;
};

/* --- lists ---------------------------------------------------------------- */

static void list_unlink(gptps_ledger *lg, uint32_t i)
{
    row *r = &lg->rows[i];
    rlist *l = &lg->lists[r->on];
    if (r->prev != LEDGER_NIL) lg->rows[r->prev].next = r->next; else l->head = r->next;
    if (r->next != LEDGER_NIL) lg->rows[r->next].prev = r->prev; else l->tail = r->prev;
    l->n -= 1;
    r->prev = r->next = LEDGER_NIL;
}

static void list_push(gptps_ledger *lg, uint32_t i, unsigned char on)
{
    row *r = &lg->rows[i];
    rlist *l = &lg->lists[on];
    r->on = on;
    r->next = LEDGER_NIL;
    r->prev = l->tail;
    if (l->tail != LEDGER_NIL) lg->rows[l->tail].next = i; else l->head = i;
    l->tail = i;
    l->n += 1;
}

/* --- the index ------------------------------------------------------------ */

/* Handles are consecutive integers, so the identity would cluster them into one run
 * of the table; a multiplicative mix spreads them over the whole of it. */
static size_t home(const gptps_ledger *lg, gptps_handle h)
{
    uint64_t x = (uint64_t)h * 0x9E3779B97F4A7C15ull;
    return (size_t)(x ^ (x >> 29)) & lg->mask;
}

/* The slot holding h, or the empty slot where it would go (*found = 0). */
static size_t idx_slot(const gptps_ledger *lg, gptps_handle h, int *found)
{
    size_t s = home(lg, h);
    while (lg->idx[s]) {
        if (lg->rows[lg->idx[s] - 1].en.handle == h) { *found = 1; return s; }
        s = (s + 1) & lg->mask;
    }
    *found = 0;
    return s;
}

static row *find_row(gptps_ledger *lg, gptps_handle h)
{
    int found;
    size_t s = idx_slot(lg, h, &found);
    return found ? &lg->rows[lg->idx[s] - 1] : NULL;
}

/* Backward-shift deletion: the entries after the hole that would no longer be
 * reachable from their home slot move up into it. No tombstones, so a ledger that has
 * seen a billion handles probes exactly as far as a fresh one. */
static void idx_remove(gptps_ledger *lg, gptps_handle h)
{
    int found;
    size_t hole = idx_slot(lg, h, &found), s, want;
    if (!found) return;
    s = hole;
    for (;;) {
        s = (s + 1) & lg->mask;
        if (!lg->idx[s]) break;
        want = home(lg, lg->rows[lg->idx[s] - 1].en.handle);
        /* s's entry may fill the hole if its home is not in (hole, s] cyclically */
        if (((s - want) & lg->mask) >= ((s - hole) & lg->mask)) {
            lg->idx[hole] = lg->idx[s];
            hole = s;
        }
    }
    lg->idx[hole] = 0;
}

/* --- rows ----------------------------------------------------------------- */

static int tomb_take(gptps_ledger *lg, gptps_handle h)
{
    size_t i;
    if (!lg->ntomb) return 0;
    for (i = 0; i < LEDGER_TOMBS; ++i)
        if (lg->tomb[i] == h) { lg->tomb[i] = 0; lg->ntomb -= 1; return 1; }
    return 0;
}

static void tomb_put(gptps_ledger *lg, gptps_handle h)
{
    if (lg->tomb[lg->tomb_w]) lg->tomb_lost += 1; else lg->ntomb += 1;
    lg->tomb[lg->tomb_w] = h;
    lg->tomb_w = (lg->tomb_w + 1) % LEDGER_TOMBS;
}

/* A row for h, which the caller has checked is not held. Takes a free row, else the
 * one that ended longest ago, else the oldest live one. Never fails: capacity >= 1. */
static row *new_row(gptps_ledger *lg, gptps_handle h)
{
    uint32_t i;
    int found;
    size_t s;
    row *r;

    if (lg->lists[L_FREE].n) {
        i = lg->lists[L_FREE].head;
    } else if (lg->lists[L_ENDED].n) {
        i = lg->lists[L_ENDED].head;
        lg->evicted_ended += 1;
        /* Its QUEUED is still to come: remember the handle so that QUEUED does not come
         * back as a live row nobody will close. */
        if (!lg->rows[i].seen_queued) tomb_put(lg, lg->rows[i].en.handle);
        idx_remove(lg, lg->rows[i].en.handle);
    } else {
        i = lg->lists[L_LIVE].head;
        lg->evicted_live += 1;
        idx_remove(lg, lg->rows[i].en.handle);
    }
    list_unlink(lg, i);
    r = &lg->rows[i];
    memset(&r->en, 0, sizeof r->en);
    r->en.handle = h;
    r->en.state  = GPTPS_LEDGER_QUEUED;
    r->seen_queued = 0;
    list_push(lg, i, L_LIVE);
    s = idx_slot(lg, h, &found);
    lg->idx[s] = i + 1;
    return r;
}

static void end_row(gptps_ledger *lg, row *r, gptps_ledger_state st, const gptps_event *ev)
{
    /* A handle ends once, so a second end must not rewrite the facts the first one
     * recorded - except after a FINISHED: only a service sees another end then, and that
     * FINISHED ended one run (one ledger_obs could not tell for a service's, its type
     * already draining toward removal). */
    if (r->on == L_ENDED && !(r->en.state == GPTPS_LEDGER_FINISHED && st != GPTPS_LEDGER_FINISHED)) return;
    r->en.state       = st;
    r->en.ended_ms    = ev->ts_ms;
    r->en.last_status = ev->status;
    list_unlink(lg, (uint32_t)(r - lg->rows));
    list_push(lg, (uint32_t)(r - lg->rows), L_ENDED);
}

/* Fields appended to gptps_event after 2.0 are read only when the event is long enough:
 * an event an older binary add-on emits through emit_event is shorter. */
#define EV_HAS(ev, f) ((ev)->struct_size >= offsetof(gptps_event, f) + sizeof((ev)->f))

/* `run_end`: a FINISHED that ends one run of an always-up service, not its handle. */
static void apply(gptps_ledger *lg, row *r, const gptps_event *ev, int run_end)
{
    gptps_ledger_entry *en = &r->en;
    const gptps_measure *m;

    en->updated_ms = ev->ts_ms;
    if (!en->task[0] && ev->task_name) {
        strncpy(en->task, ev->task_name, sizeof en->task - 1);
        en->task[sizeof en->task - 1] = '\0';
    }
    if (EV_HAS(ev, tag) && ev->tag) en->tag = ev->tag;
    /* A run's STARTED says which attempt it is, and a handle's STARTEDs come in order: a
     * requeued item's next cycle, or a service's next run, counts from 1 again. Any
     * other event may be late (a QUEUED after STARTED), so it only raises the number. */
    if (ev->kind == GPTPS_EV_STARTED || ev->attempt > en->attempt) en->attempt = ev->attempt;

    switch (ev->kind) {
    case GPTPS_EV_QUEUED:
        /* Possibly late: it fills in the time, never the state. */
        r->seen_queued = 1;
        if (!en->queued_ms) en->queued_ms = ev->ts_ms;
        break;
    case GPTPS_EV_STARTED:
        /* The one event that may reopen an ended row: a service whose FINISHED could
         * not be told for a run's end. No other handle starts after its end. */
        if (r->on == L_ENDED) {
            list_unlink(lg, (uint32_t)(r - lg->rows));
            list_push(lg, (uint32_t)(r - lg->rows), L_LIVE);
            en->ended_ms = 0;
        }
        en->state = GPTPS_LEDGER_RUNNING;
        en->runs += 1;
        en->started_ms = ev->ts_ms;
        break;
    case GPTPS_EV_PROGRESS:
        if ((m = gptps_event_measure(ev, GPTPS_M_PROGRESS_DONE)) != NULL) en->progress_done = m->value;
        m = gptps_event_measure(ev, GPTPS_M_PROGRESS_TOTAL);
        en->progress_total = m ? m->value : 0;
        if (r->on == L_LIVE) en->state = GPTPS_LEDGER_RUNNING;
        break;
    case GPTPS_EV_FAILED:
        if (ev->status == GPTPS_E_CANCELLED) { end_row(lg, r, GPTPS_LEDGER_CANCELLED, ev); break; }
        if (r->on == L_LIVE) { en->state = GPTPS_LEDGER_WAITING; en->last_status = ev->status; }
        break;
    case GPTPS_EV_RETRIED:
        if (r->on == L_LIVE) en->state = GPTPS_LEDGER_WAITING;
        break;
    case GPTPS_EV_SNOOZED:
        if (r->on == L_LIVE) { en->state = GPTPS_LEDGER_WAITING; en->last_status = ev->status; }
        en->snoozes += 1;
        break;
    case GPTPS_EV_FINISHED:
        if (!run_end) { end_row(lg, r, GPTPS_LEDGER_FINISHED, ev); break; }
        /* It restarts after its backoff, or a stop that lands first gives the handle the
         * FAILED / GPTPS_E_CANCELLED it is still owed: live until then. */
        if (r->on == L_LIVE) { en->state = GPTPS_LEDGER_WAITING; en->last_status = ev->status; }
        break;
    case GPTPS_EV_DEAD_LETTERED: end_row(lg, r, GPTPS_LEDGER_DEAD_LETTERED, ev); break;
    case GPTPS_EV_DROPPED:       end_row(lg, r, GPTPS_LEDGER_DROPPED, ev);       break;
    default: break;
    }
}

static int is_end(const gptps_event *ev)
{
    return ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DEAD_LETTERED
        || ev->kind == GPTPS_EV_DROPPED
        || (ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED);
}

/* Does this FINISHED end one run of a service the engine restarts, rather than the
 * handle? (GPTPS_TASK_SERVICE in gptps.h: always-up unless RETIRE_ON_OK.) */
static int ends_run_only(const gptps_ledger *lg, const gptps_event *ev)
{
    uint64_t fl = 0;
    return ev->kind == GPTPS_EV_FINISHED && ev->task_name
        && gptps_task_flags(lg->e, ev->task_name, &fl) == GPTPS_OK
        && (fl & (GPTPS_TASK_SERVICE | GPTPS_TASK_RETIRE_ON_OK)) == GPTPS_TASK_SERVICE;
}

static void ledger_obs(const gptps_event *ev, void *ud)
{
    gptps_ledger *lg = (gptps_ledger *)ud;
    gptps_item_phase ph;
    row *r;
    int ask = 0, run_end;

    if (ev->kind == GPTPS_EV_SAMPLE || ev->handle == 0) return;
    if (ev->kind > GPTPS_EV_PROGRESS) return;   /* a kind from a later engine: ignore */
    run_end = ends_run_only(lg, ev);

    apx_mutex_lock(&lg->mu);
    r = find_row(lg, ev->handle);
    if (!r) {
        /* Which events may make a row for a handle the ledger does not hold?
         *   - STARTED and an end: always. Neither can arrive after the handle's end
         *     (a service's next STARTED is a real restart), so neither can resurrect.
         *   - QUEUED: the normal way a row is made - unless its handle's end outran it
         *     and that row has since been dropped: the tombs say so, exactly, as long
         *     as none was forgotten; after that, the engine is asked.
         *   - anything else (RETRIED, SNOOZED, a FAILED attempt, PROGRESS) only reaches
         *     an unknown handle after its row was dropped; it may be one delivered
         *     after the cancel that ended the item, so the engine is asked. */
        if (ev->kind == GPTPS_EV_QUEUED) {
            if (tomb_take(lg, ev->handle)) {
                lg->late_ignored += 1;
                apx_mutex_unlock(&lg->mu);
                return;
            }
            ask = lg->tomb_lost != 0;
        } else if (ev->kind != GPTPS_EV_STARTED && !is_end(ev)) {
            ask = 1;
        }
        if (ask) {
            gptps_status st;
            apx_mutex_unlock(&lg->mu);
            st = gptps_item_state(lg->e, ev->handle, &ph, NULL);
            apx_mutex_lock(&lg->mu);
            r = find_row(lg, ev->handle);   /* another event may have made it meanwhile */
            if (!r && (st != GPTPS_OK || ph == GPTPS_ITEM_GONE)) {
                lg->late_ignored += 1;
                if (ev->kind == GPTPS_EV_QUEUED && lg->tomb_lost) lg->tomb_lost -= 1;
                apx_mutex_unlock(&lg->mu);
                return;
            }
        }
        if (!r) r = new_row(lg, ev->handle);
    }
    apply(lg, r, ev, run_end);
    apx_mutex_unlock(&lg->mu);
}

/* --- public --------------------------------------------------------------- */

gptps_status gptps_ledger_install(gptps *e, size_t capacity, gptps_ledger **out)
{
    gptps_ledger *lg;
    size_t i, slots;
    gptps_status st;

    if (out) *out = NULL;
    if (!e || !out) return GPTPS_E_INVAL;
    if (capacity == 0) capacity = LEDGER_DEFAULT_CAP;
    /* Row numbers are 32-bit with one value reserved, and the index needs 2x slots. */
    if (capacity >= LEDGER_NIL / 2 || capacity > ((size_t)-1) / 4 / sizeof(row)) return GPTPS_E_INVAL;

    for (slots = 2; slots < capacity * 2; slots *= 2) {}
    lg = (gptps_ledger *)calloc(1, sizeof *lg);
    if (!lg) return GPTPS_E_NOMEM;
    lg->rows = (row *)calloc(capacity, sizeof *lg->rows);
    lg->idx  = (uint32_t *)calloc(slots, sizeof *lg->idx);
    if (!lg->rows || !lg->idx) { free(lg->rows); free(lg->idx); free(lg); return GPTPS_E_NOMEM; }
    lg->e = e;
    lg->cap = capacity;
    lg->mask = slots - 1;
    for (i = 0; i < 3; ++i) { lg->lists[i].head = lg->lists[i].tail = LEDGER_NIL; lg->lists[i].n = 0; }
    for (i = 0; i < capacity; ++i) list_push(lg, (uint32_t)i, L_FREE);
    apx_mutex_init(&lg->mu);

    st = gptps_register_observer(e, ledger_obs, lg);
    if (st != GPTPS_OK) {
        apx_mutex_destroy(&lg->mu);
        free(lg->rows); free(lg->idx); free(lg);
        return st;
    }
    *out = lg;
    return GPTPS_OK;
}

gptps_status gptps_ledger_get(gptps_ledger *lg, gptps_handle h, gptps_ledger_entry *out)
{
    row *r;
    if (!lg || !out) return GPTPS_E_INVAL;
    apx_mutex_lock(&lg->mu);
    r = h ? find_row(lg, h) : NULL;
    if (r) *out = r->en;
    apx_mutex_unlock(&lg->mu);
    return r ? GPTPS_OK : GPTPS_E_NOTFOUND;
}

gptps_status gptps_ledger_find(gptps_ledger *lg, gptps_ledger_pred pred, void *user_data,
                               gptps_ledger_entry *out, size_t max, size_t *out_total)
{
    static const unsigned char order[2] = { L_LIVE, L_ENDED };
    size_t n = 0, k;
    uint32_t i;

    if (out_total) *out_total = 0;
    if (!lg || (max && !out)) return GPTPS_E_INVAL;
    apx_mutex_lock(&lg->mu);
    for (k = 0; k < 2; ++k)
        for (i = lg->lists[order[k]].head; i != LEDGER_NIL; i = lg->rows[i].next) {
            if (pred && !pred(&lg->rows[i].en, user_data)) continue;
            if (n < max) out[n] = lg->rows[i].en;
            n += 1;
        }
    apx_mutex_unlock(&lg->mu);
    if (out_total) *out_total = n;
    return GPTPS_OK;
}

gptps_status gptps_ledger_cancel_where(gptps_ledger *lg, gptps_ledger_pred pred, void *user_data,
                                       unsigned flags, size_t *out_count)
{
    gptps_handle *hs;
    size_t n = 0, done = 0, k, cap;
    uint32_t i;

    if (out_count) *out_count = 0;
    if (!lg) return GPTPS_E_INVAL;
    /* Chosen under the lock, cancelled outside it: a cancel can deliver its terminal
     * event on this thread, into ledger_obs, which takes the same (non-recursive) lock.
     * The list is allocated here rather than at install because rows can number in the
     * millions while a bulk cancel is rare; sized under the lock, it cannot be short. */
    apx_mutex_lock(&lg->mu);
    cap = lg->lists[L_LIVE].n;
    hs = cap ? (gptps_handle *)malloc(cap * sizeof *hs) : NULL;
    if (cap && !hs) { apx_mutex_unlock(&lg->mu); return GPTPS_E_NOMEM; }
    for (i = lg->lists[L_LIVE].head; i != LEDGER_NIL; i = lg->rows[i].next)
        if (!pred || pred(&lg->rows[i].en, user_data)) hs[n++] = lg->rows[i].en.handle;
    apx_mutex_unlock(&lg->mu);

    for (k = 0; k < n; ++k)
        if (gptps_cancel_ex(lg->e, hs[k], flags) == GPTPS_OK) done += 1;
    free(hs);
    if (out_count) *out_count = done;
    return GPTPS_OK;
}

gptps_status gptps_ledger_stats_get(gptps_ledger *lg, gptps_ledger_stats *out)
{
    if (!lg || !out) return GPTPS_E_INVAL;
    apx_mutex_lock(&lg->mu);
    out->live          = lg->lists[L_LIVE].n;
    out->ended         = lg->lists[L_ENDED].n;
    out->capacity      = lg->cap;
    out->evicted_ended = lg->evicted_ended;
    out->evicted_live  = lg->evicted_live;
    out->late_ignored  = lg->late_ignored;
    apx_mutex_unlock(&lg->mu);
    return GPTPS_OK;
}

const char *gptps_ledger_state_name(gptps_ledger_state s)
{
    switch (s) {
    case GPTPS_LEDGER_QUEUED:        return "queued";
    case GPTPS_LEDGER_RUNNING:       return "running";
    case GPTPS_LEDGER_WAITING:       return "waiting";
    case GPTPS_LEDGER_FINISHED:      return "finished";
    case GPTPS_LEDGER_CANCELLED:     return "cancelled";
    case GPTPS_LEDGER_DEAD_LETTERED: return "dead_lettered";
    case GPTPS_LEDGER_DROPPED:       return "dropped";
    default:                         return "?";
    }
}

void gptps_ledger_close(gptps_ledger *lg)
{
    if (!lg) return;
    /* No gptps_unregister_observer: gptps_shutdown has already freed the engine and the
     * registration with it (the same contract as gptps_await_close). */
    apx_mutex_destroy(&lg->mu);
    free(lg->rows);
    free(lg->idx);
    free(lg);
}
