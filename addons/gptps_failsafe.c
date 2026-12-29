/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_failsafe.c - feed a hardware watchdog while the work gets done (see
 * gptps_failsafe.h).
 *
 * Structure: a fixed table of checks, each with the time of its last sign of life. The
 * signs come from anywhere (the observer, beats) and one poller reads them, so each is a
 * single 32-bit word on an acquire/release pair and there is no lock to be held by
 * something that hangs. Only the poller trips, which is why safe_state runs once without
 * a compare-and-swap: gptps_failsafe_trip leaves a request the poller finds.
 *
 * Times are the low 32 bits of the millisecond clock, compared by difference, so the
 * wrap every 49.7 days is harmless while a gap is at most 2^30 ms.
 *
 * The thread's mutex and condvar are only its interruptible sleep; the check itself runs
 * with the mutex released.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps_failsafe.h"
#include "addon_compat.h"   /* portable atomics, mutex, condvar (and <windows.h> / <pthread.h>) */

#include <stddef.h>
#include <string.h>
#include <stdlib.h>

#define FS_DEFAULT_CAP 16u
#define FS_MAX_CAP     65536u

typedef struct {
    uint32_t last;          /* atomic: the latest sign of life */
    uint32_t max_gap;
    uint32_t is_task;
    char     name[GPTPS_TASK_NAME_MAX + 1];
} check;

#if defined(_WIN32)
typedef HANDLE fs_thread;
#else
typedef pthread_t fs_thread;
#endif

struct gptps_failsafe {
    gptps                *e;
    gptps_failsafe_config cfg;
    uint32_t              cap;
    uint32_t              n;          /* atomic: checks in use; grows only before start */
    uint32_t              started;    /* atomic */
    uint32_t              stopped;    /* atomic */
    uint32_t              asked;      /* atomic: gptps_failsafe_trip was called ... */
    uint32_t              code;       /* atomic: ... with this */
    uint32_t              tripped;    /* atomic: `why` is written before it, by the poller */
    uint32_t              kicks;      /* atomic, written by the poller */
    gptps_failsafe_reason why;
    int                   has_thread, stopping;
    apx_mutex             mu;
    apx_cond              cv;
    fs_thread             th;
    check                *checks;     /* cap of them */
};

static uint32_t now32(void) { return (uint32_t)gptps_now_ms(NULL); }

/* --- signs of life -------------------------------------------------------- */

static void fs_obs(const gptps_event *ev, void *ud)
{
    gptps_failsafe *fs = (gptps_failsafe *)ud;
    uint32_t i, n;
    if (ev->kind != GPTPS_EV_FINISHED || !ev->task_name) return;
    n = APX_LOAD_U32(&fs->n);
    for (i = 0; i < n; ++i) {
        if (fs->checks[i].is_task && strcmp(fs->checks[i].name, ev->task_name) == 0) {
            APX_STORE_U32(&fs->checks[i].last, now32());
            return;
        }
    }
}

gptps_status gptps_failsafe_beat(gptps_failsafe *fs, uint32_t id)
{
    if (!fs || id >= APX_LOAD_U32(&fs->n) || fs->checks[id].is_task) return GPTPS_E_INVAL;
    APX_STORE_U32(&fs->checks[id].last, now32());
    return GPTPS_OK;
}

void gptps_failsafe_trip(gptps_failsafe *fs, uint32_t code)
{
    if (!fs) return;
    APX_STORE_U32(&fs->code, code);
    APX_STORE_U32(&fs->asked, 1u);
}

/* --- the check ------------------------------------------------------------ */

static gptps_status fs_check(gptps_failsafe *fs)
{
    gptps_failsafe_reason why;
    uint32_t i, n, last, age;

    if (APX_LOAD_U32(&fs->tripped)) return GPTPS_E_DENIED;
    memset(&why, 0, sizeof why);
    why.name = "";
    if (APX_LOAD_U32(&fs->asked)) {
        why.cause = GPTPS_FAILSAFE_REQUEST;
        why.code  = APX_LOAD_U32(&fs->code);
    } else {
        n = APX_LOAD_U32(&fs->n);
        for (i = 0; i < n; ++i) {
            /* The sign first, then the clock: one given in between can only make the age
             * too large by the time between the two, never negative. The upper half is
             * "negative" all the same - a port's clock may step between threads. */
            last = APX_LOAD_U32(&fs->checks[i].last);
            age  = now32() - last;
            if (age <= fs->checks[i].max_gap || age >= 0x80000000u) continue;
            why.cause      = fs->checks[i].is_task ? GPTPS_FAILSAFE_TASK : GPTPS_FAILSAFE_CHECKPOINT;
            why.name       = fs->checks[i].name;
            why.silent_ms  = age;
            why.max_gap_ms = fs->checks[i].max_gap;
            break;
        }
    }
    if (!why.cause) {
        fs->cfg.kick(fs->cfg.user_data);
        APX_STORE_U32(&fs->kicks, fs->kicks + 1u);
        return GPTPS_OK;
    }
    /* Latched before safe_state, which may never return. */
    fs->why = why;
    APX_STORE_U32(&fs->tripped, 1u);
    if (fs->cfg.safe_state) fs->cfg.safe_state(&fs->why, fs->cfg.user_data);
    return GPTPS_E_DENIED;
}

gptps_status gptps_failsafe_poll(gptps_failsafe *fs)
{
    if (!fs) return GPTPS_E_INVAL;
    if (APX_LOAD_U32(&fs->stopped)) return GPTPS_E_SHUTDOWN;
    if (!APX_LOAD_U32(&fs->started)) return GPTPS_E_INVAL;
    if (fs->cfg.period_ms) return GPTPS_E_BUSY;
    return fs_check(fs);
}

/* --- the thread ----------------------------------------------------------- */

static void fs_loop(gptps_failsafe *fs)
{
    apx_mutex_lock(&fs->mu);
    while (!fs->stopping) {
        apx_mutex_unlock(&fs->mu);
        if (fs_check(fs) != GPTPS_OK) return;      /* tripped: nothing is left to do */
        apx_mutex_lock(&fs->mu);
        if (!fs->stopping) apx_cond_wait_ms(&fs->cv, &fs->mu, fs->cfg.period_ms);
    }
    apx_mutex_unlock(&fs->mu);
}
#if defined(_WIN32)
static DWORD WINAPI fs_main(LPVOID p) { fs_loop((gptps_failsafe *)p); return 0; }
static int  fs_start_thread(gptps_failsafe *fs)
{
    fs->th = CreateThread(NULL, 0, fs_main, fs, 0, NULL);
    return fs->th ? 0 : -1;
}
static void fs_join(gptps_failsafe *fs) { WaitForSingleObject(fs->th, INFINITE); CloseHandle(fs->th); }
#else
static void *fs_main(void *p) { fs_loop((gptps_failsafe *)p); return NULL; }
static int  fs_start_thread(gptps_failsafe *fs) { return pthread_create(&fs->th, NULL, fs_main, fs) == 0 ? 0 : -1; }
static void fs_join(gptps_failsafe *fs) { pthread_join(fs->th, NULL); }
#endif

/* --- public --------------------------------------------------------------- */

static void fs_free(gptps_failsafe *fs)
{
    apx_cond_destroy(&fs->cv);
    apx_mutex_destroy(&fs->mu);
    free(fs->checks);
    free(fs);
}

gptps_status gptps_failsafe_install(gptps *e, const gptps_failsafe_config *cfg, gptps_failsafe **out)
{
    gptps_failsafe *fs;
    gptps_status st;
    uint32_t cap;

    if (out) *out = NULL;
    if (!e || !cfg || !out || !cfg->kick) return GPTPS_E_INVAL;
    cap = cfg->capacity ? cfg->capacity : FS_DEFAULT_CAP;
    if (cap > FS_MAX_CAP) return GPTPS_E_INVAL;
    fs = (gptps_failsafe *)calloc(1, sizeof *fs);
    if (!fs) return GPTPS_E_NOMEM;
    fs->checks = (check *)calloc(cap, sizeof *fs->checks);
    if (!fs->checks) { free(fs); return GPTPS_E_NOMEM; }
    fs->e   = e;
    fs->cfg = *cfg;
    fs->cap = cap;
    apx_mutex_init(&fs->mu);
    apx_cond_init(&fs->cv);
    st = gptps_register_observer(e, fs_obs, fs);
    if (st != GPTPS_OK) { fs_free(fs); return st; }
    *out = fs;
    return GPTPS_OK;
}

static gptps_status fs_add(gptps_failsafe *fs, const char *name, uint32_t max_gap, uint32_t is_task,
                           uint32_t *out_id)
{
    uint32_t i, n;
    size_t len;
    check *c;
    if (!fs || !name || max_gap == 0 || max_gap > GPTPS_FAILSAFE_MAX_GAP_MS) return GPTPS_E_INVAL;
    len = strlen(name);
    if (len == 0 || len > GPTPS_TASK_NAME_MAX) return GPTPS_E_INVAL;
    if (APX_LOAD_U32(&fs->started) || APX_LOAD_U32(&fs->stopped)) return GPTPS_E_BUSY;
    n = APX_LOAD_U32(&fs->n);
    for (i = 0; is_task && i < n; ++i)
        if (fs->checks[i].is_task && strcmp(fs->checks[i].name, name) == 0) return GPTPS_E_DUP;
    if (n == fs->cap) return GPTPS_E_FULL;
    c = &fs->checks[n];
    memcpy(c->name, name, len + 1);
    c->max_gap = max_gap;
    c->is_task = is_task;
    if (out_id) *out_id = n;
    APX_STORE_U32(&fs->n, n + 1u);     /* last: the observer may be reading the table */
    return GPTPS_OK;
}

gptps_status gptps_failsafe_watch_task(gptps_failsafe *fs, const char *task_name, uint32_t max_gap_ms)
{
    return fs_add(fs, task_name, max_gap_ms, 1u, NULL);
}

gptps_status gptps_failsafe_add_checkpoint(gptps_failsafe *fs, const char *name, uint32_t max_gap_ms,
                                           uint32_t *out_id)
{
    if (!out_id) return GPTPS_E_INVAL;
    return fs_add(fs, name, max_gap_ms, 0u, out_id);
}

gptps_status gptps_failsafe_start(gptps_failsafe *fs)
{
    uint32_t i, n, now;
    uint64_t flags;
    gptps_status st;
    if (!fs) return GPTPS_E_INVAL;
    if (APX_LOAD_U32(&fs->stopped)) return GPTPS_E_SHUTDOWN;
    if (APX_LOAD_U32(&fs->started)) return GPTPS_E_BUSY;
    n = APX_LOAD_U32(&fs->n);
    if (n == 0) return GPTPS_E_INVAL;
    for (i = 0; i < n; ++i) {
        if (!fs->checks[i].is_task) continue;
        flags = 0;
        st = gptps_task_lookup(fs->e, fs->checks[i].name, &flags);
        if (st != GPTPS_OK) return st;
        if (flags & GPTPS_TASK_SERVICE) return GPTPS_E_INVAL;
    }
    now = now32();
    for (i = 0; i < n; ++i) APX_STORE_U32(&fs->checks[i].last, now);
    APX_STORE_U32(&fs->started, 1u);
    if (fs->cfg.period_ms) {
        if (fs_start_thread(fs) != 0) { APX_STORE_U32(&fs->started, 0u); return GPTPS_E_NOMEM; }
        fs->has_thread = 1;
    }
    return GPTPS_OK;
}

gptps_status gptps_failsafe_state_get(gptps_failsafe *fs, gptps_failsafe_state *out)
{
    if (!fs || !out) return GPTPS_E_INVAL;
    memset(out, 0, sizeof *out);
    out->started = APX_LOAD_U32(&fs->started) != 0;
    out->kicks   = APX_LOAD_U32(&fs->kicks);
    if (APX_LOAD_U32(&fs->tripped)) { out->tripped = 1; out->why = fs->why; }
    return GPTPS_OK;
}

void gptps_failsafe_stop(gptps_failsafe *fs)
{
    if (!fs) return;
    APX_STORE_U32(&fs->stopped, 1u);
    if (fs->has_thread) {
        apx_mutex_lock(&fs->mu);
        fs->stopping = 1;
        apx_cond_broadcast(&fs->cv);
        apx_mutex_unlock(&fs->mu);
        fs_join(fs);
        fs->has_thread = 0;
    }
}

void gptps_failsafe_close(gptps_failsafe *fs)
{
    if (!fs) return;
    gptps_failsafe_stop(fs);
    fs_free(fs);
}
