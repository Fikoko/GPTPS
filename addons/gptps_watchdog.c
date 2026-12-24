/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_watchdog.c - stop runs that stopped beating (see gptps_watchdog.h).
 *
 * Structure: the watched runs are a DENSE array, so a tick visits exactly the runs
 * watched and nothing else, plus an open-addressed index from handle to position, so
 * a beat and an event are O(1). Removal swaps the last run into the hole and repoints
 * its index slot. Per-type intervals are a small string-keyed table, read once per
 * STARTED.
 *
 * Locks: `mu` guards runs, the type table, the settable part of cfg (default_stale_ms,
 * period_ms, action) and the counters, and is a LEAF - never held across a call into the
 * engine or into on_stale. The settings accessors run under the engine's settings lock
 * and take only `mu`, so registering a setting is done with it released. `tmu` serialises ticks (so one
 * scratch array, allocated at install, serves them all) and IS held across the
 * engine's gptps_cancel: a cancel can deliver a terminal event on this thread, which
 * reaches the observer, which takes only `mu`. Order: tmu -> mu.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps_watchdog.h"
#include "addon_compat.h"   /* portable mutex + condvar (and <windows.h> / <pthread.h>) */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WD_DEFAULT_CAP 1024u

typedef struct {
    gptps_handle  h;
    uint64_t      tag;
    uint64_t      last_ms;     /* the latest beat (the STARTED is the first) */
    uint64_t      gen;         /* which run of h this is: see wd_tick */
    uint32_t      stale_ms;
    unsigned char fired;       /* acted on: not again (see the header) */
    char          task[GPTPS_TASK_NAME_MAX + 1];
} run;

/* One type's own interval. Allocated on its own, name behind it, and kept until close:
 * its setting points at it, while the table that finds it moves when it grows. */
typedef struct {
    gptps_watchdog *wd;
    uint32_t        stale_ms;
    char           *name;
} tset;

#if defined(_WIN32)
typedef HANDLE wd_thread;
#else
typedef pthread_t wd_thread;
#endif

struct gptps_watchdog {
    gptps                 *e;
    gptps_watchdog_config  cfg;
    apx_mutex              mu;
    apx_mutex              tmu;
    apx_cond               cv;          /* the thread's sleep, under mu */
    run                   *runs;        /* dense: [0, n) are watched */
    size_t                 n, cap;
    uint32_t              *idx;         /* position + 1; 0 = empty */
    size_t                 mask;
    tset                 **tasks;       /* NULL = empty slot */
    size_t                 tn, tcap;    /* tcap a power of two, kept >= 2 * tn */
    run                   *scratch;     /* the tick's copy of stale runs (cap of them) */
    uint64_t               gen;
    uint64_t               cancelled, requeued, spared, unwatched;
    int                    has_thread, stopping;
    int                    has_settings; /* the watchdog.* settings are this one's, not another
                                         * watchdog's on the engine; written once, at install */
    wd_thread              th;
};

/* --- the run index (the same scheme as gptps_ledger.c) ---------------------- */

static size_t home(const gptps_watchdog *wd, gptps_handle h)
{
    uint64_t x = (uint64_t)h * 0x9E3779B97F4A7C15ull;
    return (size_t)(x ^ (x >> 29)) & wd->mask;
}

static size_t idx_slot(const gptps_watchdog *wd, gptps_handle h, int *found)
{
    size_t s = home(wd, h);
    while (wd->idx[s]) {
        if (wd->runs[wd->idx[s] - 1].h == h) { *found = 1; return s; }
        s = (s + 1) & wd->mask;
    }
    *found = 0;
    return s;
}

static run *find_run(gptps_watchdog *wd, gptps_handle h)
{
    int found;
    size_t s = idx_slot(wd, h, &found);
    return found ? &wd->runs[wd->idx[s] - 1] : NULL;
}

static void idx_remove_slot(gptps_watchdog *wd, size_t hole)
{
    size_t s = hole, want;
    for (;;) {
        s = (s + 1) & wd->mask;
        if (!wd->idx[s]) break;
        want = home(wd, wd->runs[wd->idx[s] - 1].h);
        if (((s - want) & wd->mask) >= ((s - hole) & wd->mask)) {
            wd->idx[hole] = wd->idx[s];
            hole = s;
        }
    }
    wd->idx[hole] = 0;
}

static void remove_run(gptps_watchdog *wd, gptps_handle h)
{
    int found;
    size_t s = idx_slot(wd, h, &found), pos, last;
    if (!found) return;
    pos = wd->idx[s] - 1;
    idx_remove_slot(wd, s);
    last = wd->n - 1;
    if (pos != last) {
        /* Keep the array dense: the last run fills the hole, and its index slot is
         * repointed. Found after the removal above, which may have moved it. */
        wd->runs[pos] = wd->runs[last];
        s = idx_slot(wd, wd->runs[pos].h, &found);
        wd->idx[s] = (uint32_t)(pos + 1);
    }
    wd->n -= 1;
}

/* --- per-type intervals --------------------------------------------------- */

static size_t name_hash(const char *s)
{
    uint32_t h = 2166136261u;                  /* FNV-1a */
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return (size_t)h;
}

static tset **task_slot(tset **t, size_t tcap, const char *name)
{
    size_t s = name_hash(name) & (tcap - 1);
    while (t[s] && strcmp(t[s]->name, name) != 0) s = (s + 1) & (tcap - 1);
    return &t[s];
}

static uint32_t stale_for(gptps_watchdog *wd, const char *task)
{
    const tset *r;
    if (task && wd->tn) {
        r = *task_slot(wd->tasks, wd->tcap, task);
        if (r && r->stale_ms != GPTPS_WATCHDOG_INHERIT) return r->stale_ms;
    }
    return wd->cfg.default_stale_ms;
}

/* --- the observer --------------------------------------------------------- */

#define EV_HAS(ev, f) ((ev)->struct_size >= offsetof(gptps_event, f) + sizeof((ev)->f))

static void wd_obs(const gptps_event *ev, void *ud)
{
    gptps_watchdog *wd = (gptps_watchdog *)ud;
    run *r;
    uint32_t stale;
    int found;
    size_t s;

    switch (ev->kind) {
    case GPTPS_EV_STARTED:
        apx_mutex_lock(&wd->mu);
        stale = stale_for(wd, ev->task_name);
        r = find_run(wd, ev->handle);
        if (stale == 0) {                    /* not watched; a previous run's row goes */
            if (r) remove_run(wd, ev->handle);
            apx_mutex_unlock(&wd->mu);
            return;
        }
        if (!r) {
            if (wd->n == wd->cap) { wd->unwatched += 1; apx_mutex_unlock(&wd->mu); return; }
            r = &wd->runs[wd->n];
            s = idx_slot(wd, ev->handle, &found);
            wd->idx[s] = (uint32_t)(wd->n + 1);
            wd->n += 1;
        }
        r->h        = ev->handle;
        r->tag      = EV_HAS(ev, tag) ? ev->tag : 0;
        r->last_ms  = ev->ts_ms;
        r->gen      = ++wd->gen;
        r->stale_ms = stale;
        r->fired    = 0;
        r->task[0]  = '\0';
        if (ev->task_name) {
            strncpy(r->task, ev->task_name, sizeof r->task - 1);
            r->task[sizeof r->task - 1] = '\0';
        }
        apx_mutex_unlock(&wd->mu);
        return;
    case GPTPS_EV_PROGRESS:
        apx_mutex_lock(&wd->mu);
        r = find_run(wd, ev->handle);
        if (r && ev->ts_ms > r->last_ms) r->last_ms = ev->ts_ms;
        apx_mutex_unlock(&wd->mu);
        return;
    case GPTPS_EV_FINISHED: case GPTPS_EV_FAILED: case GPTPS_EV_SNOOZED:
    case GPTPS_EV_DEAD_LETTERED: case GPTPS_EV_DROPPED:
        /* The run ended (or the handle did, without a run: then it holds no row). */
        apx_mutex_lock(&wd->mu);
        remove_run(wd, ev->handle);
        apx_mutex_unlock(&wd->mu);
        return;
    default:
        return;
    }
}

/* --- the thread ----------------------------------------------------------- */

static void wd_loop(gptps_watchdog *wd)
{
    uint64_t next;
    unsigned wait;

    apx_mutex_lock(&wd->mu);
    next = wd->cfg.period_ms;
    while (!wd->stopping) {
        /* Sleep to the next run that could go stale, but never past a period: a run
         * that starts meanwhile with a shorter interval is caught within one. A new
         * period (wr_period) ends the sleep, so it holds from then on. */
        wait = next < wd->cfg.period_ms ? (unsigned)next : wd->cfg.period_ms;
        if (wait == 0) wait = 1;
        apx_cond_wait_ms(&wd->cv, &wd->mu, wait);
        if (wd->stopping) break;
        apx_mutex_unlock(&wd->mu);
        gptps_watchdog_tick(wd, NULL, &next);
        apx_mutex_lock(&wd->mu);
    }
    apx_mutex_unlock(&wd->mu);
}

#if defined(_WIN32)
static DWORD WINAPI wd_main(LPVOID p) { wd_loop((gptps_watchdog *)p); return 0; }
static int  wd_start(gptps_watchdog *wd)
{
    wd->th = CreateThread(NULL, 0, wd_main, wd, 0, NULL);
    return wd->th ? 0 : -1;
}
static void wd_join(gptps_watchdog *wd) { WaitForSingleObject(wd->th, INFINITE); CloseHandle(wd->th); }
#else
static void *wd_main(void *p) { wd_loop((gptps_watchdog *)p); return NULL; }
static int  wd_start(gptps_watchdog *wd) { return pthread_create(&wd->th, NULL, wd_main, wd) == 0 ? 0 : -1; }
static void wd_join(gptps_watchdog *wd) { pthread_join(wd->th, NULL); }
#endif

/* --- settings ------------------------------------------------------------- */

/* The registry has checked the type and the range of what a write gets. */
static uint32_t rd_u32(gptps_watchdog *wd, const uint32_t *f)
{
    uint32_t v;
    apx_mutex_lock(&wd->mu); v = *f; apx_mutex_unlock(&wd->mu);
    return v;
}
static size_t rd_stale(void *p, char *b, size_t c)
{
    gptps_watchdog *wd = (gptps_watchdog *)p;
    return (size_t)snprintf(b, c, "%lu", (unsigned long)rd_u32(wd, &wd->cfg.default_stale_ms));
}
static gptps_status wr_stale(void *p, const char *v)
{
    gptps_watchdog *wd = (gptps_watchdog *)p;
    unsigned long long n = strtoull(v, NULL, 10);
    if (n > 0xFFFFFFFFu) return GPTPS_E_CONFIG;
    apx_mutex_lock(&wd->mu); wd->cfg.default_stale_ms = (uint32_t)n; apx_mutex_unlock(&wd->mu);
    return GPTPS_OK;
}
static size_t rd_period(void *p, char *b, size_t c)
{
    gptps_watchdog *wd = (gptps_watchdog *)p;
    return (size_t)snprintf(b, c, "%lu", (unsigned long)rd_u32(wd, &wd->cfg.period_ms));
}
static gptps_status wr_period(void *p, const char *v)
{
    gptps_watchdog *wd = (gptps_watchdog *)p;
    unsigned long long n = strtoull(v, NULL, 10);
    if (n < 1 || n > 0xFFFFFFFFu) return GPTPS_E_CONFIG;
    apx_mutex_lock(&wd->mu);
    wd->cfg.period_ms = (uint32_t)n;
    apx_cond_broadcast(&wd->cv);     /* the sleep under way was for the old one */
    apx_mutex_unlock(&wd->mu);
    return GPTPS_OK;
}
static const char *const action_names[] = { "cancel", "requeue", NULL };
static size_t rd_action(void *p, char *b, size_t c)
{
    gptps_watchdog *wd = (gptps_watchdog *)p;
    int requeue;
    apx_mutex_lock(&wd->mu); requeue = wd->cfg.action == GPTPS_WATCHDOG_REQUEUE; apx_mutex_unlock(&wd->mu);
    return (size_t)snprintf(b, c, "%s", action_names[requeue]);
}
static gptps_status wr_action(void *p, const char *v)
{
    gptps_watchdog *wd = (gptps_watchdog *)p;
    gptps_watchdog_action a;
    if (strcmp(v, "cancel") == 0) a = GPTPS_WATCHDOG_CANCEL;
    else if (strcmp(v, "requeue") == 0) a = GPTPS_WATCHDOG_REQUEUE;
    else return GPTPS_E_CONFIG;
    apx_mutex_lock(&wd->mu); wd->cfg.action = a; apx_mutex_unlock(&wd->mu);
    return GPTPS_OK;
}
/* A type's own interval: -1 is GPTPS_WATCHDOG_INHERIT, which has no other number to be. */
static size_t rd_tstale(void *p, char *b, size_t c)
{
    tset *t = (tset *)p;
    uint32_t v = rd_u32(t->wd, &t->stale_ms);
    if (v == GPTPS_WATCHDOG_INHERIT) return (size_t)snprintf(b, c, "-1");
    return (size_t)snprintf(b, c, "%lu", (unsigned long)v);
}
static gptps_status wr_tstale(void *p, const char *v)
{
    tset *t = (tset *)p;
    long long n = strtoll(v, NULL, 10);
    if (n < -1 || n > 0xFFFFFFFELL) return GPTPS_E_CONFIG;
    apx_mutex_lock(&t->wd->mu);
    t->stale_ms = n < 0 ? GPTPS_WATCHDOG_INHERIT : (uint32_t)n;
    apx_mutex_unlock(&t->wd->mu);
    return GPTPS_OK;
}

static void warn_setting(const char *key, gptps_status st, const char *rest)
{
    char msg[GPTPS_TASK_NAME_MAX + 256];
    snprintf(msg, sizeof msg, "gptps_watchdog: setting %s was not registered (%s)%s", key,
             st == GPTPS_E_DUP ? "there is one already" : gptps_strerror(st), rest);
    gptps_log(NULL, GPTPS_LOG_WARN, msg);
}

static void register_settings(gptps_watchdog *wd)
{
    static const struct {
        const char *key; gptps_setting_type type; const char *desc;
        size_t (*read)(void *, char *, size_t); gptps_status (*write)(void *, const char *);
        double min, max;
    } S[] = {
        { "watchdog.default_stale_ms", GPTPS_SETTING_UINT,
          "how long a run may go without a beat (a progress report, gptps_watchdog_beat) before "
          "gptps_watchdog acts on it, in ms, for a task type with no interval of its own; applies to runs that "
          "start after a change. 0 = such types are not watched", rd_stale, wr_stale, 0, 4294967295.0 },
        { "watchdog.action", GPTPS_SETTING_ENUM,
          "what gptps_watchdog does with a run that stopped beating: cancel it, or requeue it (preempted and "
          "run again, no attempt spent); unused when the host gave an on_stale function", rd_action, wr_action,
          0, 0 },
        { "watchdog.period_ms", GPTPS_SETTING_UINT,
          "how often gptps_watchdog's thread looks for runs that stopped beating, in ms; there only when the "
          "host asked for the thread", rd_period, wr_period, 1, 4294967295.0 },
    };
    size_t i, n = sizeof S / sizeof S[0];
    gptps_setting_def d;
    gptps_status hs, st;
    if (!wd->has_thread) n -= 1;       /* no thread, no period: see the header, SETTINGS */
    memset(&d, 0, sizeof d); d.struct_size = sizeof d; d.target = wd; d.hot = 1;
    hs = gptps_settings_hold(wd->e, 1);
    for (i = 0; i < n; ++i) {
        d.key = S[i].key; d.type = S[i].type; d.desc = S[i].desc;
        d.read = S[i].read; d.write = S[i].write;
        d.has_range = S[i].type == GPTPS_SETTING_UINT; d.min = S[i].min; d.max = S[i].max;
        d.choices = S[i].type == GPTPS_SETTING_ENUM ? action_names : NULL;
        st = gptps_register_setting(wd->e, &d);
        if (st == GPTPS_OK) { if (i == 0) wd->has_settings = 1; continue; }
        if (i == 0 && st == GPTPS_E_DUP) {     /* another watchdog has them all */
            warn_setting(S[i].key, st, "; this watchdog runs on what the host gives it, and has no settings");
            break;
        }
        warn_setting(S[i].key, st, "; the watchdog runs on its config");
    }
    if (hs == GPTPS_OK) (void)gptps_settings_hold(wd->e, 0);   /* a config file's values apply */
}

/* tasks.<name>.watchdog.stale_ms, for a type set_task named. There already after an
 * earlier set_task; there again after the type was unregistered, which removed it. */
static void register_task_setting(gptps_watchdog *wd, tset *t)
{
    char key[GPTPS_TASK_NAME_MAX + 32], desc[GPTPS_TASK_NAME_MAX + 192], cur[32];
    gptps_setting_def d;
    gptps_status st;
    snprintf(key, sizeof key, "tasks.%s.watchdog.stale_ms", t->name);
    snprintf(desc, sizeof desc, "how long a run of task %s may go without a beat before gptps_watchdog acts on it, "
             "in ms; applies to runs that start after a change. -1 = as watchdog.default_stale_ms; 0 = never "
             "watched", t->name);
    memset(&d, 0, sizeof d); d.struct_size = sizeof d; d.target = t; d.hot = 1;
    d.key = key; d.type = GPTPS_SETTING_INT; d.desc = desc;
    d.has_range = 1; d.min = -1; d.max = 4294967294.0;
    d.read = rd_tstale; d.write = wr_tstale;
    st = gptps_register_setting(wd->e, &d);
    /* A bounded engine past its first submit says BUSY to every definition, one of a
     * setting it has included: that is no news. */
    if (st == GPTPS_E_BUSY && gptps_settings_get(wd->e, key, cur, sizeof cur) == GPTPS_OK) return;
    if (st != GPTPS_OK && st != GPTPS_E_DUP) warn_setting(key, st, "; the interval set by the host is in force");
}

/* --- public --------------------------------------------------------------- */

static void wd_free(gptps_watchdog *wd)
{
    size_t i;
    for (i = 0; wd->tasks && i < wd->tcap; ++i) free(wd->tasks[i]);
    free(wd->tasks);
    free(wd->runs);
    free(wd->scratch);
    free(wd->idx);
    apx_cond_destroy(&wd->cv);
    apx_mutex_destroy(&wd->tmu);
    apx_mutex_destroy(&wd->mu);
    free(wd);
}

gptps_status gptps_watchdog_install(gptps *e, const gptps_watchdog_config *cfg,
                                    gptps_watchdog **out)
{
    gptps_watchdog *wd;
    size_t slots, cap;
    gptps_status st;

    if (out) *out = NULL;
    if (!e || !out) return GPTPS_E_INVAL;
    if (cfg && cfg->action != GPTPS_WATCHDOG_CANCEL && cfg->action != GPTPS_WATCHDOG_REQUEUE)
        return GPTPS_E_INVAL;
    cap = cfg && cfg->capacity ? cfg->capacity : WD_DEFAULT_CAP;
    if (cap >= 0x7FFFFFFFu || cap > ((size_t)-1) / 4 / sizeof(run)) return GPTPS_E_INVAL;

    wd = (gptps_watchdog *)calloc(1, sizeof *wd);
    if (!wd) return GPTPS_E_NOMEM;
    if (cfg) wd->cfg = *cfg;
    wd->cfg.capacity = cap;
    for (slots = 2; slots < cap * 2; slots *= 2) {}
    wd->e       = e;
    wd->cap     = cap;
    wd->mask    = slots - 1;
    wd->tcap    = 8;
    wd->runs    = (run *)calloc(cap, sizeof *wd->runs);
    wd->scratch = (run *)calloc(cap, sizeof *wd->scratch);
    wd->idx     = (uint32_t *)calloc(slots, sizeof *wd->idx);
    wd->tasks   = (tset **)calloc(wd->tcap, sizeof *wd->tasks);
    apx_mutex_init(&wd->mu);
    apx_mutex_init(&wd->tmu);
    apx_cond_init(&wd->cv);
    if (!wd->runs || !wd->scratch || !wd->idx || !wd->tasks) { wd_free(wd); return GPTPS_E_NOMEM; }

    /* The thread first: if the observer cannot be registered, the thread - which has
     * nothing to watch yet - is simply stopped again. The other way round would leave
     * a registration pointing at freed memory if the thread failed to start. */
    if (wd->cfg.period_ms) {
        if (wd_start(wd) != 0) { wd_free(wd); return GPTPS_E_NOMEM; }
        wd->has_thread = 1;
    }
    st = gptps_register_observer(e, wd_obs, wd);
    if (st != GPTPS_OK) { gptps_watchdog_stop(wd); wd_free(wd); return st; }
    /* Last, when nothing can fail any more: a setting cannot be taken back, so one that
     * points at wd must not outlive a failed install. */
    register_settings(wd);
    *out = wd;
    return GPTPS_OK;
}

gptps_status gptps_watchdog_set_task(gptps_watchdog *wd, const char *task_name, uint32_t stale_ms)
{
    tset **r, **nt, *t;
    size_t len, i, ncap;

    if (!wd || !task_name || !*task_name) return GPTPS_E_INVAL;
    len = strlen(task_name);
    if (len > GPTPS_TASK_NAME_MAX) return GPTPS_E_INVAL;

    apx_mutex_lock(&wd->mu);
    r = task_slot(wd->tasks, wd->tcap, task_name);
    t = *r;
    if (!t) {
        if ((wd->tn + 1) * 2 > wd->tcap) {
            /* Grow while still under the lock: a STARTED reading the table meanwhile
             * would otherwise see half of it. The table holds one entry per name the host
             * gave, so this happens a handful of times, at setup. */
            ncap = wd->tcap * 2;
            nt = (tset **)calloc(ncap, sizeof *nt);
            if (!nt) { apx_mutex_unlock(&wd->mu); return GPTPS_E_NOMEM; }
            for (i = 0; i < wd->tcap; ++i)
                if (wd->tasks[i]) *task_slot(nt, ncap, wd->tasks[i]->name) = wd->tasks[i];
            free(wd->tasks);
            wd->tasks = nt;
            wd->tcap  = ncap;
            r = task_slot(wd->tasks, wd->tcap, task_name);
        }
        t = (tset *)malloc(sizeof *t + len + 1);
        if (!t) { apx_mutex_unlock(&wd->mu); return GPTPS_E_NOMEM; }
        t->wd   = wd;
        t->name = (char *)(t + 1);
        memcpy(t->name, task_name, len + 1);
        *r = t;
        wd->tn += 1;
    }
    t->stale_ms = stale_ms;
    apx_mutex_unlock(&wd->mu);

    /* Outside the lock: a config file's value for the key arrives through wr_tstale,
     * which takes it. */
    if (wd->has_settings) register_task_setting(wd, t);
    return GPTPS_OK;
}

gptps_status gptps_watchdog_beat_handle(gptps_watchdog *wd, gptps_handle h)
{
    run *r;
    uint64_t now;
    if (!wd || h == 0) return GPTPS_E_INVAL;
    now = gptps_now_ms(NULL);
    apx_mutex_lock(&wd->mu);
    r = find_run(wd, h);
    if (r && now > r->last_ms) r->last_ms = now;
    apx_mutex_unlock(&wd->mu);
    return r ? GPTPS_OK : GPTPS_E_NOTFOUND;
}

gptps_status gptps_watchdog_beat(gptps_watchdog *wd, const gptps_ctx *ctx)
{
    if (!wd || !ctx) return GPTPS_E_INVAL;
    return gptps_watchdog_beat_handle(wd, gptps_ctx_handle(ctx));
}

gptps_status gptps_watchdog_tick(gptps_watchdog *wd, size_t *out_acted, uint64_t *out_next_ms)
{
    size_t i, k = 0, acted = 0;
    uint64_t now, idle, next = UINT64_MAX;
    gptps_watchdog_action act, dflt;
    gptps_status st;
    run *r, *s;

    if (out_acted) *out_acted = 0;
    if (out_next_ms) *out_next_ms = UINT64_MAX;
    if (!wd) return GPTPS_E_INVAL;

    apx_mutex_lock(&wd->tmu);
    apx_mutex_lock(&wd->mu);
    dflt = wd->cfg.action;                  /* the setting may change it while this acts */
    now = gptps_now_ms(NULL);
    for (i = 0; i < wd->n; ++i) {
        r = &wd->runs[i];
        if (r->fired) continue;
        idle = now > r->last_ms ? now - r->last_ms : 0;
        if (idle < r->stale_ms) {
            if (r->stale_ms - idle < next) next = r->stale_ms - idle;
            continue;
        }
        r->fired = 1;
        wd->scratch[k] = *r;
        wd->scratch[k].last_ms = idle;      /* the copy carries the idle time */
        k += 1;
    }
    apx_mutex_unlock(&wd->mu);

    for (i = 0; i < k; ++i) {
        s = &wd->scratch[i];
        act = wd->cfg.on_stale ? wd->cfg.on_stale(s->h, s->task, s->tag, s->last_ms, wd->cfg.user_data)
                               : dflt;
        /* Still the same run? Between the scan and here the run may have ended and the
         * handle started again (a retry, a requeue); the gen says so, and the new run
         * has done nothing to deserve this. Checked as late as the lock allows: the
         * cancel itself must run unlocked. */
        apx_mutex_lock(&wd->mu);
        r = find_run(wd, s->h);
        if (!r || r->gen != s->gen) { apx_mutex_unlock(&wd->mu); continue; }
        if (act != GPTPS_WATCHDOG_CANCEL && act != GPTPS_WATCHDOG_REQUEUE) {
            r->last_ms = gptps_now_ms(NULL);
            r->fired   = 0;
            wd->spared += 1;
            if (r->stale_ms < next) next = r->stale_ms;
            apx_mutex_unlock(&wd->mu);
            continue;
        }
        apx_mutex_unlock(&wd->mu);
        st = act == GPTPS_WATCHDOG_CANCEL ? gptps_cancel(wd->e, s->h)
                                          : gptps_cancel_ex(wd->e, s->h, GPTPS_CANCEL_REQUEUE);
        if (st != GPTPS_OK) continue;  /* it ended meanwhile: nothing left to stop */
        acted += 1;
        apx_mutex_lock(&wd->mu);
        if (act == GPTPS_WATCHDOG_CANCEL) wd->cancelled += 1; else wd->requeued += 1;
        apx_mutex_unlock(&wd->mu);
    }
    apx_mutex_unlock(&wd->tmu);

    if (out_acted) *out_acted = acted;
    if (out_next_ms) *out_next_ms = next;
    return GPTPS_OK;
}

gptps_status gptps_watchdog_stats_get(gptps_watchdog *wd, gptps_watchdog_stats *out)
{
    if (!wd || !out) return GPTPS_E_INVAL;
    apx_mutex_lock(&wd->mu);
    out->watched   = wd->n;
    out->cancelled = wd->cancelled;
    out->requeued  = wd->requeued;
    out->spared    = wd->spared;
    out->unwatched = wd->unwatched;
    apx_mutex_unlock(&wd->mu);
    return GPTPS_OK;
}

void gptps_watchdog_stop(gptps_watchdog *wd)
{
    int join;
    if (!wd) return;
    apx_mutex_lock(&wd->mu);
    join = wd->has_thread;
    wd->has_thread = 0;
    wd->stopping = 1;
    apx_cond_broadcast(&wd->cv);
    apx_mutex_unlock(&wd->mu);
    if (join) wd_join(wd);
}

void gptps_watchdog_close(gptps_watchdog *wd)
{
    if (!wd) return;
    /* No gptps_unregister_observer: gptps_shutdown has already freed the engine and
     * the registration with it (the contract every observer add-on shares). */
    gptps_watchdog_stop(wd);
    wd_free(wd);
}
