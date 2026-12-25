/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_keyed.c - per-key concurrency limits and strands (see gptps_keyed.h).
 *
 * Three tables, all sized at install and never grown, so nothing here allocates
 * after setup - an engine in bounded mode stays bounded with this add-on on it:
 *
 *   keys    key -> { attempts counted, strand line head/tail }. A key is present
 *           while it has a count or a line, and removed when both are gone, so the
 *           table holds what is in flight, not every key ever seen.
 *   held    handle -> key, one per counted attempt. Keyed by HANDLE rather than
 *           counted per event, because an item can be admitted more than once for one
 *           attempt (another constraint DEFERs it after this one admitted it; a
 *           preempt gives an admitted item back before it starts) and an end can come
 *           for an item never counted (cancelled while it waited). With the count
 *           tied to the handle, a second admission finds it already held and an end
 *           without one gives nothing back: exactly once, whatever the path.
 *           A FAILED attempt's entry stays, uncounted, until the item is asked about
 *           again (`again`), and that first ask is always a DEFER, of 1 ms if nothing
 *           else holds the item. Every constraint is asked each time and the longest
 *           wait wins, so a wait that starts there - gptps_retry's delay - is over
 *           when the item comes back, and only then is it counted. Admitting it on the
 *           first ask held its key's count through the whole delay with nothing
 *           running. Its own ask is the only news of the item's wait there is, so this
 *           works in either install order and costs an item nobody delays 1 ms.
 *   strand  a pool of line entries, linked per key in submit order. Its index is
 *           IN the item's tag (tag = TAG_BIT | seq << IDX_BITS | index), so the
 *           constraint and the observer find an item's entry in O(1) with no third
 *           hash table, and the sequence number makes a recycled index harmless: a
 *           late event for an ended item carries an old tag that no longer matches.
 *           A dead-lettered item's entry goes to the END of the free list with its tag
 *           and key still on it, every other one to the front: so its key can be told
 *           from the dead letter's tag (gptps_keyed_redrive) until every other free
 *           entry is in use and the oldest dead letter's is taken, at no extra memory.
 *
 * keys and held are open-addressed with linear probing at most half full, and
 * removal shifts the cluster back (no tombstones), so a lookup stays O(1) expected
 * however long the engine runs.
 *
 * Locking: k->mu is a LEAF. The constraint runs with e->m held and takes it; the
 * observer and the API take it with no engine lock; nothing here calls the engine
 * while holding it (gptps_keyed_submit releases it around gptps_submit_ex), so the
 * order e->m -> k->mu is the only one there is.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L   /* addon_compat.h: fileno, ftruncate */
#endif
#include "gptps_keyed.h"
#include "addon_compat.h"   /* portable mutex */

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define DEF_LIMIT       1u
#define DEF_RECHECK_MS  10u
#define DEF_MAX_KEYS    1024u
#define DEF_MAX_RUNNING 4096u
#define DEF_MAX_STRAND  4096u
#define IDX_BITS        24
#define IDX_MASK        (((uint64_t)1 << IDX_BITS) - 1u)
#define SEQ_MASK        (((uint64_t)1 << (63 - IDX_BITS)) - 1u)
#define MAX_LIMIT       1000000u
#define MAX_RECHECK_MS  60000u
#define NIL             0xFFFFFFFFu

enum { BY_TAG = 0, BY_TASK, BY_TASK_TAG };
static const char *const by_names[] = { "tag", "task", "task+tag", NULL };

typedef struct {
    uint64_t key;
    uint32_t count;            /* attempts of this key in flight (counted) */
    uint32_t head, tail;       /* strand line, oldest first; NIL = none */
    uint32_t depth;            /* strand entries in the line */
    unsigned char used;
} kslot;

typedef struct {
    gptps_handle h;
    uint64_t     key;
    unsigned char used;
    unsigned char again;       /* not counted: its attempt failed, and its next ask is the first since */
} hslot;

typedef struct {
    uint64_t tag;              /* 0 = free */
    uint64_t key;
    uint32_t prev, next;       /* in its key's line; next doubles as the free list */
    unsigned char dead;        /* on the free list, kept for its dead letter: tag and key still tell */
} sent;

struct gptps_keyed {
    apx_mutex mu;
    gptps     *e;
    uint32_t   limit, recheck_ms;
    int        by;
    gptps_keyed_key_fn key_fn;
    void      *key_user;

    kslot     *keys;   size_t kmask, nkeys, max_keys, nline;   /* nline: keys with a strand line */
    hslot     *held;   size_t hmask, nheld, nagain, max_running;   /* nheld: counted; nagain: the others */
    sent      *ent;    uint32_t nent, free_head, free_tail; size_t max_strand, nstrand;
    uint64_t   seq;

    uint64_t   admitted, deferred_limit, deferred_strand, overflow;
    int        overflow_said;
};

/* splitmix64's finaliser: a key or handle that counts up spreads over the table */
static size_t mix(uint64_t x)
{
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return (size_t)x;
}

/* FNV-1a over the task name, for the "task" key choices */
static uint64_t hash_str(const char *s)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    if (!s) return h;
    while (*s) { h ^= (unsigned char)*s++; h *= 0x100000001b3ULL; }
    return h;
}

/* the smallest power of two that holds n entries at most half full */
static size_t table_cap(size_t n)
{
    size_t c = 16;
    while (c < 2 * n) c <<= 1;
    return c;
}

/* ------------------------------------------------------------------ keys table */

static kslot *key_find(gptps_keyed *k, uint64_t key)
{
    size_t i = mix(key) & k->kmask;
    while (k->keys[i].used) {
        if (k->keys[i].key == key) return &k->keys[i];
        i = (i + 1) & k->kmask;
    }
    return NULL;
}

/* NULL when `cap` keys are present: the caller fails safe (DEFER) */
static kslot *key_get(gptps_keyed *k, uint64_t key, size_t cap)
{
    size_t i = mix(key) & k->kmask;
    while (k->keys[i].used) {
        if (k->keys[i].key == key) return &k->keys[i];
        i = (i + 1) & k->kmask;
    }
    if (k->nkeys >= cap) return NULL;
    k->keys[i].used = 1; k->keys[i].key = key; k->keys[i].count = 0;
    k->keys[i].head = k->keys[i].tail = NIL; k->keys[i].depth = 0;
    k->nkeys += 1;
    return &k->keys[i];
}

/* Backward-shift removal: move each later member of the cluster that may sit at
 * the hole into it, so no tombstone is left for later lookups to wade through. */
static void key_del(gptps_keyed *k, kslot *s)
{
    size_t i = (size_t)(s - k->keys), j = i, home;
    for (;;) {
        j = (j + 1) & k->kmask;
        if (!k->keys[j].used) break;
        home = mix(k->keys[j].key) & k->kmask;
        /* j's entry may move to i only if its home is not in (i, j] (cyclically) */
        if ((i <= j) ? (home <= i || home > j) : (home <= i && home > j)) {
            k->keys[i] = k->keys[j];
            i = j;
        }
    }
    k->keys[i].used = 0;
    k->nkeys -= 1;
}

/* drop a key once nothing of it is in flight or in line */
static void key_maybe_del(gptps_keyed *k, kslot *s)
{
    if (s && s->count == 0 && s->head == NIL) key_del(k, s);
}

/* ------------------------------------------------------------------ held table */

static hslot *held_find(gptps_keyed *k, gptps_handle h)
{
    size_t i = mix(h) & k->hmask;
    while (k->held[i].used) {
        if (k->held[i].h == h) return &k->held[i];
        i = (i + 1) & k->hmask;
    }
    return NULL;
}

/* the caller checked nheld < max_running and that h has no entry */
static void held_put(gptps_keyed *k, gptps_handle h, uint64_t key)
{
    size_t i = mix(h) & k->hmask;
    while (k->held[i].used) i = (i + 1) & k->hmask;
    k->held[i].used = 1; k->held[i].again = 0; k->held[i].h = h; k->held[i].key = key;
    k->nheld += 1;
}

static void held_del(gptps_keyed *k, hslot *s)
{
    size_t i = (size_t)(s - k->held), j = i, home;
    if (s->again) k->nagain -= 1; else k->nheld -= 1;
    for (;;) {
        j = (j + 1) & k->hmask;
        if (!k->held[j].used) break;
        home = mix(k->held[j].h) & k->hmask;
        if ((i <= j) ? (home <= i || home > j) : (home <= i && home > j)) {
            k->held[i] = k->held[j];
            i = j;
        }
    }
    k->held[i].used = 0;
}

/* ------------------------------------------------------------------ strands */

/* The live entry a tag names, or NULL: not a strand tag, or one whose item ended
 * (its slot is free, or holds a later item with another sequence number). */
static sent *ent_of(gptps_keyed *k, uint64_t tag)
{
    uint64_t idx;
    if (!(tag & GPTPS_KEYED_TAG_BIT) || !k->nent) return NULL;
    idx = tag & IDX_MASK;
    if (idx >= k->nent || k->ent[idx].tag != tag || k->ent[idx].dead) return NULL;
    return &k->ent[idx];
}

/* Take the entry out of its key's line and free it; drops the key if that was all.
 * `dead`: its item was dead-lettered, so it is reused last (see `strand` at the top). */
static void ent_unlink(gptps_keyed *k, sent *s, int dead)
{
    uint32_t idx = (uint32_t)(s - k->ent);
    kslot *ks = key_find(k, s->key);
    if (ks) {   /* always found: a line keeps its key present */
        if (s->prev != NIL) k->ent[s->prev].next = s->next; else ks->head = s->next;
        if (s->next != NIL) k->ent[s->next].prev = s->prev; else ks->tail = s->prev;
        ks->depth -= 1;
        if (ks->head == NIL) k->nline -= 1;
    }
    s->prev = NIL;
    s->dead = (unsigned char)dead;
    if (dead) {
        s->next = NIL;
        if (k->free_tail != NIL) k->ent[k->free_tail].next = idx; else k->free_head = idx;
        k->free_tail = idx;
    } else {
        s->tag = 0;
        s->next = k->free_head;
        if (k->free_head == NIL) k->free_tail = idx;
        k->free_head = idx;
    }
    k->nstrand -= 1;
    key_maybe_del(k, ks);
}

/* ------------------------------------------------------------------ the seams */

static void say_overflow(gptps_keyed *k, int *say)
{
    k->overflow += 1;
    if (!k->overflow_said) { k->overflow_said = 1; *say = 1; }
}

/* Count `h` against `ks` and admit it, or fail safe if the held table is full. */
static gptps_admit_decision take(gptps_keyed *k, kslot *ks, gptps_handle h, int *say)
{
    if (k->nheld >= k->max_running) {
        say_overflow(k, say);
        key_maybe_del(k, ks);          /* a key made for this item alone goes again */
        return GPTPS_DEFER;
    }
    held_put(k, h, ks->key);
    ks->count += 1;
    k->admitted += 1;
    return GPTPS_ADMIT;
}

static int default_key(const gptps_keyed *k, const gptps_constraint_input *in, uint64_t *key)
{
    uint64_t tag = in->struct_size >= offsetof(gptps_constraint_input, tag) + sizeof in->tag ? in->tag : 0;
    switch (k->by) {
    case BY_TASK:
        *key = hash_str(in->task_name);
        return 1;
    case BY_TASK_TAG:
        if (!tag) return 0;
        *key = hash_str(in->task_name) ^ (uint64_t)mix(tag);
        return 1;
    default:
        if (!tag) return 0;
        *key = tag;
        return 1;
    }
}

static gptps_admit_decision keyed_fn(const gptps_constraint_input *in, uint32_t *retry_after_ms, void *ud)
{
    gptps_keyed *k = (gptps_keyed *)ud;
    gptps_admit_decision d = GPTPS_ADMIT;
    uint64_t tag = in->struct_size >= offsetof(gptps_constraint_input, tag) + sizeof in->tag ? in->tag : 0;
    uint64_t key = 0;
    uint32_t limit;
    sent *s;
    kslot *ks;
    hslot *hs;
    int say = 0, again = 0;

    apx_mutex_lock(&k->mu);
    limit = k->limit;
    hs = held_find(k, in->handle);
    if (hs && hs->again) { held_del(k, hs); hs = NULL; again = 1; }
    if (hs) {
        /* Already counted for this attempt: admitted by this hook, then held back by
         * another constraint (or given back by a preempt) before it started. Counting
         * it again would leak a count no end ever gives back. */
        d = GPTPS_ADMIT;
    } else if ((s = ent_of(k, tag)) != NULL) {
        ks = key_find(k, s->key);
        if (!ks || ks->head != (uint32_t)(s - k->ent)) {
            k->deferred_strand += 1;
            d = GPTPS_DEFER;
        } else if (ks->count >= limit) {
            k->deferred_limit += 1;
            d = GPTPS_DEFER;
        } else if (!again) {
            d = take(k, ks, in->handle, &say);
        }
    } else if (k->key_fn ? k->key_fn(in, &key, &limit, k->key_user) : default_key(k, in, &key)) {
        if (!limit) limit = 1;
        /* max_keys budgets the keys WITHOUT a strand line; keys with one are budgeted
         * on top, by max_strand. Capping the whole table at max_keys let waiting
         * strand items use up the plain budget: max_keys strand keys in line, and
         * every plain item on a new key was deferred as overflow with nothing of its
         * own in flight, for as long as the strands took to drain. */
        ks = key_get(k, key, k->max_keys + k->nline);
        if (!ks) {
            say_overflow(k, &say);
            d = GPTPS_DEFER;
        } else if (ks->count >= limit) {
            k->deferred_limit += 1;
            d = GPTPS_DEFER;
        } else if (!again) {
            d = take(k, ks, in->handle, &say);
        } else {
            key_maybe_del(k, ks);      /* not counted yet: a key made for it alone goes again */
        }
    }
    if (d == GPTPS_DEFER) *retry_after_ms = k->recheck_ms;
    else if (again) { *retry_after_ms = 1; d = GPTPS_DEFER; }   /* the first ask since it failed: see `held` */
    apx_mutex_unlock(&k->mu);
    if (say)
        gptps_log(NULL, GPTPS_LOG_WARN, "gptps_keyed: a table is full (max_keys or max_running); items that need "
                  "a new key or count wait until one frees up, never run over their limit. "
                  "gptps_keyed_stats.overflow counts them");
    return d;
}

/* Same predicate as addons/gptps_await.c and tests/test_reconcile.c: a FAILED is an
 * attempt's end unless it carries GPTPS_E_CANCELLED, which ends the item. */
static int is_terminal(const gptps_event *ev)
{
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DROPPED ||
        ev->kind == GPTPS_EV_DEAD_LETTERED) return 1;
    return ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED;
}

static void keyed_obs(const gptps_event *ev, void *ud)
{
    gptps_keyed *k = (gptps_keyed *)ud;
    uint64_t tag;
    hslot *hs;
    sent *s;
    switch (ev->kind) {
    case GPTPS_EV_FINISHED: case GPTPS_EV_FAILED: case GPTPS_EV_SNOOZED:
    case GPTPS_EV_DEAD_LETTERED: case GPTPS_EV_DROPPED:
        break;
    default:
        return;              /* QUEUED, STARTED, RETRIED, SAMPLE, PROGRESS, a later kind: nothing ends */
    }
    tag = ev->struct_size >= offsetof(gptps_event, tag) + sizeof ev->tag ? ev->tag : 0;
    apx_mutex_lock(&k->mu);
    if ((hs = held_find(k, ev->handle)) != NULL) {
        kslot *ks = hs->again ? NULL : key_find(k, hs->key);
        if (ks) { ks->count -= 1; key_maybe_del(k, ks); }   /* the attempt it was taken for has ended */
        /* The entry stays, uncounted, for a retry (see `held` at the top). Past
         * max_running of them it goes, and that retry is counted on its first ask. */
        if (ks && ev->kind == GPTPS_EV_FAILED && !is_terminal(ev) && k->nagain < k->max_running) {
            hs->again = 1;
            k->nheld -= 1;
            k->nagain += 1;
        } else {
            held_del(k, hs);
        }
    }
    if (is_terminal(ev) && (s = ent_of(k, tag)) != NULL)
        ent_unlink(k, s, ev->kind == GPTPS_EV_DEAD_LETTERED);   /* the next of its key is the head from now on */
    apx_mutex_unlock(&k->mu);
}

/* ------------------------------------------------------------------ settings */

static size_t rd_limit(void *p, char *b, size_t c)
{
    gptps_keyed *k = (gptps_keyed *)p;
    unsigned long v;
    apx_mutex_lock(&k->mu); v = k->limit; apx_mutex_unlock(&k->mu);
    return (size_t)snprintf(b, c, "%lu", v);
}
static gptps_status wr_limit(void *p, const char *v)
{
    gptps_keyed *k = (gptps_keyed *)p;
    unsigned long n = strtoul(v, NULL, 10);
    if (n < 1 || n > MAX_LIMIT) return GPTPS_E_CONFIG;
    apx_mutex_lock(&k->mu); k->limit = (uint32_t)n; apx_mutex_unlock(&k->mu);
    return GPTPS_OK;
}
static size_t rd_recheck(void *p, char *b, size_t c)
{
    gptps_keyed *k = (gptps_keyed *)p;
    unsigned long v;
    apx_mutex_lock(&k->mu); v = k->recheck_ms; apx_mutex_unlock(&k->mu);
    return (size_t)snprintf(b, c, "%lu", v);
}
static gptps_status wr_recheck(void *p, const char *v)
{
    gptps_keyed *k = (gptps_keyed *)p;
    unsigned long n = strtoul(v, NULL, 10);
    if (n < 1 || n > MAX_RECHECK_MS) return GPTPS_E_CONFIG;
    apx_mutex_lock(&k->mu); k->recheck_ms = (uint32_t)n; apx_mutex_unlock(&k->mu);
    return GPTPS_OK;
}
static size_t rd_by(void *p, char *b, size_t c)
{
    gptps_keyed *k = (gptps_keyed *)p;
    int v;
    apx_mutex_lock(&k->mu); v = k->by; apx_mutex_unlock(&k->mu);
    return (size_t)snprintf(b, c, "%s", by_names[v]);
}
static gptps_status wr_by(void *p, const char *v)
{
    gptps_keyed *k = (gptps_keyed *)p;
    int i;
    for (i = 0; by_names[i]; ++i) {
        if (strcmp(v, by_names[i]) == 0) {
            apx_mutex_lock(&k->mu); k->by = i; apx_mutex_unlock(&k->mu);
            return GPTPS_OK;
        }
    }
    return GPTPS_E_CONFIG;
}

static void register_settings(gptps *e, gptps_keyed *k)
{
    static const struct {
        const char *key; gptps_setting_type type; const char *desc;
        size_t (*read)(void *, char *, size_t); gptps_status (*write)(void *, const char *);
        int has_range; double min, max;
    } S[] = {
        { "keyed.limit", GPTPS_SETTING_UINT,
          "attempts in flight per key (gptps_keyed); an item of a key at its limit waits, and a key "
          "function may give an item another limit", rd_limit, wr_limit, 1, 1, (double)MAX_LIMIT },
        { "keyed.key", GPTPS_SETTING_ENUM,
          "what keys an item gptps_keyed limits: its tag (an item with no tag is not limited), its task "
          "type, or both; unused when the host gave a key function", rd_by, wr_by, 0, 0, 0 },
        { "keyed.recheck_ms", GPTPS_SETTING_UINT,
          "how long an item gptps_keyed holds back (its key at its limit, or behind its strand's head) "
          "waits before it is asked again; a key that frees up is taken up within this", rd_recheck, wr_recheck,
          1, 1, (double)MAX_RECHECK_MS },
    };
    size_t i;
    gptps_setting_def d;
    gptps_status hs;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d; d.target = k;
    hs = gptps_settings_hold(e, 1);    /* a config file's keyed.* values apply together, below */
    for (i = 0; i < sizeof S / sizeof S[0]; ++i) {
        gptps_status st;
        d.key = S[i].key; d.type = S[i].type; d.desc = S[i].desc; d.hot = 1;
        d.read = S[i].read; d.write = S[i].write;
        d.has_range = S[i].has_range; d.min = S[i].min; d.max = S[i].max;
        d.choices = S[i].type == GPTPS_SETTING_ENUM ? by_names : NULL;
        st = gptps_register_setting(e, &d);
        if (st != GPTPS_OK) {          /* never silent: the add-on runs, the knob does not */
            char msg[160];
            snprintf(msg, sizeof msg, "gptps_keyed: setting %s was not registered (%s); the add-on runs on "
                     "its config", S[i].key, gptps_strerror(st));
            gptps_log(NULL, GPTPS_LOG_WARN, msg);
        }
    }
    if (hs == GPTPS_OK) (void)gptps_settings_hold(e, 0);
}

/* ------------------------------------------------------------------ API */

gptps_status gptps_keyed_install(gptps *e, const gptps_keyed_config *cfg, gptps_keyed **out)
{
    gptps_keyed_config c;
    gptps_keyed *k;
    gptps_status st;
    uint32_t i;
    if (!e || !out) return GPTPS_E_INVAL;
    *out = NULL;
    memset(&c, 0, sizeof c);
    if (cfg) {
        if (cfg->struct_size < sizeof c) return GPTPS_E_INVAL;
        memcpy(&c, cfg, sizeof c);
    }
    if (c.max_strand > (1u << IDX_BITS)) return GPTPS_E_INVAL;
    k = (gptps_keyed *)calloc(1, sizeof *k);
    if (!k) return GPTPS_E_NOMEM;
    apx_mutex_init(&k->mu);
    k->e           = e;
    k->limit       = !c.limit ? DEF_LIMIT : c.limit > MAX_LIMIT ? MAX_LIMIT : c.limit;
    k->recheck_ms  = !c.recheck_ms ? DEF_RECHECK_MS : c.recheck_ms > MAX_RECHECK_MS ? MAX_RECHECK_MS : c.recheck_ms;
    k->by          = BY_TAG;
    k->key_fn      = c.key_fn;
    k->key_user    = c.key_user;
    k->max_keys    = c.max_keys    ? c.max_keys    : DEF_MAX_KEYS;
    k->max_running = c.max_running ? c.max_running : DEF_MAX_RUNNING;
    k->max_strand  = c.max_strand  ? c.max_strand  : DEF_MAX_STRAND;
    /* A key is present for a strand line or for a count. Every strand entry keeps its key
     * present, and so does every count - max_running of them, not max_keys: a plain item
     * that joined a key with a line keeps it, without one, once the line has drained. So
     * this many keys at most, and gptps_keyed_submit always finds room for one. */
    k->kmask = table_cap(k->max_running + k->max_strand) - 1;
    k->hmask = table_cap(2 * k->max_running) - 1;    /* counted attempts, and failed ones to be asked again */
    k->keys  = (kslot *)calloc(k->kmask + 1, sizeof *k->keys);
    k->held  = (hslot *)calloc(k->hmask + 1, sizeof *k->held);
    k->ent   = (sent *)calloc(k->max_strand, sizeof *k->ent);
    if (!k->keys || !k->held || !k->ent) { gptps_keyed_close(k); return GPTPS_E_NOMEM; }
    k->nent = (uint32_t)k->max_strand;
    for (i = 0; i < k->nent; ++i) { k->ent[i].prev = NIL; k->ent[i].next = i + 1 < k->nent ? i + 1 : NIL; }
    k->free_head = 0;
    k->free_tail = k->nent - 1;

    st = gptps_register_observer(e, keyed_obs, k);
    if (st != GPTPS_OK) { gptps_keyed_close(k); return st; }
    st = gptps_register_constraint(e, keyed_fn, k);
    if (st != GPTPS_OK) {
        gptps_unregister_observer(e, keyed_obs, k);
        gptps_keyed_close(k);
        return st;
    }
    register_settings(e, k);
    *out = k;
    return GPTPS_OK;
}

gptps_status gptps_keyed_submit(gptps_keyed *k, uint64_t key, const char *task_name,
                                const void *payload, size_t len, const gptps_submit_options *opts,
                                gptps_handle *out_handle)
{
    gptps_submit_ext x;
    kslot *ks;
    sent *s;
    uint32_t idx;
    uint64_t tag;
    gptps_status st;
    if (!k || !task_name) return GPTPS_E_INVAL;
    if (opts && (opts->struct_size < sizeof *opts || (opts->flags & GPTPS_SUBMIT_TAG))) return GPTPS_E_INVAL;
    memset(&x, 0, sizeof x);
    if (opts) memcpy(&x, opts, opts->struct_size < sizeof x ? opts->struct_size : sizeof x);
    x.base.struct_size = sizeof x;

    /* Take the place in line BEFORE the engine has the item: the dispatcher can ask
     * about it before gptps_submit_ex returns, and must find it in line by then. */
    apx_mutex_lock(&k->mu);
    /* A free entry means fewer than max_strand items are in line, so fewer than
     * max_strand keys have one; the keys without one have a count each, so number at
     * most max_running. So this cap is never what refuses a strand item: max_strand
     * alone is. (It was max_keys + max_strand, and keys whose line had drained under a
     * plain item filled it: GPTPS_E_FULL with nothing in line.) */
    if (k->free_head == NIL || (ks = key_get(k, key, k->max_running + k->max_strand)) == NULL) {
        apx_mutex_unlock(&k->mu);
        return GPTPS_E_FULL;
    }
    idx = k->free_head;
    s = &k->ent[idx];
    k->free_head = s->next;
    if (k->free_head == NIL) k->free_tail = NIL;
    k->seq = (k->seq + 1) & SEQ_MASK;
    tag = GPTPS_KEYED_TAG_BIT | (k->seq << IDX_BITS) | idx;
    s->tag = tag; s->key = key; s->dead = 0; s->next = NIL; s->prev = ks->tail;
    if (ks->tail != NIL) k->ent[ks->tail].next = idx; else { ks->head = idx; k->nline += 1; }
    ks->tail = idx;
    ks->depth += 1;
    k->nstrand += 1;
    apx_mutex_unlock(&k->mu);

    x.base.flags |= GPTPS_SUBMIT_TAG;
    x.tag = tag;
    st = gptps_submit_ex(k->e, task_name, payload, len, &x.base, out_handle);
    if (st != GPTPS_OK) {
        /* never in the engine, so no event will take it out of line: do it here */
        apx_mutex_lock(&k->mu);
        if ((s = ent_of(k, tag)) != NULL) ent_unlink(k, s, 0);
        apx_mutex_unlock(&k->mu);
    }
    return st;
}

uint32_t gptps_keyed_running(gptps_keyed *k, uint64_t key)
{
    kslot *ks;
    uint32_t n = 0;
    if (!k) return 0;
    apx_mutex_lock(&k->mu);
    if ((ks = key_find(k, key)) != NULL) n = ks->count;
    apx_mutex_unlock(&k->mu);
    return n;
}

uint32_t gptps_keyed_strand_depth(gptps_keyed *k, uint64_t key)
{
    kslot *ks;
    uint32_t n = 0;
    if (!k) return 0;
    apx_mutex_lock(&k->mu);
    if ((ks = key_find(k, key)) != NULL) n = ks->depth;
    apx_mutex_unlock(&k->mu);
    return n;
}

int gptps_keyed_key_of_tag(gptps_keyed *k, uint64_t tag, uint64_t *key)
{
    uint64_t idx = tag & IDX_MASK;
    int found;
    if (!k || !(tag & GPTPS_KEYED_TAG_BIT)) return 0;
    apx_mutex_lock(&k->mu);
    /* a live entry, or one kept for its dead letter: any other has no tag */
    found = idx < k->nent && k->ent[idx].tag == tag;
    if (found && key) *key = k->ent[idx].key;
    apx_mutex_unlock(&k->mu);
    return found;
}

gptps_status gptps_keyed_redrive(gptps_keyed *k, const gptps_dead_letter *dl, gptps_handle *out_handle)
{
    gptps_submit_ext x;
    uint64_t key;
    if (!k || !dl || dl->struct_size < offsetof(gptps_dead_letter, tag) + sizeof dl->tag) return GPTPS_E_INVAL;
    if (!gptps_keyed_key_of_tag(k, dl->tag, &key)) return GPTPS_E_NOTFOUND;
    memset(&x, 0, sizeof x);
    x.base = dl->options;
    x.base.struct_size = sizeof x;
    x.base.flags &= ~(unsigned)GPTPS_SUBMIT_TAG;      /* it gets a new one, with its new place in line */
    x.not_before_in_ms = dl->not_before_in_ms;
    return gptps_keyed_submit(k, key, dl->task_name, dl->payload, dl->payload_len, &x.base, out_handle);
}

gptps_status gptps_keyed_get_stats(gptps_keyed *k, gptps_keyed_stats *out)
{
    gptps_keyed_stats s;
    size_t n;
    if (!k || !out || out->struct_size < sizeof(size_t)) return GPTPS_E_INVAL;
    memset(&s, 0, sizeof s);
    apx_mutex_lock(&k->mu);
    s.keys = k->nkeys; s.running = k->nheld; s.strand_items = k->nstrand;
    s.admitted = k->admitted; s.deferred_limit = k->deferred_limit;
    s.deferred_strand = k->deferred_strand; s.overflow = k->overflow;
    apx_mutex_unlock(&k->mu);
    n = out->struct_size < sizeof s ? out->struct_size : sizeof s;
    s.struct_size = out->struct_size;
    memcpy(out, &s, n);
    return GPTPS_OK;
}

void gptps_keyed_close(gptps_keyed *k)
{
    if (!k) return;
    free(k->keys);
    free(k->held);
    free(k->ent);
    apx_mutex_destroy(&k->mu);
    free(k);
}
