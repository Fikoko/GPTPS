/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_balance.c - late-binding router above gptps_pool.
 *
 * Structure: one lock, one priority heap (the router queue), one hash table from
 * balance handle to item, and per shard an observer plus a hash table from that
 * shard's engine handle to item. Dispatch runs under the lock and hands the head of
 * the heap to the least-loaded shard with room, repeating until no shard has room or
 * the heap is empty. It is called from submit (new work) and from the observers
 * (room freed).
 *
 * Room. A shard's depth bounds what occupies it: running, or waiting in its queue. Two
 * kinds of item it holds do neither, and once filled every place for as long as they
 * lasted, leaving an idle shard with work queued here:
 *   - one that SNOOZED, or FAILED and has a backoff to wait out, is parked until its
 *     time comes. Its event says so, and its next
 *     STARTED that it is back; in between only the shard knows whether it still sleeps
 *     or is due and waiting, so the shard's own count of ready items bounds what is
 *     handed over beside parked ones: short snoozes cannot pile the backlog up there.
 *   - one that PENDS (gptps_complete_later) has no event for it. The shard's count of
 *     them is read when it matters: work queued here, a shard with no other room, and
 *     something just happened there or a submit came.
 * Both counts are one O(1) gptps_engine_counts, and a shard that is neither full nor
 * holds such items is never asked. A failed attempt's item is parked like a snoozed one:
 * it waits out its backoff (a retry's or a requeue's), a gptps_retry delay on top, and
 * its next STARTED says that it is back - or its terminal event follows at once. With
 * retry_backoff_seconds 0, the default, it is due again at once, and a preempted item
 * queues again at once: both keep their place. Parked, such failures let a shard hold up
 * to three times its depth for as long as they lasted, and work stay bound behind a
 * retry there while another shard had nothing to do.
 *
 * The one subtle rule: gptps_submit emits the engine's QUEUED event synchronously on
 * the CALLING thread, and dispatch calls gptps_submit while holding this module's
 * lock. So the observer must ignore QUEUED before it takes the lock - which is fine,
 * because this module emits its own QUEUED at balance_submit time, when the item was
 * actually queued (here). Every other engine event comes from a shard's worker or
 * dispatcher thread and simply waits for the lock. Host callbacks always run with the
 * lock released.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps_balance.h"
#include "addon_compat.h"   /* portable mutex */

#include <stddef.h>   /* offsetof: the appended fields of caller structs */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

enum { IT_QUEUED = 1, IT_DISPATCHED = 2 };

typedef struct bitem {
    gptps_balance_handle bh;
    uint32_t     state;
    size_t       shard;
    gptps_handle eh;
    int32_t      prio;
    uint64_t     kdue;        /* router order: the due time under BY_DEADLINE (UINT64_MAX for
                               * none), else 0 for every item, so it never decides */
    uint64_t     seq;
    size_t       hi;          /* its index in the router heap while IT_QUEUED, so a cancel
                               * takes it out in O(log n) rather than leaving it there */
    int          has_o;       /* gptps_balance_submit_opts: options for the shard */
    gptps_submit_options o;   /* ... as given, except a due time, held in `due` */
    uint64_t     due;         /* GPTPS_SUBMIT_DEADLINE: absolute, gptps_now_ms clock */
    uint64_t     tag;         /* GPTPS_SUBMIT_TAG (o.flags has it): the shard's item gets it, and
                               * this module's own events carry it */
    unsigned char running;    /* its STARTED came, the end of that attempt has not */
    unsigned char parked;     /* it snoozed or failed, and has not started again */
    unsigned char backoff;    /* its retry_backoff_seconds is not 0 (observe) */
    char        *task;
    void        *payload;
    size_t       len;
    struct bitem *next;       /* for the deferred-emit lists */
    gptps_status  fail;       /* status for a deferred terminal event */
} bitem;

/* ---- u64 -> item hash (open addressing, backward-shift delete) ----
 * Grows past three quarters full and SHRINKS below one eighth (to half its size, so
 * a quarter full: no resize can follow straight after another), down to 64 slots. It
 * used to only grow, so one burst of queued or in-flight work kept its peak-sized
 * tables for the balancer's life; space is now O(current), amortized O(1) per op. */
typedef struct { uint64_t key; bitem *val; } hslot;
typedef struct { hslot *tab; size_t cap, n; } hmap;

static size_t hh(uint64_t x, size_t cap)
{ x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; return (size_t)x & (cap - 1); }
static bitem *hm_get(hmap *m, uint64_t k)
{
    size_t i;
    if (!m->cap) return NULL;
    for (i = hh(k, m->cap); ; i = (i + 1) & (m->cap - 1)) {
        if (m->tab[i].key == k) return m->tab[i].val;
        if (m->tab[i].key == 0) return NULL;
    }
}
#define HM_MIN 64u
static int hm_resize(hmap *m, size_t nc)
{
    size_t i;
    hslot *nt = (hslot *)calloc(nc, sizeof *nt);
    if (!nt) return -1;
    for (i = 0; i < m->cap; ++i) if (m->tab[i].key) {
        size_t j; for (j = hh(m->tab[i].key, nc); nt[j].key; j = (j + 1) & (nc - 1)) { }
        nt[j] = m->tab[i];
    }
    free(m->tab); m->tab = nt; m->cap = nc; return 0;
}
static int hm_grow(hmap *m) { return hm_resize(m, m->cap ? m->cap * 2 : HM_MIN); }
static int hm_put(hmap *m, uint64_t k, bitem *v)
{
    size_t i;
    if ((m->n + 1) * 4 > m->cap * 3 && hm_grow(m) != 0) return -1;
    for (i = hh(k, m->cap); m->tab[i].key; i = (i + 1) & (m->cap - 1))
        if (m->tab[i].key == k) { m->tab[i].val = v; return 0; }
    m->tab[i].key = k; m->tab[i].val = v; m->n += 1; return 0;
}
static void hm_del(hmap *m, uint64_t k)
{
    size_t i, j, cap = m->cap;
    if (!cap) return;
    for (i = hh(k, cap); m->tab[i].key != k; i = (i + 1) & (cap - 1)) if (!m->tab[i].key) return;
    j = i;
    for (;;) {
        size_t h;
        j = (j + 1) & (cap - 1);
        if (!m->tab[j].key) break;
        h = hh(m->tab[j].key, cap);
        if ((i <= j) ? (h <= i || h > j) : (h <= i && h > j)) { m->tab[i] = m->tab[j]; i = j; }
    }
    m->tab[i].key = 0; m->tab[i].val = NULL; m->n -= 1;
    /* A failed shrink keeps the bigger table: it is still correct, only larger. */
    if (cap > HM_MIN && m->n * 8 < cap) (void)hm_resize(m, cap / 2);
}

/* ---- the router queue: binary heap by (kdue asc, prio desc, seq asc) ----
 * Indexed: each item knows its slot (hi), so a cancel removes it in O(log n). A
 * cancelled item used to stay in the heap, payload and all, until a dispatch popped it
 * - and dispatch stops as soon as no live item is queued, or while every shard is full,
 * so a heap of cancelled items kept every one of them (and their payloads) until the
 * next live submit found room. The array shrinks by half below a quarter full, as the
 * hash maps do, down to 64 slots. */
typedef struct { bitem **a; size_t n, cap; } heap;
#define HEAP_MIN 64u
static int before(const bitem *x, const bitem *y)
{
    if (x->kdue != y->kdue) return x->kdue < y->kdue;   /* all 0 unless BY_DEADLINE */
    return x->prio != y->prio ? x->prio > y->prio : x->seq < y->seq;
}
static void heap_set(heap *h, size_t i, bitem *it) { h->a[i] = it; it->hi = i; }
static void heap_up(heap *h, size_t i, bitem *it)
{
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (!before(it, h->a[p])) break;
        heap_set(h, i, h->a[p]); i = p;
    }
    heap_set(h, i, it);
}
static void heap_down(heap *h, size_t i, bitem *it)
{
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, c;
        if (l >= h->n) break;
        c = (r < h->n && before(h->a[r], h->a[l])) ? r : l;
        if (!before(h->a[c], it)) break;
        heap_set(h, i, h->a[c]); i = c;
    }
    heap_set(h, i, it);
}
static void heap_shrink(heap *h)
{
    if (h->cap > HEAP_MIN && h->n * 4 < h->cap) {
        bitem **na = (bitem **)realloc(h->a, (h->cap / 2) * sizeof *na);
        if (na) { h->a = na; h->cap /= 2; }        /* failed: keep the bigger array */
    }
}
static int heap_push(heap *h, bitem *it)
{
    if (h->n == h->cap) {
        size_t nc = h->cap ? h->cap * 2 : HEAP_MIN;
        bitem **na = (bitem **)realloc(h->a, nc * sizeof *na);
        if (!na) return -1;
        h->a = na; h->cap = nc;
    }
    heap_up(h, h->n++, it);
    return 0;
}
/* Take `it` out, wherever it is: the last item fills its slot and moves up or down. */
static void heap_remove(heap *h, bitem *it)
{
    size_t i = it->hi;
    bitem *last = h->a[--h->n];
    if (last != it) {
        if (i > 0 && before(last, h->a[(i - 1) / 2])) heap_up(h, i, last);
        else                                          heap_down(h, i, last);
    }
    heap_shrink(h);
}
static bitem *heap_pop(heap *h)
{
    bitem *top;
    if (!h->n) return NULL;
    top = h->a[0];
    heap_remove(h, top);
    return top;
}

/* ---- shards ---- */
typedef struct {
    struct gptps_balance *b;
    gptps    *e;
    uint32_t  cap;        /* shard_depth: running + waiting in the shard */
    uint32_t  load;       /* handed over, not yet terminal */
    uint32_t  parked;     /* of load: snoozed or failed, not started again */
    uint32_t  running;    /* of load: in an attempt, a pending one included */
    int       refused;    /* GPTPS_E_FULL beside parked or pending items: not offered more
                           * until something happens there */
    /* the shard's own counts as last read (look_at): */
    uint64_t  pending;    /* attempts pending - work submitted straight to it included */
    uint64_t  ready;      /* items waiting to run now */
    hmap      by_eh;
} bshard;

struct gptps_balance {
    apx_mutex      mu;
    gptps_pool    *pool;
    bshard        *sh;
    size_t         nsh;
    heap           q;
    size_t         queued;      /* items in q (a cancel takes its item out: q.n == queued) */
    hmap           by_bh;
    uint64_t       next_bh, next_seq;
    size_t         turn;        /* the shard the next submit into a backlog looks at */
    gptps_event_cb cb; void *cb_ud;
    int            by_deadline;  /* GPTPS_BALANCE_BY_DEADLINE */
};

static void item_free(bitem *it)
{ if (it) { free(it->task); free(it->payload); free(it); } }

static void emit_as(gptps_balance *b, gptps_balance_handle bh, const char *task,
                    gptps_event_kind kind, gptps_status st, uint64_t tag)
{
    gptps_event ev;
    if (!b->cb) return;
    memset(&ev, 0, sizeof ev);
    ev.struct_size = sizeof ev; ev.kind = kind; ev.handle = bh;
    ev.task_name = task; ev.ts_ms = gptps_now_ms(NULL); ev.status = st;
    ev.tag = tag;   /* as the engine's own events carry it (ABI 2.12) */
    /* This module's own DEAD_LETTERED / DROPPED with E_SHUTDOWN are always teardown's:
     * a stopping shard refused the dispatch, or close found the item still queued. A
     * body's own E_SHUTDOWN arrives forwarded, with the shard's flags. */
    if ((kind == GPTPS_EV_DEAD_LETTERED || kind == GPTPS_EV_DROPPED) && st == GPTPS_E_SHUTDOWN)
        ev.flags = GPTPS_EV_FLAG_SHUTDOWN;
    b->cb(&ev, b->cb_ud);
}

/* Only for an item no other thread can reach any more: off the heap and out of the
 * dispatch tables, or anything at close, when nothing else may call in. Once b->mu
 * drops, an item still in the heap can be dispatched by a shard worker's observe(),
 * run, and freed, so it must not be read after unlocking: callers capture what they
 * need under the lock and use emit_as. */
static void emit_own(gptps_balance *b, const bitem *it, gptps_event_kind kind, gptps_status st)
{
    emit_as(b, it->bh, it->task, kind, st, it->tag);
}

/* What occupies the shard: handed over, less what is parked or pending there. The
 * shard's count of pending attempts includes those of work submitted straight to it,
 * so it is held to the attempts we know of: at worst the shard gets as many items more
 * as it runs of ours at once. */
static uint32_t occupied(const bshard *s)
{
    uint32_t n = s->load - s->parked;
    return n - (s->pending < s->running ? (uint32_t)s->pending : s->running);
}
static int has_room(const bshard *s)
{
    return !s->refused && occupied(s) < s->cap && (!s->parked || s->ready < s->cap);
}
/* Read the shard's own counts, if they can matter. b->mu HELD; one O(1) call, under
 * the engine's lock, which is taken inside b->mu by gptps_submit_ex too. */
static void look_at(bshard *s)
{
    gptps_engine_totals t;
    if (!s->parked && !s->pending && s->load < s->cap) return;
    memset(&t, 0, sizeof t);
    t.struct_size = sizeof t;
    if (gptps_engine_counts(s->e, &t) != GPTPS_OK) return;
    s->pending = t.pending;
    s->ready = t.queued - t.delayed;
}

/* Hand queued work to shards with room. b->mu HELD. Items that could not be
 * dispatched (the shard refused the submit) are returned on a list for the caller to
 * emit + free with the lock released. */
static bitem *dispatch_locked(gptps_balance *b)
{
    bitem *fails = NULL;
    for (;;) {
        size_t i, best = (size_t)-1; uint32_t bestload = 0;
        bitem *it;
        gptps_submit_ext x;       /* gptps_submit_ext so a tag (2.12) reaches the shard */
        gptps_submit_options *o = &x.base;
        gptps_status st;

        if (!b->queued) break;
        /* The pool is closing: hand out nothing more. What is still queued here is
         * dropped by gptps_balance_close with GPTPS_E_SHUTDOWN, whatever the shards'
         * loads - it used to go to whichever shard was least loaded, so whether an
         * item started during close or was dead-lettered depended on load ties. */
        if (gptps_pool_closing(b->pool)) break;
        for (i = 0; i < b->nsh; ++i)
            if (has_room(&b->sh[i]) && (best == (size_t)-1 || occupied(&b->sh[i]) < bestload))
            { best = i; bestload = occupied(&b->sh[i]); }
        if (best == (size_t)-1) break;                  /* every shard is full to its depth */
        if (b->sh[best].parked || b->sh[best].pending) {
            /* its counts may be old; if it turns out full it is not picked again */
            look_at(&b->sh[best]);
            if (!has_room(&b->sh[best])) continue;
        }

        it = heap_pop(&b->q);
        if (!it) break;
        b->queued -= 1;

        it->state = IT_DISPATCHED; it->shard = best;
        b->sh[best].load += 1;
        memset(&x, 0, sizeof x);
        if (it->has_o) {                                /* the caller's, due time as what is left */
            *o = it->o;
            if (o->flags & GPTPS_SUBMIT_DEADLINE) {
                uint64_t now = gptps_now_ms(NULL);
                o->deadline_in_ms = it->due > now ? it->due - now : 0u;
            }
        }
        o->struct_size = sizeof x;
        /* A start time is not forwarded: it->o kept the flag but never the value (the
         * struct it copies into cannot hold it), and the router has no parking of its
         * own, so it is dropped as before rather than re-armed at hand-over. */
        o->flags &= ~(unsigned)GPTPS_SUBMIT_NOT_BEFORE;
        x.tag = it->tag;
        o->flags |= GPTPS_SUBMIT_PRIORITY; o->priority = it->prio;
        /* Emits the engine's QUEUED on THIS thread; the observer ignores QUEUED. */
        st = gptps_submit_ex(b->sh[best].e, it->task, it->payload, it->len, o, &it->eh);
        if (st == GPTPS_OK && hm_put(&b->sh[best].by_eh, it->eh, it) == 0) {
            free(it->payload); it->payload = NULL; it->len = 0;   /* the engine copied it */
            b->sh[best].ready += 1;
            continue;
        }
        /* Parked and pending items take no place here, but they do in the shard's own
         * bounds (a type's max_queued, a bounded engine's max_items). Full with
         * them is not a verdict on this item: it goes back where it was in the queue -
         * the slot its pop left is still there, so the push allocates nothing - and the
         * shard is offered no more until something happens to an item of ours in it. */
        if (st == GPTPS_E_FULL &&
            (b->sh[best].parked || (b->sh[best].pending && b->sh[best].running)) &&
            heap_push(&b->q, it) == 0) {
            it->state = IT_QUEUED; it->eh = 0;
            b->queued += 1;
            b->sh[best].load -= 1;
            b->sh[best].refused = 1;
            continue;
        }
        /* Refused (E_SHUTDOWN, E_BUDGET, E_FULL...) or no memory to track it: this
         * item is terminal here. If the engine did accept it and we failed to track
         * it, emit_fails cancels it (it->eh != 0), so its own terminal event cannot
         * leak past us - NOT here: a still-queued item's FAILED / E_CANCELLED is
         * emitted on the cancelling thread, and observe() would take b->mu, which this
         * thread holds. Untracked, observe() ignores that event. */
        if (st != GPTPS_OK) it->eh = 0;
        b->sh[best].load -= 1;
        hm_del(&b->by_bh, it->bh);
        it->fail = (st == GPTPS_OK) ? GPTPS_E_NOMEM : st;
        it->next = fails; fails = it;
    }
    return fails;
}
static void emit_fails(gptps_balance *b, bitem *fails)
{
    while (fails) {
        bitem *n = fails->next;
        if (fails->eh) gptps_cancel(b->sh[fails->shard].e, fails->eh);   /* accepted, untracked */
        emit_own(b, fails, GPTPS_EV_DEAD_LETTERED, fails->fail);
        item_free(fails);
        fails = n;
    }
}

static int is_terminal(const gptps_event *ev)
{
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DROPPED ||
        ev->kind == GPTPS_EV_DEAD_LETTERED) return 1;
    return ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED;
}

/* Follow an item through its shard. b->mu HELD. */
static void set_running(bshard *s, bitem *it, int on)
{
    if (it->running == on) return;
    it->running = (unsigned char)on;
    if (on) s->running += 1; else s->running -= 1;
}
static void set_parked(bshard *s, bitem *it, int on)
{
    if (it->parked == on) return;
    it->parked = (unsigned char)on;
    if (on) s->parked += 1; else s->parked -= 1;
}

/* Observer on one shard (its worker and dispatcher threads; QUEUED also on submitters). */
static void observe(const gptps_event *ev, void *ud)
{
    bshard *s = (bshard *)ud;
    gptps_balance *b = s->b;
    bitem *it, *fails = NULL;
    gptps_event fwd;
    int term, moved = 1, backoff = -1;

    if (ev->kind == GPTPS_EV_QUEUED) return;         /* see the header comment */
    if (ev->kind == GPTPS_EV_STARTED && ev->attempt <= 1 && ev->task_name) {
        /* Whether a failure of this item will wait: no event says it. Read as it starts,
         * always on the shard's own thread, and before b->mu: this takes the engine's
         * settings lock, which a caller of ours (a submit, a gptps_complete that emits
         * FAILED) may hold already, in a setting's write accessor. */
        char key[GPTPS_TASK_NAME_MAX + 40], v[32];
        snprintf(key, sizeof key, "tasks.%s.retry_backoff_seconds", ev->task_name);
        backoff = gptps_settings_get(s->e, key, v, sizeof v) == GPTPS_OK && strcmp(v, "0") != 0;
    }

    apx_mutex_lock(&b->mu);
    it = hm_get(&s->by_eh, ev->handle);
    if (!it) { apx_mutex_unlock(&b->mu); return; }   /* not balanced work */
    fwd = *ev; fwd.handle = it->bh;
    term = is_terminal(ev);
    if (term) {
        hm_del(&s->by_eh, ev->handle);
        hm_del(&b->by_bh, it->bh);
        set_running(s, it, 0);
        set_parked(s, it, 0);
        s->load -= 1;
    } else switch (ev->kind) {
    case GPTPS_EV_STARTED:                            /* a parked item is back */
        set_parked(s, it, 0);
        set_running(s, it, 1);
        if (it->has_o && (it->o.flags & GPTPS_SUBMIT_POLICY))   /* its own, not its type's */
            it->backoff = it->o.policy.retry_backoff_seconds != 0;
        else if (backoff >= 0)
            it->backoff = (unsigned char)backoff;
        break;
    case GPTPS_EV_FAILED:                             /* it waits out its backoff, if it has one */
        set_running(s, it, 0);
        if (it->backoff) set_parked(s, it, 1);
        break;
    case GPTPS_EV_SNOOZED:                            /* preempted: it queues again now */
        set_running(s, it, 0);
        if (!(ev->flags & GPTPS_EV_FLAG_PREEMPTED)) set_parked(s, it, 1);
        break;
    default:
        moved = 0;
        break;
    }
    if (moved) {
        s->refused = 0;
        if (b->queued) {
            look_at(s);
            fails = dispatch_locked(b);               /* hand over the next, if there is room */
        }
    }
    apx_mutex_unlock(&b->mu);

    if (b->cb) b->cb(&fwd, b->cb_ud);
    if (term) item_free(it);
    emit_fails(b, fails);
}

/* ---- public ---- */
gptps_balance *gptps_balance_open(gptps_pool *p, const gptps_balance_config *cfg)
{
    gptps_balance *b;
    size_t i, n;
    uint32_t depth = 0;
    int by_deadline = 0;

    if (!p) return NULL;
    if (cfg) {
        /* The floor is the 1.0 layout, which ends at shard_depth: `< sizeof` would
         * refuse every caller compiled before `flags` was appended. */
        if (cfg->struct_size < offsetof(gptps_balance_config, shard_depth) + sizeof cfg->shard_depth) return NULL;
        depth = cfg->shard_depth;
        if (cfg->struct_size >= offsetof(gptps_balance_config, flags) + sizeof cfg->flags)
            by_deadline = (cfg->flags & GPTPS_BALANCE_BY_DEADLINE) != 0;
    }
    n = gptps_pool_count(p);
    if (!n) return NULL;
    b = (gptps_balance *)calloc(1, sizeof *b);
    if (!b) return NULL;
    b->sh = (bshard *)calloc(n, sizeof *b->sh);
    if (!b->sh) { free(b); return NULL; }
    b->pool = p; b->nsh = n; b->by_deadline = by_deadline;
    apx_mutex_init(&b->mu);

    for (i = 0; i < n; ++i) {
        char v[64]; unsigned long conc = 1;
        b->sh[i].b = b;
        b->sh[i].e = gptps_pool_shard(p, i);
        if (gptps_settings_get(b->sh[i].e, "limits.max_concurrent_tasks", v, sizeof v) == GPTPS_OK)
            conc = strtoul(v, NULL, 10);
        if (conc < 1) conc = 1;
        b->sh[i].cap = depth ? depth : 2u * (uint32_t)conc;
        if (gptps_register_observer(b->sh[i].e, observe, &b->sh[i]) != GPTPS_OK) {
            size_t j;
            for (j = 0; j < i; ++j) gptps_unregister_observer(b->sh[j].e, observe, &b->sh[j]);
            apx_mutex_destroy(&b->mu); free(b->sh); free(b);
            return NULL;
        }
    }
    return b;
}

gptps_status gptps_balance_set_event_cb(gptps_balance *b, gptps_event_cb cb, void *ud)
{
    if (!b) return GPTPS_E_INVAL;
    apx_mutex_lock(&b->mu);
    b->cb = cb; b->cb_ud = ud;
    apx_mutex_unlock(&b->mu);
    return GPTPS_OK;
}

/* A balancer hands out WORK ITEMS. A GPTPS_TASK_SERVICE handle is a supervised
 * lifetime instead, and routing one through here corrupts the router's own
 * accounting in a way it cannot detect from the event stream: under the default
 * always-up policy each run of a service ends with its own terminal event, and this
 * module treats the FIRST one as the item finishing - it drops the shard mapping,
 * decrements that shard's load and frees the item, while the instance is still
 * occupying the shard and about to restart. From then on the router believes that
 * shard has a free slot it does not have, permanently, and over-sends to it.
 *
 * The skewed load is the visible half. The dangerous half is that losing track of the
 * item also loses the only handle close() had on it: gptps_balance_close cancels the
 * work it still knows about, and a service dropped at its first run-end is no longer
 * on that list - so close frees the balancer while the instance is still running on
 * the shard with this module's observer still registered, and the next event it emits
 * reads freed memory. Reproduced under ASan: heap-use-after-free in observe(), read
 * on a worker thread, freed by gptps_balance_close. So this is refused rather than
 * merely accounted for - there is no bookkeeping fix for a lifetime this module was
 * never told about.
 *
 * Forwarding was never the problem: a later terminal event for the same shard handle
 * finds no mapping and is not forwarded, so a balance handle still reaches exactly one
 * terminal event. That is precisely why the defect had to be refused at the boundary
 * instead of detected downstream - by the time it shows, the evidence is gone.
 *
 * By name, through gptps_task_lookup (2.12): whether the type takes submits and its
 * flags, under ONE lock of shard 0's engine. It was gptps_task_exists and then
 * gptps_task_flags, two lookups and two acquisitions of that lock per balanced submit,
 * contending with shard 0's dispatcher even for work bound for another shard - and
 * gptps_task_flags alone would not do, because it answers for a disabled type too.
 * Walking gptps_task_get_info instead - as this first did - compared against a `name`
 * that is borrowed only until the registry next changes, so an unregister on another
 * thread could free it mid-strcmp (tests/test_balance.c case 5), and each call also
 * scanned every item the engine held to fill its counters.
 * GPTPS_OK, GPTPS_E_NOTFOUND (not registered, draining or disabled) or GPTPS_E_INVAL
 * (a service). */
static gptps_status task_admissible(gptps *e, const char *name)
{
    uint64_t flags = 0;
    if (gptps_task_lookup(e, name, &flags) != GPTPS_OK) return GPTPS_E_NOTFOUND;
    return (flags & GPTPS_TASK_SERVICE) ? GPTPS_E_INVAL : GPTPS_OK;
}

gptps_status gptps_balance_submit_ex(gptps_balance *b, const char *task,
                                     const void *payload, size_t len, int32_t priority,
                                     gptps_balance_handle *out)
{
    gptps_submit_options o;
    memset(&o, 0, sizeof o);
    o.struct_size = sizeof o; o.flags = GPTPS_SUBMIT_PRIORITY; o.priority = priority;
    return gptps_balance_submit_opts(b, task, payload, len, &o, out);
}

#define BAL_OPTS_MIN_SIZE (offsetof(gptps_submit_options, timeout_ms) + sizeof(uint32_t))

gptps_status gptps_balance_submit_opts(gptps_balance *b, const char *task,
                                       const void *payload, size_t len,
                                       const gptps_submit_options *opts,
                                       gptps_balance_handle *out)
{
    bitem *it, *fails;
    gptps_balance_handle bh;
    uint64_t tag;
    int32_t priority = 0;
    gptps_status st;
    if (out) *out = 0;
    if (!b || !task || !*task) return GPTPS_E_INVAL;
    if (opts && opts->struct_size < BAL_OPTS_MIN_SIZE) return GPTPS_E_INVAL;
    if (len && !payload) return GPTPS_E_INVAL;
    if ((st = task_admissible(b->sh[0].e, task)) != GPTPS_OK) return st;

    it = (bitem *)calloc(1, sizeof *it);
    if (!it) return GPTPS_E_NOMEM;
    it->task = (char *)malloc(strlen(task) + 1);
    if (!it->task) { free(it); return GPTPS_E_NOMEM; }
    strcpy(it->task, task);
    if (len) {
        it->payload = malloc(len);
        if (!it->payload) { item_free(it); return GPTPS_E_NOMEM; }
        memcpy(it->payload, payload, len);
    }
    if (opts) {
        /* Copy only what the caller's struct holds; an older one is shorter. A due
         * time is held absolute, so the wait in this queue counts against it. */
        size_t n = opts->struct_size < sizeof it->o ? opts->struct_size : sizeof it->o;
        memcpy(&it->o, opts, n);
        it->o.struct_size = sizeof it->o;
        it->has_o = 1;
        if (it->o.flags & GPTPS_SUBMIT_PRIORITY) priority = it->o.priority;
        if ((it->o.flags & GPTPS_SUBMIT_DEADLINE) &&
            opts->struct_size >= offsetof(gptps_submit_options, deadline_in_ms) + sizeof opts->deadline_in_ms) {
            uint64_t now = gptps_now_ms(NULL);
            it->due = (it->o.deadline_in_ms > UINT64_MAX - 1u - now) ? UINT64_MAX - 1u : now + it->o.deadline_in_ms;
        } else {
            it->o.flags &= ~(unsigned)GPTPS_SUBMIT_DEADLINE;
        }
        /* A 2.12 tag lives in gptps_submit_ext, past what it->o holds. */
        if ((it->o.flags & GPTPS_SUBMIT_TAG) &&
            opts->struct_size >= offsetof(gptps_submit_ext, tag) + sizeof(uint64_t))
            it->tag = ((const gptps_submit_ext *)(const void *)opts)->tag;
        else
            it->o.flags &= ~(unsigned)GPTPS_SUBMIT_TAG;
    }
    /* UINT64_MAX - 1 at most for a due item, so it still sorts ahead of the
     * UINT64_MAX that marks "no due time" */
    it->kdue = !b->by_deadline ? 0u : (it->o.flags & GPTPS_SUBMIT_DEADLINE) ? it->due : UINT64_MAX;
    it->len = len; it->prio = priority; it->state = IT_QUEUED;

    apx_mutex_lock(&b->mu);
    it->bh = ++b->next_bh; it->seq = ++b->next_seq;
    if (hm_put(&b->by_bh, it->bh, it) != 0 || heap_push(&b->q, it) != 0) {
        hm_del(&b->by_bh, it->bh);
        apx_mutex_unlock(&b->mu); item_free(it); return GPTPS_E_NOMEM;
    }
    b->queued += 1;
    bh = it->bh;             /* `it` is reachable by other threads from here on */
    tag = it->tag;
    apx_mutex_unlock(&b->mu);

    /* Not `it` from here: a shard worker finishing earlier work runs dispatch_locked,
     * which can pop this item, submit it and - once it ends - free it, all before this
     * thread gets here. So QUEUED is emitted from the captured handle and the caller's
     * name, and may arrive after the item's STARTED or FINISHED, as the engine's own
     * off-lock QUEUED may (see gptps.h, EVENT ORDER). */
    if (out) *out = bh;
    emit_as(b, bh, task, GPTPS_EV_QUEUED, GPTPS_OK, tag);

    apx_mutex_lock(&b->mu);
    /* An item that pended since its shard's last event is only seen by asking. Into an
     * empty router, ask every full shard: this item may otherwise wait long. Into a
     * backlog, one, in turn: O(1) shards asked a submit. */
    if (b->queued == 1) {
        size_t i;
        for (i = 0; i < b->nsh; ++i) look_at(&b->sh[i]);
    } else if (b->queued) {
        b->turn = (b->turn + 1) % b->nsh;
        look_at(&b->sh[b->turn]);
    }
    fails = dispatch_locked(b);
    apx_mutex_unlock(&b->mu);
    emit_fails(b, fails);
    return GPTPS_OK;
}

gptps_status gptps_balance_submit(gptps_balance *b, const char *task,
                                  const void *payload, size_t len, gptps_balance_handle *out)
{ return gptps_balance_submit_ex(b, task, payload, len, 0, out); }

gptps_status gptps_balance_cancel(gptps_balance *b, gptps_balance_handle h)
{
    bitem *it; gptps *e; gptps_handle eh;
    if (!b) return GPTPS_E_INVAL;
    apx_mutex_lock(&b->mu);
    it = hm_get(&b->by_bh, h);
    if (!it) { apx_mutex_unlock(&b->mu); return GPTPS_E_NOTFOUND; }
    if (it->state == IT_QUEUED) {
        /* Out of the heap and the handle table at once, so a second cancel is NOTFOUND
         * and nothing else can reach it: it is this thread's to emit its one terminal
         * event from and to free, payload included, with the lock released. */
        heap_remove(&b->q, it);
        b->queued -= 1;
        hm_del(&b->by_bh, h);
        apx_mutex_unlock(&b->mu);
        emit_own(b, it, GPTPS_EV_FAILED, GPTPS_E_CANCELLED);
        item_free(it);
        return GPTPS_OK;
    }
    e = b->sh[it->shard].e; eh = it->eh;
    apx_mutex_unlock(&b->mu);
    return gptps_cancel(e, eh);                       /* its terminal event flows back through observe() */
}

size_t gptps_balance_queued(gptps_balance *b)
{
    size_t n;
    if (!b) return 0;
    apx_mutex_lock(&b->mu); n = b->queued; apx_mutex_unlock(&b->mu);
    return n;
}

size_t gptps_balance_shard_load(gptps_balance *b, size_t i)
{
    size_t n;
    if (!b || i >= b->nsh) return 0;
    apx_mutex_lock(&b->mu); n = b->sh[i].load; apx_mutex_unlock(&b->mu);
    return n;
}

void gptps_balance_close(gptps_balance *b)
{
    bitem *it; size_t i;
    if (!b) return;
    /* No unregister: this runs AFTER gptps_pool_close freed the shards. Whatever was
     * still queued here never reached a shard and owes its terminal event. */
    apx_mutex_lock(&b->mu);
    while ((it = heap_pop(&b->q)) != NULL) {
        it->next = NULL; it->fail = GPTPS_E_SHUTDOWN;
        apx_mutex_unlock(&b->mu);
        emit_own(b, it, GPTPS_EV_DROPPED, GPTPS_E_SHUTDOWN);
        item_free(it);
        apx_mutex_lock(&b->mu);
    }
    b->queued = 0;
    /* Dispatched items all reached a terminal event during the pool's shutdown and
     * were freed by observe(); anything left is defensive cleanup. */
    for (i = 0; i < b->nsh; ++i) {
        size_t k;
        for (k = 0; k < b->sh[i].by_eh.cap; ++k)
            if (b->sh[i].by_eh.tab[k].key) item_free(b->sh[i].by_eh.tab[k].val);
        free(b->sh[i].by_eh.tab);
    }
    apx_mutex_unlock(&b->mu);
    apx_mutex_destroy(&b->mu);
    free(b->by_bh.tab);
    free(b->q.a);
    free(b->sh);
    free(b);
}
