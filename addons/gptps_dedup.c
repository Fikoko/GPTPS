/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_dedup.c - coalescing submit keyed by a string or a tag (see gptps_dedup.h).
 *
 * Structure: one fixed array of entries, made by install and never grown, threaded on
 * four lists by index rather than by pointer (an index is half a pointer on 64-bit
 * and survives nothing moving, which nothing does):
 *   key chains    - hash buckets by key, for submit / lookup / forget / adopt;
 *   handle chains - hash buckets by handle, for the observer: a terminal event names
 *                   a handle, never a key;
 *   recent FIFO   - entries kept after their item ended, oldest first. They keep WHEN
 *                   they ended, not when they expire: the one TTL is a live setting,
 *                   and under any TTL, with a clock that does not go back,
 *                   oldest-ended is soonest-expiring, so expiry is a walk from the head that stops at
 *                   the first live entry, and eviction under pressure takes the head;
 *   free list     - threaded through the key-chain link of unused entries.
 * An entry is SUBMITTING (reserved, its submit not yet returned), INFLIGHT (on a
 * handle chain), or RECENT (on the FIFO).
 *
 * An INFLIGHT entry can outlive its item for as long as the terminal event takes to
 * get here: the engine calls the host's event callback and every observer registered
 * later first, and a submit made from one of those, or by a thread one of them woke,
 * comes in that gap. find_settled closes it where the engine can say the item is gone;
 * a FINISHED, or the FAILED of an attempt cancelled while it ran, is delivered before
 * the engine lets go of its item, so for those the host passes the event on itself
 * (gptps_dedup_on_event).
 *
 * Lock order: dd->mu is a LEAF. It is never held across a call into the engine -
 * not gptps_submit (whose QUEUED runs every observer on this thread), not
 * gptps_item_state, not gptps_task_flags - so no engine lock or callback can ever be
 * waited on while it is held, and the observer may take it from any thread.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps_dedup.h"
#include "addon_compat.h"   /* portable mutex + condvar */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DD_NIL          0xFFFFFFFFu
#define DD_DEFAULT_KEYS 1024u
#define DD_DEFAULT_KLEN 64u
/* Terminal events for handles not yet claimed, kept only while a submit is in
 * progress. Its size bounds memory, not correctness: an event pushed out of it is
 * recovered by asking the engine (see dd_submit), so it only needs to be large enough
 * that the slow path stays rare - many unrelated items would have to end inside the
 * few microseconds one submit takes. */
#define DD_EARLY_CAP    64u

enum { ST_FREE = 0, ST_SUBMITTING, ST_INFLIGHT, ST_RECENT };

typedef struct {
    uint64_t         tag;      /* the key, for a tag key */
    uint64_t         ended;    /* RECENT: when its item ended; it leaves the window ttl later */
    gptps_handle     h;        /* INFLIGHT / RECENT: the item's handle */
    uint32_t         hash;     /* of the key */
    uint32_t         knext;    /* key chain, or free list */
    uint32_t         hnext;    /* handle chain (INFLIGHT) */
    uint32_t         prev, next;   /* recent FIFO (RECENT) */
    uint32_t         klen;     /* string key length; key bytes live in dd->keys */
    unsigned char    state;
    unsigned char    is_tag;
    gptps_event_kind kind;     /* RECENT: how the item ended */
    gptps_status     status;
} dd_ent;

typedef struct {
    gptps_handle     h;
    gptps_event_kind kind;
    gptps_status     status;
} dd_early;

struct gptps_dedup {
    apx_mutex     mu;
    apx_cond      cv;          /* a SUBMITTING entry settled */
    gptps        *e;
    dd_ent       *ent;
    char         *keys;        /* max_keys * klen_max bytes */
    uint32_t     *kb, *hb;     /* bucket heads, nb each */
    uint32_t      nb;          /* power of two >= max_keys */
    uint32_t      cap;
    size_t        klen_max;
    uint32_t      free_head;
    uint32_t      fifo_head, fifo_tail;
    uint64_t      ttl;         /* settable while running, as flags: under mu */
    unsigned      flags;
    gptps_dedup_submit_fn submit;
    void         *submit_user;
    uint64_t    (*clock)(void *);
    void         *clock_user;
    dd_early      early[DD_EARLY_CAP];
    size_t        early_head, early_n;
    unsigned long early_drops; /* events pushed out of `early`, ever */
    unsigned      nsubmitting; /* threads between reserving an entry and settling it */
    unsigned      nwaiting;    /* threads waiting on cv */
    gptps_dedup_counts counts;
};

/* Same predicate as tests/test_reconcile.c and addons/gptps_await.c: the one event a
 * handle produces last. A plain FAILED is an attempt (a retry may follow) and SNOOZED
 * a run, so neither frees the key. */
static int is_terminal(const gptps_event *ev)
{
    if (ev->kind == GPTPS_EV_FINISHED ||
        ev->kind == GPTPS_EV_DROPPED  ||
        ev->kind == GPTPS_EV_DEAD_LETTERED) return 1;
    return ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED;
}

static uint64_t dd_now(gptps_dedup *dd)
{
    return dd->clock ? dd->clock(dd->clock_user) : gptps_now_ms(NULL);
}

/* 64 -> 32 bits with every input bit reaching the top ones, which are what the bucket
 * mask keeps (handles are sequential, so their low bits alone would chain fine, but a
 * host's tags need not be). */
static uint32_t mix64(uint64_t x)
{
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (uint32_t)x;
}

static uint32_t key_hash(int is_tag, const char *key, size_t klen, uint64_t tag)
{
    uint32_t h = 2166136261u;          /* FNV-1a */
    size_t i;
    if (is_tag) return mix64(tag) ^ 0x9e3779b9u;   /* so tag 0 and "" differ in bucket too */
    for (i = 0; i < klen; ++i) { h ^= (unsigned char)key[i]; h *= 16777619u; }
    return h;
}

static char *key_at(gptps_dedup *dd, uint32_t i) { return dd->keys + (size_t)i * dd->klen_max; }

static uint32_t find_key(gptps_dedup *dd, int is_tag, const char *key, size_t klen,
                         uint64_t tag, uint32_t hash)
{
    uint32_t i;
    for (i = dd->kb[hash & (dd->nb - 1)]; i != DD_NIL; i = dd->ent[i].knext) {
        dd_ent *x = &dd->ent[i];
        if (x->hash != hash || x->is_tag != (unsigned char)is_tag) continue;
        if (is_tag ? x->tag == tag
                   : (x->klen == klen && memcmp(key_at(dd, i), key, klen) == 0)) return i;
    }
    return DD_NIL;
}

static uint32_t find_handle(gptps_dedup *dd, gptps_handle h)
{
    uint32_t i;
    for (i = dd->hb[mix64(h) & (dd->nb - 1)]; i != DD_NIL; i = dd->ent[i].hnext)
        if (dd->ent[i].h == h) return i;
    return DD_NIL;
}

static void unlink_chain(gptps_dedup *dd, uint32_t *head, uint32_t idx, int by_key)
{
    uint32_t *pp = head;
    while (*pp != DD_NIL) {
        uint32_t *nx = by_key ? &dd->ent[*pp].knext : &dd->ent[*pp].hnext;
        if (*pp == idx) { *pp = *nx; return; }
        pp = nx;
    }
}

static void h_link(gptps_dedup *dd, uint32_t idx)
{
    uint32_t *head = &dd->hb[mix64(dd->ent[idx].h) & (dd->nb - 1)];
    dd->ent[idx].hnext = *head;
    *head = idx;
    dd->ent[idx].state = ST_INFLIGHT;
    dd->counts.in_flight += 1;
}

static void fifo_unlink(gptps_dedup *dd, uint32_t idx)
{
    dd_ent *x = &dd->ent[idx];
    if (x->prev != DD_NIL) dd->ent[x->prev].next = x->next; else dd->fifo_head = x->next;
    if (x->next != DD_NIL) dd->ent[x->next].prev = x->prev; else dd->fifo_tail = x->prev;
    dd->counts.recent -= 1;
}

/* Back to the free list, from whatever state. Caller holds mu. */
static void ent_free(gptps_dedup *dd, uint32_t idx)
{
    dd_ent *x = &dd->ent[idx];
    unlink_chain(dd, &dd->kb[x->hash & (dd->nb - 1)], idx, 1);
    if (x->state == ST_INFLIGHT) {
        unlink_chain(dd, &dd->hb[mix64(x->h) & (dd->nb - 1)], idx, 0);
        dd->counts.in_flight -= 1;
    } else if (x->state == ST_RECENT) {
        fifo_unlink(dd, idx);
    }
    x->state = ST_FREE;
    x->knext = dd->free_head;
    dd->free_head = idx;
}

/* Drop expired recent entries. They are in expiry order (see the top of the file),
 * so this stops at the first live one: O(1) amortized, each entry expires once. */
static void purge_expired(gptps_dedup *dd, uint64_t now)
{
    while (dd->fifo_head != DD_NIL) {
        uint64_t t = dd->ent[dd->fifo_head].ended;
        if (now < (t > UINT64_MAX - dd->ttl ? UINT64_MAX : t + dd->ttl)) return;
        ent_free(dd, dd->fifo_head);
    }
}

/* A free entry, making room if there is none: the oldest recent entry goes first
 * (purge_expired already took the expired ones), so the window shrinks under
 * pressure before a key in flight could ever be lost. DD_NIL only when every entry is
 * in flight or being submitted. Caller holds mu. */
static uint32_t ent_alloc(gptps_dedup *dd)
{
    uint32_t idx;
    if (dd->free_head == DD_NIL) {
        if (dd->fifo_head == DD_NIL) return DD_NIL;
        ent_free(dd, dd->fifo_head);
        dd->counts.evicted += 1;
    }
    idx = dd->free_head;
    dd->free_head = dd->ent[idx].knext;
    return idx;
}

static void ent_claim(gptps_dedup *dd, uint32_t idx, int is_tag, const char *key,
                      size_t klen, uint64_t tag, uint32_t hash)
{
    dd_ent *x = &dd->ent[idx];
    uint32_t *head = &dd->kb[hash & (dd->nb - 1)];
    memset(x, 0, sizeof *x);
    x->is_tag = (unsigned char)is_tag;
    x->tag = tag;
    x->hash = hash;
    x->klen = (uint32_t)klen;
    if (!is_tag) memcpy(key_at(dd, idx), key, klen);
    x->prev = x->next = x->hnext = DD_NIL;
    x->knext = *head;
    *head = idx;
}

/* An INFLIGHT entry's item ended. `known` is 0 when only gptps_item_state said so:
 * the outcome is then not known, and an unknown outcome is never remembered - the
 * window is for answering "it already ran", which would be a guess. Caller holds mu. */
static void end_entry(gptps_dedup *dd, uint32_t idx, gptps_event_kind kind,
                      gptps_status status, int known)
{
    dd_ent *x = &dd->ent[idx];
    if (!known) dd->counts.unknown_end += 1;
    if (!known || dd->ttl == 0 ||
        (kind != GPTPS_EV_FINISHED && !(dd->flags & GPTPS_DEDUP_REMEMBER_FAILED))) {
        ent_free(dd, idx);
        return;
    }
    unlink_chain(dd, &dd->hb[mix64(x->h) & (dd->nb - 1)], idx, 0);
    dd->counts.in_flight -= 1;
    x->state = ST_RECENT;
    x->kind = kind;
    x->status = status;
    x->ended = dd_now(dd);
    x->next = DD_NIL;
    x->prev = dd->fifo_tail;
    if (dd->fifo_tail != DD_NIL) dd->ent[dd->fifo_tail].next = idx; else dd->fifo_head = idx;
    dd->fifo_tail = idx;
    dd->counts.recent += 1;
}

static void early_push(gptps_dedup *dd, const gptps_event *ev)
{
    dd_early *s;
    size_t i;
    /* The host may have passed the same event on already (gptps_dedup_on_event). */
    for (i = 0; i < dd->early_n; ++i)
        if (dd->early[(dd->early_head + i) % DD_EARLY_CAP].h == ev->handle) return;
    if (dd->early_n == DD_EARLY_CAP) {          /* oldest out; dd_submit recovers it */
        dd->early_head = (dd->early_head + 1) % DD_EARLY_CAP;
        dd->early_n -= 1;
        dd->early_drops += 1;
    }
    s = &dd->early[(dd->early_head + dd->early_n) % DD_EARLY_CAP];
    s->h = ev->handle; s->kind = ev->kind; s->status = ev->status;
    dd->early_n += 1;
}

static int early_take(gptps_dedup *dd, gptps_handle h, gptps_event_kind *kind,
                      gptps_status *status)
{
    size_t i;
    for (i = 0; i < dd->early_n; ++i) {
        size_t a = (dd->early_head + i) % DD_EARLY_CAP;
        if (dd->early[a].h != h) continue;
        *kind = dd->early[a].kind; *status = dd->early[a].status;
        for (; i + 1 < dd->early_n; ++i)
            dd->early[(dd->early_head + i) % DD_EARLY_CAP] =
                dd->early[(dd->early_head + i + 1) % DD_EARLY_CAP];
        dd->early_n -= 1;
        return 1;
    }
    return 0;
}

static void dd_obs(const gptps_event *ev, void *ud)
{
    gptps_dedup *dd = (gptps_dedup *)ud;
    uint32_t idx;
    if (!is_terminal(ev)) return;     /* before the lock: QUEUED etc. cost nothing */
    apx_mutex_lock(&dd->mu);
    idx = find_handle(dd, ev->handle);
    if (idx != DD_NIL) end_entry(dd, idx, ev->kind, ev->status, 1);
    else if (dd->nsubmitting) early_push(dd, ev);   /* maybe a submit's not yet returned */
    apx_mutex_unlock(&dd->mu);
}

void gptps_dedup_on_event(gptps_dedup *dd, const gptps_event *ev)
{
    uint32_t idx;
    if (!dd || !ev || !is_terminal(ev)) return;
    apx_mutex_lock(&dd->mu);
    idx = find_handle(dd, ev->handle);
    if (idx != DD_NIL) end_entry(dd, idx, ev->kind, ev->status, 1);
    /* Kept for a submit still out now, not when dd_obs sees it: the host may submit the
     * key again before that, and would wait for that submit only to be given its item. */
    else if (dd->nsubmitting) early_push(dd, ev);
    apx_mutex_unlock(&dd->mu);
}

/* ---- settings ------------------------------------------------------------ */

static size_t rd_ttl(void *p, char *b, size_t c)
{
    gptps_dedup *dd = (gptps_dedup *)p;
    uint64_t v;
    apx_mutex_lock(&dd->mu); v = dd->ttl; apx_mutex_unlock(&dd->mu);
    return (size_t)snprintf(b, c, "%llu", (unsigned long long)v);
}
static gptps_status wr_ttl(void *p, const char *v)
{
    gptps_dedup *dd = (gptps_dedup *)p;
    uint64_t n = strtoull(v, NULL, 10), now;      /* the registry checked it: a whole number that fits */
    apx_mutex_lock(&dd->mu);
    now = dd_now(dd);
    purge_expired(dd, now);       /* by the old window: a longer one brings no expired key back */
    dd->ttl = n;
    purge_expired(dd, now);       /* and by the new: a shorter one lets go of its keys now */
    apx_mutex_unlock(&dd->mu);
    return GPTPS_OK;
}
static size_t rd_failed(void *p, char *b, size_t c)
{
    gptps_dedup *dd = (gptps_dedup *)p;
    int on;
    apx_mutex_lock(&dd->mu); on = (dd->flags & GPTPS_DEDUP_REMEMBER_FAILED) != 0; apx_mutex_unlock(&dd->mu);
    return (size_t)snprintf(b, c, "%s", on ? "true" : "false");
}
static gptps_status wr_failed(void *p, const char *v)
{
    gptps_dedup *dd = (gptps_dedup *)p;
    int on = strcmp(v, "true") == 0;
    apx_mutex_lock(&dd->mu);
    if (on) dd->flags |= GPTPS_DEDUP_REMEMBER_FAILED;
    else    dd->flags &= ~(unsigned)GPTPS_DEDUP_REMEMBER_FAILED;
    apx_mutex_unlock(&dd->mu);
    return GPTPS_OK;
}

static void warn_setting(const char *key, gptps_status st, const char *rest)
{
    char msg[256];
    snprintf(msg, sizeof msg, "gptps_dedup: setting %s was not registered (%s)%s", key,
             st == GPTPS_E_DUP ? "there is one already" : gptps_strerror(st), rest);
    gptps_log(NULL, GPTPS_LOG_WARN, msg);
}

static void register_settings(gptps_dedup *dd)
{
    gptps_setting_def d;
    gptps_status hs, st;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d; d.target = dd; d.hot = 1;
    hs = gptps_settings_hold(dd->e, 1);
    d.key = "dedup.recent_ttl_ms"; d.type = GPTPS_SETTING_UINT;
    d.desc = "how long gptps_dedup remembers a key after its item ends, in ms: the same key submitted again "
             "within it does not run again; applies to the keys remembered now, too. 0 = not at all";
    d.read = rd_ttl; d.write = wr_ttl;
    st = gptps_register_setting(dd->e, &d);
    if (st == GPTPS_E_DUP) {               /* another gptps_dedup has them both */
        warn_setting(d.key, st, "; this gptps_dedup runs on its config, and has no settings");
    } else {
        if (st != GPTPS_OK) warn_setting(d.key, st, "; the add-on runs on its config");
        d.key = "dedup.remember_failed"; d.type = GPTPS_SETTING_BOOL;
        d.desc = "whether gptps_dedup remembers a key however its item ended (dead-lettered, dropped or "
                 "cancelled too), or only after a success; applies to items that end after a change";
        d.read = rd_failed; d.write = wr_failed;
        st = gptps_register_setting(dd->e, &d);
        if (st != GPTPS_OK) warn_setting(d.key, st, "; the add-on runs on its config");
    }
    if (hs == GPTPS_OK) (void)gptps_settings_hold(dd->e, 0);   /* a config file's values apply */
}

gptps_dedup *gptps_dedup_install(gptps *e, const gptps_dedup_config *cfg)
{
    gptps_dedup *dd;
    size_t cap = DD_DEFAULT_KEYS, klen = DD_DEFAULT_KLEN, i;
    uint32_t nb = 1;

    if (!e) return NULL;
    if (cfg && cfg->struct_size < sizeof *cfg) return NULL;
    if (cfg && cfg->max_keys)    cap  = cfg->max_keys;
    if (cfg && cfg->max_key_len) klen = cfg->max_key_len;
    /* Indices are 32-bit with one value reserved; and the key store is cap * klen, which
     * must not wrap. */
    if (cap >= DD_NIL || klen > 0xFFFFFFFEu || cap > ((size_t)-1) / klen) return NULL;
    while (nb < cap) nb <<= 1;   /* load factor <= 1: chains average under one */

    dd = (gptps_dedup *)calloc(1, sizeof *dd);
    if (!dd) return NULL;
    dd->ent  = (dd_ent *)calloc(cap, sizeof *dd->ent);
    dd->keys = (char *)malloc(cap * klen);
    dd->kb   = (uint32_t *)malloc((size_t)nb * sizeof *dd->kb);
    dd->hb   = (uint32_t *)malloc((size_t)nb * sizeof *dd->hb);
    if (!dd->ent || !dd->keys || !dd->kb || !dd->hb) goto fail;
    dd->e = e;
    dd->cap = (uint32_t)cap;
    dd->klen_max = klen;
    dd->nb = nb;
    for (i = 0; i < nb; ++i) dd->kb[i] = dd->hb[i] = DD_NIL;
    for (i = 0; i < cap; ++i) dd->ent[i].knext = (i + 1 < cap) ? (uint32_t)(i + 1) : DD_NIL;
    dd->free_head = 0;
    dd->fifo_head = dd->fifo_tail = DD_NIL;
    if (cfg) {
        dd->ttl         = cfg->recent_ttl_ms;
        dd->flags       = cfg->flags;
        dd->submit      = cfg->submit;
        dd->submit_user = cfg->submit_user;
        dd->clock       = cfg->clock;
        dd->clock_user  = cfg->clock_user;
    }
    dd->counts.struct_size = sizeof dd->counts;
    apx_mutex_init(&dd->mu);
    apx_cond_init(&dd->cv);
    if (gptps_register_observer(e, dd_obs, dd) != GPTPS_OK) {
        apx_cond_destroy(&dd->cv);
        apx_mutex_destroy(&dd->mu);
        goto fail;
    }
    register_settings(dd);   /* last: a setting cannot be taken back, so nothing may fail after it */
    return dd;
fail:
    free(dd->ent); free(dd->keys); free(dd->kb); free(dd->hb); free(dd);
    return NULL;
}

/* A plain gptps_submit_ex, for a config without a submit function of its own. */
static gptps_status submit_engine(gptps_dedup *dd, const char *task, const void *p,
                                  size_t len, const gptps_submit_options *o, gptps_handle *h)
{
    if (dd->submit) return dd->submit(dd->submit_user, task, p, len, o, h);
    return gptps_submit_ex(dd->e, task, p, len, o, h);
}

/* Find the key's entry, waiting out another thread's submit of it. Returns the entry
 * (INFLIGHT or RECENT) or DD_NIL if the key is free; *busy is set if the wait ran out.
 * Caller holds mu, which this may release and retake while it waits or asks the engine.
 *   An INFLIGHT entry is answered only once the engine still holds its item: one it has
 * let go of ended, with its event on the way here (see the top of the file). The key is
 * freed as that event would free it: what the engine lets go of BEFORE it reports the
 * end is a cancel, a dead letter or a drop, which leave nothing behind - unless
 * REMEMBER_FAILED keeps them, and then the entry stays for the event that says how it
 * ended; nothing is to be submitted either way. */
static uint32_t find_settled(gptps_dedup *dd, int is_tag, const char *key, size_t klen,
                             uint64_t tag, uint32_t hash, int *busy)
{
    uint64_t deadline = 0;
    gptps_handle asked = 0;    /* the engine still holds this one, or it was just freed */
    *busy = 0;
    for (;;) {
        uint32_t idx;
        uint64_t now;
        /* each time round: mu was released, and both are live settings */
        int remembers = dd->ttl != 0 && (dd->flags & GPTPS_DEDUP_REMEMBER_FAILED);
        purge_expired(dd, dd_now(dd));
        idx = find_key(dd, is_tag, key, klen, tag, hash);
        if (idx != DD_NIL && dd->ent[idx].state == ST_INFLIGHT && !remembers &&
            dd->ent[idx].h != asked) {
            gptps_item_phase ph = GPTPS_ITEM_GONE;
            gptps_status st;
            asked = dd->ent[idx].h;
            apx_mutex_unlock(&dd->mu);
            st = gptps_item_state(dd->e, asked, &ph, NULL);
            apx_mutex_lock(&dd->mu);
            if (st == GPTPS_E_NOTFOUND && (idx = find_handle(dd, asked)) != DD_NIL) ent_free(dd, idx);
            continue;                      /* look again: mu was released */
        }
        if (idx == DD_NIL || dd->ent[idx].state != ST_SUBMITTING) return idx;
        /* Someone else is between reserving this key and hearing back from the engine;
         * their answer is ours. Real time, not dd->clock: this bounds a wait on a
         * thread, which a test clock that stands still must not make endless. */
        now = gptps_now_ms(NULL);
        if (!deadline) deadline = now + GPTPS_DEDUP_BUSY_WAIT_MS;
        if (now >= deadline) { *busy = 1; return DD_NIL; }
        dd->nwaiting += 1;
        apx_cond_wait_ms(&dd->cv, &dd->mu, (unsigned)(deadline - now));
        dd->nwaiting -= 1;
    }
}

static void answer(gptps_dedup *dd, uint32_t idx, gptps_handle *out_h,
                   gptps_dedup_outcome *out_how)
{
    if (dd->ent[idx].state == ST_INFLIGHT) {
        dd->counts.coalesced += 1;
        if (out_how) *out_how = GPTPS_DEDUP_INFLIGHT;
    } else {
        dd->counts.recent_hits += 1;
        if (out_how) *out_how = GPTPS_DEDUP_RECENT;
    }
    if (out_h) *out_h = dd->ent[idx].h;
}

static gptps_status dd_submit(gptps_dedup *dd, int is_tag, const char *key, size_t klen,
                              uint64_t tag, const char *task, const void *payload,
                              size_t len, const gptps_submit_options *opts,
                              gptps_handle *out_h, gptps_dedup_outcome *out_how)
{
    uint32_t hash = key_hash(is_tag, key, klen, tag), idx;
    unsigned long drops0;
    uint64_t fl = 0;
    gptps_handle h = 0;
    gptps_event_kind kind = GPTPS_EV_FINISHED;
    gptps_status st, est = GPTPS_OK;
    int busy, found = 0, check;

    apx_mutex_lock(&dd->mu);
    idx = find_settled(dd, is_tag, key, klen, tag, hash, &busy);
    if (busy) { apx_mutex_unlock(&dd->mu); return GPTPS_E_BUSY; }
    if (idx != DD_NIL) {
        answer(dd, idx, out_h, out_how);
        apx_mutex_unlock(&dd->mu);
        return GPTPS_OK;
    }
    idx = ent_alloc(dd);
    if (idx == DD_NIL) {
        dd->counts.full += 1;
        apx_mutex_unlock(&dd->mu);
        return GPTPS_E_FULL;
    }
    ent_claim(dd, idx, is_tag, key, klen, tag, hash);
    dd->ent[idx].state = ST_SUBMITTING;
    dd->nsubmitting += 1;
    drops0 = dd->early_drops;
    apx_mutex_unlock(&dd->mu);

    /* A service's handle ends once per run, so its key would be freed while the
     * instance lives on. Asked here, not before the lookup: a coalesced call does not
     * look at the type. */
    st = gptps_task_flags(dd->e, task, &fl);
    if (st == GPTPS_OK && (fl & GPTPS_TASK_SERVICE)) st = GPTPS_E_INVAL;
    if (st == GPTPS_OK) st = submit_engine(dd, task, payload, len, opts, &h);

    apx_mutex_lock(&dd->mu);
    dd->nsubmitting -= 1;
    if (st != GPTPS_OK) {
        ent_free(dd, idx);              /* SUBMITTING: on no handle chain or FIFO */
    } else {
        dd->ent[idx].h = h;
        h_link(dd, idx);
        /* The race the header describes: did the item already end? */
        found = early_take(dd, h, &kind, &est);
        if (found) end_entry(dd, idx, kind, est, 1);
        dd->counts.submitted += 1;
    }
    /* Nobody is left to claim what the ring holds. */
    if (!dd->nsubmitting) { dd->early_head = 0; dd->early_n = 0; }
    check = (st == GPTPS_OK && !found && dd->early_drops != drops0);
    if (dd->nwaiting) apx_cond_broadcast(&dd->cv);
    apx_mutex_unlock(&dd->mu);
    if (st != GPTPS_OK) return st;

    if (check) {
        /* An event was pushed out of the ring while this submit was out: perhaps
         * this item's. The engine knows whether it is still there; GONE means its
         * terminal event is out or on its way, so the key may be freed - and if the
         * event does still come, it finds no entry and is ignored. */
        gptps_item_phase ph = GPTPS_ITEM_GONE;
        if (gptps_item_state(dd->e, h, &ph, NULL) == GPTPS_E_NOTFOUND) {
            apx_mutex_lock(&dd->mu);
            idx = find_handle(dd, h);
            if (idx != DD_NIL) end_entry(dd, idx, GPTPS_EV_FINISHED, GPTPS_OK, 0);
            apx_mutex_unlock(&dd->mu);
        }
    }
    if (out_h) *out_h = h;
    if (out_how) *out_how = GPTPS_DEDUP_NEW;
    return GPTPS_OK;
}

gptps_status gptps_dedup_submit(gptps_dedup *dd, const char *key, const char *task_name,
                                const void *payload, size_t len,
                                const gptps_submit_options *opts,
                                gptps_handle *out_handle, gptps_dedup_outcome *out_how)
{
    size_t klen;
    if (out_handle) *out_handle = 0;
    if (!dd || !key || !task_name) return GPTPS_E_INVAL;
    klen = strlen(key);
    if (klen == 0 || klen > dd->klen_max) return GPTPS_E_INVAL;
    return dd_submit(dd, 0, key, klen, 0, task_name, payload, len, opts, out_handle, out_how);
}

/* Bytes of gptps_submit_options gptps_submit_ex insists on: up to timeout_ms. */
#define DD_OPTS_MIN (offsetof(gptps_submit_options, timeout_ms) + \
                     sizeof(((gptps_submit_options *)0)->timeout_ms))

gptps_status gptps_dedup_submit_tag(gptps_dedup *dd, uint64_t tag, const char *task_name,
                                    const void *payload, size_t len,
                                    const gptps_submit_options *opts,
                                    gptps_handle *out_handle, gptps_dedup_outcome *out_how)
{
    gptps_submit_ext x;
    size_t n;
    if (out_handle) *out_handle = 0;
    if (!dd || !task_name) return GPTPS_E_INVAL;
    memset(&x, 0, sizeof x);
    if (opts) {
        /* Grown to a gptps_submit_ext to carry the tag. Only what the caller's struct
         * holds is copied, and a flag whose field it does not hold is cleared: set
         * in the bigger struct, the engine would read that field - zero - as a real
         * value (a deadline of "now"). Too small for gptps_submit_ex is refused as it
         * would refuse it, not silently grown into something valid. */
        if (opts->struct_size < DD_OPTS_MIN) return GPTPS_E_INVAL;
        n = opts->struct_size < sizeof x ? opts->struct_size : sizeof x;
        memcpy(&x, opts, n);
        if (n < offsetof(gptps_submit_options, deadline_in_ms) + sizeof(uint64_t))
            x.base.flags &= ~(unsigned)GPTPS_SUBMIT_DEADLINE;
        if (n < offsetof(gptps_submit_ext, not_before_in_ms) + sizeof(uint64_t))
            x.base.flags &= ~(unsigned)GPTPS_SUBMIT_NOT_BEFORE;
    }
    x.base.struct_size = sizeof x;
    x.base.flags |= GPTPS_SUBMIT_TAG;
    x.tag = tag;
    return dd_submit(dd, 1, NULL, 0, tag, task_name, payload, len, &x.base, out_handle, out_how);
}

static gptps_status dd_lookup(gptps_dedup *dd, int is_tag, const char *key, size_t klen,
                              uint64_t tag, gptps_handle *out_h, gptps_dedup_outcome *out_how,
                              gptps_event_kind *out_kind, gptps_status *out_status)
{
    uint32_t idx;
    apx_mutex_lock(&dd->mu);
    purge_expired(dd, dd_now(dd));
    idx = find_key(dd, is_tag, key, klen, tag, key_hash(is_tag, key, klen, tag));
    /* A key mid-submit has no handle yet: free, as far as an answer can say. */
    if (idx == DD_NIL || dd->ent[idx].state == ST_SUBMITTING) {
        apx_mutex_unlock(&dd->mu);
        return GPTPS_E_NOTFOUND;
    }
    if (out_h)   *out_h = dd->ent[idx].h;
    if (out_how) *out_how = dd->ent[idx].state == ST_INFLIGHT ? GPTPS_DEDUP_INFLIGHT
                                                              : GPTPS_DEDUP_RECENT;
    if (dd->ent[idx].state == ST_RECENT) {
        if (out_kind)   *out_kind = dd->ent[idx].kind;
        if (out_status) *out_status = dd->ent[idx].status;
    }
    apx_mutex_unlock(&dd->mu);
    return GPTPS_OK;
}

gptps_status gptps_dedup_lookup(gptps_dedup *dd, const char *key, gptps_handle *out_handle,
                                gptps_dedup_outcome *out_how, gptps_event_kind *out_kind,
                                gptps_status *out_status)
{
    size_t klen;
    if (!dd || !key) return GPTPS_E_INVAL;
    klen = strlen(key);
    if (klen == 0 || klen > dd->klen_max) return GPTPS_E_INVAL;
    return dd_lookup(dd, 0, key, klen, 0, out_handle, out_how, out_kind, out_status);
}

gptps_status gptps_dedup_lookup_tag(gptps_dedup *dd, uint64_t tag, gptps_handle *out_handle,
                                    gptps_dedup_outcome *out_how, gptps_event_kind *out_kind,
                                    gptps_status *out_status)
{
    if (!dd) return GPTPS_E_INVAL;
    return dd_lookup(dd, 1, NULL, 0, tag, out_handle, out_how, out_kind, out_status);
}

static gptps_status dd_forget(gptps_dedup *dd, int is_tag, const char *key, size_t klen,
                              uint64_t tag)
{
    uint32_t idx;
    gptps_status st = GPTPS_OK;
    apx_mutex_lock(&dd->mu);
    idx = find_key(dd, is_tag, key, klen, tag, key_hash(is_tag, key, klen, tag));
    if (idx == DD_NIL) st = GPTPS_E_NOTFOUND;
    /* The submitting thread owns that entry until its submit returns. */
    else if (dd->ent[idx].state == ST_SUBMITTING) st = GPTPS_E_BUSY;
    else ent_free(dd, idx);
    apx_mutex_unlock(&dd->mu);
    return st;
}

gptps_status gptps_dedup_forget(gptps_dedup *dd, const char *key)
{
    size_t klen;
    if (!dd || !key) return GPTPS_E_INVAL;
    klen = strlen(key);
    if (klen == 0 || klen > dd->klen_max) return GPTPS_E_INVAL;
    return dd_forget(dd, 0, key, klen, 0);
}

gptps_status gptps_dedup_forget_tag(gptps_dedup *dd, uint64_t tag)
{
    if (!dd) return GPTPS_E_INVAL;
    return dd_forget(dd, 1, NULL, 0, tag);
}

static gptps_status dd_adopt(gptps_dedup *dd, int is_tag, const char *key, size_t klen,
                             uint64_t tag, gptps_handle h)
{
    uint32_t hash = key_hash(is_tag, key, klen, tag), idx;
    gptps_item_phase ph = GPTPS_ITEM_GONE;
    int busy;

    apx_mutex_lock(&dd->mu);
    idx = find_settled(dd, is_tag, key, klen, tag, hash, &busy);
    if (busy) { apx_mutex_unlock(&dd->mu); return GPTPS_E_BUSY; }
    if (idx != DD_NIL) {
        int same = dd->ent[idx].state == ST_INFLIGHT && dd->ent[idx].h == h;
        apx_mutex_unlock(&dd->mu);
        return same ? GPTPS_OK : GPTPS_E_DUP;
    }
    /* One handle under two keys would end only one of them: the observer finds the
     * first entry on the chain. */
    if (find_handle(dd, h) != DD_NIL) { apx_mutex_unlock(&dd->mu); return GPTPS_E_DUP; }
    idx = ent_alloc(dd);
    if (idx == DD_NIL) {
        dd->counts.full += 1;
        apx_mutex_unlock(&dd->mu);
        return GPTPS_E_FULL;
    }
    ent_claim(dd, idx, is_tag, key, klen, tag, hash);
    dd->ent[idx].h = h;
    h_link(dd, idx);
    apx_mutex_unlock(&dd->mu);

    /* Linked first, asked second: an end after the link is seen by the observer, one
     * before it is seen here. Unlike a submit, an end before the link left no event
     * to claim, so its outcome is unknown and the key is simply freed. */
    if (gptps_item_state(dd->e, h, &ph, NULL) == GPTPS_E_NOTFOUND) {
        apx_mutex_lock(&dd->mu);
        idx = find_handle(dd, h);
        if (idx != DD_NIL) ent_free(dd, idx);
        apx_mutex_unlock(&dd->mu);
        return GPTPS_E_NOTFOUND;
    }
    return GPTPS_OK;
}

gptps_status gptps_dedup_adopt(gptps_dedup *dd, const char *key, gptps_handle h)
{
    size_t klen;
    if (!dd || !key || h == 0) return GPTPS_E_INVAL;
    klen = strlen(key);
    if (klen == 0 || klen > dd->klen_max) return GPTPS_E_INVAL;
    return dd_adopt(dd, 0, key, klen, 0, h);
}

gptps_status gptps_dedup_adopt_tag(gptps_dedup *dd, uint64_t tag, gptps_handle h)
{
    if (!dd || h == 0) return GPTPS_E_INVAL;
    return dd_adopt(dd, 1, NULL, 0, tag, h);
}

gptps_status gptps_dedup_get_counts(gptps_dedup *dd, gptps_dedup_counts *out)
{
    if (!dd || !out || out->struct_size < sizeof *out) return GPTPS_E_INVAL;
    apx_mutex_lock(&dd->mu);
    *out = dd->counts;
    apx_mutex_unlock(&dd->mu);
    return GPTPS_OK;
}

void gptps_dedup_close(gptps_dedup *dd)
{
    if (!dd) return;
    /* No gptps_unregister_observer: gptps_shutdown has already freed the engine and
     * its registrations with it (see gptps_await_close for the use-after-free that
     * unregistering here would be). */
    apx_cond_destroy(&dd->cv);
    apx_mutex_destroy(&dd->mu);
    free(dd->ent); free(dd->keys); free(dd->kb); free(dd->hb); free(dd);
}
