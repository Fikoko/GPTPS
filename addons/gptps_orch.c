/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_orch.c - run-after / fan-in orchestration (see gptps_orch.h).
 *
 * One observer watches terminal events and remembers how each handle ended. A gate
 * holds a pending submission plus counts of how its dependencies have ended; when its
 * trigger rule fires the gate is released (gptps_submit), and when the rule can no
 * longer fire it is skipped. Both the public calls and the observer take the same
 * lock, in the same order (orch lock -> engine lock, via gptps_submit), so there is no
 * lock inversion; the observer runs with the engine lock released, which the API
 * guarantees. Nothing that can emit a terminal event on the calling thread
 * (gptps_cancel) and no host callback (notify) runs under the orch lock.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps_orch.h"
#include "addon_compat.h"   /* portable mutex */

#include <stddef.h>   /* offsetof: an options struct's appended fields */
#include <stdlib.h>
#include <string.h>

/* ---- submit options held while a gate waits (gptps_orch_after_ex) ----
 * A gate is submitted later than the call that made it, so a due time
 * (GPTPS_SUBMIT_DEADLINE) given as "due in N ms" must not start counting again at
 * release. It is held as an absolute time on the engine's clock (gptps_now_ms) and
 * handed over as what is left of it - 0, "due now", once it has passed - so an item
 * that waited behind its dependencies keeps the due time it was given. */
typedef struct {
    int                  has;
    gptps_submit_options o;
    uint64_t             due;     /* GPTPS_SUBMIT_DEADLINE: when it is due, gptps_now_ms clock */
    uint64_t             tag;     /* GPTPS_SUBMIT_TAG (ABI 2.12; o.flags has it): past what `o`
                                   * holds, so kept beside it and handed over in a gptps_submit_ext */
} held_opts;

#define ORCH_OPTS_MIN_SIZE (offsetof(gptps_submit_options, timeout_ms) + sizeof(uint32_t))

/* 0, or GPTPS_E_INVAL for an options struct smaller than gptps_submit_ex accepts. */
static gptps_status hold_opts(held_opts *h, const gptps_submit_options *in)
{
    size_t n;
    memset(h, 0, sizeof *h);
    if (!in) return GPTPS_OK;
    if (in->struct_size < ORCH_OPTS_MIN_SIZE) return GPTPS_E_INVAL;
    n = in->struct_size < sizeof h->o ? in->struct_size : sizeof h->o;
    memcpy(&h->o, in, n);                     /* an older caller's struct: the rest stays 0 */
    h->o.struct_size = sizeof h->o;
    h->has = 1;
    if ((h->o.flags & GPTPS_SUBMIT_DEADLINE) &&
        in->struct_size >= offsetof(gptps_submit_options, deadline_in_ms) + sizeof in->deadline_in_ms) {
        uint64_t now = gptps_now_ms(NULL);
        h->due = (h->o.deadline_in_ms > UINT64_MAX - now) ? UINT64_MAX : now + h->o.deadline_in_ms;
    } else {
        h->o.flags &= ~(unsigned)GPTPS_SUBMIT_DEADLINE;   /* nothing the caller's struct can back */
    }
    if ((h->o.flags & GPTPS_SUBMIT_TAG) &&
        in->struct_size >= offsetof(gptps_submit_ext, tag) + sizeof(uint64_t))
        h->tag = ((const gptps_submit_ext *)(const void *)in)->tag;
    else
        h->o.flags &= ~(unsigned)GPTPS_SUBMIT_TAG;
    /* A start time is not held: what `o` copies cannot carry its value, so the flag
     * alone would hand the engine a gptps_submit_ext whose not_before_in_ms is 0 - the
     * same "start now" a held gate always had. Cleared so it does not say otherwise. */
    h->o.flags &= ~(unsigned)GPTPS_SUBMIT_NOT_BEFORE;
    return GPTPS_OK;
}

/* The options to submit with now, in *tmp; NULL when there are none. */
static const gptps_submit_options *give_opts(const held_opts *h, gptps_submit_ext *tmp)
{
    if (!h->has) return NULL;
    memset(tmp, 0, sizeof *tmp);
    tmp->base = h->o;
    tmp->base.struct_size = sizeof *tmp;
    tmp->tag = h->tag;
    if (tmp->base.flags & GPTPS_SUBMIT_DEADLINE) {
        uint64_t now = gptps_now_ms(NULL);
        tmp->base.deadline_in_ms = h->due > now ? h->due - now : 0u;
    }
    return &tmp->base;
}

/* How many times a gate whose dependencies are all satisfied may be re-submitted
 * before the orchestrator gives up on it. A retry is not free: each one runs
 * gptps_submit's pre-lock work - a malloc + memcpy of the whole payload - inside an
 * observer callback on the engine's emit path, so an uncapped retry turns one stuck
 * gate into a per-terminal-event tax on the entire engine. The cap is what makes
 * gptps_orch_pending() converge to 0 and the cost bounded.
 *
 * 16 is chosen to ride out a BRIEF pause (the TUI's `a` key, a tasks.<t>.enabled
 * flip) while capping the worst case at 16 payload copies. A type that stays paused
 * longer than sixteen terminal events is a host-level condition the orchestrator
 * cannot paper over, and retrying into it indefinitely only makes it everyone's
 * problem. Note E_NOTFOUND cannot distinguish "paused" from "never registered", so a
 * typo'd task name also costs this many attempts before the gate is abandoned. */
#define GPTPS_ORCH_RELEASE_ATTEMPTS 16

/* ---- the shape of the bookkeeping ----
 *
 * The first version kept every gate in one array and walked all of them, and all
 * their dependencies, on EVERY terminal event - O(gates x deps) per event on the
 * engine's emit path, even for an event no gate cared about. Now it is Kahn's
 * algorithm: a reverse index maps each awaited key (an engine handle, or a gate id) to
 * the list of `waiter`s on it, so an event looks its handle up once and touches only
 * the k gates that name it. A gate carries one waiter per dependency, plus one more -
 * the FORWARD node - linked under its item's handle once it is submitted, so the
 * item's terminal event resolves the gate and, through its id, the gates after it.
 *
 * Gates that fired but whose submit was refused transiently sit on an explicit READY
 * list and are retried there; without the walk over every gate, nothing else would
 * ever look at them again. The list is kept in creation order, which is the order the
 * old walk released gates in, and so the order they reach the engine's FIFO intake. */
typedef struct gate   gate;
typedef struct waiter waiter;
typedef struct note   note;

struct waiter {
    gate        *g;
    waiter      *prev, *next;   /* circular list of every waiter on `key`; the index holds its head */
    uint64_t     key;
    int          linked;
    /* how this dependency ended, once it has (dependency nodes only) */
    int          outcome;       /* gptps_orch_outcome, 0 while it has not */
    gptps_status status;
    void        *cap;           /* captured FINISHED result bytes, only with a combine */
    size_t       cap_len, full_len;
};

/* A note waiting to be delivered once o->mu is released. Allocated with its gate but
 * owned by whoever queues it, because the gate may be freed before delivery. */
struct note {
    note                *next;
    gptps_orch_notify_fn fn;
    void                *ud;
    gptps_orch_note      n;
};

enum { G_WAITING = 1, G_READY, G_ABANDONED, G_RUNNING, G_LATCH };
enum { D_WAIT = 0, D_FIRE, D_SKIP };

struct gate {
    gptps_handle          id;          /* 0: a gptps_orch_after gate, which nothing can name */
    uint64_t              seq;         /* creation order */
    int                   state;       /* G_* */
    int                   trigger;     /* gptps_orch_trigger */
    char                 *task;        /* NULL for a latch */
    void                 *payload;
    size_t                len;
    held_opts             opts;        /* gptps_orch_after_ex's options, due time held absolute */
    size_t                ndeps;
    size_t                remaining;   /* deps not yet ended */
    size_t                n_ok, n_fail, n_skip;
    waiter               *w;           /* ndeps dependency nodes, then the forward node */
    unsigned              attempts;    /* rejected submits so far (see the cap) */
    gptps_status          last_status; /* the engine's last verdict on this gate's submit */
    gptps_handle          handle;      /* its item, once submitted */
    gptps_orch_combine_fn combine;
    void                 *combine_ud;
    size_t                capture_max, combine_cap;
    note                 *n_rel, *n_res;  /* not yet queued; NULL without a notify */
    gate                 *lprev, *lnext;  /* on the READY or the ABANDONED list */
    int                   listed;      /* 0, G_READY or G_ABANDONED: which list */
    gate                 *aprev, *anext;  /* every gate: what close frees */
    gate                 *qnext;       /* on a run's resolve queue */
    int                   r_outcome;   /* what it resolves with, while queued */
    gptps_status          r_status;
    uint64_t              tried;       /* the settle() pass that last tried to submit it */
};

/* An open-addressed map from a non-zero 64-bit key to a pointer: linear probing, load
 * at most 1/2, backward-shift deletion (no tombstones, so a long run of adds and
 * removes cannot fill it), and it shrinks when it is mostly empty so a burst of
 * thousands of gates does not pin its peak size. */
typedef struct {
    uint64_t *k;
    void    **v;
    size_t    n, cap;
} kmap;

struct gptps_orch {
    gptps        *e;
    apx_mutex     mu;
    /* Terminal keys seen so far - engine handles and resolved gate ids - with how each
     * ended, as an OPEN-ADDRESSED SET: dcap is a power of two (or 0), an empty slot
     * holds 0, and key 0 is never stored because the engine numbers items from 1. It
     * was a plain array scanned linearly, which made every terminal event cost O(handles
     * completed so far) - quadratic over a run, paid on the engine's emit path, and paid
     * even by a host that never gates anything.
     *
     * Why not the smaller complement (a high-water mark plus the handles still in
     * flight, as the engine numbers them densely)? Because a trigger rule needs HOW a
     * dependency ended, not only that it did, and the complement forgets exactly that. */
    uint64_t     *done;
    unsigned char *dout;       /* gptps_orch_outcome per slot */
    gptps_status *dst;         /* status per slot */
    size_t        ndone, dcap;
    size_t        done_cap;    /* 0 = remember for the process lifetime (the default) */
    kmap          wait;        /* awaited key -> head of its waiter list */
    kmap          live;        /* gate id -> gate, for every gate made by gptps_orch_gate/latch */
    gate         *ready_h, *ready_t;   /* fired, submit to (re)try; creation order */
    gate         *aband_h, *aband_t;   /* abandoned; creation order (stalled_at counts in it) */
    gate         *all;                 /* every gate */
    size_t        ng;          /* gates held, of every state */
    size_t        npending;    /* WAITING + READY + unopened latches */
    size_t        nstalled;    /* ABANDONED */
    uint64_t      seq;         /* last gate number issued (ids are this | GPTPS_ORCH_ID_BIT) */
    uint64_t      pass;        /* settle() passes, so a gate is tried once per pass */
    int           ready_dirty; /* a gate joined READY during a settle() pass */
};

/* What one locked section owes once it unlocks, and the gates it has resolved but not
 * yet told their dependents about. The queue is what keeps a failure running down a
 * long chain iterative: each skipped gate is queued, not recursed into. */
typedef struct {
    note *nh, *nt;
    gate *qh, *qt;
} orch_run;

static char *dup_str(const char *s) { size_t n = strlen(s) + 1; char *o = (char *)malloc(n); if (o) memcpy(o, s, n); return o; }
static void *dup_mem(const void *s, size_t n) { void *o; if (!n) return NULL; o = malloc(n); if (o) memcpy(o, s, n); return o; }

/* Is this event the LAST one this handle will ever produce?
 *
 * This is the whole correctness of the add-on, and the obvious answer is wrong.
 * GPTPS_EV_FAILED is NOT terminal: execute() emits it after EVERY failed attempt,
 * and only afterwards does the dispatcher decide retry / drop / dead-letter. A gate
 * that counted FAILED released as soon as a dependency FAILED TWICE - so "run C
 * after A and B" would run C while B was still going, merely because A retried.
 * With a single dep it is just as wrong: A fails once, C runs, A then retries and
 * succeeds - C ran before its dependency finished.
 *
 * Derived from the dispatcher's own branches in src/engine.c:
 *   retry              -> EV_RETRIED, then the item runs again
 *   ON_FAILURE_DROP    -> EV_DROPPED        after the attempt's FAILED
 *   ON_FAILURE_DEAD_.. -> EV_DEAD_LETTERED  after the attempt's FAILED
 *   ON_FAILURE_REQUEUE -> re-admitted; NEVER terminal (see the header)
 *   gptps_cancel       -> FAILED/E_CANCELLED, exactly once: emitted by execute() if
 *                         the item ran, or by the dispatcher if it never started
 *   snooze / preempt   -> EV_SNOOZED (ABI 2.12): the run ended, the handle did not
 * A FAILED carrying E_TIMEOUT is therefore not terminal either - a timed-out item
 * still goes through retry and the on_failure policy like any other failure.
 *
 * This is the same predicate tests/test_reconcile.c uses, and the same one
 * durable_queue.c already applies. What that test asserts is exactly one terminal
 * event per ONE-SHOT handle; a REQUEUE item emits none while it keeps failing, and a
 * SERVICE handle emits one per run. The gate below is written to survive both - see
 * the header - so this predicate stays a definition of "terminal", not a promise
 * about how many times it fires for a given handle. */
static int is_terminal(const gptps_event *ev)
{
    if (ev->kind == GPTPS_EV_FINISHED ||
        ev->kind == GPTPS_EV_DROPPED  ||
        ev->kind == GPTPS_EV_DEAD_LETTERED) return 1;
    return ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED;
}

/* Scatter the key before probing. Handles are allocated sequentially, but only a
 * SUBSET of them is ever recorded here (one task type of several, say), and a subset
 * with a stride that shares factors with the table size would pile every entry into
 * the same few slots under an identity hash. Gate ids differ only in their low bits
 * too, and share the top one. */
static uint64_t done_hash(uint64_t x)
{
    x ^= x >> 33;
    x *= (uint64_t)0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x;
}

/* ---- kmap ---- */

static size_t km_find(const kmap *m, uint64_t key)   /* m->cap != 0 */
{
    size_t mask = m->cap - 1;
    size_t i = (size_t)(done_hash(key) & (uint64_t)mask);
    while (m->k[i] && m->k[i] != key) i = (i + 1) & mask;
    return i;
}

static void *km_get(const kmap *m, uint64_t key)
{
    size_t i;
    if (!m->cap) return NULL;
    i = km_find(m, key);
    return m->k[i] == key ? m->v[i] : NULL;
}

/* Rehash into nc slots (a power of two, more than twice n). 0 on OOM, map intact. */
static int km_resize(kmap *m, size_t nc)
{
    kmap t;
    size_t i;
    t.k = (uint64_t *)calloc(nc, sizeof *t.k);
    t.v = (void **)calloc(nc, sizeof *t.v);
    if (!t.k || !t.v) { free(t.k); free(t.v); return 0; }
    t.n = m->n; t.cap = nc;
    for (i = 0; i < m->cap; ++i) {
        if (m->k[i]) {
            size_t j = km_find(&t, m->k[i]);
            t.k[j] = m->k[i]; t.v[j] = m->v[i];
        }
    }
    free(m->k); free(m->v);
    *m = t;
    return 1;
}

/* Room for `extra` more keys without allocating; 0 on OOM. Callers reserve before a
 * multi-key change so it cannot fail half-way through. */
static int km_reserve(kmap *m, size_t extra)
{
    size_t nc = m->cap ? m->cap : 16;
    while ((m->n + extra) * 2 > nc) {
        if (nc > ((size_t)-1) / 4) return 0;
        nc *= 2;
    }
    return nc == m->cap ? 1 : km_resize(m, nc);
}

/* Set key -> v. The caller has reserved room for it. */
static void km_set(kmap *m, uint64_t key, void *v)
{
    size_t i = km_find(m, key);
    if (m->k[i] != key) { m->k[i] = key; m->n += 1; }
    m->v[i] = v;
}

static void km_del(kmap *m, uint64_t key)
{
    size_t mask, i, j;
    if (!m->cap) return;
    mask = m->cap - 1;
    i = km_find(m, key);
    if (m->k[i] != key) return;
    /* Backward shift: pull each later entry of the probe run back into the hole unless
     * its home slot lies cyclically in (i, j], where moving it would hide it. */
    j = i;
    for (;;) {
        size_t h;
        j = (j + 1) & mask;
        if (!m->k[j]) break;
        h = (size_t)(done_hash(m->k[j]) & (uint64_t)mask);
        if (i <= j ? (h <= i || h > j) : (h <= i && h > j)) {
            m->k[i] = m->k[j]; m->v[i] = m->v[j];
            i = j;
        }
    }
    m->k[i] = 0; m->v[i] = NULL;
    m->n -= 1;
    /* Give the peak back once it is mostly unused; a failed shrink keeps the table. */
    if (m->cap > 32 && m->n * 8 < m->cap) (void)km_resize(m, m->cap / 2);
}

static void km_free(kmap *m) { free(m->k); free(m->v); m->k = NULL; m->v = NULL; m->n = m->cap = 0; }

/* ---- the remembered terminal keys ---- */

static size_t orch_prune_locked(gptps_orch *o);   /* defined with the public prune */

static size_t done_slot(const uint64_t *tab, size_t cap, uint64_t h)
{
    size_t mask = cap - 1;
    size_t i = (size_t)(done_hash(h) & (uint64_t)mask);
    while (tab[i] && tab[i] != h) i = (i + 1) & mask;
    return i;
}

/* 1 and how it ended if `key` is remembered as ended, else 0. */
static int done_get(const gptps_orch *o, uint64_t key, int *outcome, gptps_status *st)
{
    size_t i;
    if (!o->dcap || !key) return 0;
    i = done_slot(o->done, o->dcap, key);
    if (o->done[i] != key) return 0;
    if (outcome) *outcome = o->dout[i];
    if (st) *st = o->dst[i];
    return 1;
}

/* Double the table and rehash. Returns 0 on OOM, leaving the old table intact. */
static int done_grow(gptps_orch *o)
{
    size_t nc = o->dcap ? o->dcap * 2 : 32;
    size_t i;
    uint64_t *nt = (uint64_t *)calloc(nc, sizeof *nt);
    unsigned char *no = (unsigned char *)calloc(nc, sizeof *no);
    gptps_status *ns = (gptps_status *)calloc(nc, sizeof *ns);
    if (!nt || !no || !ns) { free(nt); free(no); free(ns); return 0; }
    for (i = 0; i < o->dcap; ++i) {
        if (o->done[i]) {
            size_t j = done_slot(nt, nc, o->done[i]);
            nt[j] = o->done[i]; no[j] = o->dout[i]; ns[j] = o->dst[i];
        }
    }
    free(o->done); free(o->dout); free(o->dst);
    o->done = nt; o->dout = no; o->dst = ns; o->dcap = nc;
    return 1;
}

/* Record a terminal key. Returns 1 if it is NEWLY terminal, 0 if it was already
 * known. Callers advance gates only on a 1, which makes the resolution idempotent:
 * even if a future engine ever emitted two terminal events for one handle, a gate
 * could not be counted twice into an early release. On an allocation failure we
 * cannot remember the key, so we return 1 and let the gates advance - best effort,
 * matching the pre-existing choice to risk a lost hint rather than stall a gate
 * forever. */
static int mark_done(gptps_orch *o, uint64_t h, int outcome, gptps_status st)
{
    size_t i;
    if (!h) return 0;                /* 0 is the table's empty marker; the engine never
                                      * issues it, so refuse to advance a gate on one */
    /* An opt-in ceiling on what we remember (gptps_orch_install_ex). Pruning HERE,
     * before the insert, is what makes the bound real rather than a bound plus one
     * doubling. */
    if (o->done_cap && o->ndone >= o->done_cap) (void)orch_prune_locked(o);
    if (done_get(o, h, NULL, NULL)) return 0;
    /* keep the load factor at 1/2 so probe chains stay short */
    if ((o->ndone + 1) * 2 > o->dcap) {
        if (!done_grow(o)) return 1; /* drop the hint; advance anyway (see above) */
    }
    i = done_slot(o->done, o->dcap, h);
    o->done[i] = h; o->dout[i] = (unsigned char)outcome; o->dst[i] = st;
    o->ndone += 1;
    return 1;
}

/* ---- gates: state, lists, waiters ---- */

static int counts_pending(int st) { return st == G_WAITING || st == G_READY || st == G_LATCH; }

static void set_state(gptps_orch *o, gate *g, int st)
{
    if (counts_pending(g->state)) o->npending -= 1;
    if (g->state == G_ABANDONED)  o->nstalled -= 1;
    g->state = st;
    if (counts_pending(st))       o->npending += 1;
    if (st == G_ABANDONED)        o->nstalled += 1;
}

static void list_remove(gptps_orch *o, gate *g)
{
    gate **h, **t;
    if (!g->listed) return;
    h = g->listed == G_READY ? &o->ready_h : &o->aband_h;
    t = g->listed == G_READY ? &o->ready_t : &o->aband_t;
    if (g->lprev) g->lprev->lnext = g->lnext; else *h = g->lnext;
    if (g->lnext) g->lnext->lprev = g->lprev; else *t = g->lprev;
    g->lprev = g->lnext = NULL;
    g->listed = 0;
}

/* Insert into a list kept in creation order. From the tail: a gate is almost always
 * the newest to join, so this is O(1) but for a retried gate overtaken by younger ones. */
static void list_insert(gptps_orch *o, gate *g, int which)
{
    gate **h = which == G_READY ? &o->ready_h : &o->aband_h;
    gate **t = which == G_READY ? &o->ready_t : &o->aband_t;
    gate *p = *t;
    list_remove(o, g);
    while (p && p->seq > g->seq) p = p->lprev;
    g->lprev = p;
    g->lnext = p ? p->lnext : *h;
    if (g->lnext) g->lnext->lprev = g; else *t = g;
    if (p) p->lnext = g; else *h = g;
    g->listed = which;
    if (which == G_READY) o->ready_dirty = 1;
}

/* Link w under `key`, at the tail so a list stays in creation order. The caller has
 * reserved room in o->wait. */
static void wl_add(gptps_orch *o, waiter *w, uint64_t key)
{
    waiter *h = (waiter *)km_get(&o->wait, key);
    w->key = key; w->linked = 1;
    if (!h) { w->prev = w->next = w; km_set(&o->wait, key, w); return; }
    w->next = h; w->prev = h->prev;
    h->prev->next = w; h->prev = w;
}

static void wl_del(gptps_orch *o, waiter *w)
{
    if (!w->linked) return;
    w->linked = 0;
    if (w->next == w) { km_del(&o->wait, w->key); return; }
    w->prev->next = w->next; w->next->prev = w->prev;
    if (km_get(&o->wait, w->key) == w) km_set(&o->wait, w->key, w->next);
}

static void note_push(orch_run *run, note **slot, gptps_orch_event_kind kind, const gate *g,
                      int outcome, gptps_status st)
{
    note *n = *slot;
    if (!n) return;
    *slot = NULL;                     /* the run owns it now; delivered once */
    n->n.kind = kind; n->n.id = g->id; n->n.handle = g->handle;
    n->n.outcome = (gptps_orch_outcome)outcome; n->n.status = st;
    n->next = NULL;
    if (run->nt) run->nt->next = n; else run->nh = n;
    run->nt = n;
}

/* Deliver a run's notes. Called with o->mu released: a callback may call back in. */
static void run_deliver(orch_run *run)
{
    note *n = run->nh;
    run->nh = run->nt = NULL;
    while (n) {
        note *next = n->next;
        n->fn(&n->n, n->ud);
        free(n);
        n = next;
    }
}

static void gate_free_bits(gate *g)
{
    size_t i;
    for (i = 0; i < g->ndeps; ++i) { free(g->w[i].cap); g->w[i].cap = NULL; }
    free(g->task); free(g->payload);
    g->task = NULL; g->payload = NULL;
}

/* Unlink a gate from everything and free it. */
static void gate_free(gptps_orch *o, gate *g)
{
    size_t i;
    for (i = 0; i <= g->ndeps; ++i) wl_del(o, &g->w[i]);
    list_remove(o, g);
    set_state(o, g, 0);
    if (g->id) km_del(&o->live, g->id);
    if (g->aprev) g->aprev->anext = g->anext; else o->all = g->anext;
    if (g->anext) g->anext->aprev = g->aprev;
    o->ng -= 1;
    gate_free_bits(g);
    free(g->n_rel); free(g->n_res);
    free(g);
}

static void rq_push(orch_run *run, gate *g, int outcome, gptps_status st)
{
    g->r_outcome = outcome; g->r_status = st;
    g->qnext = NULL;
    if (run->qt) run->qt->qnext = g; else run->qh = g;
    run->qt = g;
}

/* What a gate's trigger rule says, given the outcomes so far. Each rule decides as
 * soon as it can - an ALL_SUCCESS gate does not wait out its other deps once one has
 * failed - so a failure crosses a graph in one pass instead of waiting at every level
 * for siblings that no longer matter. */
static int decide(const gate *g)
{
    int all = g->remaining == 0;
    switch (g->trigger) {
    case GPTPS_ORCH_ALL_SUCCESS: if (g->n_fail || g->n_skip) return D_SKIP; return all ? D_FIRE : D_WAIT;
    case GPTPS_ORCH_ANY_FAILED:  if (g->n_fail) return D_FIRE;              return all ? D_SKIP : D_WAIT;
    case GPTPS_ORCH_ANY_DONE:    if (g->n_ok || g->n_fail) return D_FIRE;   return all ? D_SKIP : D_WAIT;
    case GPTPS_ORCH_ANY_SUCCESS: if (g->n_ok) return D_FIRE;                return all ? D_SKIP : D_WAIT;
    case GPTPS_ORCH_NONE_FAILED: if (g->n_fail) return D_SKIP;              return all ? D_FIRE : D_WAIT;
    case GPTPS_ORCH_ALL_FAILED:  if (g->n_ok || g->n_skip) return D_SKIP;   return all ? D_FIRE : D_WAIT;
    default:                     return all ? D_FIRE : D_WAIT;   /* GPTPS_ORCH_ALL_DONE */
    }
}

static void count_outcome(gate *g, int outcome)
{
    g->remaining -= 1;
    if (outcome == GPTPS_ORCH_SUCCESS)      g->n_ok   += 1;
    else if (outcome == GPTPS_ORCH_SKIPPED) g->n_skip += 1;
    else                                    g->n_fail += 1;
}

/* Act on a decision: a gate that fires joins READY, one that cannot is queued to
 * resolve SKIPPED. Either way it stops listening to deps it no longer needs. */
static void apply_decision(gptps_orch *o, orch_run *run, gate *g, int d)
{
    size_t i;
    if (d == D_WAIT) return;
    for (i = 0; i < g->ndeps; ++i) wl_del(o, &g->w[i]);
    if (d == D_FIRE) { set_state(o, g, G_READY); list_insert(o, g, G_READY); }
    else             rq_push(run, g, GPTPS_ORCH_SKIPPED, GPTPS_OK);
}

static void key_resolved(gptps_orch *o, orch_run *run, uint64_t key, int outcome,
                         gptps_status st, const void *res, size_t rlen);

/* Gate g has ended. Remember it under its id (so a gate made later still sees how),
 * tell the host, free it, and tell the gates after it - passing on the result its item
 * finished with, which is what their combine captures. */
static void gate_resolve(gptps_orch *o, orch_run *run, gate *g, int outcome, gptps_status st,
                         const void *res, size_t rlen)
{
    gptps_handle id = g->id;
    if (id) {
        (void)mark_done(o, id, outcome, st);
        note_push(run, &g->n_res, GPTPS_ORCH_EV_RESOLVED, g, outcome, st);
    }
    gate_free(o, g);
    if (id) key_resolved(o, run, id, outcome, st, res, rlen);
}

/* One waiter's key has ended. */
static void waiter_fire(gptps_orch *o, orch_run *run, waiter *w, int outcome, gptps_status st,
                        const void *res, size_t rlen)
{
    gate *g = w->g;
    if (w == &g->w[g->ndeps]) {   /* the forward node: the gate's own item ended */
        gate_resolve(o, run, g, outcome, st, res, rlen);
        return;
    }
    w->outcome = outcome; w->status = st;
    if (outcome == GPTPS_ORCH_SUCCESS && g->capture_max && res && rlen) {
        size_t n = rlen < g->capture_max ? rlen : g->capture_max;
        w->full_len = rlen;
        w->cap = malloc(n);              /* lost on OOM: full_len > cap_len tells combine */
        if (w->cap) { memcpy(w->cap, res, n); w->cap_len = n; }
    }
    count_outcome(g, outcome);
    apply_decision(o, run, g, decide(g));
}

/* Every waiter on `key` hears how it ended, in creation order. The head is re-read
 * after each one because telling a gate can unlink others (a gate that names the same
 * key twice, or decides early) and resolve gates whose own ids have waiters - though
 * never this key's, as a forward node waits on an engine handle and an id's waiters
 * are dependency nodes, so this nests at most two deep. */
static void key_resolved(gptps_orch *o, orch_run *run, uint64_t key, int outcome,
                         gptps_status st, const void *res, size_t rlen)
{
    waiter *w;
    while ((w = (waiter *)km_get(&o->wait, key)) != NULL) {
        wl_del(o, w);
        waiter_fire(o, run, w, outcome, st, res, rlen);
    }
}

static void run_queue(gptps_orch *o, orch_run *run)
{
    while (run->qh) {
        gate *g = run->qh;
        run->qh = g->qnext;
        if (!run->qh) run->qt = NULL;
        gate_resolve(o, run, g, g->r_outcome, g->r_status, NULL, 0);
    }
}

/* Submit a READY gate (caller holds o->mu; gptps_submit takes the engine lock,
 * preserving the orch->engine lock order). Returns 1 if it was submitted, 0 if it
 * stays READY to be retried, -1 if it ended here (abandoned, or its combine refused).
 * Takes the gate off the READY list itself unless it stays.
 *
 * A rejected submit used to mark the gate released anyway, dropping the submission
 * on the floor: the task never ran, no event was emitted, and gptps_orch_pending()
 * fell to 0, so the host could not even observe the loss. Some rejections really are
 * transient - the type is PAUSED (E_NOTFOUND, what the TUI's `a` key and
 * tasks.<t>.enabled do) or the intake is at limits.max_intake_depth (E_FULL) - and
 * those deserve a retry on the next terminal event.
 *
 * But most are NOT transient, and retrying them forever is worse than dropping them.
 * gptps_submit rejects permanently for a cost that can never fit the budget
 * (E_BUDGET, "never-fits: reject at submit"), for a status a task type's cost hook
 * returns, and for a task name that was simply never registered - which is reachable
 * here because gptps_orch_after does not validate the name on the held-gate path, so
 * a typo surfaces only at release time. Holding those forever pins
 * gptps_orch_pending() above 0 (a documented liveness predicate that hosts and
 * tests/test_orch.c drain on) and re-submits the gate on EVERY subsequent terminal
 * event, with no cap - a full payload malloc+memcpy per event, engine-wide.
 *
 * So: retry only the statuses that can plausibly clear, and only a bounded number of
 * times. Anything else ends the gate immediately. Either way the gate always leaves
 * the pending count, so pending() always converges. */
static int release_gate(gptps_orch *o, orch_run *run, gate *g)
{
    gptps_handle h = 0;
    gptps_submit_ext tmp;
    const void *pl = g->payload;
    size_t plen = g->len;
    void *buf = NULL;
    gptps_status st = GPTPS_OK;

    if (g->combine) {
        /* Built at release, not when each parent ends: the rule may fire before every
         * parent has (ANY_*), and the combine sees the set as it stands. The buffer is
         * bounded by combine_cap, and the engine copies the payload at submit, so it
         * lives only for this call. */
        gptps_orch_parent *par = g->ndeps ? (gptps_orch_parent *)calloc(g->ndeps, sizeof *par) : NULL;
        size_t i, outl = 0;
        buf = g->combine_cap ? malloc(g->combine_cap) : NULL;
        if ((g->ndeps && !par) || (g->combine_cap && !buf)) {
            st = GPTPS_E_NOMEM;   /* treated as transient below */
        } else {
            for (i = 0; i < g->ndeps; ++i) {
                par[i].dep        = g->w[i].key;
                par[i].outcome    = (gptps_orch_outcome)g->w[i].outcome;
                par[i].status     = g->w[i].status;
                par[i].result     = g->w[i].cap;
                par[i].result_len = g->w[i].cap_len;
                par[i].full_len   = g->w[i].full_len;
            }
            st = g->combine(par, g->ndeps, g->payload, g->len, buf, g->combine_cap, &outl, g->combine_ud);
            if (st != GPTPS_OK) {
                free(par); free(buf);
                gate_resolve(o, run, g, GPTPS_ORCH_FAILED, st, NULL, 0);
                return -1;
            }
            if (outl > g->combine_cap) outl = g->combine_cap;   /* never past what it was given */
            pl = buf; plen = outl;
        }
        free(par);
    }
    /* A gate others can name must be able to hear its item end: room for the forward
     * node is made BEFORE the submit, so a submitted item can never be left without
     * one (its dependents would wait forever). */
    if (st == GPTPS_OK && g->id && !km_reserve(&o->wait, 1)) st = GPTPS_E_NOMEM;
    if (st == GPTPS_OK)
        st = gptps_submit_ex(o->e, g->task, pl, plen, give_opts(&g->opts, &tmp), &h);
    free(buf);

    g->last_status = st;
    if (st == GPTPS_OK) {
        g->handle = h;
        if (!g->id) { gate_free(o, g); return 1; }   /* gptps_orch_after's: nothing can name it */
        list_remove(o, g);
        set_state(o, g, G_RUNNING);
        gate_free_bits(g);                           /* the engine has its own copy now */
        /* The item may already be running on a worker; its terminal event waits on
         * o->mu, which we hold, so it finds this node. */
        wl_add(o, &g->w[g->ndeps], (uint64_t)h);
        note_push(run, &g->n_rel, GPTPS_ORCH_EV_RELEASED, g, 0, GPTPS_OK);
        return 1;
    }

    /* Transient: a paused type can be resumed, a full intake can drain, and memory
     * can come back. Everything else - E_BUDGET, E_SHUTDOWN, E_INVAL, a cost hook's
     * own status - will say the same thing next time, so stop now. */
    if ((st != GPTPS_E_NOTFOUND && st != GPTPS_E_FULL && st != GPTPS_E_NOMEM) ||
        ++g->attempts >= GPTPS_ORCH_RELEASE_ATTEMPTS) {
        set_state(o, g, G_ABANDONED);
        list_insert(o, g, G_ABANDONED);
        return -1;
    }
    if (g->listed != G_READY) list_insert(o, g, G_READY);
    return 0;
}

/* Bring the orchestrator to rest: resolve what is queued and submit what is READY,
 * until neither produces more. Each READY gate is tried at most once per call;
 * `retry_all` == 0 tries only gates never tried before (a fresh release), so that only
 * a terminal event - as before - spends a retry on a gate the engine refused. A gate
 * that a resolution makes READY during the pass is caught by the next one, so a
 * cascade finishes here instead of waiting for an event an idle engine may never
 * produce. */
static void settle(gptps_orch *o, orch_run *run, int retry_all)
{
    o->pass += 1;
    for (;;) {
        gate *g, *next;
        run_queue(o, run);
        o->ready_dirty = 0;
        for (g = o->ready_h; g; g = next) {
            next = g->lnext;
            if (g->tried == o->pass) continue;
            if (!retry_all && g->attempts) continue;
            g->tried = o->pass;
            (void)release_gate(o, run, g);
            /* a combine that refused resolved a gate here; anything it made READY
             * may sit before `next`, which the dirty flag sends round again */
            if (run->qh) break;
        }
        if (!o->ready_dirty && !run->qh) break;
    }
}

static void orch_obs(const gptps_event *ev, void *ud)
{
    gptps_orch *o = (gptps_orch *)ud;
    orch_run run;
    int outcome;
    /* only terminal events advance dependencies; ignore QUEUED/STARTED/RETRIED and
     * every non-final FAILED (see is_terminal). Returning before taking the lock also
     * means a re-entrant QUEUED - emitted by the gptps_submit in release_gate, while
     * we still hold o->mu - can't deadlock. */
    if (!is_terminal(ev)) return;
    outcome = ev->kind == GPTPS_EV_FINISHED ? GPTPS_ORCH_SUCCESS : GPTPS_ORCH_FAILED;

    memset(&run, 0, sizeof run);
    apx_mutex_lock(&o->mu);
    if (!mark_done(o, ev->handle, outcome, ev->status)) { apx_mutex_unlock(&o->mu); return; }  /* already counted */
    key_resolved(o, &run, ev->handle, outcome, ev->status,
                 ev->kind == GPTPS_EV_FINISHED ? ev->result : NULL,
                 ev->kind == GPTPS_EV_FINISHED ? ev->result_len : 0);
    /* O(1) when nothing is queued or READY: an event no gate names costs a lookup */
    if (run.qh || o->ready_h) settle(o, &run, 1);
    apx_mutex_unlock(&o->mu);
    run_deliver(&run);
}

gptps_orch *gptps_orch_install_ex(gptps *e, size_t done_cap)
{
    gptps_orch *o;
    if (!e) return NULL;
    o = (gptps_orch *)calloc(1, sizeof *o);
    if (!o) return NULL;
    apx_mutex_init(&o->mu);
    o->e = e;
    o->done_cap = done_cap;
    if (gptps_register_observer(e, orch_obs, o) != GPTPS_OK) {
        apx_mutex_destroy(&o->mu); free(o); return NULL;
    }
    return o;
}

gptps_orch *gptps_orch_install(gptps *e) { return gptps_orch_install_ex(e, 0); }

/* Forget every remembered terminal key. Caller holds o->mu.
 *
 * Clearing the WHOLE set is correct, which is not obvious. The set answers exactly
 * one question - "had this key already ended, and how, when a gate named it?" - and
 * it is consulted nowhere else. A gate that is still unresolved cannot have any of
 * its outstanding deps in the set: a dep present at creation time was counted at
 * once, and one that ends later is counted by its waiter in the same call that
 * records it. So no live gate depends on a single entry here; the only thing pruning
 * costs is a FUTURE gate that names a key which ended before the prune - and that
 * gate waits forever (an engine handle, which the orchestrator cannot tell from one
 * still running), or is refused with GPTPS_E_NOTFOUND (a gate id, which it can). */
static size_t orch_prune_locked(gptps_orch *o)
{
    size_t n = o->ndone;
    if (o->done) memset(o->done, 0, o->dcap * sizeof *o->done);
    o->ndone = 0;
    return n;
}

size_t gptps_orch_prune(gptps_orch *o)
{
    size_t n;
    if (!o) return 0;
    apx_mutex_lock(&o->mu);
    n = orch_prune_locked(o);
    apx_mutex_unlock(&o->mu);
    return n;
}

size_t gptps_orch_stalled(gptps_orch *o)
{
    size_t n;
    if (!o) return 0;
    apx_mutex_lock(&o->mu);
    n = o->nstalled;
    apx_mutex_unlock(&o->mu);
    return n;
}

gptps_status gptps_orch_stalled_at(gptps_orch *o, size_t index,
                                   char *buf, size_t cap, gptps_status *out_last)
{
    gate *g;
    size_t n = 0;
    if (!o || !buf || !cap) return GPTPS_E_INVAL;
    apx_mutex_lock(&o->mu);
    for (g = o->aband_h; g; g = g->lnext) {
        if (n++ != index) continue;
        /* copy, never hand out g->task: the gate is freed by gptps_orch_close and
         * the caller has no way to know when */
        {   const char *t = g->task ? g->task : "";
            size_t L = strlen(t);
            if (L >= cap) L = cap - 1;
            memcpy(buf, t, L); buf[L] = '\0';
        }
        if (out_last) *out_last = g->last_status;
        apx_mutex_unlock(&o->mu);
        return GPTPS_OK;
    }
    apx_mutex_unlock(&o->mu);
    return GPTPS_E_NOTFOUND;
}

size_t gptps_orch_retry(gptps_orch *o)
{
    gate *g, *next;
    size_t n = 0;
    orch_run run;
    if (!o) return 0;
    memset(&run, 0, sizeof run);
    apx_mutex_lock(&o->mu);
    for (g = o->aband_h; g; g = next) {
        next = g->lnext;
        /* Re-arm and submit NOW rather than waiting for the next terminal event:
         * the host has just told us the condition changed (it resumed the paused
         * type, or drained the queue), and on an idle engine there may never BE
         * another terminal event to piggyback on. Refused again, it is abandoned
         * again (stays on the list); refused transiently, it is READY again. */
        list_remove(o, g);
        set_state(o, g, G_READY);
        g->attempts = 0;
        if (release_gate(o, &run, g) == 1) ++n;
    }
    settle(o, &run, 0);   /* a combine that refused may have resolved some */
    apx_mutex_unlock(&o->mu);
    run_deliver(&run);
    return n;
}

size_t gptps_orch_discard_stalled(gptps_orch *o)
{
    gate *g;
    size_t n = 0;
    orch_run run;
    if (!o) return 0;
    memset(&run, 0, sizeof run);
    apx_mutex_lock(&o->mu);
    while ((g = o->aband_h) != NULL) {
        ++n;
        /* a gate others can name ends FAILED with the status it was refused with, so
         * they do not wait forever on work that will never run */
        if (g->id) gate_resolve(o, &run, g, GPTPS_ORCH_FAILED, g->last_status, NULL, 0);
        else       gate_free(o, g);
    }
    settle(o, &run, 0);
    apx_mutex_unlock(&o->mu);
    run_deliver(&run);
    return n;
}

/* ---- making gates ---- */

/* Look a dependency up: 1 if it has ended (*outcome, *st say how), 0 if it is to be
 * waited on, or a status refusing it. Caller holds o->mu. */
static int dep_lookup(gptps_orch *o, gptps_handle d, int *outcome, gptps_status *st, gptps_status *err)
{
    if (d == 0) { *err = GPTPS_E_INVAL; return -1; }
    if (GPTPS_ORCH_IS_ID(d)) {
        uint64_t num = (uint64_t)(d & ~GPTPS_ORCH_ID_BIT);
        /* only an id issued before this gate: what makes a cycle impossible to declare */
        if (num == 0 || num > o->seq) { *err = GPTPS_E_INVAL; return -1; }
        if (km_get(&o->live, d)) return 0;
        if (done_get(o, d, outcome, st)) return 1;
        *err = GPTPS_E_NOTFOUND;   /* resolved and forgotten (pruned), or a legacy gate's number */
        return -1;
    }
    return done_get(o, d, outcome, st);
}

/* Make a gate (caller holds o->mu, deps validated as ndeps entries of dep_lookup). The
 * gate starts WAITING with each dependency that has already ended counted in; the
 * caller decides what to do with it. NULL on OOM, nothing changed. */
static gate *gate_new(gptps_orch *o, const char *task, const void *payload, size_t len,
                      const gptps_handle *deps, size_t ndeps, const held_opts *ho,
                      int with_id, int want_notes)
{
    gate *g;
    size_t i;
    if (ndeps > (((size_t)-1) - sizeof *g) / sizeof(waiter) - 1) return NULL;
    /* every key this gate can add to the index, and its id, reserved first so nothing
     * below can fail half-way through linking it */
    if (!km_reserve(&o->wait, ndeps)) return NULL;
    if (with_id && !km_reserve(&o->live, 1)) return NULL;
    /* the gate and its waiters in one block: sizeof(gate) is a multiple of its
     * alignment, which a waiter's (pointers, uint64_t, size_t) does not exceed */
    g = (gate *)calloc(1, sizeof *g + (ndeps + 1) * sizeof(waiter));
    if (!g) return NULL;
    g->w = (waiter *)(void *)(g + 1);
    if (task)  g->task = dup_str(task);
    g->payload = dup_mem(payload, len);
    g->len = len;
    if (want_notes) {
        g->n_rel = (note *)calloc(1, sizeof *g->n_rel);
        g->n_res = (note *)calloc(1, sizeof *g->n_res);
    }
    if ((task && !g->task) || (len && !g->payload) || (want_notes && (!g->n_rel || !g->n_res))) {
        free(g->task); free(g->payload); free(g->n_rel); free(g->n_res); free(g);
        return NULL;
    }
    if (ho) g->opts = *ho;
    g->seq = ++o->seq;
    if (with_id) { g->id = GPTPS_ORCH_ID_BIT | (gptps_handle)g->seq; km_set(&o->live, g->id, g); }
    g->ndeps = ndeps;
    g->remaining = ndeps;
    for (i = 0; i <= ndeps; ++i) g->w[i].g = g;
    for (i = 0; i < ndeps; ++i) {
        int out = 0;
        gptps_status st = GPTPS_OK, err = GPTPS_OK;
        g->w[i].key = deps[i];
        if (dep_lookup(o, deps[i], &out, &st, &err) == 1) {
            g->w[i].outcome = out; g->w[i].status = st;
            count_outcome(g, out);
        } else {
            wl_add(o, &g->w[i], deps[i]);
        }
    }
    g->anext = o->all; if (o->all) o->all->aprev = g; o->all = g;
    o->ng += 1;
    set_state(o, g, G_WAITING);
    return g;
}

static gptps_status check_deps(gptps_orch *o, const gptps_handle *deps, size_t ndeps, size_t *remaining)
{
    size_t i;
    *remaining = 0;
    for (i = 0; i < ndeps; ++i) {
        int out; gptps_status st, err = GPTPS_OK;
        int r = dep_lookup(o, deps[i], &out, &st, &err);
        if (r < 0) return err;
        if (r == 0) *remaining += 1;
    }
    return GPTPS_OK;
}

gptps_status gptps_orch_after(gptps_orch *o, const char *task,
                              const void *payload, size_t len,
                              const gptps_handle *deps, size_t ndeps,
                              gptps_handle *out)
{
    return gptps_orch_after_ex(o, task, payload, len, deps, ndeps, NULL, out);
}

gptps_status gptps_orch_after_ex(gptps_orch *o, const char *task,
                                 const void *payload, size_t len,
                                 const gptps_handle *deps, size_t ndeps,
                                 const gptps_submit_options *opts, gptps_handle *out)
{
    size_t i, remaining;
    held_opts ho;
    gptps_status st;
    if (out) *out = 0;
    if (!o || !task || (ndeps && !deps)) return GPTPS_E_INVAL;
    if (hold_opts(&ho, opts) != GPTPS_OK) return GPTPS_E_INVAL;
    /* 0 is no handle: the engine never issues it, so it never terminates, and a
     * gate on it was held forever - pending() never reached 0. It is exactly what a
     * held gate's *out holds, which makes it an easy value to pass on by mistake. */
    for (i = 0; i < ndeps; ++i) if (deps[i] == 0) return GPTPS_E_INVAL;

    apx_mutex_lock(&o->mu);
    st = check_deps(o, deps, ndeps, &remaining);
    if (st != GPTPS_OK) { apx_mutex_unlock(&o->mu); return st; }

    /* fast path: no deps, or all deps already terminal => submit immediately */
    if (remaining == 0) {
        gptps_handle h = 0;
        st = gptps_submit_ex(o->e, task, payload, len, opts, &h);   /* now: as given */
        apx_mutex_unlock(&o->mu);
        if (st == GPTPS_OK && out) *out = h;
        return st;
    }

    /* hold a gate until the remaining deps finish */
    st = gate_new(o, task, payload, len, deps, ndeps, &ho, 0, 0) ? GPTPS_OK : GPTPS_E_NOMEM;
    apx_mutex_unlock(&o->mu);
    return st;
}

#define ORCH_SPEC_MIN (offsetof(gptps_orch_spec, trigger) + sizeof(gptps_orch_trigger))
#define ORCH_SPEC_HAS(s, f) ((s)->struct_size >= offsetof(gptps_orch_spec, f) + sizeof((s)->f))

gptps_status gptps_orch_gate(gptps_orch *o, const gptps_orch_spec *spec, gptps_handle *out_id)
{
    held_opts ho;
    gptps_status st;
    size_t remaining, capture_max = 0, combine_cap = 0;
    gptps_orch_combine_fn combine = NULL;
    void *combine_ud = NULL;
    gptps_orch_notify_fn notify = NULL;
    void *notify_ud = NULL;
    gptps_handle id;
    orch_run run;
    gate *g;

    if (out_id) *out_id = 0;
    if (!o || !spec || spec->struct_size < ORCH_SPEC_MIN || !spec->task ||
        (spec->ndeps && !spec->deps) || (spec->len && !spec->payload) ||
        (int)spec->trigger < GPTPS_ORCH_ALL_DONE || (int)spec->trigger > GPTPS_ORCH_ALL_FAILED)
        return GPTPS_E_INVAL;
    if (hold_opts(&ho, spec->opts) != GPTPS_OK) return GPTPS_E_INVAL;
    if (ORCH_SPEC_HAS(spec, combine_cap) && spec->combine) {
        combine = spec->combine; combine_ud = spec->combine_ud;
        capture_max = spec->capture_max ? spec->capture_max : GPTPS_ORCH_CAPTURE_DEFAULT;
        combine_cap = spec->combine_cap;
        if (!combine_cap) {
            /* len + ndeps * capture_max, refused rather than wrapped */
            if (spec->ndeps && capture_max > (((size_t)-1) - spec->len) / spec->ndeps) return GPTPS_E_INVAL;
            combine_cap = spec->len + spec->ndeps * capture_max;
        }
    }
    if (ORCH_SPEC_HAS(spec, notify_ud) && spec->notify) { notify = spec->notify; notify_ud = spec->notify_ud; }

    memset(&run, 0, sizeof run);
    apx_mutex_lock(&o->mu);
    st = check_deps(o, spec->deps, spec->ndeps, &remaining);
    if (st != GPTPS_OK) { apx_mutex_unlock(&o->mu); return st; }
    g = gate_new(o, spec->task, spec->payload, spec->len, spec->deps, spec->ndeps, &ho, 1, notify != NULL);
    if (!g) { apx_mutex_unlock(&o->mu); return GPTPS_E_NOMEM; }
    g->trigger = (int)spec->trigger;
    g->combine = combine; g->combine_ud = combine_ud;
    g->capture_max = capture_max; g->combine_cap = combine_cap;
    if (notify) {
        g->n_rel->fn = notify; g->n_rel->ud = notify_ud;
        g->n_res->fn = notify; g->n_res->ud = notify_ud;
    }
    id = g->id;
    apply_decision(o, &run, g, decide(g));
    settle(o, &run, 0);
    apx_mutex_unlock(&o->mu);
    run_deliver(&run);
    if (out_id) *out_id = id;
    return GPTPS_OK;
}

gptps_status gptps_orch_latch(gptps_orch *o, gptps_handle *out_id)
{
    gate *g;
    if (out_id) *out_id = 0;
    if (!o) return GPTPS_E_INVAL;
    apx_mutex_lock(&o->mu);
    g = gate_new(o, NULL, NULL, 0, NULL, 0, NULL, 1, 0);
    if (g) {
        set_state(o, g, G_LATCH);
        if (out_id) *out_id = g->id;
    }
    apx_mutex_unlock(&o->mu);
    return g ? GPTPS_OK : GPTPS_E_NOMEM;
}

gptps_status gptps_orch_open(gptps_orch *o, gptps_handle id, gptps_status status)
{
    gate *g;
    orch_run run;
    if (!o) return GPTPS_E_INVAL;
    memset(&run, 0, sizeof run);
    apx_mutex_lock(&o->mu);
    g = GPTPS_ORCH_IS_ID(id) ? (gate *)km_get(&o->live, id) : NULL;
    if (!g || g->state != G_LATCH) { apx_mutex_unlock(&o->mu); return GPTPS_E_NOTFOUND; }
    gate_resolve(o, &run, g, status == GPTPS_OK ? GPTPS_ORCH_SUCCESS : GPTPS_ORCH_FAILED, status, NULL, 0);
    settle(o, &run, 0);
    apx_mutex_unlock(&o->mu);
    run_deliver(&run);
    return GPTPS_OK;
}

gptps_status gptps_orch_cancel(gptps_orch *o, gptps_handle id)
{
    gate *g;
    orch_run run;
    if (!o) return GPTPS_E_INVAL;
    memset(&run, 0, sizeof run);
    apx_mutex_lock(&o->mu);
    g = GPTPS_ORCH_IS_ID(id) ? (gate *)km_get(&o->live, id) : NULL;
    if (!g) { apx_mutex_unlock(&o->mu); return GPTPS_E_NOTFOUND; }
    if (g->state == G_RUNNING) {
        gptps_handle h = g->handle;
        /* Outside o->mu: a cancel of an item not yet started emits its terminal event
         * on THIS thread, and our observer takes o->mu. The gate resolves there. */
        apx_mutex_unlock(&o->mu);
        return gptps_cancel(o->e, h);
    }
    gate_resolve(o, &run, g, GPTPS_ORCH_FAILED, GPTPS_E_CANCELLED, NULL, 0);
    settle(o, &run, 0);
    apx_mutex_unlock(&o->mu);
    run_deliver(&run);
    return GPTPS_OK;
}

gptps_status gptps_orch_gate_state(gptps_orch *o, gptps_handle id, gptps_orch_state *state,
                                   gptps_handle *handle, gptps_orch_outcome *outcome,
                                   gptps_status *status)
{
    gate *g;
    gptps_orch_state s = GPTPS_ORCH_GONE;
    gptps_handle h = 0;
    int out = 0;
    gptps_status st = GPTPS_OK;
    if (!o || !GPTPS_ORCH_IS_ID(id)) return GPTPS_E_INVAL;
    apx_mutex_lock(&o->mu);
    g = (gate *)km_get(&o->live, id);
    if (g) {
        switch (g->state) {
        case G_READY:     s = GPTPS_ORCH_READY;     break;
        case G_ABANDONED: s = GPTPS_ORCH_ABANDONED; st = g->last_status; break;
        case G_RUNNING:   s = GPTPS_ORCH_RUNNING;   h = g->handle; break;
        default:          s = GPTPS_ORCH_WAITING;   break;
        }
    } else if (done_get(o, id, &out, &st)) {
        s = GPTPS_ORCH_RESOLVED;
    }
    apx_mutex_unlock(&o->mu);
    if (state)   *state = s;
    if (handle)  *handle = h;
    if (outcome) *outcome = (gptps_orch_outcome)out;
    if (status)  *status = st;
    return GPTPS_OK;
}

size_t gptps_orch_pending(gptps_orch *o)
{
    size_t n;
    if (!o) return 0;
    apx_mutex_lock(&o->mu);
    n = o->npending;
    apx_mutex_unlock(&o->mu);
    return n;
}

void gptps_orch_close(gptps_orch *o)
{
    gate *g;
    if (!o) return;
    /* Caller contract: engine already shut down, so no observer fires here. */
    while ((g = o->all) != NULL) {
        o->all = g->anext;
        gate_free_bits(g);
        free(g->n_rel); free(g->n_res);
        free(g);
    }
    km_free(&o->wait); km_free(&o->live);
    free(o->done); free(o->dout); free(o->dst);
    apx_mutex_destroy(&o->mu);
    free(o);
}
