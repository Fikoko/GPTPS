/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_retry.c - retry rules by exit code, status and attempt, with backoff and
 * jitter (see gptps_retry.h).
 *
 * The observer runs on whichever thread emits, with the engine lock released; the
 * constraint runs on the dispatcher with the engine lock held. Both take r->mu, a
 * LEAF: neither calls the engine while holding it. So do the settings' accessors, under
 * the engine's settings lock; a setting is therefore registered with r->mu released.
 *
 * A FAILED attempt's verdict is stored by handle until the item's next admission
 * consumes it. The order is guaranteed: an attempt's FAILED is emitted by the thread
 * that ran it, before the item goes back to the dispatcher - so before any retry of
 * it can be admitted. A verdict whose retry never comes (no retries left, cancelled
 * while it waited) is forgotten on the item's terminal event, and the table is
 * bounded besides: past MAX_PENDING the oldest verdict is dropped, and that retry
 * runs as its policy says - the safe direction to be wrong in.
 *
 * The wait, jitter included, is worked out once, at the FAILED: the constraint is
 * asked again on every pass the item is DEFERred, and a fresh draw each time would
 * make the wait a moving target instead of one draw from the distribution.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L   /* addon_compat.h: fileno, ftruncate */
#endif
#include "gptps_retry.h"
#include "addon_compat.h"   /* portable mutex */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NAME_MAX_LEN 128
#define MAX_PENDING  4096   /* a power of two: the index is twice the pool */
#define WAIT_TOP     0xFFFFFFFEu   /* the longest wait; one more is GPTPS_RETRY_NEVER */

typedef struct {
    char               task[NAME_MAX_LEN + 1];   /* "" = every task type */
    int                any;
    gptps_retry_match  match;
    gptps_status       status;
    uint32_t           code;
    uint32_t           from;       /* from_attempt, 0 read as 1 */
    uint32_t           wait_ms;
    uint32_t           mult_pct;   /* 0 read as 100 */
    uint32_t           max_ms;     /* 0 = no cap */
    gptps_retry_jitter jitter;
} rule;

/* A pending verdict. The pool is indexed by slot; prev/next thread the live ones in
 * age order (for "forget the oldest") and next alone threads the free ones. Every
 * link is slot + 1, so 0 is "none" and a calloc'd gptps_retry is an empty, valid one
 * (test_retry_forget builds it that way). */
typedef struct {
    gptps_handle handle;
    uint64_t     until_ms;    /* 0 until its admission is first held */
    uint32_t     wait_ms;     /* GPTPS_RETRY_NEVER, or how long to hold the retry */
    uint32_t     prev, next;
} verdict;

/* What the four settings of one rule - MATCH_ANY from the first attempt, for `task` or
 * for every task - point at. The rule itself is looked up each time: the array it is in
 * moves when it grows. */
typedef struct rset {
    gptps_retry *r;
    struct rset *next;
    char         task[NAME_MAX_LEN + 1];   /* "" = every task type */
} rset;

enum { F_WAIT = 1u, F_MULT = 2u, F_MAX = 4u, F_JITTER = 8u };   /* a rule's fields */

struct gptps_retry {
    apx_mutex mu;
    rule     *rules;
    size_t    nrules, caprules;
    verdict  *pend;           /* the pool, cappend slots */
    uint32_t  npend;          /* written under mu, with APX_STORE_U32: retry_fn reads it without */
    size_t    cappend;
    uint32_t  oldest, newest; /* the age list */
    uint32_t  freel;          /* the free list */
    uint32_t *idx;            /* open addressing by handle, linear probing: slot + 1, 0 = empty;
                               * 2 * cappend entries, so it is never more than half full */
    uint64_t  rng;            /* splitmix64 state: any value, 0 included, is a valid one */
    uint64_t  refused, delayed, forgotten;
    int       forgot_said;    /* the one WARN about a forgotten verdict is out */
    gptps    *e;              /* for the per-task settings */
    rset      all;            /* the retry.* settings' target */
    rset     *sets;           /* one per task type with settings; freed at close */
    int       has_settings;   /* the retry.* settings are this one's; written once, at install */
    int       installing;     /* a write now is a config file's */
    unsigned  filed;          /* the every-task rule's fields (F_*) a config file set and the
                               * host has not yet set over (put_rule) */
};

/* ---- the jitter PRNG ------------------------------------------------------------- */

/* splitmix64: one add and a mix per draw, every state valid, a full 2^64 period, and
 * good enough low bits for a modulo - all a backoff spread needs. Not for secrets. */
static uint64_t rng_next(gptps_retry *r)
{
    uint64_t z = (r->rng += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* A uniform draw from [0, n]. n + 1 is at most 2^32, so the modulo bias is at most
 * 2^32 / 2^64 - far below anything a wait can show. */
static uint32_t rng_upto(gptps_retry *r, uint32_t n)
{
    return (uint32_t)(rng_next(r) % ((uint64_t)n + 1u));
}

/* ---- rules ------------------------------------------------------------------------ */

static int kind_rank(gptps_retry_match m)
{
    return m == GPTPS_RETRY_MATCH_EXIT || m == GPTPS_RETRY_MATCH_START ? 2
         : m == GPTPS_RETRY_MATCH_STATUS ? 1 : 0;
}

/* The rule for this failure, in the header's WHICH RULE order: this task's before every
 * task's, then exit/start before status before any, then the highest from_attempt not
 * above `attempt`. has_code/has_start say which measurement the event carried. NULL =
 * none. Linear in the rules: a host sets a handful, and the observer is not the hot
 * path the admission side is. */
static const rule *find_rule(const gptps_retry *r, const char *task, uint32_t attempt,
                             gptps_status status, int has_code, uint32_t code, int has_start)
{
    const rule *best = NULL;
    int best_rank = -1;
    size_t i;
    for (i = 0; i < r->nrules; ++i) {
        const rule *x = &r->rules[i];
        int rank;
        switch (x->match) {
        case GPTPS_RETRY_MATCH_EXIT:   if (!has_code || x->code != code) continue; break;
        case GPTPS_RETRY_MATCH_START:  if (!has_start) continue; break;
        case GPTPS_RETRY_MATCH_STATUS: if (x->status != status) continue; break;
        default: break;
        }
        if (!x->any && (!task || strcmp(x->task, task) != 0)) continue;
        if (x->from > attempt) continue;
        rank = (x->any ? 0 : 4) + kind_rank(x->match);
        if (rank > best_rank || (rank == best_rank && x->from > best->from)) { best = x; best_rank = rank; }
    }
    return best;
}

/* The rule's wait for a failure of `attempt`: grown, capped, jittered. Under r->mu (the
 * draw advances r->rng). Each step rounds UP, so a multiplier over 100 always grows the
 * wait - 1 ms at 150% would otherwise stay 1 ms forever - and the loop stops once the
 * wait reaches its cap: it runs at most min(attempt, ~2000) times (the 101% worst
 * case to 2^32), whatever max_retries is. */
static uint32_t rule_wait(gptps_retry *r, const rule *x, uint32_t attempt)
{
    uint64_t w = x->wait_ms;
    uint64_t cap = x->max_ms ? x->max_ms : WAIT_TOP;
    uint32_t n;
    if (x->wait_ms == GPTPS_RETRY_NEVER || !x->wait_ms) return x->wait_ms;
    if (cap > WAIT_TOP) cap = WAIT_TOP;
    if (x->mult_pct > 100)
        for (n = attempt - x->from; n > 0 && w < cap; --n) w = (w * x->mult_pct + 99u) / 100u;
    if (w > cap) w = cap;
    switch (x->jitter) {
    case GPTPS_RETRY_JITTER_FULL:  w = rng_upto(r, (uint32_t)w); break;
    case GPTPS_RETRY_JITTER_EQUAL: w = w - w / 2 + rng_upto(r, (uint32_t)(w / 2)); break;
    default: break;
    }
    return (uint32_t)w;
}

/* ---- the pending verdicts: a hash by handle with an age list ------------------------ */

static size_t hslot(gptps_handle h, size_t cap)
{
    /* Fibonacci hashing: handles are sequential, and the multiply spreads them over
     * every bit before the mask takes the low ones. */
    uint64_t x = (uint64_t)h * 0x9E3779B97F4A7C15ull;
    return (size_t)(x ^ (x >> 32)) & (cap - 1);
}

/* The index position holding `h`, or (size_t)-1. O(1) expected: never over half full. */
static size_t find_pos(const gptps_retry *r, gptps_handle h)
{
    size_t cap = r->cappend * 2, p;
    if (!r->npend) return (size_t)-1;
    for (p = hslot(h, cap); r->idx[p]; p = (p + 1) & (cap - 1))
        if (r->pend[r->idx[p] - 1].handle == h) return p;
    return (size_t)-1;
}

static void idx_put(gptps_retry *r, uint32_t slot1)
{
    size_t cap = r->cappend * 2, p;
    for (p = hslot(r->pend[slot1 - 1].handle, cap); r->idx[p]; p = (p + 1) & (cap - 1)) {}
    r->idx[p] = slot1;
}

/* Remove index position p by backward shift, so the index never fills with
 * tombstones: a long failure storm would otherwise degrade every probe to a scan. */
static void idx_del(gptps_retry *r, size_t p)
{
    size_t cap = r->cappend * 2, mask = cap - 1, q = p;
    r->idx[p] = 0;
    for (;;) {
        size_t home;
        q = (q + 1) & mask;
        if (!r->idx[q]) return;
        home = hslot(r->pend[r->idx[q] - 1].handle, cap);
        /* move q's entry back into the hole unless its home lies cyclically in (p, q] */
        if (((q - home) & mask) >= ((q - p) & mask)) {
            r->idx[p] = r->idx[q];
            r->idx[q] = 0;
            p = q;
        }
    }
}

/* Drop the verdict at index position p: off the index, off the age list, onto the
 * free list. O(1) expected. */
static void drop_at(gptps_retry *r, size_t p)
{
    uint32_t s1 = r->idx[p];
    verdict *v = &r->pend[s1 - 1];
    idx_del(r, p);
    if (v->prev) r->pend[v->prev - 1].next = v->next; else r->oldest = v->next;
    if (v->next) r->pend[v->next - 1].prev = v->prev; else r->newest = v->prev;
    v->next = r->freel;
    v->prev = 0;
    r->freel = s1;
    APX_STORE_U32(&r->npend, r->npend - 1u);
}

static void drop_handle(gptps_retry *r, gptps_handle h)
{
    size_t p = find_pos(r, h);
    if (p != (size_t)-1) drop_at(r, p);
}

/* Double the pool (16 to start, MAX_PENDING at most) and rebuild the index for it.
 * The new index is taken before the pool moves, so a failure leaves the old table
 * whole. Returns 0 when it cannot grow. */
static int grow(gptps_retry *r)
{
    size_t ncap = r->cappend ? r->cappend * 2 : 16, i;
    uint32_t *nidx, s1;
    verdict *np;
    if (ncap > MAX_PENDING) return 0;
    nidx = (uint32_t *)calloc(ncap * 2, sizeof *nidx);
    if (!nidx) return 0;
    np = (verdict *)realloc(r->pend, ncap * sizeof *np);
    if (!np) { free(nidx); return 0; }
    r->pend = np;
    for (i = ncap; i-- > r->cappend;) {          /* new slots onto the free list */
        np[i].next = r->freel;
        np[i].prev = 0;
        r->freel = (uint32_t)i + 1u;
    }
    free(r->idx);
    r->idx = nidx;
    r->cappend = ncap;
    for (s1 = r->oldest; s1; s1 = np[s1 - 1].next) idx_put(r, s1);
    return 1;
}

/* Store h's verdict, replacing any it had. Returns 1 when a verdict had to be
 * forgotten to make room (never silently: the caller counts it, and says so once,
 * outside the lock). */
static int put_pend(gptps_retry *r, gptps_handle h, uint32_t wait_ms)
{
    int forgot = 0;
    uint32_t s1;
    verdict *v;
    drop_handle(r, h);
    if (!r->freel && !grow(r)) {
        if (!r->npend) { r->forgotten += 1; return 1; }   /* nowhere to keep this one */
        drop_at(r, find_pos(r, r->pend[r->oldest - 1].handle)); /* full: forget the oldest */
        forgot = 1;
    }
    s1 = r->freel;
    v = &r->pend[s1 - 1];
    r->freel = v->next;
    v->handle = h;
    v->wait_ms = wait_ms;
    v->until_ms = 0;
    v->next = 0;
    v->prev = r->newest;
    if (r->newest) r->pend[r->newest - 1].next = s1; else r->oldest = s1;
    r->newest = s1;
    APX_STORE_U32(&r->npend, r->npend + 1u);
    idx_put(r, s1);
    if (forgot) r->forgotten += 1;
    return forgot;
}

static void retry_obs(const gptps_event *ev, void *ud)
{
    gptps_retry *r = (gptps_retry *)ud;
    const gptps_measure *m, *ms;
    const rule *x;
    uint32_t attempt, wait = 0;
    int say = 0;
    switch (ev->kind) {
    case GPTPS_EV_FAILED:
        m = gptps_event_measure(ev, GPTPS_M_EXIT_CODE);
        ms = gptps_event_measure(ev, GPTPS_M_START_ERROR);   /* ABI 2.8: it never started */
        attempt = ev->attempt ? ev->attempt : 1;
        apx_mutex_lock(&r->mu);
        /* A FAILED / GPTPS_E_CANCELLED closes the handle: no retry follows and no
         * terminal event after it would forget a verdict stored now. */
        x = ev->status == GPTPS_E_CANCELLED ? NULL
          : find_rule(r, ev->task_name, attempt, ev->status,
                      !ms && m && m->value <= 0xFFFFFFFFu, m ? (uint32_t)m->value : 0, ms != NULL);
        if (x) wait = rule_wait(r, x, attempt);
        if (wait) {
            if (put_pend(r, ev->handle, wait) && !r->forgot_said) { r->forgot_said = 1; say = 1; }
        } else {
            drop_handle(r, ev->handle);                       /* this failure has no verdict */
        }
        apx_mutex_unlock(&r->mu);
        if (say)
            gptps_log(NULL, GPTPS_LOG_WARN, "gptps_retry: more failed items are waiting for a retry decision "
                      "than it keeps (4096); the oldest decision was dropped and that item retries as its "
                      "policy says. gptps_retry_forgotten() counts them");
        break;
    case GPTPS_EV_FINISHED:
    case GPTPS_EV_DEAD_LETTERED:
    case GPTPS_EV_DROPPED:
        apx_mutex_lock(&r->mu);
        drop_handle(r, ev->handle);
        apx_mutex_unlock(&r->mu);
        break;
    default:
        break;
    }
}

static gptps_admit_decision retry_fn(const gptps_constraint_input *in, uint32_t *retry_after_ms, void *ud)
{
    gptps_retry *r = (gptps_retry *)ud;
    gptps_admit_decision d = GPTPS_ADMIT;
    uint64_t now;
    size_t p;
    /* The common case, without the lock. It cannot miss this item's own verdict: that was
     * stored before the item went back to the dispatcher (top of file), and is counted
     * here until it is dropped. */
    if (!APX_LOAD_U32(&r->npend)) return GPTPS_ADMIT;
    now = in->struct_size >= offsetof(gptps_constraint_input, now_ms) + sizeof in->now_ms
        ? in->now_ms : gptps_now_ms(NULL);
    apx_mutex_lock(&r->mu);
    p = find_pos(r, in->handle);
    if (p != (size_t)-1) {
        verdict *v = &r->pend[r->idx[p] - 1];
        if (v->wait_ms == GPTPS_RETRY_NEVER) {
            drop_at(r, p);
            r->refused += 1;
            d = GPTPS_DENY;
        } else {
            if (!v->until_ms) { v->until_ms = now + v->wait_ms; r->delayed += 1; }
            if (now < v->until_ms) {
                uint64_t left = v->until_ms - now;
                *retry_after_ms = left > 0xFFFFFFFEu ? 0xFFFFFFFEu : (uint32_t)left;
                d = GPTPS_DEFER;
            } else {
                drop_at(r, p);             /* its wait is over: admitted as usual */
            }
        }
    }
    apx_mutex_unlock(&r->mu);
    return d;
}

/* The fields a rule is identified by, as its match reads them. */
static int same_rule(const rule *x, const rule *y)
{
    if (x->any != y->any || x->match != y->match || x->from != y->from) return 0;
    if (!x->any && strcmp(x->task, y->task) != 0) return 0;
    if (x->match == GPTPS_RETRY_MATCH_EXIT) return x->code == y->code;
    if (x->match == GPTPS_RETRY_MATCH_STATUS) return x->status == y->status;
    return 1;
}

/* The rule that is nx's, replaced by it, or a new one. NULL when out of memory. The
 * caller holds r->mu. */
static rule *put_rule(gptps_retry *r, const rule *nx)
{
    size_t i;
    for (i = 0; i < r->nrules; ++i) {
        rule *x = &r->rules[i];
        if (!same_rule(x, nx)) continue;
        if (r->filed && x->any && x->match == GPTPS_RETRY_MATCH_ANY && x->from == 1) {
            /* The host's first word on a rule the config file has already spoken on: the
             * file's fields stand, as they do for every value a host passes when an
             * add-on is set up. Its next word is a change like any other. */
            rule f = *x;
            *x = *nx;
            if (r->filed & F_WAIT)   x->wait_ms  = f.wait_ms;
            if (r->filed & F_MULT)   x->mult_pct = f.mult_pct;
            if (r->filed & F_MAX)    x->max_ms   = f.max_ms;
            if (r->filed & F_JITTER) x->jitter   = f.jitter;
            r->filed = 0;
        } else {
            *x = *nx;                                     /* replaces */
        }
        return x;
    }
    if (r->nrules == r->caprules) {
        size_t ncap = r->caprules ? r->caprules * 2 : 8;
        rule *nr = (rule *)realloc(r->rules, ncap * sizeof *nr);
        if (!nr) return NULL;
        r->rules = nr; r->caprules = ncap;
    }
    r->rules[r->nrules] = *nx;
    r->nrules += 1;
    return &r->rules[r->nrules - 1];
}

/* ---- settings --------------------------------------------------------------------- */

/* The rule t's settings are, or NULL while there is none - which acts, and reads, as one
 * with every field 0. Under r->mu. */
static rule *set_rule(const rset *t)
{
    size_t i;
    rule k;
    memset(&k, 0, sizeof k);
    k.any = !t->task[0]; k.match = GPTPS_RETRY_MATCH_ANY; k.from = 1;
    memcpy(k.task, t->task, sizeof k.task);
    for (i = 0; i < t->r->nrules; ++i)
        if (same_rule(&t->r->rules[i], &k)) return &t->r->rules[i];
    return NULL;
}

/* One field written. A rule that did not exist is made with a wait of 0, which is "as the
 * policy says": for every task, the lowest in WHICH RULE, that is what no rule is. */
static gptps_status set_field(rset *t, unsigned f, uint32_t v)
{
    gptps_retry *r = t->r;
    rule *x, k;
    apx_mutex_lock(&r->mu);
    x = set_rule(t);
    if (!x) {
        memset(&k, 0, sizeof k);
        k.any = !t->task[0]; k.match = GPTPS_RETRY_MATCH_ANY; k.from = 1;
        memcpy(k.task, t->task, sizeof k.task);
        x = put_rule(r, &k);
        if (!x) { apx_mutex_unlock(&r->mu); return GPTPS_E_NOMEM; }
    }
    switch (f) {
        case F_WAIT: x->wait_ms  = v; break;
        case F_MULT: x->mult_pct = v; break;
        case F_MAX:  x->max_ms   = v; break;
        default:     x->jitter   = (gptps_retry_jitter)v; break;
    }
    if (r->installing) r->filed |= f;
    apx_mutex_unlock(&r->mu);
    return GPTPS_OK;
}
static uint32_t get_field(rset *t, unsigned f)
{
    const rule *x;
    uint32_t v = 0;
    apx_mutex_lock(&t->r->mu);
    if ((x = set_rule(t)) != NULL)
        v = f == F_WAIT ? x->wait_ms : f == F_MULT ? x->mult_pct : f == F_MAX ? x->max_ms : (uint32_t)x->jitter;
    apx_mutex_unlock(&t->r->mu);
    return v;
}

/* The registry has checked the type and the range of what a write gets. */
static size_t rd_wait(void *p, char *b, size_t c)
{
    uint32_t v = get_field((rset *)p, F_WAIT);
    if (v == GPTPS_RETRY_NEVER) return (size_t)snprintf(b, c, "-1");
    return (size_t)snprintf(b, c, "%lu", (unsigned long)v);
}
static gptps_status wr_wait(void *p, const char *v)
{
    long long n = strtoll(v, NULL, 10);
    if (n < -1 || n > (long long)WAIT_TOP) return GPTPS_E_CONFIG;
    return set_field((rset *)p, F_WAIT, n < 0 ? GPTPS_RETRY_NEVER : (uint32_t)n);
}
static size_t rd_mult(void *p, char *b, size_t c)
{
    uint32_t v = get_field((rset *)p, F_MULT);
    return (size_t)snprintf(b, c, "%lu", (unsigned long)(v ? v : 100u));   /* 0 is read as 100 */
}
static gptps_status wr_mult(void *p, const char *v)
{
    unsigned long long n = strtoull(v, NULL, 10);
    if (n < 100 || n > 0xFFFFFFFFu) return GPTPS_E_CONFIG;
    return set_field((rset *)p, F_MULT, (uint32_t)n);
}
static size_t rd_max(void *p, char *b, size_t c)
{
    return (size_t)snprintf(b, c, "%lu", (unsigned long)get_field((rset *)p, F_MAX));
}
static gptps_status wr_max(void *p, const char *v)
{
    unsigned long long n = strtoull(v, NULL, 10);
    if (n > 0xFFFFFFFFu) return GPTPS_E_CONFIG;
    return set_field((rset *)p, F_MAX, (uint32_t)n);
}
static const char *const jitter_names[] = { "none", "full", "equal", NULL };   /* by gptps_retry_jitter */
static size_t rd_jitter(void *p, char *b, size_t c)
{
    return (size_t)snprintf(b, c, "%s", jitter_names[get_field((rset *)p, F_JITTER)]);
}
static gptps_status wr_jitter(void *p, const char *v)
{
    uint32_t i;
    for (i = 0; jitter_names[i]; ++i)
        if (strcmp(v, jitter_names[i]) == 0) return set_field((rset *)p, F_JITTER, i);
    return GPTPS_E_CONFIG;
}

/* Register the four settings of t's rule: "<prefix>.wait_ms" and so on. GPTPS_E_DUP, and
 * nothing said, when the first is there already; any other failure is a WARN. */
static gptps_status register_rule(gptps *e, rset *t, const char *prefix, const char *what)
{
    static const struct {
        const char *leaf; gptps_setting_type type; double min, max; const char *desc;
        size_t (*read)(void *, char *, size_t); gptps_status (*write)(void *, const char *);
    } S[] = {
        { "wait_ms", GPTPS_SETTING_INT, -1, 4294967294.0,
          "the wait gptps_retry adds before the first retry of %s, in ms, on top of the task's "
          "retry_backoff_seconds; applies to failures after a change. -1 = never retry; 0 = as the task's "
          "policy says", rd_wait, wr_wait },
        { "multiplier_pct", GPTPS_SETTING_UINT, 100, 4294967295.0,
          "how that wait of %s grows with each further attempt, in percent: 200 doubles it, 100 keeps it",
          rd_mult, wr_mult },
        { "max_wait_ms", GPTPS_SETTING_UINT, 0, 4294967295.0,
          "the longest that wait of %s may grow to, in ms, before jitter; 0 = no limit", rd_max, wr_max },
        { "jitter", GPTPS_SETTING_ENUM, 0, 0,
          "how that wait w of %s is spread: none; full - a draw from 0 to w; equal - from w/2 to w",
          rd_jitter, wr_jitter },
    };
    char key[NAME_MAX_LEN + 64], desc[NAME_MAX_LEN + 320], msg[NAME_MAX_LEN + 256], cur[32];
    gptps_setting_def d;
    gptps_status hs, st, first = GPTPS_OK;
    size_t i;
    hs = gptps_settings_hold(e, 1);
    for (i = 0; i < sizeof S / sizeof S[0]; ++i) {
        snprintf(key, sizeof key, "%s.%s", prefix, S[i].leaf);
        snprintf(desc, sizeof desc, S[i].desc, what);
        memset(&d, 0, sizeof d); d.struct_size = sizeof d; d.target = t; d.hot = 1;
        d.key = key; d.type = S[i].type; d.desc = desc;
        d.has_range = S[i].type != GPTPS_SETTING_ENUM; d.min = S[i].min; d.max = S[i].max;
        d.choices = S[i].type == GPTPS_SETTING_ENUM ? jitter_names : NULL;
        d.read = S[i].read; d.write = S[i].write;
        st = gptps_register_setting(e, &d);
        /* A bounded engine past its first submit says BUSY to every definition, one of a
         * setting it has included: that is a DUP too. */
        if (i == 0 && st == GPTPS_E_BUSY && gptps_settings_get(e, key, cur, sizeof cur) == GPTPS_OK) st = GPTPS_E_DUP;
        if (i == 0) first = st;
        if (i == 0 && st == GPTPS_E_DUP) break;
        if (st != GPTPS_OK) {
            snprintf(msg, sizeof msg, "gptps_retry: setting %s was not registered (%s); the rules the host sets "
                     "are in force", key, st == GPTPS_E_DUP ? "there is one already" : gptps_strerror(st));
            gptps_log(NULL, GPTPS_LOG_WARN, msg);
        }
    }
    if (hs == GPTPS_OK) (void)gptps_settings_hold(e, 0);   /* a config file's values apply */
    return first;
}

/* The settings of `task`'s own MATCH_ANY rule, which the host has just set. There already
 * after an earlier set; there again after the type was unregistered, which removed them. */
static void register_task_rule(gptps_retry *r, const char *task)
{
    char prefix[NAME_MAX_LEN + 32], what[NAME_MAX_LEN + 16];
    rset *t;
    apx_mutex_lock(&r->mu);
    for (t = r->sets; t && strcmp(t->task, task) != 0; t = t->next) {}
    if (!t && (t = (rset *)calloc(1, sizeof *t)) != NULL) {
        t->r = r;
        memcpy(t->task, task, strlen(task) + 1);
        t->next = r->sets;
        r->sets = t;
    }
    apx_mutex_unlock(&r->mu);
    if (!t) {
        gptps_log(NULL, GPTPS_LOG_WARN, "gptps_retry: no memory for a task's retry settings; the rule is in force");
        return;
    }
    snprintf(prefix, sizeof prefix, "tasks.%s.retry", task);
    snprintf(what, sizeof what, "task %s", task);
    (void)register_rule(r->e, t, prefix, what);
}

/* ---- the API ------------------------------------------------------------------------ */

gptps_status gptps_retry_install(gptps *e, gptps_retry **out)
{
    gptps_retry *r;
    gptps_status st;
    if (!e || !out) return GPTPS_E_INVAL;
    *out = NULL;
    r = (gptps_retry *)calloc(1, sizeof *r);
    if (!r) return GPTPS_E_NOMEM;
    apx_mutex_init(&r->mu);
    st = gptps_register_observer(e, retry_obs, r);
    if (st != GPTPS_OK) { gptps_retry_close(r); return st; }
    st = gptps_register_constraint(e, retry_fn, r);
    if (st != GPTPS_OK) {
        gptps_unregister_observer(e, retry_obs, r);
        gptps_retry_close(r);
        return st;
    }
    /* Last, when nothing can fail any more: a setting cannot be taken back, so one that
     * points at r must not outlive a failed install. */
    r->e = e;
    r->all.r = r;
    apx_mutex_lock(&r->mu); r->installing = 1; apx_mutex_unlock(&r->mu);
    st = register_rule(e, &r->all, "retry", "every task type without a rule of its own");
    apx_mutex_lock(&r->mu); r->installing = 0; apx_mutex_unlock(&r->mu);
    r->has_settings = st == GPTPS_OK;
    if (st == GPTPS_E_DUP)
        gptps_log(NULL, GPTPS_LOG_WARN, "gptps_retry: setting retry.wait_ms was not registered (there is one "
                  "already); this gptps_retry runs on the rules the host sets, and has no settings");
    *out = r;
    return GPTPS_OK;
}

gptps_status gptps_retry_set(gptps_retry *r, const gptps_retry_rule *in)
{
    rule nx;
    int made;
    if (!r || !in || in->struct_size < offsetof(gptps_retry_rule, jitter) + sizeof in->jitter)
        return GPTPS_E_INVAL;
    if (in->task_name && strlen(in->task_name) > NAME_MAX_LEN) return GPTPS_E_INVAL;
    if (in->match != GPTPS_RETRY_MATCH_ANY && in->match != GPTPS_RETRY_MATCH_STATUS &&
        in->match != GPTPS_RETRY_MATCH_EXIT && in->match != GPTPS_RETRY_MATCH_START)
        return GPTPS_E_INVAL;
    if (in->jitter != GPTPS_RETRY_JITTER_NONE && in->jitter != GPTPS_RETRY_JITTER_FULL &&
        in->jitter != GPTPS_RETRY_JITTER_EQUAL)
        return GPTPS_E_INVAL;
    if (in->multiplier_pct > 0 && in->multiplier_pct < 100) return GPTPS_E_INVAL;   /* a shrinking backoff */
    /* OK is never a failure, and a FAILED / GPTPS_E_CANCELLED has no retry to decide:
     * a rule for either could never fire, so it is a mistake worth saying at setup */
    if (in->match == GPTPS_RETRY_MATCH_STATUS &&
        (in->status == GPTPS_OK || in->status == GPTPS_E_CANCELLED))
        return GPTPS_E_INVAL;
    memset(&nx, 0, sizeof nx);
    nx.any = in->task_name == NULL;
    if (in->task_name) memcpy(nx.task, in->task_name, strlen(in->task_name) + 1);
    nx.match = in->match;
    nx.status = in->match == GPTPS_RETRY_MATCH_STATUS ? in->status : GPTPS_OK;
    nx.code = in->match == GPTPS_RETRY_MATCH_EXIT ? in->exit_code : 0;
    nx.from = in->from_attempt ? in->from_attempt : 1;
    nx.wait_ms = in->wait_ms;
    nx.mult_pct = in->multiplier_pct;
    nx.max_ms = in->max_wait_ms;
    nx.jitter = in->jitter;
    apx_mutex_lock(&r->mu);
    made = put_rule(r, &nx) != NULL;
    apx_mutex_unlock(&r->mu);
    if (!made) return GPTPS_E_NOMEM;
    if (!nx.any && nx.match == GPTPS_RETRY_MATCH_ANY && nx.from == 1 && nx.task[0] && r->has_settings)
        register_task_rule(r, nx.task);
    return GPTPS_OK;
}

static gptps_status set_simple(gptps_retry *r, const char *task_name, gptps_retry_match match,
                               gptps_status status, uint32_t exit_code, uint32_t wait_ms)
{
    gptps_retry_rule x;
    memset(&x, 0, sizeof x);
    x.struct_size = sizeof x;
    x.task_name = task_name;
    x.match = match;
    x.status = status;
    x.exit_code = exit_code;
    x.wait_ms = wait_ms;
    return gptps_retry_set(r, &x);
}

gptps_status gptps_retry_on_exit(gptps_retry *r, const char *task_name, uint32_t exit_code,
                                 uint32_t wait_ms)
{
    return set_simple(r, task_name, GPTPS_RETRY_MATCH_EXIT, GPTPS_OK, exit_code, wait_ms);
}

gptps_status gptps_retry_on_start_error(gptps_retry *r, const char *task_name, uint32_t wait_ms)
{
    return set_simple(r, task_name, GPTPS_RETRY_MATCH_START, GPTPS_OK, 0, wait_ms);
}

gptps_status gptps_retry_on_status(gptps_retry *r, const char *task_name, gptps_status status,
                                   uint32_t wait_ms)
{
    return set_simple(r, task_name, GPTPS_RETRY_MATCH_STATUS, status, 0, wait_ms);
}

void gptps_retry_seed(gptps_retry *r, uint64_t seed)
{
    if (!r) return;
    apx_mutex_lock(&r->mu);
    r->rng = seed;
    apx_mutex_unlock(&r->mu);
}

uint64_t gptps_retry_forgotten(const gptps_retry *r)
{
    uint64_t n;
    if (!r) return 0;
    apx_mutex_lock((apx_mutex *)&r->mu);
    n = r->forgotten;
    apx_mutex_unlock((apx_mutex *)&r->mu);
    return n;
}

uint64_t gptps_retry_refused(const gptps_retry *r)
{
    uint64_t n;
    if (!r) return 0;
    apx_mutex_lock((apx_mutex *)&r->mu);
    n = r->refused;
    apx_mutex_unlock((apx_mutex *)&r->mu);
    return n;
}

uint64_t gptps_retry_delayed(const gptps_retry *r)
{
    uint64_t n;
    if (!r) return 0;
    apx_mutex_lock((apx_mutex *)&r->mu);
    n = r->delayed;
    apx_mutex_unlock((apx_mutex *)&r->mu);
    return n;
}

void gptps_retry_close(gptps_retry *r)
{
    if (!r) return;
    while (r->sets) { rset *t = r->sets; r->sets = t->next; free(t); }
    free(r->rules);
    free(r->pend);
    free(r->idx);
    apx_mutex_destroy(&r->mu);
    free(r);
}
