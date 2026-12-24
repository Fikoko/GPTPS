/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * settings.c - the generic, typed settings registry (Phase 1 of the settings
 * subsystem). It is SCHEMA + ACCESSOR BINDING only: each entry stores metadata
 * plus a target pointer and read/write callbacks. The live engine / add-on state
 * remains the single source of truth, so displayed values never drift. This TU
 * never sees `struct gptps` or any add-on layout - it only ever calls
 * entry->read(target, ...) / entry->write(target, value).
 *
 * Validation (range / enum / type-parseable) happens HERE, before write() is
 * called - the validation that the raw TOML path lacks.
 */
#include "gptps.h"
#include "gptps_hal.h"
#include "gptps_internal.h"

#include <errno.h>
#include <float.h>
#include <locale.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef struct gptps_setting_entry {
    char                *key;       /* these three point into the entry's own block: */
    char                *desc;      /* one allocation per setting (entry_make), freed */
    char                *defval;    /* whole; defval is the value rendered at registration */
    gptps_setting_type   type;
    int                  hot, has_range;
    double               min, max;
    const char *const   *choices;   /* borrowed (must be static / outlive engine) */
    void                *target;
    const void          *owner;     /* reg whose unregister removes it, or NULL */
    size_t             (*read)(void *, char *, size_t);
    gptps_status       (*write)(void *, const char *);
    int                  mark;      /* transient, used while serializing */
    const void          *tag;       /* the add-on load that registered it, while one runs */
    int                  dirty;     /* last set live (gptps_settings_set), not by a file */
    int                  nosave;    /* a statistic, not configuration: save leaves it out */
    uint32_t             hash;      /* of key (gptps_hash_bytes), for the key index */
    struct gptps_setting_entry *next, *prev;          /* registration order */
    struct gptps_setting_entry *own_next, *own_prev;  /* its owner's chain (see `chained`) */
} gptps_setting_entry;

typedef struct gptps_setting_watcher {
    gptps_settings_cb            cb;
    void                        *ud;
    int                          files;  /* an add-on's: hears a config file's values too */
    const void                  *tag;    /* the add-on load that registered it, while one runs */
    uint32_t                     off;    /* its add-on's setup failed (acquire/release: it is
                                          * read by notifiers without the lock) */
    struct gptps_setting_watcher *next;  /* set once, at creation: notifiers walk it unlocked */
} gptps_setting_watcher;

/* The list keeps registration order, which enumeration and save show. Three indexes
 * sit beside it, because every walk of it was O(s) per call and registration made
 * that quadratic: registering t tasks looked each of their k keys up among the k*t
 * already there (1,600 tasks took 8 s, nearly all of it in the duplicate check).
 *  - kidx: the entries by key, open addressing with linear probing at a load of at
 *    most 1/2 and no tombstones (removal shifts back, as hidx_del does). Expected
 *    O(L) per lookup.
 *  - oidx: the head of each owner's chain (own_next), so a type's unregister visits
 *    its own k entries, not all s. Unowned keys under "tasks." form one more chain
 *    (owner NULL): an unregister also removes a host's keys under the type's prefix.
 *  - vec: the entries by position, for gptps_settings_get_info(index). A removal only
 *    marks it stale; the next read refills it in place - its room never shrinks below
 *    n, so that read allocates nothing (settings reads are allocation-free in bounded
 *    mode, docs/BOUNDED.md).
 * They grow only where a setting is added, before any seal. When growing one fails,
 * it is dropped and the old walk of the list takes its place until the next add
 * manages to rebuild it: a setting is never refused, nor a batch of them made to fail
 * part-way (publish_locked), because an index could not grow. Cost: 8 bytes a slot,
 * some 32-48 bytes a setting in all. */
struct gptps_settings {
    gptps_mutex           *m;
    gptps_setting_entry   *head, *tail;
    size_t                 n;
    gptps_setting_watcher *watchers;
    gptps_setting_entry  **kidx;     /* NULL: walk the list */
    size_t                 kcap;
    gptps_setting_entry  **oidx;     /* NULL: walk the list */
    size_t                 ocap, on; /* on: chains in it */
    gptps_setting_entry  **vec;      /* NULL: walk the list; else vcap >= n */
    size_t                 vcap;
    int                    vstale;   /* a removal since vec was filled */
    gptps_mutex           *wm;       /* a leaf, inside m: guards the two below */
    uint64_t               wtid;     /* the thread in a write accessor now (writes are one at a time) */
    int                    won;
};

#define SIDX_MIN 64     /* a fresh index's slots: no rebuild for the first 32 settings */

/* Whether the entry is on an owner chain: every owned one, and the unowned ones a
 * type's unregister may remove by prefix (gptps_settings_remove_task). */
static int chained(const gptps_setting_entry *e)
{
    return e->owner != NULL || strncmp(e->key, "tasks.", 6) == 0;
}

static uint32_t owner_hash(const void *owner)
{
    return gptps_hash_bytes(GPTPS_HASH_SEED, (const char *)&owner, sizeof owner);
}

/* The slot an entry hashes to: by key in kidx, by owner in oidx. */
static size_t sidx_home(const gptps_setting_entry *e, int by_owner, size_t cap)
{
    return (size_t)(by_owner ? owner_hash(e->owner) : e->hash) & (cap - 1);
}

static void sidx_put(gptps_setting_entry **t, size_t cap, gptps_setting_entry *e, int by_owner)
{
    size_t i = sidx_home(e, by_owner, cap);
    while (t[i]) i = (i + 1) & (cap - 1);
    t[i] = e;
}

/* Empty slot i, shifting back what probed past it (Knuth's Algorithm R): no
 * tombstones, so a table that sees many removals never fills up with them. */
static void sidx_del_at(gptps_setting_entry **t, size_t cap, size_t i, int by_owner)
{
    size_t j = i, k;
    for (;;) {
        j = (j + 1) & (cap - 1);
        if (!t[j]) { t[i] = NULL; return; }
        k = sidx_home(t[j], by_owner, cap);
        /* t[j] stays when its home lies cyclically in (i, j]: moving it to i would put
         * it before its home, where a probe never looks */
        if (i <= j ? (i < k && k <= j) : (i < k || k <= j)) continue;
        t[i] = t[j];
        i = j;
    }
}

static size_t sidx_cap_for(size_t n)
{
    size_t cap = SIDX_MIN;
    while (cap < 2 * n + 2) cap *= 2;
    return cap;
}

/* Fill the key and owner indexes afresh from the list, sized for n + 1 entries and
 * chains: when one is missing (it failed to grow) or would pass half full. Out of
 * memory drops it. Caller holds r->m. */
static void sidx_reserve(gptps_settings *r)
{
    gptps_setting_entry *e;
    if (!r->kidx || 2 * (r->n + 1) > r->kcap) {
        size_t cap = sidx_cap_for(r->n + 1);
        gptps_setting_entry **t = (gptps_setting_entry **)gptps_calloc(cap, sizeof *t);
        gptps_free(r->kidx);
        r->kidx = t; r->kcap = t ? cap : 0;
        for (e = r->head; t && e; e = e->next) sidx_put(t, cap, e, 0);
    }
    if (!r->oidx || 2 * (r->on + 1) > r->ocap) {
        size_t cap, chains = 0;
        gptps_setting_entry **t;
        for (e = r->head; e; e = e->next) if (chained(e) && !e->own_prev) ++chains;
        cap = sidx_cap_for(chains + 1);
        t = (gptps_setting_entry **)gptps_calloc(cap, sizeof *t);
        gptps_free(r->oidx);
        r->oidx = t; r->ocap = t ? cap : 0; r->on = t ? chains : 0;
        for (e = r->head; t && e; e = e->next) if (chained(e) && !e->own_prev) sidx_put(t, cap, e, 1);
    }
    if (!r->vec || r->n + 1 > r->vcap) {
        size_t cap = r->vcap ? r->vcap * 2 : SIDX_MIN;
        gptps_setting_entry **v;
        while (cap < r->n + 1) cap *= 2;
        v = (gptps_setting_entry **)gptps_realloc(r->vec, cap * sizeof *v);
        if (!v) { gptps_free(r->vec); r->vec = NULL; r->vcap = 0; }
        else if (!r->vec) { r->vec = v; r->vcap = cap; r->vstale = 1; }   /* filled at the next read */
        else { r->vec = v; r->vcap = cap; }
    }
}

/* The slot in oidx holding `owner`'s chain, or (size_t)-1. */
static size_t oidx_slot(const gptps_settings *r, const void *owner)
{
    size_t i;
    if (!r->oidx) return (size_t)-1;
    for (i = (size_t)owner_hash(owner) & (r->ocap - 1); r->oidx[i]; i = (i + 1) & (r->ocap - 1))
        if (r->oidx[i]->owner == owner) return i;
    return (size_t)-1;
}

/* Link a new entry in: the list's tail, the indexes, its owner's chain. Never
 * fails (see struct gptps_settings). Caller holds r->m. */
static void entry_link(gptps_settings *r, gptps_setting_entry *e)
{
    sidx_reserve(r);
    e->next = NULL; e->prev = r->tail;
    e->own_next = e->own_prev = NULL;
    if (r->tail) r->tail->next = e; else r->head = e;
    r->tail = e;
    if (r->kidx) sidx_put(r->kidx, r->kcap, e, 0);
    if (r->vec && !r->vstale) r->vec[r->n] = e;
    r->n += 1;
    if (chained(e)) {
        size_t s = oidx_slot(r, e->owner);
        gptps_setting_entry *h = NULL;
        gptps_setting_entry *x;
        if (s != (size_t)-1) h = r->oidx[s];
        else if (!r->oidx)              /* no index: the chain's head is the one with no prev */
            for (x = r->head; x && x != e; x = x->next)
                if (chained(x) && x->owner == e->owner && !x->own_prev) { h = x; break; }
        e->own_next = h;                /* the new entry heads its chain */
        if (h) h->own_prev = e;
        if (s != (size_t)-1) r->oidx[s] = e;
        else if (r->oidx) { sidx_put(r->oidx, r->ocap, e, 1); r->on += 1; }
    }
}

/* Unlink an entry and free it. Allocates nothing. Caller holds r->m. */
static void entry_unlink(gptps_settings *r, gptps_setting_entry *e)
{
    size_t i;
    if (e->prev) e->prev->next = e->next; else r->head = e->next;
    if (e->next) e->next->prev = e->prev; else r->tail = e->prev;
    if (r->kidx) {
        for (i = (size_t)e->hash & (r->kcap - 1); r->kidx[i] != e; i = (i + 1) & (r->kcap - 1)) { }
        sidx_del_at(r->kidx, r->kcap, i, 0);
    }
    if (chained(e)) {
        if (e->own_next) e->own_next->own_prev = e->own_prev;
        if (e->own_prev) e->own_prev->own_next = e->own_next;
        else if ((i = oidx_slot(r, e->owner)) != (size_t)-1) {    /* it headed the chain */
            if (e->own_next) r->oidx[i] = e->own_next;
            else { sidx_del_at(r->oidx, r->ocap, i, 1); r->on -= 1; }
        }
    }
    r->vstale = 1;
    r->n -= 1;
    gptps_free(e);
}

/* One block for the entry and its three strings, the default at its own length:
 * most defaults are "0" or "false", and a fixed 256-byte buffer each, with the key
 * and the description apart, was four allocations and some 450 bytes a setting. */
static gptps_setting_entry *entry_make(const gptps_setting_def *def, const void *owner, const char *defval)
{
    size_t kn = strlen(def->key) + 1, dn = strlen(def->desc ? def->desc : "") + 1, vn = strlen(defval) + 1;
    gptps_setting_entry *e = (gptps_setting_entry *)gptps_calloc(1, sizeof *e + kn + dn + vn);
    if (!e) return NULL;
    e->key = (char *)(e + 1);
    e->desc = e->key + kn;
    e->defval = e->desc + dn;
    memcpy(e->key, def->key, kn);
    memcpy(e->desc, def->desc ? def->desc : "", dn);
    memcpy(e->defval, defval, vn);
    e->hash = gptps_hash_bytes(GPTPS_HASH_SEED, def->key, kn - 1);
    e->type = def->type; e->hot = def->hot; e->has_range = def->has_range;
    e->min = def->min; e->max = def->max; e->choices = def->choices;
    e->target = def->target; e->read = def->read; e->write = def->write;
    e->owner = owner;
    return e;
}

gptps_settings *gptps_settings_create(void)
{
    gptps_settings *r = (gptps_settings *)gptps_calloc(1, sizeof *r);
    if (!r) return NULL;
    r->m = gptps_mutex_create();
    r->wm = gptps_mutex_create();
    if (!r->m || !r->wm) {
        if (r->m) gptps_mutex_destroy(r->m);
        if (r->wm) gptps_mutex_destroy(r->wm);
        gptps_free(r);
        return NULL;
    }
    return r;
}

static gptps_setting_entry *setting_find(gptps_settings *r, const char *key);
/* Whether this thread is in a write accessor, and so holds the settings lock. */
int gptps_settings_writing(gptps_settings *r)
{
    int yes;
    gptps_mutex_lock(r->wm);
    yes = r->won && r->wtid == gptps_hal_thread_id();
    gptps_mutex_unlock(r->wm);
    return yes;
}
/* For a thread that is: whether a setting has this key. */
int gptps_settings_has_held(gptps_settings *r, const char *key) { return key && setting_find(r, key) != NULL; }
static void writer_set(gptps_settings *r, int on)
{
    gptps_mutex_lock(r->wm);
    r->won = on; r->wtid = gptps_hal_thread_id();
    gptps_mutex_unlock(r->wm);
}

void gptps_settings_destroy(gptps_settings *r)
{
    gptps_setting_entry *e;
    if (!r) return;
    e = r->head;
    while (e) { gptps_setting_entry *n = e->next; gptps_free(e); e = n; }
    { gptps_setting_watcher *w = r->watchers; while (w) { gptps_setting_watcher *n = w->next; gptps_free(w); w = n; } }
    gptps_free(r->kidx); gptps_free(r->oidx); gptps_free(r->vec);
    gptps_mutex_destroy(r->wm);
    gptps_mutex_destroy(r->m);
    gptps_free(r);
}

static gptps_setting_entry *setting_find(gptps_settings *r, const char *key);

gptps_status gptps_settings_watch_add(gptps_settings *r, gptps_settings_cb cb, void *ud, int files,
                                      const void *tag)
{
    gptps_setting_watcher *w;
    if (!r || !cb) return GPTPS_E_INVAL;
    w = (gptps_setting_watcher *)gptps_calloc(1, sizeof *w);
    if (!w) return GPTPS_E_NOMEM;
    w->cb = cb; w->ud = ud; w->files = files; w->tag = tag;
    gptps_mutex_lock(r->m); w->next = r->watchers; r->watchers = w; gptps_mutex_unlock(r->m);
    return GPTPS_OK;
}

/* A failed add-on load: its watchers hear nothing more, and its settings go - their
 * accessors and targets are the add-on's, set up by a setup that did not finish.
 * By the load's tag, so another thread's watcher or setting registered meanwhile is
 * left alone. A watcher is switched off, not freed: notifiers walk the list without
 * the lock. (One already past its `off` check may still be calling it.) */
void gptps_settings_forget_tag(gptps_settings *r, const void *tag)
{
    gptps_setting_watcher *w;
    gptps_setting_entry *e;
    if (!r || !tag) return;
    gptps_mutex_lock(r->m);
    for (w = r->watchers; w; w = w->next)
        if (w->tag == tag) gptps_hal_store_release_u32(&w->off, 1);
    e = r->head;
    while (e) {
        gptps_setting_entry *next = e->next;
        if (e->tag == tag) entry_unlink(r, e);
        e = next;
    }
    gptps_mutex_unlock(r->m);
}

/* The add-on load registering `key` now (gptps_register_setting, inside a setup). */
void gptps_settings_set_tag(gptps_settings *r, const char *key, const void *tag)
{
    gptps_setting_entry *e;
    if (!r || !key) return;
    gptps_mutex_lock(r->m);
    if ((e = setting_find(r, key)) != NULL) e->tag = tag;
    gptps_mutex_unlock(r->m);
}


/* caller holds r->m */
static gptps_setting_entry *setting_find(gptps_settings *r, const char *key)
{
    gptps_setting_entry *e;
    if (r->kidx) {
        uint32_t h = gptps_hash_bytes(GPTPS_HASH_SEED, key, strlen(key));
        size_t i;
        for (i = (size_t)h & (r->kcap - 1); (e = r->kidx[i]) != NULL; i = (i + 1) & (r->kcap - 1))
            if (e->hash == h && strcmp(e->key, key) == 0) return e;
        return NULL;
    }
    for (e = r->head; e; e = e->next) if (strcmp(e->key, key) == 0) return e;
    return NULL;
}


gptps_status gptps_settings_add(gptps_settings *r, const gptps_setting_def *def)
{
    return gptps_settings_add_owned(r, def, NULL);
}

gptps_status gptps_settings_add_owned(gptps_settings *r, const gptps_setting_def *def,
                                      const void *owner)
{
    gptps_setting_entry *e;
    char dv[GPTPS_SETTINGS_VALUE_MAX];
    if (!r || !def || !def->key || !def->read || !def->write) return GPTPS_E_INVAL;
    gptps_mutex_lock(r->m);
    if (setting_find(r, def->key)) { gptps_mutex_unlock(r->m); return GPTPS_E_DUP; }
    dv[0] = 0;
    def->read(def->target, dv, sizeof dv);    /* snapshot the default */
    dv[sizeof dv - 1] = 0;
    if (!(e = entry_make(def, owner, dv))) { gptps_mutex_unlock(r->m); return GPTPS_E_NOMEM; }
    entry_link(r, e);
    gptps_mutex_unlock(r->m);
    return GPTPS_OK;
}

/* ---- settings made first, published at once (gptps_internal.h) ---- */
gptps_status gptps_settings_prepare(const gptps_setting_def *def, const void *owner,
                                    const char *defval, gptps_setting_prep **out)
{
    char dv[GPTPS_SETTINGS_VALUE_MAX];
    if (!out) return GPTPS_E_INVAL;
    *out = NULL;
    if (!def || !def->key || !def->read || !def->write) return GPTPS_E_INVAL;
    dv[0] = 0;
    if (defval) snprintf(dv, sizeof dv, "%s", defval);
    else        def->read(def->target, dv, sizeof dv);   /* no lock held */
    dv[sizeof dv - 1] = 0;
    if (!(*out = entry_make(def, owner, dv))) return GPTPS_E_NOMEM;
    return GPTPS_OK;
}

void gptps_settings_prep_free(gptps_setting_prep *p)
{
    gptps_free(p);
}

void gptps_settings_lock(gptps_settings *r)   { gptps_mutex_lock(r->m); }
void gptps_settings_unlock(gptps_settings *r) { gptps_mutex_unlock(r->m); }

int gptps_settings_publish_locked(gptps_settings *r, gptps_setting_prep *p)
{
    if (setting_find(r, p->key)) return 0;      /* someone else's: it stays theirs */
    entry_link(r, p);
    return 1;
}

size_t gptps_settings_size(gptps_settings *r)
{
    size_t n;
    if (!r) return 0;
    gptps_mutex_lock(r->m); n = r->n; gptps_mutex_unlock(r->m);
    return n;
}

static int has_prefix(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }

/* Whether an unowned key under `prefix` goes with the type: not when it lies under a
 * live sibling's own prefix as well. */
static int host_key_goes(const gptps_setting_entry *e, const char *prefix, const char *const *keep, size_t nkeep)
{
    size_t k;
    if (e->owner || !prefix || !has_prefix(e->key, prefix)) return 0;   /* a host's key under this type's prefix */
    for (k = 0; k < nkeep; ++k)
        if (has_prefix(e->key, keep[k])) return 0;                      /* ...or a live sibling's */
    return 1;
}

size_t gptps_settings_remove_task(gptps_settings *r, const void *owner, const char *prefix,
                                  const char *const *keep, size_t nkeep)
{
    gptps_setting_entry *e, *next;
    size_t removed = 0, s;
    if (!r || !owner) return 0;
    gptps_mutex_lock(r->m);
    if (r->oidx && (!prefix || has_prefix(prefix, "tasks."))) {
        /* The type's own chain, then the chain of unowned "tasks." keys: O(k + u) for
         * its k settings and the host's u keys under "tasks.", where walking the list
         * made unregistering t types one by one O(t * s). A prefix outside "tasks."
         * could name keys off that chain, so it takes the walk below. */
        if ((s = oidx_slot(r, owner)) != (size_t)-1)
            for (e = r->oidx[s]; e; e = next) { next = e->own_next; entry_unlink(r, e); ++removed; }
        if (prefix && (s = oidx_slot(r, NULL)) != (size_t)-1)
            for (e = r->oidx[s]; e; e = next) {
                next = e->own_next;
                if (host_key_goes(e, prefix, keep, nkeep)) { entry_unlink(r, e); ++removed; }
            }
    } else {
        for (e = r->head; e; e = next) {
            next = e->next;
            if (e->owner == owner || host_key_goes(e, prefix, keep, nkeep)) { entry_unlink(r, e); ++removed; }
        }
    }
    gptps_mutex_unlock(r->m);
    return removed;
}

/* parse + range/enum check; 0 = invalid, 1 = ok */
/* A number as a config file writes it: a sign, digits, and for one that need not be
 * whole a fraction and an exponent - no spaces, no hex, no inf or nan. Every number
 * a setting takes is one of these, so whatever a save writes reads back the same
 * (docs/CONFIG.md). The parser holds the file to the same grammar. */
int gptps_settings_plain_number(const char *v, int whole)
{
    const char *p = v;
    int digits = 0;
    if (!p) return 0;
    if (*p == '+' || *p == '-') ++p;
    while (*p >= '0' && *p <= '9') { ++p; ++digits; }
    if (!whole && *p == '.') { ++p; while (*p >= '0' && *p <= '9') { ++p; ++digits; } }
    if (!digits) return 0;
    if (!whole && (*p == 'e' || *p == 'E')) {
        int ed = 0;
        ++p;
        if (*p == '+' || *p == '-') ++p;
        while (*p >= '0' && *p <= '9') { ++p; ++ed; }
        if (!ed) return 0;
    }
    return *p == 0;
}

/* Numbers as the C locale reads and writes them, whatever LC_NUMERIC the host set
 * (a GUI toolkit's init usually sets it from the environment): a config file says
 * 1.5, where a German locale's strtod stops at the '.' and its printf writes 1,5. */
double gptps_strtod_c(const char *s, char **end)
{
    const char *dp = localeconv()->decimal_point;
    char buf[2 * GPTPS_SETTINGS_VALUE_MAX], *e2;
    size_t dl, n = strlen(s), i, w = 0, dot = (size_t)-1, used;
    double v;
    if (!dp || !*dp || !strcmp(dp, ".") || n + 16 >= sizeof buf) return strtod(s, end);
    dl = strlen(dp);
    for (i = 0; i < n; ++i) {
        if (s[i] == '.' && dot == (size_t)-1) { memcpy(buf + w, dp, dl); w += dl; dot = i; }
        else buf[w++] = s[i];
    }
    buf[w] = 0;
    v = strtod(buf, &e2);
    used = (size_t)(e2 - buf);
    if (dot != (size_t)-1 && used > dot) used -= dl - 1;
    if (end) *end = (char *)s + used;
    return v;
}

int gptps_fmt_cut(char *buf, size_t cap, const char *fmt, ...)
{
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(cap ? buf : NULL, cap, fmt, ap);
    va_end(ap);
    return n;
}

size_t gptps_copy_cut(char *buf, size_t cap, const char *src)
{
    size_t n;
    if (!cap) return 0;
    n = strlen(src);
    if (n > cap - 1) n = cap - 1;
    memcpy(buf, src, n);
    buf[n] = 0;
    return n;
}

void gptps_fmt_double_c(char *buf, size_t cap, double v)
{
    const char *dp = localeconv()->decimal_point;
    char *at;
    int p;
    if (v > -1e15 && v < 1e15 && (double)(long long)v == v) {
        snprintf(buf, cap, "%.0f", v);     /* a whole number as one: 10, not 1e+01 */
    } else {
        for (p = 1; p <= 17; ++p) {        /* the shortest that reads back: 0.1, not 0.10000000000000001 */
            snprintf(buf, cap, "%.*g", p, v);
            if (strtod(buf, NULL) == v) break;   /* in the locale it was written in */
        }
    }
    if (dp && *dp && strcmp(dp, ".") && (at = strstr(buf, dp)) != NULL) {
        size_t dl = strlen(dp);
        *at = '.';
        memmove(at + 1, at + dl, strlen(at + dl) + 1);
    }
}

static int valid_value(const gptps_setting_entry *e, const char *v)
{
    char *end;
    if ((e->type == GPTPS_SETTING_INT || e->type == GPTPS_SETTING_UINT || e->type == GPTPS_SETTING_DOUBLE) &&
        !gptps_settings_plain_number(v, e->type != GPTPS_SETTING_DOUBLE))
        return 0;
    switch (e->type) {
        case GPTPS_SETTING_INT: {
            long long x;
            errno = 0;
            x = strtoll(v, &end, 10);
            if (end == v) return 0;
            /* strtoll SATURATES at LLONG_MIN/MAX instead of failing, so without the
             * ERANGE check a nonsense value was accepted and silently clamped to a
             * number the operator never asked for. A limit that cannot be honoured
             * has to be refused, not guessed at. */
            if (errno == ERANGE) return 0;
            while (*end == ' ' || *end == '\t') ++end;
            if (*end) return 0;
            if (e->has_range && ((double)x < e->min || (double)x > e->max)) return 0;
            return 1;
        }
        case GPTPS_SETTING_UINT: {
            unsigned long long x;
            const char *p = v; while (*p == ' ' || *p == '\t') ++p;
            if (*p == '-') return 0;
            errno = 0;
            x = strtoull(v, &end, 10);
            if (end == v) return 0;
            if (errno == ERANGE) return 0;   /* saturated to ULLONG_MAX; see above */
            while (*end == ' ' || *end == '\t') ++end;
            if (*end) return 0;
            if (e->has_range && ((double)x < e->min || (double)x > e->max)) return 0;
            return 1;
        }
        case GPTPS_SETTING_DOUBLE: {
            double x = gptps_strtod_c(v, &end);
            if (end == v || *end) return 0;
            if (!(x == x) || x > DBL_MAX || x < -DBL_MAX) return 0;     /* 1e999 is inf */
            if (e->has_range && (x < e->min || x > e->max)) return 0;
            return 1;
        }
        case GPTPS_SETTING_BOOL:
            return strcmp(v, "true") == 0 || strcmp(v, "false") == 0;
        case GPTPS_SETTING_ENUM: {
            const char *const *c;
            if (!e->choices) return 0;
            for (c = e->choices; *c; ++c) if (strcmp(*c, v) == 0) return 1;
            return 0;
        }
        case GPTPS_SETTING_STRING:
            return strlen(v) < GPTPS_SETTINGS_VALUE_MAX;
    }
    return 0;
}

/* Why a value of this shape was refused, in the operator's terms. Shared by the
 * live path and the config loader, so both say the same thing. */
void gptps_settings_explain(gptps_setting_type type, int has_range, double min, double max,
                            const char *const *choices, const char *v, char *why, size_t cap)
{
    char range[96];
    range[0] = 0;
    if (!why || !cap) return;
    if (has_range) {
        char a[40], b[40];
        gptps_fmt_double_c(a, sizeof a, min);
        gptps_fmt_double_c(b, sizeof b, max);
        snprintf(range, sizeof range, " between %s and %s", a, b);
    }
    switch (type) {
        case GPTPS_SETTING_INT:    gptps_fmt_cut(why, cap, "%s must be a whole number%s", v, range); break;
        case GPTPS_SETTING_UINT:   gptps_fmt_cut(why, cap, "%s must be a whole number%s%s", v, *range ? "" : " of 0 or more", range); break;
        case GPTPS_SETTING_DOUBLE: gptps_fmt_cut(why, cap, "%s must be a number%s", v, range); break;
        case GPTPS_SETTING_BOOL:   gptps_fmt_cut(why, cap, "%s must be true or false", v); break;
        case GPTPS_SETTING_STRING: gptps_fmt_cut(why, cap, "the value is longer than %d characters", GPTPS_SETTINGS_VALUE_MAX - 1); break;
        case GPTPS_SETTING_ENUM: {
            const char *const *c;
            size_t k = (size_t)gptps_fmt_cut(why, cap, "%s must be one of:", v);
            for (c = choices; c && *c && k < cap; ++c)
                k += (size_t)gptps_fmt_cut(why + k, cap - k, "%s %s", c == choices ? "" : ",", *c);
            break;
        }
    }
}

static void invalid_reason(const gptps_setting_entry *e, const char *v, char *why, size_t cap)
{
    gptps_settings_explain(e->type, e->has_range, e->min, e->max, e->choices, v, why, cap);
}

/* The type of the setting `key`: 1 and *out, or 0 when there is no such setting. */
int gptps_settings_type_of(gptps_settings *r, const char *key, gptps_setting_type *out)
{
    gptps_setting_entry *e;
    if (!r || !key) return 0;
    gptps_mutex_lock(r->m);
    if ((e = setting_find(r, key)) != NULL && out) *out = e->type;
    gptps_mutex_unlock(r->m);
    return e != NULL;
}

int gptps_settings_has(gptps_settings *r, const char *key)
{
    int has;
    if (!r || !key) return 0;
    gptps_mutex_lock(r->m);
    has = setting_find(r, key) != NULL;
    gptps_mutex_unlock(r->m);
    return has;
}

/* Edit distance (insert, delete, substitute), giving up past `cap`: a typo is a
 * near miss, and anything further is not worth suggesting. */
size_t gptps_edit_distance(const char *a, const char *b, size_t cap)
{
    size_t la = strlen(a), lb = strlen(b), i, j, row[257];
    if (la > 256 || lb > 256) return cap + 1;
    if ((la > lb ? la - lb : lb - la) > cap) return cap + 1;
    for (j = 0; j <= lb; ++j) row[j] = j;
    for (i = 1; i <= la; ++i) {
        size_t diag = row[0], best;
        row[0] = i; best = row[0];
        for (j = 1; j <= lb; ++j) {
            size_t up = row[j], v = diag + (a[i - 1] != b[j - 1]);
            if (row[j - 1] + 1 < v) v = row[j - 1] + 1;
            if (up + 1 < v) v = up + 1;
            diag = up; row[j] = v;
            if (v < best) best = v;
        }
        if (best > cap) return cap + 1;
    }
    return row[lb];
}

/* The registered key nearest `key`, if it is a near miss: a typo's likely intent.
 * 1 and `buf` filled, or 0. */
int gptps_settings_closest(gptps_settings *r, const char *key, char *buf, size_t cap)
{
    gptps_setting_entry *e;
    size_t best = (size_t)-1, limit = strlen(key) / 4 < 2 ? 2 : strlen(key) / 4;
    if (!r || !key || !buf || !cap) return 0;
    gptps_mutex_lock(r->m);
    for (e = r->head; e; e = e->next) {
        size_t d = gptps_edit_distance(key, e->key, limit);
        if (d <= limit && d < best) { best = d; gptps_copy_cut(buf, cap, e->key); }
    }
    gptps_mutex_unlock(r->m);
    return best != (size_t)-1;
}

gptps_status gptps_settings_get_by(gptps_settings *r, const char *key, char *buf, size_t cap)
{
    gptps_setting_entry *e;
    if (!r || !key || !buf || cap == 0) return GPTPS_E_INVAL;
    gptps_mutex_lock(r->m);
    e = setting_find(r, key);
    if (e) e->read(e->target, buf, cap);
    gptps_mutex_unlock(r->m);
    return e ? GPTPS_OK : GPTPS_E_NOTFOUND;
}

/* validate + apply one entry; caller holds r->m. *by_write: the write accessor
 * answered (the value passed the registry's own checks). *writing (may be NULL) is 1
 * exactly while the write accessor runs - not while the watchers run after it. */
static gptps_status apply_entry(gptps_settings *r, gptps_setting_entry *e, const char *value, char *why, size_t whylen,
                                int *by_write, int *writing)
{
    gptps_status st;
    if (!valid_value(e, value)) {
        if (why && whylen) invalid_reason(e, value, why, whylen);
        return GPTPS_E_CONFIG;
    }
    *by_write = 1;
    if (writing) *writing = 1;
    writer_set(r, 1);
    st = e->write(e->target, value);     /* write_fn takes the target's own lock */
    writer_set(r, 0);
    if (writing) *writing = 0;
    if (st != GPTPS_OK && why && whylen) gptps_fmt_cut(why, whylen, "%s was refused (%s)", value, gptps_strerror(st));
    return st;
}

/* The one path a value takes, from a file or live (docs/CONFIG.md). `live` records
 * which, for save: a value set live is the operator's change, one a file set is
 * already in a file. */
static gptps_status set_value(gptps_settings *r, const char *key, const char *value,
                              char *why, size_t whylen, int live, int *by_write, int *writing,
                              gptps_settings_check_fn check, void *check_ud)
{
    gptps_setting_entry *e;
    gptps_setting_watcher *head = NULL;
    gptps_status st;
    char applied[GPTPS_SETTINGS_VALUE_MAX], typed[GPTPS_SETTINGS_VALUE_MAX];
    int ok = 0, wrote = 0;
    if (why && whylen) why[0] = 0;
    if (by_write) *by_write = 0;
    if (!r || !key || !value) return GPTPS_E_INVAL;
    gptps_mutex_lock(r->m);
    e = setting_find(r, key);
    if (!e) { gptps_mutex_unlock(r->m); return GPTPS_E_NOTFOUND; }
    if (check && !check(e->type, check_ud, why, whylen)) { gptps_mutex_unlock(r->m); return GPTPS_E_CONFIG; }
    if (live && e->type != GPTPS_SETTING_STRING && strlen(value) < sizeof typed) {
        /* What a person types into a dashboard, or a form posts, may carry white
         * space at either end; for anything but a string it is not part of the
         * value. A file's value comes from the parser, which has trimmed it. */
        size_t n;
        while (*value && strchr(" \t\r\n\v\f", *value)) ++value;
        n = strlen(value);
        while (n && strchr(" \t\r\n\v\f", value[n - 1])) --n;
        memcpy(typed, value, n); typed[n] = 0;
        value = typed;
    }
    st = apply_entry(r, e, value, why, whylen, &wrote, writing);
    if (by_write) *by_write = wrote;
    if (st == GPTPS_OK) { applied[0] = 0; e->read(e->target, applied, sizeof applied); ok = 1; e->dirty = live; }
    head = r->watchers;                 /* the list as it is now: watchers are prepended, and a */
    gptps_mutex_unlock(r->m);           /* node's next never changes, so this walks unlocked */
    /* A host's watchers hear the live sets, as they always have: one that saves on a
     * change must not save once per key a reload reads, nor write a stale live value
     * over the file being read. An add-on's watchers hear the config file's values
     * too - that is how a plug-in learns its configuration (gptps.h). */
    if (ok) {   /* notify watchers with the lock RELEASED (register-before-use; may re-enter get) */
        gptps_setting_watcher *w;
        for (w = head; w; w = w->next)
            if ((live || w->files) && !gptps_hal_load_acquire_u32(&w->off)) w->cb(key, applied, w->ud);
    }
    return st;
}

gptps_status gptps_settings_set_by(gptps_settings *r, const char *key, const char *value)
{
    return set_value(r, key, value, NULL, 0, 1, NULL, NULL, NULL, NULL);
}

gptps_status gptps_settings_set_live(gptps_settings *r, const char *key, const char *value,
                                     char *why, size_t whylen)
{
    return set_value(r, key, value, why, whylen, 1, NULL, NULL, NULL, NULL);
}

gptps_status gptps_settings_set_text(gptps_settings *r, const char *key, const char *value,
                                     char *why, size_t whylen)
{
    return set_value(r, key, value, why, whylen, 0, NULL, NULL, NULL, NULL);
}

gptps_status gptps_settings_set_file(gptps_settings *r, const char *key, const char *value,
                                     char *why, size_t whylen, int *by_write, int *writing,
                                     gptps_settings_check_fn check, void *check_ud)
{
    return set_value(r, key, value, why, whylen, 0, by_write, writing, check, check_ud);
}

void gptps_settings_nosave(gptps_settings *r, const char *key)
{
    gptps_setting_entry *e;
    if (!r || !key) return;
    gptps_mutex_lock(r->m);
    if ((e = setting_find(r, key)) != NULL) e->nosave = 1;
    gptps_mutex_unlock(r->m);
}

gptps_status gptps_settings_info_at(gptps_settings *r, size_t index, gptps_setting_info *out)
{
    gptps_setting_entry *e;
    size_t i = 0;
    if (!r || !out) return GPTPS_E_INVAL;
    if (out->struct_size < GPTPS_SETTING_INFO_MIN_SIZE) return GPTPS_E_INVAL;
    gptps_mutex_lock(r->m);
    if (r->vec) {
        /* O(1): listing every setting by index was O(s) a call, O(s^2) a listing - a
         * dashboard that refreshes the list paid that on every refresh. Refilled in
         * place after a removal: vcap >= n, so nothing is allocated here. */
        if (r->vstale) {
            for (e = r->head; e; e = e->next) r->vec[i++] = e;
            r->vstale = 0;
        }
        e = index < r->n ? r->vec[index] : NULL;
    } else {
        for (e = r->head; e && i < index; e = e->next) ++i;
    }
    if (!e) { gptps_mutex_unlock(r->m); return GPTPS_E_NOTFOUND; }
    if (out->struct_size >= GPTPS_SETTING_INFO_COPY_SIZE) {   /* ABI 2.8: copies that outlive the entry */
        size_t kn = strlen(e->key), dn = e->desc ? strlen(e->desc) : 0;
        if (kn < sizeof out->key_copy) memcpy(out->key_copy, e->key, kn + 1);
        else out->key_copy[0] = 0;                 /* never a shortened key */
        if (dn >= sizeof out->desc_copy) {         /* cut at a character boundary */
            dn = sizeof out->desc_copy - 1;
            while (dn && ((unsigned char)e->desc[dn] & 0xC0u) == 0x80u) --dn;
        }
        if (dn) memcpy(out->desc_copy, e->desc, dn);
        out->desc_copy[dn] = 0;
    }
    out->key = e->key; out->type = e->type; out->desc = e->desc;
    out->hot = e->hot; out->has_range = e->has_range; out->min = e->min; out->max = e->max;
    out->choices = e->choices;
    out->value[0] = 0;
    e->read(e->target, out->value, sizeof out->value);
    gptps_copy_cut(out->defval, sizeof out->defval, e->defval);   /* held at its own length */
    gptps_mutex_unlock(r->m);
    return GPTPS_OK;
}

/* ---- TOML serialization (save) ----
 * gptps_settings_save writes the settings an operator changed: the values set live,
 * through gptps_settings_set. A file that exists is updated in place. A changed value
 * is rewritten on its own line, which keeps the line's key, spacing and comment; a
 * changed setting the file lacks is added next to its siblings; every other line -
 * comments, blank lines, order, keys that are not settings, values nobody changed -
 * is copied as it was. So a "0 = auto" stays auto, and a file keeps saying what its
 * author wrote. The file is parsed first, with the loader's own parser; one that does
 * not parse is not touched, since it is someone's hand-written work with a mistake in
 * it. A new file gets the changed values and those the loaded config file set - a copy
 * of that file, when it can still be read - but never a value the engine refused: the
 * setting's current value goes in its place, and a key no setting has is left out, so
 * the new file opens to what the engine runs with. */

/* leaf = after the last '.'; *seclen = bytes of the section prefix (0 if none) */
static const char *leaf_of(const char *key, size_t *seclen)
{
    const char *dot = strrchr(key, '.');
    if (!dot) { *seclen = 0; return key; }
    *seclen = (size_t)(dot - key);
    return dot + 1;
}

static int save_ws(int c)   { return c == ' ' || c == '\t' || c == '\r'; }
static int save_bare(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                     c == '_' || c == '-' || c == '.'; }

/* A string as a TOML string: quoted, with " and \ escaped and every control
 * character too, so it reads back byte for byte and stays on its line. */
static void put_quoted(FILE *f, const char *s, size_t n)
{
    size_t i;
    fputc('"', f);
    for (i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"': case '\\': fputc('\\', f); fputc(c, f); break;
            case '\n': fputs("\\n", f); break;
            case '\t': fputs("\\t", f); break;
            case '\r': fputs("\\r", f); break;
            default:
                if (c < 0x20 || c == 0x7f) fprintf(f, "\\u%04X", (unsigned)c);
                else fputc(c, f);
        }
    }
    fputc('"', f);
}

/* Whether `s` (n bytes) can be written bare as a dotted path: every part between
 * dots non-empty and of bare characters only. */
static int bare_path(const char *s, size_t n)
{
    size_t i;
    if (n == 0 || s[0] == '.' || s[n - 1] == '.') return 0;
    for (i = 0; i < n; ++i) {
        if (!save_bare((unsigned char)s[i])) return 0;
        if (s[i] == '.' && s[i + 1] == '.') return 0;
    }
    return 1;
}

/* A key: bare when it can be, quoted otherwise. */
static void put_key(FILE *f, const char *k)
{
    size_t n = strlen(k);
    if (bare_path(k, n)) fputs(k, f);
    else put_quoted(f, k, n);
}

/* A [table] line for the name's first n bytes: each part between dots bare when it
 * can be, quoted when not - [tasks."resize v2"]. */
static void put_table(FILE *f, const char *name, size_t n)
{
    size_t i = 0;
    fputc('[', f);
    for (;;) {
        size_t j = i;
        while (j < n && name[j] != '.') ++j;
        if (bare_path(name + i, j - i)) fwrite(name + i, 1, j - i, f);
        else put_quoted(f, name + i, j - i);
        if (j >= n) break;
        fputc('.', f);
        i = j + 1;
    }
    fputs("]\n", f);
}

/* A setting's current value: strings and enums quoted, the rest as they render. */
static void put_value(FILE *f, gptps_setting_entry *e)
{
    char val[GPTPS_SETTINGS_VALUE_MAX];
    val[0] = 0;
    e->read(e->target, val, sizeof val);
    if (e->type == GPTPS_SETTING_STRING || e->type == GPTPS_SETTING_ENUM) { put_quoted(f, val, strlen(val)); return; }
    fputs(val, f);
    if (e->type == GPTPS_SETTING_DOUBLE && gptps_settings_plain_number(val, 1)) {
        /* 1e30 written out as digits: an integer past what the parser reads (64
         * bits), so it is written as the float it is */
        int over;
        errno = 0;
        if (val[0] == '-') { (void)strtoll(val, NULL, 10); over = errno == ERANGE; }
        else               { (void)strtoull(val, NULL, 10); over = errno == ERANGE; }
        if (over) fputs(".0", f);
    }
}

/* limits.max_memory_gb is the file's other spelling of limits.max_memory_bytes
 * (engine.c, cfg_open_keys); a file that uses it keeps using it - while GiB can
 * say the value exactly. A count of bytes is exact as a double below 2^53, and so
 * is that count over 2^30; past it the line is rewritten in bytes. */
#define SAVE_GB_KEY    "limits.max_memory_gb"
#define SAVE_BYTES_KEY "limits.max_memory_bytes"
#define SAVE_GB_EXACT  9007199254740992ULL      /* 2^53 */
static unsigned long long setting_ull(gptps_setting_entry *e)
{
    char val[GPTPS_SETTINGS_VALUE_MAX];
    val[0] = 0;
    e->read(e->target, val, sizeof val);
    return strtoull(val, NULL, 10);
}

typedef struct {
    const char *start;          /* the line, in the file's text */
    size_t      len;            /* without its '\n' */
    long        header;         /* a [table] line: its index in the parser's tables; else -1 */
    int         comment;        /* a line with only a comment */
    long        entry;          /* key = value: its index in the parsed file; else -1 */
    size_t      block;          /* 0 before the first header; each header starts the next */
    const char *dotted;         /* a key line's key, dotted in full; else NULL */
    size_t      dlen;
} save_line;

typedef struct {
    size_t      first_line;     /* its header, or 0 */
    long        last_key;       /* its last key line; -1 if it has none */
    char        section[256];
} save_block;

typedef struct {
    gptps_setting_entry *e;
    long                 after; /* written after this line (-1: before the first) */
    int                  at_end;/* or in a new section at the end */
    size_t               skip;  /* bytes of e->key the written key leaves out */
    int                  file;  /* write `val`, the loaded file's value, not the current one */
    size_t               next;  /* the next addition after the same line, or in the same new table */
    size_t               tail;  /* a new table's first addition: its chain's last */
    char                 val[GPTPS_SETTINGS_VALUE_MAX];
} save_add;

/* The value's span in a key = value line: after '=' and its spaces, before a
 * trailing comment and the spaces before it. Quotes and escapes are read as the
 * parser reads them: an '=' in a quoted part of the key, or a '#' inside a string,
 * is not where they end. */
static void value_span(const char *l, size_t len, size_t *vs, size_t *vl)
{
    size_t i, end;
    int in_str = 0;
    for (i = 0; i < len; ++i) {                         /* the key: to the first '=' outside quotes */
        if (in_str) { if (l[i] == '\\' && i + 1 < len) ++i; else if (l[i] == '"') in_str = 0; continue; }
        if (l[i] == '"') in_str = 1;
        else if (l[i] == '=') break;
    }
    in_str = 0;
    for (++i; i < len && save_ws((unsigned char)l[i]); ++i) { }
    *vs = i;
    for (end = i; end < len; ++end) {
        if (in_str && l[end] == '\\' && end + 1 < len) { ++end; continue; }
        if (l[end] == '"') in_str = !in_str;
        else if (l[end] == '#' && !in_str) break;
    }
    while (end > i && save_ws((unsigned char)l[end - 1])) --end;
    *vl = end - i;
}

/* Whether a save writes this setting where the file does not have it: one set live,
 * with its current value; or, in a new file, one the loaded config file set, with
 * the value that file gives it - not what it resolved to here, so a "0 = auto"
 * stays auto - unless that value is one the engine refused, or not one the setting
 * takes: then with its current value, which the engine runs with. */
static int save_wants(gptps_setting_entry *e, const gptps_toml *t, gptps_settings_in_file_fn in_file, void *ud,
                      save_add *A)
{
    int k;
    A->file = 0;
    if (e->nosave) return 0;
    if (e->dirty) return 1;
    if (t || !in_file) return 0;
    A->val[0] = 0;
    if ((k = in_file(e->key, ud, A->val, sizeof A->val)) == 0) return 0;
    A->file = k == 1 && valid_value(e, A->val);
    return 1;
}

static void put_add(FILE *f, const save_add *A)
{
    put_key(f, A->e->key + A->skip);
    fputs(" = ", f);
    if (!A->file) put_value(f, A->e);
    else if (A->e->type == GPTPS_SETTING_STRING || A->e->type == GPTPS_SETTING_ENUM) put_quoted(f, A->val, strlen(A->val));
    else fputs(A->val, f);
    fputc('\n', f);
}

/* A table of byte strings to a number, for a save's lookups (write_settings): a
 * string's first insertion wins, as the first match of the scans it replaces did.
 * Open addressing, at most half full. */
typedef struct {
    const char *s;              /* NULL: empty */
    size_t      len;
    uint32_t    h;
    size_t      val;
} save_slot;

typedef struct {
    save_slot  *t;
    size_t      cap;
} save_map;

static int smap_init(save_map *m, size_t n)
{
    m->cap = 16;
    while (m->cap < 2 * n + 2) m->cap *= 2;
    m->t = (save_slot *)gptps_calloc(m->cap, sizeof *m->t);
    return m->t ? 0 : -1;
}

static size_t smap_probe(const save_map *m, const char *s, size_t len, uint32_t h)
{
    size_t i;
    for (i = (size_t)h & (m->cap - 1); m->t[i].s; i = (i + 1) & (m->cap - 1))
        if (m->t[i].h == h && m->t[i].len == len && memcmp(m->t[i].s, s, len) == 0) break;
    return i;
}

/* Insert unless present. The caller sized the table for every insertion. */
static void smap_put(save_map *m, const char *s, size_t len, uint32_t h, size_t val)
{
    size_t i = smap_probe(m, s, len, h);
    if (m->t[i].s) return;
    m->t[i].s = s; m->t[i].len = len; m->t[i].h = h; m->t[i].val = val;
}

/* The value s[0..len) maps to, or (size_t)-1. */
static size_t smap_get(const save_map *m, const char *s, size_t len)
{
    size_t i = smap_probe(m, s, len, gptps_hash_bytes(GPTPS_HASH_SEED, s, len));
    return m->t[i].s ? m->t[i].val : (size_t)-1;
}

#define SAVE_NONE ((size_t)-1)

/* `text` (`t` parsed; NULL for a new file) with the changed settings, to `f`. With
 * `refused` - `text` is a copy of the loaded file - a line whose value the engine
 * refused gets the setting's current value, or is left out if no setting has it.
 * Caller holds r->m. 0, or -1 out of memory.
 *
 * O(B + s*L) expected, for a file of B bytes and s settings of keys of L bytes: every
 * question a save asks - which line holds this key, which table is this one's, where
 * are its siblings, which additions go after this line, which go in the same new
 * table - is a lookup in a table built once, where each used to be a scan. The
 * scans made a save O(F*s + A*F + A^2) for F lines and A additions: thousands of
 * settings saved to a new file, where every one is an addition, took seconds. */
static int write_settings(gptps_settings *r, FILE *f, const char *text, const gptps_toml *t,
                          gptps_settings_in_file_fn in_file, gptps_settings_refused_fn refused, void *ud)
{
    save_line  *lines = NULL;
    save_block *blocks = NULL;
    save_add   *adds = NULL;
    char       *dots = NULL;            /* every entry line's dotted key, NUL after each */
    size_t     *after = NULL;           /* the first addition after line i-1, at [i] */
    save_map    secs = { NULL, 0 }, sibs = { NULL, 0 }, groups = { NULL, 0 };
    size_t nlines = 0, nblocks = 1, nadds = 0, cap = 0, i, j, wrote = 0, dn = 0, nsib = 0;
    long top_at = -2;                   /* block 0 has no keys: where its additions go */
    int  top_gap = 0;                   /* ... and whether a blank line follows them */
    int  gb_alias = t && gptps_toml_find_dotted(t, SAVE_GB_KEY) >= 0 && gptps_toml_find_dotted(t, SAVE_BYTES_KEY) < 0;
    const char *p = text;
    gptps_setting_entry *e;
    int rc = -1;

    /* the lines, and the blocks the headers divide them into */
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p), k = 0;
        save_line *L;
        if (nlines == cap) {
            size_t nc = cap ? cap * 2 : 64;
            save_line *grown = (save_line *)gptps_realloc(lines, nc * sizeof *grown);
            if (!grown) goto out;
            lines = grown; cap = nc;
        }
        L = &lines[nlines];
        L->start = p; L->len = len; L->header = -1; L->comment = 0; L->entry = -1; L->dotted = NULL;
        while (k < len && save_ws((unsigned char)p[k])) ++k;
        if (k < len && p[k] == '#') L->comment = 1;
        ++nlines;
        p = nl ? nl + 1 : p + len;
    }
    /* which line holds which key, and which starts which table: the parser's own
     * reading, by line number (1-based), so nothing here re-reads TOML */
    for (i = 0; t && i < gptps_toml_count(t); ++i) {
        int ln = gptps_toml_line_at(t, i);
        if (ln >= 1 && (size_t)ln <= nlines) {
            lines[ln - 1].entry = (long)i;
            dn += strlen(gptps_toml_section_at(t, i)) + strlen(gptps_toml_key_at(t, i)) + 2;
        }
    }
    for (i = 0; t && i < gptps_toml_table_count(t); ++i) {
        int ln = gptps_toml_table_line_at(t, i);
        if (ln >= 1 && (size_t)ln <= nlines) { lines[ln - 1].header = (long)i; ++nblocks; }
    }
    blocks = (save_block *)gptps_calloc(nblocks, sizeof *blocks);
    adds = (save_add *)gptps_calloc(r->n ? r->n : 1, sizeof *adds);
    dots = (char *)gptps_malloc(dn ? dn : 1);
    after = (size_t *)gptps_malloc((nlines + 1) * sizeof *after);
    if (!blocks || !adds || !dots || !after || smap_init(&secs, nblocks)) goto out;
    for (j = 0; j < nblocks; ++j) blocks[j].last_key = -1;
    for (i = 0, j = 0, dn = 0; i < nlines; ++i) {
        save_block *B;
        after[i] = SAVE_NONE;
        if (lines[i].header >= 0) {
            const char *name = gptps_toml_table_at(t, (size_t)lines[i].header);
            B = &blocks[++j];
            if (strlen(name) < sizeof B->section) memcpy(B->section, name, strlen(name) + 1);
            B->first_line = i;
            /* the first table of each name: where a setting under it goes */
            smap_put(&secs, B->section, strlen(B->section),
                     gptps_hash_bytes(GPTPS_HASH_SEED, B->section, strlen(B->section)), j);
        } else {
            B = &blocks[j];
            if (lines[i].entry >= 0) {
                const char *d;
                B->last_key = (long)i;
                lines[i].dotted = dots + dn;
                gptps_toml_dotted_at(t, (size_t)lines[i].entry, dots + dn, strlen(gptps_toml_section_at(t, (size_t)lines[i].entry)) +
                                     strlen(gptps_toml_key_at(t, (size_t)lines[i].entry)) + 2);
                lines[i].dlen = strlen(lines[i].dotted);
                dn += lines[i].dlen + 1;
                for (d = lines[i].dotted; *d; ++d) nsib += *d == '.';
            }
        }
        lines[i].block = j;
    }
    after[nlines] = SAVE_NONE;
    /* Every dotted prefix of every key, at a dot no earlier than the end of its
     * table's name, to the first line that has it: the line a setting with no table
     * of its own is written by. Only there: [tasks.x.resources] holds the sibling
     * tasks.x.resources.gpu, but cannot hold tasks.x.priority. */
    if (smap_init(&sibs, nsib)) goto out;
    for (i = 0; i < nlines; ++i) {
        size_t secl, k;
        uint32_t h = GPTPS_HASH_SEED;
        if (!lines[i].dotted) continue;
        secl = strlen(blocks[lines[i].block].section);
        for (k = 0; k < lines[i].dlen; ++k) {
            if (lines[i].dotted[k] == '.' && k >= secl) smap_put(&sibs, lines[i].dotted, k, h, i);
            h = gptps_hash_bytes(h, lines[i].dotted + k, 1);
        }
    }

    /* the settings to add, and where each goes */
    for (e = r->head; e; e = e->next) {
        size_t sl;
        save_add *A;
        long target = -1;                               /* a block */
        if (t && (gptps_toml_find_dotted(t, e->key) >= 0 || (gb_alias && !strcmp(e->key, SAVE_BYTES_KEY)))) continue;
        A = &adds[nadds];
        if (!save_wants(e, t, in_file, ud, A)) continue;
        ++nadds;
        leaf_of(e->key, &sl);
        A->e = e;
        A->next = SAVE_NONE;
        if (sl == 0 || sl >= 255) {
            target = 0; A->skip = 0;                    /* a key with no table - or one whose table
                                                         * name is past what a [table] line holds */
        } else {
            size_t at;
            if ((at = smap_get(&secs, e->key, sl)) != SAVE_NONE) {          /* its own [section] */
                target = (long)at; A->skip = sl + 1;
            } else if ((at = smap_get(&sibs, e->key, sl)) != SAVE_NONE) {   /* its siblings, as dotted keys */
                size_t secl = strlen(blocks[lines[at].block].section);
                target = (long)lines[at].block;
                A->skip = secl ? secl + 1 : 0;
            }
            if (target < 0) { A->at_end = 1; A->skip = sl + 1; continue; }
        }
        if (blocks[target].last_key >= 0) A->after = blocks[target].last_key;
        else if (target > 0) A->after = (long)blocks[target].first_line;
        else {
            /* block 0 has no keys: before the first header and the comment above it */
            if (top_at == -2) {
                if (nblocks > 1) {
                    size_t h = blocks[1].first_line;
                    while (h > 0 && lines[h - 1].comment) --h;   /* the comment over the first table */
                    top_at = (long)h - 1; top_gap = 1;
                } else {
                    top_at = (long)nlines - 1;
                }
            }
            A->after = top_at;
        }
    }
    /* each line's additions, in the order they were registered: chained from the
     * last, so each goes in at its chain's head */
    for (j = nadds; j-- > 0; ) {
        if (adds[j].at_end) continue;
        adds[j].next = after[adds[j].after + 1];
        after[adds[j].after + 1] = j;
    }

    /* the file, with the changed values rewritten and the additions in place */
    for (i = 0; i <= nlines; ++i) {
        long at = (long)i - 1;                          /* additions after line i-1 */
        int any = 0;
        for (j = after[i]; j != SAVE_NONE; j = adds[j].next) {
            put_add(f, &adds[j]);
            any = 1; ++wrote;
        }
        if (any && at == top_at && top_gap) fputc('\n', f);
        if (i == nlines) break;
        if (lines[i].entry >= 0) {
            size_t ei = (size_t)lines[i].entry;
            const char *d = lines[i].dotted;
            int gb, bad;
            gb = gb_alias && !strcmp(d, SAVE_GB_KEY);
            e = setting_find(r, gb ? SAVE_BYTES_KEY : d);
            if (e && e->nosave) e = NULL;
            /* A value the engine refused, copied, would be refused again where the copy
             * is opened: the setting's value goes there instead - the one the engine runs
             * with - and a key no setting has is left out. */
            bad = refused && refused(d, gptps_toml_text_at(t, ei), ud);
            if (bad && !e) continue;
            if (e && (e->dirty || bad)) {
                size_t vs, vl;
                value_span(lines[i].start, lines[i].len, &vs, &vl);
                if (gb && setting_ull(e) > SAVE_GB_EXACT) {
                    /* the key as the line spells it, its last part in bytes instead */
                    const char *k = gptps_toml_key_at(t, (size_t)lines[i].entry);
                    char nk[512];
                    size_t ind = 0, kl = strlen(k), pl = kl - 13;   /* less "max_memory_gb" */
                    while (ind < lines[i].len && save_ws((unsigned char)lines[i].start[ind])) ++ind;
                    /* the key is SAVE_GB_KEY or a tail of it, so pl <= 7: the bound only
                     * says so where -Wformat-truncation can see it */
                    if (pl > sizeof nk - sizeof "max_memory_bytes") pl = sizeof nk - sizeof "max_memory_bytes";
                    snprintf(nk, sizeof nk, "%.*smax_memory_bytes", (int)pl, k);
                    fwrite(lines[i].start, 1, ind, f);
                    put_key(f, nk);
                    fputs(" = ", f);
                    put_value(f, e);
                } else {
                    fwrite(lines[i].start, 1, vs, f);
                    if (gb) {
                        char g[40];
                        gptps_fmt_double_c(g, sizeof g, (double)setting_ull(e) / 1073741824.0);
                        fputs(g, f);
                    } else {
                        put_value(f, e);
                    }
                }
                fwrite(lines[i].start + vs + vl, 1, lines[i].len - vs - vl, f);
                fputc('\n', f);
                continue;
            }
        }
        fwrite(lines[i].start, 1, lines[i].len, f);
        fputc('\n', f);
    }
    /* sections the file does not have, at the end, in the order they were registered:
     * each new table's additions chained behind its first, found by the table's name */
    if (smap_init(&groups, nadds)) goto out;
    for (j = 0; j < nadds; ++j) {
        size_t sl, g;
        if (!adds[j].at_end) continue;
        leaf_of(adds[j].e->key, &sl);
        g = smap_get(&groups, adds[j].e->key, sl);
        if (g == SAVE_NONE) {
            smap_put(&groups, adds[j].e->key, sl, gptps_hash_bytes(GPTPS_HASH_SEED, adds[j].e->key, sl), j);
            adds[j].tail = j;                           /* a new table: it heads its chain */
        } else {
            adds[adds[g].tail].next = j;
            adds[g].tail = j;
            adds[j].at_end = 0;                         /* written with its table's first */
        }
    }
    for (j = 0; j < nadds; ++j) {
        size_t sl, k;
        if (!adds[j].at_end) continue;
        leaf_of(adds[j].e->key, &sl);
        if (nlines || wrote) fputc('\n', f);
        put_table(f, adds[j].e->key, sl);
        for (k = j; k != SAVE_NONE; k = adds[k].next) { put_add(f, &adds[k]); ++wrote; }
    }
    rc = 0;
out:
    gptps_free(groups.t);
    gptps_free(sibs.t);
    gptps_free(secs.t);
    gptps_free(after);
    gptps_free(dots);
    gptps_free(adds);
    gptps_free(blocks);
    gptps_free(lines);
    return rc;
}

gptps_status gptps_settings_save_to(gptps_settings *r, const char *path, const char *base,
                                    gptps_settings_in_file_fn in_file, gptps_settings_refused_fn refused,
                                    void *ud)
{
    char err[4096], msg[900], *tmp = NULL, *text = NULL;
    gptps_toml *t = NULL;
    gptps_log_level lvl = GPTPS_LOG_ERROR;
    size_t tn;
    FILE *f;
    int made = 0, copy = 0, oom = 0, why = 0;
    gptps_status st = GPTPS_OK;
    if (!r || !path) return GPTPS_E_INVAL;
    msg[0] = 0;                            /* what to log, once the lock is released */
    /* One save at a time, from reading the file to renaming its replacement into place.
     * Every save to a path writes the same "<path>.tmp": a second save let in between
     * the first's write and its rename truncated that file and wrote into it, so the
     * first renamed a half-written file into place, and the second's rename found
     * nothing left to move (GPTPS_E_IO). Reading under the lock too means a save edits
     * the file the last one left rather than a copy from before it - and, on Windows,
     * which will not replace a file another handle has open, that one save is never
     * reading the file while another renames over it.
     *
     * From here every way out goes through `out`, which releases the lock, frees what
     * was read and logs: a return in between would leave r->m held, and the next save
     * would wait for it forever. */
    gptps_mutex_lock(r->m);
    f = gptps_fopen_path(path, "rb");
    if (!f && errno == ENOENT && base && strcmp(base, path) != 0) {
        /* A new file starts as a copy of the config file the engine loaded - its
         * add-ons, [task_defaults], comments and all - with the live changes made
         * in it as in place. If that file cannot be read or no longer parses, the
         * settings alone are written, as for an engine opened without a file. Not
         * when memory ran out reading it: the file is fine, and the copy would be
         * left out of a save that reported success. */
        text = gptps_toml_read_file(base, err, sizeof err, &why);
        if (text && !(t = gptps_toml_parse_text(base, text, err, sizeof err, &oom))) { gptps_free(text); text = NULL; }
        if (oom || why == GPTPS_TOML_NOMEM) { st = GPTPS_E_NOMEM; goto out; }   /* not a return: r->m is held */
        copy = t != NULL;
        if (!t) {
            char *nl = strchr(err, '\n');
            if (nl) *nl = 0;
            snprintf(msg, sizeof msg, "settings saved to %.300s without a copy of the loaded config file: %.500s",
                     path, err);
            lvl = GPTPS_LOG_WARN;           /* logged only if the save then succeeds */
        }
    } else if (f) {
        fclose(f);
        text = gptps_toml_read_file(path, err, sizeof err, &why);
        if (text) t = gptps_toml_parse_text(path, text, err, sizeof err, &oom);
        if (!t) {
            char *nl;
            /* Out of memory reading it is not a file that does not parse: the file may
             * be fine, so there is nothing to say about it. */
            st = (oom || why == GPTPS_TOML_NOMEM) ? GPTPS_E_NOMEM : text ? GPTPS_E_CONFIG : GPTPS_E_IO;
            if (st == GPTPS_E_NOMEM) goto out;
            nl = strchr(err, '\n');          /* the first problem says enough */
            if (nl) *nl = 0;
            snprintf(msg, sizeof msg, "settings not saved: %.700s%s - the file was left as it is; "
                     "fix it, or save to another path", err, nl ? " (and more)" : "");
            goto out;
        }
    } else if (errno != ENOENT) {
        st = GPTPS_E_IO;                    /* there, but not readable: leave it */
        goto out;
    }
    tn = strlen(path) + 5;
    tmp = (char *)gptps_malloc(tn);
    if (!tmp) { st = GPTPS_E_NOMEM; goto out; }
    memcpy(tmp, path, tn - 5);
    memcpy(tmp + tn - 5, ".tmp", 5);      /* path + ".tmp" + NUL: exactly tn */

    /* private from the start: nobody else can read the settings while they are
     * written, nor write into the file before it becomes the config (which can name
     * add-ons to load). The path is UTF-8, as gptps_fopen_path reads it (HAL) */
    f = gptps_hal_open_private(tmp);
    if (!f) st = GPTPS_E_IO;
    else {
        const char *body = text ? text : "";
        made = 1;
        if (!text)
            fputs("# GPTPS settings, written by gptps_settings_save: the values changed live and\n"
                  "# the ones the config file set. Edit freely - a later save updates the values\n"
                  "# you change and keeps the rest, comments included. Every key: docs/CONFIG.md.\n\n", f);
        /* A byte order mark the file opens with stays where it is - the tool that wrote
         * it may need it to read the file as UTF-8 - and the lines are edited after it,
         * so line 1 is read (a comment, a key to rewrite) as the parser read it. */
        if (!strncmp(body, GPTPS_UTF8_BOM, 3)) { fputs(GPTPS_UTF8_BOM, f); body += 3; }
        if (write_settings(r, f, body, t, in_file, copy ? refused : NULL, ud) != 0) st = GPTPS_E_NOMEM;
        if (fflush(f) != 0 && st == GPTPS_OK) st = GPTPS_E_IO;
        if (fclose(f) != 0 && st == GPTPS_OK) st = GPTPS_E_IO;
    }
    if (st == GPTPS_OK) st = gptps_hal_atomic_replace(tmp, path);
    if (st != GPTPS_OK && made) gptps_remove_path(tmp);
out:
    gptps_mutex_unlock(r->m);
    gptps_toml_free(t);
    gptps_free(text);
    gptps_free(tmp);
    /* After the unlock: a log sink is host code, and one that hands the message to a
     * thread of its own, which reads a setting, must not find the lock still held. */
    if (msg[0] && (lvl == GPTPS_LOG_ERROR || st == GPTPS_OK)) gptps_log(NULL, lvl, msg);
    return st;
}
