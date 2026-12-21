/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_ratelimit.c - token-bucket rate limiting at admission (see gptps_ratelimit.h).
 *
 * The constraint runs on the dispatcher with the engine lock held; the observer on
 * whichever thread emits, with it released; the settings accessors under the
 * registry's lock. All of them take r->mu, a LEAF: nothing is called while it is
 * held, so no lock order is added to the engine's (settings->m -> e->m).
 *
 * THE BUCKET is GCRA: one theoretical arrival time `tat` per key. A rule of `count`
 * tokens per `period` ms has an emission interval of period/count ms, which is not a
 * whole number of ms in general, so time is kept in units of 1/count ms: the interval
 * is then exactly `period` units and a burst of B is a tolerance of (B-1)*period. A
 * start conforms when tat <= now + tolerance; it then moves tat to max(tat, now) +
 * period. Integers throughout, so nothing drifts. `tat` is measured from r->t0, the
 * install time, which keeps now*count well inside 64 bits (counts are at most 2^20,
 * and 2^43 ms is some 278 years).
 *
 * A token is HELD for its item (a charge, by handle) from the admission that took it
 * to the item's STARTED, because an admit here is not the item's start: a constraint
 * consulted after this one may still defer or deny it, a fail-closed allocation may
 * leave it queued, a cancel or a preempt may take it back before it runs. A charge
 * that sees its item come back to admission is reused; one whose item ends first is
 * refunded (see do_refund for when that is exact).
 *
 * Every table is allocated at install: the rules, the buckets (with a hash index),
 * the charges (open addressing, deletion by backward shift so it never fills with
 * tombstones). Nothing allocates after, which is what "bounded" means here.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L   /* addon_compat.h: fileno, ftruncate */
#endif
#include "gptps_ratelimit.h"
#include "addon_compat.h"   /* portable mutex */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RL_NAME   (GPTPS_TASK_NAME_MAX + 1)
#define RL_END    0xFFFFFFFFu                /* end of the free list */
#define RL_NEVER  (~(uint64_t)0)             /* no bucket can go idle (none exists) */
#define RL_MAX_KEYS    1048576u
#define RL_MAX_RULES   4096u
#define RL_MAX_CHARGES 1048576u

typedef struct {
    gptps_ratelimit *r;                       /* the settings accessors' way back */
    uint32_t count, period, burst;            /* count 0 = unlimited */
    uint32_t hash;
    uint64_t key;                             /* KEY_TAG / KEY_FN */
    char     name[RL_NAME];                   /* KEY_TASK */
} rl_rule;

typedef struct {
    uint64_t tat;         /* in units of 1/unit ms since r->t0 */
    uint64_t bk;          /* tat right after the latest charge no earlier token may be
                           * given back over: a booking, or an admission the burst cap
                           * clipped (see do_refund). 0 = none */
    uint64_t key;
    uint32_t hash;
    uint32_t unit;        /* the count `tat` is kept in; resynced when the rule changes */
    uint32_t gen;         /* bumped when the slot is recycled: a charge on the old key refunds nothing */
    uint32_t next_free;
    int32_t  rule;        /* index into rules, -1 = the default rule */
    int      used;
} rl_bucket;

typedef struct {
    gptps_handle h;       /* 0 = empty (no handle is 0) */
    uint64_t     end;     /* the bucket's tat right after this token was taken */
    uint64_t     due;     /* booked: when (ms since t0) it may start; 0 = admitted */
    uint32_t     slot, gen, unit;
} rl_charge;

struct gptps_ratelimit {
    apx_mutex              mu;
    gptps                 *e;                          /* for the per-task settings */
    unsigned               mode, flags;
    gptps_ratelimit_key_fn key_fn;
    void                  *key_user;
    uint64_t               t0;
    rl_rule                def;                        /* the default rule */
    rl_rule               *rules;
    uint32_t               nrules, maxrules;
    int32_t               *ridx;                       /* hash index over rules, -1 empty */
    uint32_t               rmask;
    rl_bucket             *b;
    char                 (*names)[RL_NAME];            /* KEY_TASK: each bucket's task name */
    uint32_t               maxkeys, nkeys, free_head;
    int32_t               *bidx;                       /* hash index over buckets, -1 empty */
    uint32_t               bmask;
    uint64_t               full_until;                 /* no bucket goes idle before this (a lower bound) */
    rl_charge             *ch;
    uint32_t               chmask, nch, maxch;
    uint64_t               admitted, deferred, booked, refunded, forfeited, overflowed, untracked;
};

/* ---- small pieces ------------------------------------------------------- */

static uint32_t pow2_at_least(uint32_t n)
{
    uint32_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

static uint32_t hash_name(const char *s)
{
    uint32_t h = 2166136261u;                 /* FNV-1a */
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

static uint32_t hash_u64(uint64_t k)
{
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL;   /* murmur3's finaliser: tags are often 1, 2, 3 ... */
    k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return (uint32_t)k;
}

static int rule_ok(uint32_t count, uint32_t period_ms, uint32_t burst)
{
    if (!count) return 1;                     /* unlimited: the rest is not read */
    return count <= GPTPS_RATELIMIT_MAX_COUNT && period_ms >= 1 && period_ms <= GPTPS_RATELIMIT_MAX_PERIOD
        && burst <= GPTPS_RATELIMIT_MAX_BURST;
}

static const rl_rule *rule_of(const gptps_ratelimit *r, int32_t i)
{
    return i < 0 ? &r->def : &r->rules[i];
}

static uint64_t ceil_div(uint64_t a, uint64_t b) { return a / b + (a % b != 0); }

static uint32_t clamp_ms(uint64_t ms)
{
    if (ms < 1) return 1;
    return ms > 0xFFFFFFFEu ? 0xFFFFFFFEu : (uint32_t)ms;
}

/* ---- rules -------------------------------------------------------------- */

static int32_t rule_find(const gptps_ratelimit *r, uint32_t hash, uint64_t key, const char *name)
{
    uint32_t pos = hash & r->rmask;
    int32_t i;
    while ((i = r->ridx[pos]) >= 0) {
        const rl_rule *x = &r->rules[i];
        if (x->hash == hash && (name ? strcmp(x->name, name) == 0 : x->key == key)) return i;
        pos = (pos + 1) & r->rmask;
    }
    return -1;
}

/* A rule changes: a bucket may now be idle sooner (a faster rate, or unlimited), so
 * the overflow scan may no longer wait for full_until. The burst is kept even while
 * the rate is unlimited, so a config file that sets a burst before its rate keeps
 * both. */
static void rule_assign(gptps_ratelimit *r, rl_rule *x, uint32_t count, uint32_t period_ms, uint32_t burst)
{
    x->count = count;
    if (count) x->period = period_ms;
    x->burst = burst ? burst : 1;
    r->full_until = 0;
}

/* ---- buckets ------------------------------------------------------------ */

static int32_t bucket_find(const gptps_ratelimit *r, uint32_t hash, uint64_t key, const char *name)
{
    uint32_t pos = hash & r->bmask;
    int32_t i;
    while ((i = r->bidx[pos]) >= 0) {
        const rl_bucket *x = &r->b[i];
        if (x->hash == hash && (name ? strcmp(r->names[i], name) == 0 : x->key == key)) return i;
        pos = (pos + 1) & r->bmask;
    }
    return -1;
}

static void bidx_put(gptps_ratelimit *r, uint32_t slot)
{
    uint32_t pos = r->b[slot].hash & r->bmask;
    while (r->bidx[pos] >= 0) pos = (pos + 1) & r->bmask;
    r->bidx[pos] = (int32_t)slot;
}

/* Bring a bucket to its rule's unit. A changed count changes the unit; what the
 * bucket had used up is kept, rounded UP to the new unit - the side that never
 * admits early. The latest booking mark moves with it. */
static void bucket_sync(rl_bucket *x, const rl_rule *rule)
{
    uint64_t q, rem;
    if (!rule->count || x->unit == rule->count) return;
    if (x->unit) {
        q = x->tat / x->unit; rem = x->tat % x->unit;
        x->tat = q * rule->count + ceil_div(rem * rule->count, x->unit);
        q = x->bk / x->unit; rem = x->bk % x->unit;
        x->bk = q * rule->count + ceil_div(rem * rule->count, x->unit);
    } else {
        x->tat = 0; x->bk = 0;
    }
    x->unit = rule->count;
}

/* When the bucket is full again (ms since t0): from then on it holds nothing a fresh
 * one would not. */
static uint64_t bucket_idle_at(const gptps_ratelimit *r, const rl_bucket *x)
{
    if (!rule_of(r, x->rule)->count || !x->unit) return 0;
    return ceil_div(x->tat, x->unit);
}

static void note_idle(gptps_ratelimit *r, const rl_bucket *x)
{
    uint64_t t = bucket_idle_at(r, x);
    if (t < r->full_until) r->full_until = t;
}

/* Recycle every full bucket, and learn when the soonest of the rest fills. Only run
 * when a new key needs a slot, none is free, and full_until says one may be idle by
 * now, so a scan that frees nothing is not repeated before something can change. */
static void compact(gptps_ratelimit *r, uint64_t rel)
{
    uint64_t soonest = RL_NEVER, t;
    uint32_t i;
    int freed = 0;
    for (i = 0; i < r->maxkeys; ++i) {
        rl_bucket *x = &r->b[i];
        if (!x->used) continue;
        t = bucket_idle_at(r, x);
        if (t <= rel) {
            x->used = 0; x->gen += 1;             /* a charge on it now refunds nothing: it was full anyway */
            x->next_free = r->free_head; r->free_head = i;
            r->nkeys -= 1; freed = 1;
        } else if (t < soonest) {
            soonest = t;
        }
    }
    r->full_until = soonest;
    if (freed) {                                  /* rebuild the index: cheaper than one deletion per slot */
        memset(r->bidx, 0xFF, (size_t)(r->bmask + 1) * sizeof *r->bidx);
        for (i = 0; i < r->maxkeys; ++i) if (r->b[i].used) bidx_put(r, i);
    }
}

static int32_t bucket_new(gptps_ratelimit *r, uint32_t hash, uint64_t key, const char *name,
                          int32_t rule, uint64_t rel)
{
    uint32_t i;
    rl_bucket *x;
    if (r->free_head == RL_END && rel >= r->full_until) compact(r, rel);
    if (r->free_head == RL_END) return -1;
    i = r->free_head;
    x = &r->b[i];
    r->free_head = x->next_free;
    x->used = 1; x->tat = 0; x->bk = 0; x->unit = 0;
    x->key = key; x->hash = hash; x->rule = rule;
    if (name) memcpy(r->names[i], name, strlen(name) + 1);
    bidx_put(r, i);
    r->nkeys += 1;
    return (int32_t)i;
}

/* ---- charges ------------------------------------------------------------ */

static int32_t charge_find(const gptps_ratelimit *r, gptps_handle h)
{
    uint32_t pos = hash_u64(h) & r->chmask;
    while (r->ch[pos].h) {
        if (r->ch[pos].h == h) return (int32_t)pos;
        pos = (pos + 1) & r->chmask;
    }
    return -1;
}

static int charge_add(gptps_ratelimit *r, gptps_handle h, uint32_t slot, uint64_t due)
{
    uint32_t pos;
    if (r->nch >= r->maxch) return 0;
    pos = hash_u64(h) & r->chmask;
    while (r->ch[pos].h) pos = (pos + 1) & r->chmask;
    r->ch[pos].h = h;
    r->ch[pos].slot = slot;
    r->ch[pos].gen = r->b[slot].gen;
    r->ch[pos].unit = r->b[slot].unit;
    r->ch[pos].end = r->b[slot].tat;
    r->ch[pos].due = due;
    r->nch += 1;
    return 1;
}

/* Linear probing's deletion by backward shift: every entry after the hole that would
 * not be found across it moves into it, so a lookup never needs a tombstone. */
static void charge_del(gptps_ratelimit *r, uint32_t i)
{
    uint32_t j = i, k;
    for (;;) {
        j = (j + 1) & r->chmask;
        if (!r->ch[j].h) break;
        k = hash_u64(r->ch[j].h) & r->chmask;
        if (i <= j ? (i < k && k <= j) : (i < k || k <= j)) continue;   /* home in (i, j]: stays */
        r->ch[i] = r->ch[j];
        i = j;
    }
    r->ch[i].h = 0;
    r->nch -= 1;
}

/* A held token whose item ended without starting goes back to its bucket - when
 * that is exact, i.e. when the bucket ends up as if the token had never been taken.
 * Taking one moved tat by exactly one interval, and so did every charge after it,
 * unless the burst cap clipped one: an admission that found tat below now + one
 * interval (the bucket full, or a token short of it) set tat from `now`, not from tat,
 * so the refill had already paid this token back. Giving it back again then let one
 * start more than the limit: 1/s, burst 1, A admitted at 0 and held back, B admitted
 * and started at 1000, A cancelled at 1500 - and C started at 1500, two starts in
 * 500 ms. Such an admission marks the bucket (bk), as a BOOKING does, whose start time
 * was computed from a tat this token had already advanced. So a token taken before the
 * key's latest mark (bk > end) is forfeited - kept, never over-admitted; at most the
 * part of one interval the cap did not already return is lost - and so is one whose
 * bucket's unit has changed since (its `end` is in the old unit and cannot be
 * compared). A bucket recycled since was full, which a refund cannot add to. */
static void do_refund(gptps_ratelimit *r, const rl_charge *c)
{
    rl_bucket *x = &r->b[c->slot];
    const rl_rule *rule;
    if (!x->used || x->gen != c->gen) { r->refunded += 1; return; }
    rule = rule_of(r, x->rule);
    if (!rule->count) { r->refunded += 1; return; }   /* unlimited now: nothing to give back to */
    if (x->bk && (x->unit != c->unit || x->bk > c->end)) { r->forfeited += 1; return; }
    bucket_sync(x, rule);
    x->tat = x->tat > rule->period ? x->tat - rule->period : 0;
    /* An earlier booking may still stand below the new tat; marking the new tat as
     * the latest keeps every token taken before it from being given back over it. */
    if (x->bk) x->bk = x->tat;
    r->refunded += 1;
    note_idle(r, x);
}

/* ---- the seams ---------------------------------------------------------- */

static gptps_admit_decision rl_fn(const gptps_constraint_input *in, uint32_t *retry_after_ms, void *ud)
{
    gptps_ratelimit *r = (gptps_ratelimit *)ud;
    const char *name = NULL;
    uint64_t key = 0, now, rel, nowu, tau, wait;
    uint32_t hash;
    int32_t slot, ci, ridx;
    const rl_rule *rule;
    rl_bucket *x;
    gptps_admit_decision d;

    now = in->struct_size >= offsetof(gptps_constraint_input, now_ms) + sizeof in->now_ms
        ? in->now_ms : gptps_now_ms(NULL);
    switch (r->mode) {
    case GPTPS_RATELIMIT_KEY_TASK:
        name = in->task_name ? in->task_name : "";
        if (strlen(name) >= RL_NAME) return GPTPS_ADMIT;   /* never registrable; nothing to key */
        hash = hash_name(name);
        break;
    case GPTPS_RATELIMIT_KEY_TAG:
        if (in->struct_size >= offsetof(gptps_constraint_input, tag) + sizeof in->tag) key = in->tag;
        hash = hash_u64(key);
        break;
    case GPTPS_RATELIMIT_KEY_FN:
        if (!r->key_fn(in, &key, r->key_user)) return GPTPS_ADMIT;   /* exempt */
        hash = hash_u64(key);
        break;
    default:                                                         /* KEY_GLOBAL */
        hash = hash_u64(0);
        break;
    }

    apx_mutex_lock(&r->mu);
    rel = now > r->t0 ? now - r->t0 : 0;

    /* It already holds a token: admitted before and not started since (another
     * constraint deferred it, ...), or booked. Its token is not taken twice. */
    if (r->nch && (ci = charge_find(r, in->handle)) >= 0) {
        rl_charge *c = &r->ch[ci];
        if (c->due > rel) {                  /* booked, and back early */
            *retry_after_ms = clamp_ms(c->due - rel);
            r->deferred += 1;
            apx_mutex_unlock(&r->mu);
            return GPTPS_DEFER;
        }
        if (c->due) { c->due = 0; r->admitted += 1; }   /* its booked slot has come */
        apx_mutex_unlock(&r->mu);
        return GPTPS_ADMIT;
    }

    slot = bucket_find(r, hash, key, name);
    ridx = slot >= 0 ? r->b[slot].rule : rule_find(r, hash, key, name);
    rule = rule_of(r, ridx);
    if (!rule->count) { apx_mutex_unlock(&r->mu); return GPTPS_ADMIT; }   /* unlimited: no bucket */
    if (slot < 0 && (slot = bucket_new(r, hash, key, name, ridx, rel)) < 0) {
        /* Every bucket is in use and none is full. Fail closed by default: this key
         * waits for the soonest bucket to fill (compact set full_until to it). */
        r->overflowed += 1;
        if (r->flags & GPTPS_RATELIMIT_FAIL_OPEN) { apx_mutex_unlock(&r->mu); return GPTPS_ADMIT; }
        *retry_after_ms = clamp_ms(r->full_until > rel ? r->full_until - rel : 1);
        r->deferred += 1;
        apx_mutex_unlock(&r->mu);
        return GPTPS_DEFER;
    }

    x = &r->b[slot];
    bucket_sync(x, rule);
    nowu = rel * rule->count;
    tau  = (uint64_t)(rule->burst - 1) * rule->period;
    if (x->tat <= nowu + tau) {              /* conforms: take a token */
        /* Within an interval of now, a token given back from before this charge
         * would fall under the cap that max() applies here: mark it (do_refund). */
        int clipped = x->tat < nowu + rule->period;
        x->tat = (x->tat > nowu ? x->tat : nowu) + rule->period;
        if (clipped) x->bk = x->tat;
        r->admitted += 1;
        if (!charge_add(r, in->handle, (uint32_t)slot, 0)) r->untracked += 1;
        note_idle(r, x);
        d = GPTPS_ADMIT;
    } else {
        wait = x->tat - tau - nowu;          /* units until the next token: > 0 */
        if ((r->flags & GPTPS_RATELIMIT_BOOK) && r->nch < r->maxch) {
            /* take the token at the time it will exist, so this item, and only it,
             * comes back exactly then (COST in the header) */
            uint64_t due = rel + ceil_div(wait, rule->count);
            x->tat += rule->period;
            x->bk = x->tat;
            charge_add(r, in->handle, (uint32_t)slot, due);
            r->booked += 1;
            *retry_after_ms = clamp_ms(due - rel);
        } else {
            *retry_after_ms = clamp_ms(ceil_div(wait, rule->count));
        }
        r->deferred += 1;
        d = GPTPS_DEFER;
    }
    apx_mutex_unlock(&r->mu);
    return d;
}

static void rl_obs(const gptps_event *ev, void *ud)
{
    gptps_ratelimit *r = (gptps_ratelimit *)ud;
    int refund;
    int32_t i;
    switch (ev->kind) {
    case GPTPS_EV_STARTED:       refund = 0; break;   /* its token is used: let go of it */
    case GPTPS_EV_FINISHED:
    case GPTPS_EV_FAILED:
    case GPTPS_EV_DEAD_LETTERED:
    case GPTPS_EV_DROPPED:       refund = 1; break;   /* ended holding one: it never started */
    default:                     return;
    }
    apx_mutex_lock(&r->mu);
    if (r->nch && (i = charge_find(r, ev->handle)) >= 0) {
        rl_charge c = r->ch[i];
        charge_del(r, (uint32_t)i);
        if (refund) do_refund(r, &c);
    }
    apx_mutex_unlock(&r->mu);
}

/* ---- settings ----------------------------------------------------------- */

/* "<count>/<period>": "10/s", "5/250ms", "100/2m", "1/h", "3/d"; "0", "off" or ""
 * for unlimited. Strict: anything else is refused, so a typo never becomes a rate. */
static int rate_parse(const char *s, uint32_t *count, uint32_t *period)
{
    unsigned long c = 0, n = 0, unit;
    int digits = 0;
    while (*s == ' ' || *s == '\t') ++s;
    if (!*s || strcmp(s, "0") == 0 || strcmp(s, "off") == 0) { *count = 0; *period = 0; return 1; }
    while (*s >= '0' && *s <= '9') {
        c = c * 10 + (unsigned long)(*s++ - '0');
        if (c > GPTPS_RATELIMIT_MAX_COUNT) return 0;
        digits = 1;
    }
    if (!digits || c == 0 || *s++ != '/') return 0;
    digits = 0;
    while (*s >= '0' && *s <= '9') {
        n = n * 10 + (unsigned long)(*s++ - '0');
        if (n > GPTPS_RATELIMIT_MAX_PERIOD) return 0;
        digits = 1;
    }
    if (!digits) n = 1;
    if (strncmp(s, "ms", 2) == 0)      { unit = 1;        s += 2; }
    else if (strncmp(s, "min", 3) == 0) { unit = 60000;    s += 3; }
    else if (*s == 's')                { unit = 1000;     s += 1; }
    else if (*s == 'm')                { unit = 60000;    s += 1; }
    else if (*s == 'h')                { unit = 3600000;  s += 1; }
    else if (*s == 'd')                { unit = 86400000; s += 1; }
    else return 0;
    while (*s == ' ' || *s == '\t') ++s;
    if (*s || n == 0 || n > GPTPS_RATELIMIT_MAX_PERIOD / unit) return 0;
    *count = (uint32_t)c;
    *period = (uint32_t)(n * unit);
    return 1;
}

static size_t rate_render(uint32_t count, uint32_t period, char *b, size_t cap)
{
    const char *u = "ms";
    uint32_t n = period;
    int w;
    if (!count) w = snprintf(b, cap, "0");
    else {
        if (period % 86400000u == 0)     { u = "d";  n = period / 86400000u; }
        else if (period % 3600000u == 0) { u = "h";  n = period / 3600000u; }
        else if (period % 60000u == 0)   { u = "m";  n = period / 60000u; }
        else if (period % 1000u == 0)    { u = "s";  n = period / 1000u; }
        w = n == 1 ? snprintf(b, cap, "%lu/%s", (unsigned long)count, u)
                   : snprintf(b, cap, "%lu/%lu%s", (unsigned long)count, (unsigned long)n, u);
    }
    return w < 0 ? 0 : (size_t)w;
}

static size_t rd_rate(void *p, char *b, size_t cap)
{
    rl_rule *x = (rl_rule *)p;
    uint32_t c, per;
    apx_mutex_lock(&x->r->mu);
    c = x->count; per = x->period;
    apx_mutex_unlock(&x->r->mu);
    return rate_render(c, per, b, cap);
}

static gptps_status wr_rate(void *p, const char *v)
{
    rl_rule *x = (rl_rule *)p;
    uint32_t c, per;
    if (!rate_parse(v, &c, &per)) return GPTPS_E_CONFIG;
    apx_mutex_lock(&x->r->mu);
    rule_assign(x->r, x, c, per, x->burst);
    apx_mutex_unlock(&x->r->mu);
    return GPTPS_OK;
}

static size_t rd_burst(void *p, char *b, size_t cap)
{
    rl_rule *x = (rl_rule *)p;
    unsigned long n;
    int w;
    apx_mutex_lock(&x->r->mu);
    n = x->burst ? x->burst : 1;
    apx_mutex_unlock(&x->r->mu);
    w = snprintf(b, cap, "%lu", n);
    return w < 0 ? 0 : (size_t)w;
}

static gptps_status wr_burst(void *p, const char *v)
{
    rl_rule *x = (rl_rule *)p;
    char *end;
    unsigned long n = strtoul(v, &end, 10);
    if (end == v || *end || n > GPTPS_RATELIMIT_MAX_BURST) return GPTPS_E_CONFIG;
    apx_mutex_lock(&x->r->mu);
    x->burst = n ? (uint32_t)n : 1u;
    x->r->full_until = 0;
    apx_mutex_unlock(&x->r->mu);
    return GPTPS_OK;
}

static gptps_status register_pair(gptps *e, const char *rate_key, const char *burst_key, rl_rule *x,
                                  const char *what)
{
    gptps_setting_def d;
    gptps_status st;
    char desc[RL_NAME + 160];                  /* the longest name, and the text around it */
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d;
    d.key = rate_key; d.type = GPTPS_SETTING_STRING; d.hot = 1;
    snprintf(desc, sizeof desc, "rate limit of %s (gptps_ratelimit): count/period, as 10/s, 5/250ms or 1/h; 0 = unlimited", what);
    d.desc = desc; d.target = x; d.read = rd_rate; d.write = wr_rate;
    st = gptps_register_setting(e, &d);
    if (st != GPTPS_OK) return st;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d;
    d.key = burst_key; d.type = GPTPS_SETTING_UINT; d.hot = 1;
    d.has_range = 1; d.min = 0; d.max = GPTPS_RATELIMIT_MAX_BURST;
    snprintf(desc, sizeof desc, "burst of %s (gptps_ratelimit): starts allowed at once; 0 = 1", what);
    d.desc = desc; d.target = x; d.read = rd_burst; d.write = wr_burst;
    return gptps_register_setting(e, &d);
}

/* ---- the API ------------------------------------------------------------ */

static void free_all(gptps_ratelimit *r)
{
    free(r->rules); free(r->ridx); free(r->b); free(r->names); free(r->bidx); free(r->ch);
    apx_mutex_destroy(&r->mu);
    free(r);
}

gptps_status gptps_ratelimit_install(gptps *e, const gptps_ratelimit_config *cfg, gptps_ratelimit **out)
{
    gptps_ratelimit_config c;
    gptps_ratelimit *r;
    gptps_status st;
    uint32_t i;
    if (!e || !out) return GPTPS_E_INVAL;
    *out = NULL;
    memset(&c, 0, sizeof c);
    if (cfg) {
        if (cfg->struct_size < sizeof c) return GPTPS_E_INVAL;
        memcpy(&c, cfg, sizeof c);
    }
    if (c.key > GPTPS_RATELIMIT_KEY_FN || (c.key == GPTPS_RATELIMIT_KEY_FN && !c.key_fn)) return GPTPS_E_INVAL;
    if (!rule_ok(c.count, c.period_ms, c.burst)) return GPTPS_E_INVAL;
    if (!c.max_keys) c.max_keys = 1024;   /* about 64 bytes a key, 192 keyed by task name */
    if (!c.max_rules) c.max_rules = 64;
    if (!c.max_charges) c.max_charges = 1024;
    if (c.max_keys > RL_MAX_KEYS || c.max_rules > RL_MAX_RULES || c.max_charges > RL_MAX_CHARGES)
        return GPTPS_E_INVAL;

    r = (gptps_ratelimit *)calloc(1, sizeof *r);
    if (!r) return GPTPS_E_NOMEM;
    apx_mutex_init(&r->mu);
    r->e = e;
    r->mode = c.key; r->flags = c.flags;
    r->key_fn = c.key_fn; r->key_user = c.key_user;
    r->maxrules = c.max_rules;
    r->rmask = pow2_at_least(c.max_rules * 2) - 1;
    r->maxkeys = c.max_keys;
    r->bmask = pow2_at_least(c.max_keys * 2) - 1;    /* at most half full: short probes */
    r->maxch = c.max_charges;
    r->chmask = pow2_at_least(c.max_charges * 2) - 1;
    r->rules = (rl_rule *)calloc(r->maxrules, sizeof *r->rules);
    r->ridx = (int32_t *)malloc((size_t)(r->rmask + 1) * sizeof *r->ridx);
    r->b = (rl_bucket *)calloc(r->maxkeys, sizeof *r->b);
    r->bidx = (int32_t *)malloc((size_t)(r->bmask + 1) * sizeof *r->bidx);
    r->ch = (rl_charge *)calloc((size_t)r->chmask + 1, sizeof *r->ch);
    if (r->mode == GPTPS_RATELIMIT_KEY_TASK)          /* names only where keys are names */
        r->names = (char (*)[RL_NAME])malloc((size_t)r->maxkeys * RL_NAME);
    if (!r->rules || !r->ridx || !r->b || !r->bidx || !r->ch ||
        (r->mode == GPTPS_RATELIMIT_KEY_TASK && !r->names)) {
        free_all(r);
        return GPTPS_E_NOMEM;
    }
    memset(r->ridx, 0xFF, (size_t)(r->rmask + 1) * sizeof *r->ridx);
    memset(r->bidx, 0xFF, (size_t)(r->bmask + 1) * sizeof *r->bidx);
    for (i = 0; i < r->maxkeys; ++i) r->b[i].next_free = i + 1 < r->maxkeys ? i + 1 : RL_END;
    r->free_head = 0;
    r->full_until = RL_NEVER;
    r->def.r = r;
    r->def.burst = 1;
    rule_assign(r, &r->def, c.count, c.period_ms, c.burst);
    r->full_until = RL_NEVER;
    r->t0 = gptps_now_ms(NULL);

    /* The settings first: they take a config file's values as they register, so
     * the limiter starts with the operator's default rule, not the host's. */
    {
        gptps_setting_def d;
        memset(&d, 0, sizeof d);
        d.struct_size = sizeof d;
        d.key = "ratelimit.rate"; d.type = GPTPS_SETTING_STRING; d.hot = 1;
        d.desc = "default rate limit (gptps_ratelimit): count/period, as 10/s, 5/250ms or 1/h; 0 = unlimited";
        d.target = &r->def; d.read = rd_rate; d.write = wr_rate;
        st = gptps_register_setting(e, &d);
        if (st != GPTPS_OK) { free_all(r); return st; }   /* nothing registered: nothing points at r */
        memset(&d, 0, sizeof d);
        d.struct_size = sizeof d;
        d.key = "ratelimit.burst"; d.type = GPTPS_SETTING_UINT; d.hot = 1;
        d.has_range = 1; d.min = 0; d.max = GPTPS_RATELIMIT_MAX_BURST;
        d.desc = "default burst (gptps_ratelimit): starts allowed at once; 0 = 1";
        d.target = &r->def; d.read = rd_burst; d.write = wr_burst;
        st = gptps_register_setting(e, &d);
        if (st != GPTPS_OK) { *out = r; return st; }      /* "ratelimit.rate" points at r */
    }
    st = gptps_register_constraint(e, rl_fn, r);
    if (st != GPTPS_OK) { *out = r; return st; }
    st = gptps_register_observer(e, rl_obs, r);
    if (st != GPTPS_OK) {
        gptps_unregister_constraint(e, rl_fn, r);  /* a constraint without its observer would never refund */
        *out = r;
        return st;
    }
    *out = r;
    return GPTPS_OK;
}

gptps_status gptps_ratelimit_set(gptps_ratelimit *r, const char *task_name,
                                 uint32_t count, uint32_t period_ms, uint32_t burst)
{
    char rk[RL_NAME + 32], bk[RL_NAME + 32], what[RL_NAME + 16];
    uint32_t hash;
    int32_t i, slot;
    rl_rule *x;
    gptps_status st;
    gptps *e;
    if (!r || !rule_ok(count, period_ms, burst)) return GPTPS_E_INVAL;
    if (!task_name) {
        apx_mutex_lock(&r->mu);
        rule_assign(r, &r->def, count, period_ms, burst);
        apx_mutex_unlock(&r->mu);
        return GPTPS_OK;
    }
    if (r->mode != GPTPS_RATELIMIT_KEY_TASK || strlen(task_name) >= RL_NAME) return GPTPS_E_INVAL;
    hash = hash_name(task_name);
    apx_mutex_lock(&r->mu);
    i = rule_find(r, hash, 0, task_name);
    if (i < 0) {
        uint32_t pos;
        if (r->nrules >= r->maxrules) { apx_mutex_unlock(&r->mu); return GPTPS_E_FULL; }
        i = (int32_t)r->nrules++;
        x = &r->rules[i];
        x->r = r; x->hash = hash;
        memcpy(x->name, task_name, strlen(task_name) + 1);
        pos = hash & r->rmask;
        while (r->ridx[pos] >= 0) pos = (pos + 1) & r->rmask;
        r->ridx[pos] = i;
        if ((slot = bucket_find(r, hash, 0, task_name)) >= 0) r->b[slot].rule = i;   /* it had the default */
    }
    x = &r->rules[i];
    rule_assign(r, x, count, period_ms, burst);
    apx_mutex_unlock(&r->mu);

    /* Outside r->mu: registering applies a config file's value through wr_rate /
     * wr_burst, which take it. A setting already there (an earlier set) is kept. */
    e = r->e;
    snprintf(rk, sizeof rk, "tasks.%s.ratelimit.rate", task_name);
    snprintf(bk, sizeof bk, "tasks.%s.ratelimit.burst", task_name);
    snprintf(what, sizeof what, "task %s", task_name);
    st = register_pair(e, rk, bk, x, what);
    return st == GPTPS_E_DUP ? GPTPS_OK : st;
}

gptps_status gptps_ratelimit_set_key(gptps_ratelimit *r, uint64_t key,
                                     uint32_t count, uint32_t period_ms, uint32_t burst)
{
    uint32_t hash = hash_u64(key);
    int32_t i, slot;
    if (!r || !rule_ok(count, period_ms, burst)) return GPTPS_E_INVAL;
    if (r->mode != GPTPS_RATELIMIT_KEY_TAG && r->mode != GPTPS_RATELIMIT_KEY_FN) return GPTPS_E_INVAL;
    apx_mutex_lock(&r->mu);
    i = rule_find(r, hash, key, NULL);
    if (i < 0) {
        uint32_t pos;
        if (r->nrules >= r->maxrules) { apx_mutex_unlock(&r->mu); return GPTPS_E_FULL; }
        i = (int32_t)r->nrules++;
        r->rules[i].r = r; r->rules[i].hash = hash; r->rules[i].key = key;
        pos = hash & r->rmask;
        while (r->ridx[pos] >= 0) pos = (pos + 1) & r->rmask;
        r->ridx[pos] = i;
        if ((slot = bucket_find(r, hash, key, NULL)) >= 0) r->b[slot].rule = i;
    }
    rule_assign(r, &r->rules[i], count, period_ms, burst);
    apx_mutex_unlock(&r->mu);
    return GPTPS_OK;
}

gptps_status gptps_ratelimit_get_stats(const gptps_ratelimit *r, gptps_ratelimit_stats *out)
{
    gptps_ratelimit *w = (gptps_ratelimit *)r;   /* the lock only; nothing is changed */
    if (!r || !out || out->struct_size < sizeof *out) return GPTPS_E_INVAL;
    apx_mutex_lock(&w->mu);
    out->admitted   = r->admitted;
    out->deferred   = r->deferred;
    out->booked     = r->booked;
    out->refunded   = r->refunded;
    out->forfeited  = r->forfeited;
    out->overflowed = r->overflowed;
    out->untracked  = r->untracked;
    out->keys       = r->nkeys;
    out->charges    = r->nch;
    apx_mutex_unlock(&w->mu);
    return GPTPS_OK;
}

void gptps_ratelimit_close(gptps_ratelimit *r)
{
    if (r) free_all(r);
}
