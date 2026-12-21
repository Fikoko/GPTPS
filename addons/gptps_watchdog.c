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
 * Locks: `mu` guards runs, the type table and the counters, and is a LEAF - never held
 * across a call into the engine or into on_stale. `tmu` serialises ticks (so one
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

typedef struct {
    char     *name;            /* NULL = empty slot */
    uint32_t  stale_ms;
} trow;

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
    trow                  *tasks;
    size_t                 tn, tcap;    /* tcap a power of two, kept >= 2 * tn */
    run                   *scratch;     /* the tick's copy of stale runs (cap of them) */
    uint64_t               gen;
    uint64_t               cancelled, requeued, spared, unwatched;
    int                    has_thread, stopping;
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

static trow *task_slot(trow *t, size_t tcap, const char *name)
{
    size_t s = name_hash(name) & (tcap - 1);
    while (t[s].name && strcmp(t[s].name, name) != 0) s = (s + 1) & (tcap - 1);
    return &t[s];
}

static uint32_t stale_for(gptps_watchdog *wd, const char *task)
{
    trow *r;
    if (task && wd->tn) {
        r = task_slot(wd->tasks, wd->tcap, task);
        if (r->name && r->stale_ms != GPTPS_WATCHDOG_INHERIT) return r->stale_ms;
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
    uint64_t next = wd->cfg.period_ms;
    unsigned wait;

    apx_mutex_lock(&wd->mu);
    while (!wd->stopping) {
        /* Sleep to the next run that could go stale, but never past a period: a run
         * that starts meanwhile with a shorter interval is caught within one. */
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

/* --- public --------------------------------------------------------------- */

static void wd_free(gptps_watchdog *wd)
{
    size_t i;
    for (i = 0; wd->tasks && i < wd->tcap; ++i) free(wd->tasks[i].name);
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
    wd->tasks   = (trow *)calloc(wd->tcap, sizeof *wd->tasks);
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
    *out = wd;
    return GPTPS_OK;
}

gptps_status gptps_watchdog_set_task(gptps_watchdog *wd, const char *task_name, uint32_t stale_ms)
{
    trow *r, *nt;
    size_t len, i, ncap;
    char *copy;

    if (!wd || !task_name || !*task_name) return GPTPS_E_INVAL;
    len = strlen(task_name);
    if (len > GPTPS_TASK_NAME_MAX) return GPTPS_E_INVAL;

    apx_mutex_lock(&wd->mu);
    r = task_slot(wd->tasks, wd->tcap, task_name);
    if (r->name) { r->stale_ms = stale_ms; apx_mutex_unlock(&wd->mu); return GPTPS_OK; }
    if ((wd->tn + 1) * 2 > wd->tcap) {
        /* Grow while still under the lock: a STARTED reading the table meanwhile
         * would otherwise see half of it. The table holds one entry per name the host
         * gave, so this happens a handful of times, at setup. */
        ncap = wd->tcap * 2;
        nt = (trow *)calloc(ncap, sizeof *nt);
        if (!nt) { apx_mutex_unlock(&wd->mu); return GPTPS_E_NOMEM; }
        for (i = 0; i < wd->tcap; ++i)
            if (wd->tasks[i].name) *task_slot(nt, ncap, wd->tasks[i].name) = wd->tasks[i];
        free(wd->tasks);
        wd->tasks = nt;
        wd->tcap  = ncap;
        r = task_slot(wd->tasks, wd->tcap, task_name);
    }
    copy = (char *)malloc(len + 1);
    if (!copy) { apx_mutex_unlock(&wd->mu); return GPTPS_E_NOMEM; }
    memcpy(copy, task_name, len + 1);
    r->name     = copy;
    r->stale_ms = stale_ms;
    wd->tn     += 1;
    apx_mutex_unlock(&wd->mu);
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
    gptps_watchdog_action act;
    gptps_status st;
    run *r, *s;

    if (out_acted) *out_acted = 0;
    if (out_next_ms) *out_next_ms = UINT64_MAX;
    if (!wd) return GPTPS_E_INVAL;

    apx_mutex_lock(&wd->tmu);
    apx_mutex_lock(&wd->mu);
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
                               : wd->cfg.action;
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
