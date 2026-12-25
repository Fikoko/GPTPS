/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_xport.c - worker-process transport (scale-out) built on POSIX IPC.
 *
 * open() creates N socketpairs and forks a worker for each - all forks happen BEFORE
 * any thread is started here, so every child is born from a parent whose only
 * xport threads are none. Then one READER thread per link is started in the parent.
 *
 * Wire (native-endian, unversioned: both ends are the same forked binary):
 *   request  [u64 id][u32 tlen][task][u64 plen][payload][u32 olen][options]
 *            olen is 0, or sizeof(gptps_submit_ext): the same binary's struct, as
 *            gptps_xport_submit_opts was given it (see there) - the 2.12 struct, so a
 *            start time and a tag cross as well.
 *   reply    [u64 id][i32 status][u64 rlen][result][u32 mlen][measurements]
 *            [u32 tlen][stderr tail]
 * The measurements (docs/MEASUREMENTS.md) are those of the item's last attempt, as
 * meas_encode lays them out; mlen is 0 when there are none, as in handler mode. The
 * tail (ABI 2.8) is that attempt's stderr tail (gptps_event.stderr_tail); tlen is 0
 * when there is none, as in handler mode.
 *
 * Before any of that, each worker sends ONE hello frame, [u32 magic][i32 status]
 * [u32 step][u32 index], once its setup is done (status GPTPS_OK, step XP_STEP_READY)
 * or as it fails (the step that failed, and for a task the index of its def); then
 * it exits. open_ex reads every hello before it starts a reader or returns, so a
 * worker whose setup failed fails the open instead of leaving a dead link behind.
 *
 * PARENT: submit() appends a pending record to the link's list under pmu (bounded
 * by max_in_flight -> E_FULL), writes the frame under the link's wmu, and either
 * waits on the record's own condvar (blocking) or returns (async). The reader thread
 * reads replies, matches them by id, and completes the record: fills + signals that
 * one waiter, or invokes the callback for an async one. On EOF/error it marks the
 * link dead and fails every outstanding record with E_IO.
 *   Matching walks the list from its oldest record. Records are appended at the tail,
 * so the reply a link sends next - in handler mode always, in engine mode whenever
 * work finishes in roughly the order it came - is at or near the head: O(1) per
 * reply, not O(in flight). A hash keyed by id would make the out-of-order case O(1)
 * too, but would cost a table sized by max_in_flight, which a caller may set to
 * anything; the list costs nothing beyond the records themselves.
 *   A blocking waiter waits on a condvar of its own, not one per link: a completion
 * wakes the one thread it is for, where a broadcast woke every blocked submitter on
 * the link to re-check and sleep again - O(waiters) wakeups per reply.
 *
 * RESPAWN (opt-in, gptps_xport_config.respawn_max): a SPAWNER process is forked
 * first, before any worker or thread. It stays single-threaded, so it can still
 * fork safely when the parent cannot; it forks each replacement worker from its
 * open-time image and passes the new link back with SCM_RIGHTS. A dead link's reader
 * waits out a backoff, asks for a replacement, reads its hello like open does, and
 * installs it in the same slot under a new link generation (see send_request for
 * why a generation). The spawner reaps its own children and, when close() ends it,
 * reports to the parent those that did not exit cleanly, so their exits reach the
 * host's log sink like the first workers' do.
 *
 * Locks: wmu (frame writes) and pmu (pending list + liveness) are never held at the
 * same time by anyone, and cursor_lock (rotation) is never held while acquiring
 * either. The reader takes pmu only - and wmu to install a replacement link. zmu
 * (the spawner's socket) is taken with none of the others held. A callback runs with
 * no lock held.
 *
 * WORKER, engine mode: the main thread reads requests and gptps_submit()s them to
 * the worker's own engine, recording handle -> request id. An OBSERVER on that
 * engine writes the reply on the item's terminal event. Not the event callback: that
 * slot is the host's (gptps_set_event_cb is single-slot), and a child_init that set
 * one used to replace the reply path, so every submit then waited forever. EOF on
 * the link => gptps_shutdown (bounded drain; remaining replies are sent) => _exit.
 *
 * WORKER, handler mode: the main thread reads a request, runs the handler, writes
 * the reply. Sequential, as the original transport was.
 *
 * No core change; everything here is POSIX + the public header.
 */
#if defined(_WIN32)
/* fork()/socketpair() have no Win32 equivalent; this reference add-on is POSIX-only
 * (like GPTPS_EXEC_OOP). It compiles to nothing on Windows - no symbol, no code. ISO C
 * forbids an empty translation unit (gcc -pedantic), so one file-scope typedef keeps it
 * non-empty: a typedef has no linkage and emits nothing. */
typedef int gptps_xport_unavailable_on_win32;
#else

#if defined(__linux__) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#endif

#include "gptps_xport.h"
#include "addon_compat.h"

#include <stddef.h>   /* offsetof: an options struct's appended fields */
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>    /* snprintf: what a failed worker is reported with */
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>     /* kill: a replacement still in setup when close begins */
#include <sys/socket.h>
#include <sys/uio.h>    /* struct iovec: SCM_RIGHTS */
#include <sys/wait.h>

#ifndef MSG_NOSIGNAL
#  define MSG_NOSIGNAL 0   /* macOS/BSD: rely on SO_NOSIGPIPE (set below) instead */
#endif

/* ============================================================================
 * framed socket I/O (EINTR-safe; SIGPIPE suppressed per-call)
 * ==========================================================================*/
static int sock_write_all(int fd, const void *buf, size_t n)
{
    const char *p = (const char *)buf; size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, p + off, n - off, MSG_NOSIGNAL);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return 0;
}
static int sock_read_all(int fd, void *buf, size_t n)
{
    char *p = (char *)buf; size_t off = 0;
    while (off < n) {
        ssize_t r = recv(fd, p + off, n - off, 0);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return -1;   /* peer closed */
        off += (size_t)r;
    }
    return 0;
}
static void set_nosigpipe(int fd)
{
#if defined(SO_NOSIGPIPE)   /* macOS/BSD per-socket SIGPIPE suppression */
    int on = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#else
    (void)fd;
#endif
}

/* ---- measurements on the wire -------------------------------------------
 * [u32 n][u8 cut] then n x { [u64 value][u16 unit][u16 kind][u32 flags]
 * [u16 name_len][name, NUL included][u16 method_len][method, NUL included] }.
 * At most GPTPS_XPORT_MAX_MEASURES entries, each string under
 * GPTPS_XPORT_MEASURE_STR bytes; what does not fit is left out and `cut` says so. */
#define XP_MEAS_HDR   5u
#define XP_MEAS_ENTRY (8u + 2u + 2u + 4u + 2u + 2u)
#define XP_MEAS_CAP   (XP_MEAS_HDR + GPTPS_XPORT_MAX_MEASURES * (XP_MEAS_ENTRY + 2u * GPTPS_XPORT_MEASURE_STR))

/* What meas_encode hands back when it cannot have the memory for an event's
 * measurements: none of them, and `cut` set, so the parent learns they were there. */
static const unsigned char k_meas_lost[XP_MEAS_HDR] = { 0, 0, 0, 0, 1 };

static void meas_free(unsigned char *b)
{
    if (b != k_meas_lost) free(b);
}

static int meas_fits(const gptps_measure *m)
{
    return m->name && m->method && strlen(m->name) < GPTPS_XPORT_MEASURE_STR &&
           strlen(m->method) < GPTPS_XPORT_MEASURE_STR;
}

/* The event's measurements as a blob (*len its size) to release with meas_free, or
 * NULL when it has none. Without the memory for them, the blob says they were cut. */
static unsigned char *meas_encode(const gptps_event *ev, uint32_t *len)
{
    size_t i, sz = XP_MEAS_HDR, at;
    uint32_t n = 0;
    unsigned char cut = 0, *b;
    *len = 0;
    if (ev->struct_size < offsetof(gptps_event, n_measures) + sizeof(size_t) ||
        !ev->measures || !ev->n_measures) return NULL;
    for (i = 0; i < ev->n_measures; ++i) {
        if (n == GPTPS_XPORT_MAX_MEASURES || !meas_fits(&ev->measures[i])) { cut = 1; continue; }
        sz += XP_MEAS_ENTRY + strlen(ev->measures[i].name) + 1 + strlen(ev->measures[i].method) + 1;
        ++n;
    }
    b = (unsigned char *)malloc(sz);
    if (!b) { *len = XP_MEAS_HDR; return (unsigned char *)(uintptr_t)k_meas_lost; }
    memcpy(b, &n, 4); b[4] = cut;
    at = XP_MEAS_HDR;
    for (i = 0, n = 0; i < ev->n_measures; ++i) {
        const gptps_measure *m = &ev->measures[i];
        uint16_t nl, ml;
        if (n == GPTPS_XPORT_MAX_MEASURES || !meas_fits(m)) continue;
        nl = (uint16_t)(strlen(m->name) + 1); ml = (uint16_t)(strlen(m->method) + 1);
        memcpy(b + at, &m->value, 8); at += 8;
        memcpy(b + at, &m->unit, 2);  at += 2;
        memcpy(b + at, &m->kind, 2);  at += 2;
        memcpy(b + at, &m->flags, 4); at += 4;
        memcpy(b + at, &nl, 2); at += 2; memcpy(b + at, m->name, nl); at += nl;
        memcpy(b + at, &ml, 2); at += 2; memcpy(b + at, m->method, ml); at += ml;
        ++n;
    }
    *len = (uint32_t)at;
    return b;
}

/* Decode a blob into ONE malloc'd block - the array, then the strings it points at -
 * so a single free releases it. 0 on success (*out NULL when there are none), -1 if
 * the blob does not add up: the frame is then not trusted. */
static int meas_decode(const unsigned char *b, uint32_t len, gptps_measure **out, size_t *nout, int *cut)
{
    uint32_t n, i;
    size_t at = XP_MEAS_HDR, strbytes;
    gptps_measure *arr;
    char *sp;
    *out = NULL; *nout = 0; *cut = 0;
    if (len == 0) return 0;
    if (len < XP_MEAS_HDR) return -1;
    memcpy(&n, b, 4); *cut = b[4] != 0;
    if (n > GPTPS_XPORT_MAX_MEASURES) return -1;
    strbytes = len;                     /* the strings take less than the whole blob */
    arr = (gptps_measure *)malloc((size_t)n * sizeof *arr + strbytes + 1);
    if (!arr) return -1;
    sp = (char *)(arr + n);
    for (i = 0; i < n; ++i) {
        uint16_t nl, ml;
        if (len - at < XP_MEAS_ENTRY) { free(arr); return -1; }
        memcpy(&arr[i].value, b + at, 8); at += 8;
        memcpy(&arr[i].unit, b + at, 2);  at += 2;
        memcpy(&arr[i].kind, b + at, 2);  at += 2;
        memcpy(&arr[i].flags, b + at, 4); at += 4;
        memcpy(&nl, b + at, 2); at += 2;
        if (nl == 0 || len - at < nl || b[at + nl - 1] != 0) { free(arr); return -1; }
        memcpy(sp, b + at, nl); arr[i].name = sp; sp += nl; at += nl;
        if (len - at < 2) { free(arr); return -1; }
        memcpy(&ml, b + at, 2); at += 2;
        if (ml == 0 || len - at < ml || b[at + ml - 1] != 0) { free(arr); return -1; }
        memcpy(sp, b + at, ml); arr[i].method = sp; sp += ml; at += ml;
    }
    if (at != len) { free(arr); return -1; }
    if (n == 0) { free(arr); return 0; }
    *out = arr; *nout = n;
    return 0;
}

/* One reply frame. The status is clamped to the frame cap on the way out so the
 * channel stays byte-synchronised whatever the result size (see the worker). */
#define XP_TAIL_CAP 65536u    /* gptps_task_def.stderr_tail_bytes' own cap */
static int write_reply(int fd, uint64_t id, int32_t st, const void *res, uint64_t rlen,
                       const unsigned char *meas, uint32_t mlen, const char *tail, uint32_t tlen)
{
    if (sock_write_all(fd, &id, sizeof id) != 0) return -1;
    if (sock_write_all(fd, &st, sizeof st) != 0) return -1;
    if (sock_write_all(fd, &rlen, sizeof rlen) != 0) return -1;
    if (rlen && sock_write_all(fd, res, (size_t)rlen) != 0) return -1;
    if (sock_write_all(fd, &mlen, sizeof mlen) != 0) return -1;
    if (mlen && sock_write_all(fd, meas, mlen) != 0) return -1;
    if (tlen > XP_TAIL_CAP) tlen = XP_TAIL_CAP;
    if (sock_write_all(fd, &tlen, sizeof tlen) != 0) return -1;    /* ABI 2.8: the stderr tail */
    if (tlen && sock_write_all(fd, tail, tlen) != 0) return -1;
    return 0;
}

/* ---- the hello: a worker's setup, reported once before the first request ---- */
#define XP_HELLO_MAGIC  0x47585031u   /* "GXP1" */
#define XP_STEP_READY    0u           /* set up; the link is open for requests */
#define XP_STEP_OPEN     1u           /* gptps_open_ex(engine_cfg) */
#define XP_STEP_TASK     2u           /* gptps_register_task(tasks[index]) */
#define XP_STEP_OBSERVER 3u           /* registering the reply observer */
#define XP_STEP_INIT     4u           /* child_init_ex */

static int send_hello(int fd, gptps_status st, uint32_t step, uint32_t index)
{
    uint32_t f[4];
    f[0] = XP_HELLO_MAGIC; f[1] = (uint32_t)(int32_t)st; f[2] = step; f[3] = index;
    return sock_write_all(fd, f, sizeof f);
}

/* Read worker `i`'s hello. 0: ready. -1: not, with why in msg. */
static int read_hello(int fd, size_t i, const gptps_xport_config *cfg, const char *outcome,
                      char *msg, size_t cap)
{
    uint32_t f[4];
    const char *what;
    char task[160];
    gptps_status st;
    if (sock_read_all(fd, f, sizeof f) != 0) {
        snprintf(msg, cap, "gptps_xport: worker %lu exited before it was set up "
                 "(gptps_xport_close reports how); %s", (unsigned long)i, outcome);
        return -1;
    }
    if (f[0] != XP_HELLO_MAGIC) {
        snprintf(msg, cap, "gptps_xport: worker %lu sent no hello; %s", (unsigned long)i, outcome);
        return -1;
    }
    st = (gptps_status)(int32_t)f[1];
    if (f[2] == XP_STEP_READY && st == GPTPS_OK) return 0;
    task[0] = 0;
    switch (f[2]) {
    case XP_STEP_OPEN:     what = "gptps_open_ex(engine_cfg)"; break;
    case XP_STEP_TASK:
        snprintf(task, sizeof task, "gptps_register_task(tasks[%lu] \"%.100s\")", (unsigned long)f[3],
                 (cfg->tasks && f[3] < cfg->ntasks && cfg->tasks[f[3]].name) ? cfg->tasks[f[3]].name : "?");
        what = task; break;
    case XP_STEP_OBSERVER: what = "registering its reply observer"; break;
    case XP_STEP_INIT:     what = "child_init_ex"; break;
    default:               what = "its setup"; break;
    }
    snprintf(msg, cap, "gptps_xport: worker %lu could not be set up: %s returned %s (%d); %s",
             (unsigned long)i, what, gptps_strerror(st), (int)st, outcome);
    return -1;
}

/* Read one request. Returns 0 with malloc'd task and payload, -1 on EOF/error/bad
 * length (the caller drops the link: a stream cannot resynchronise mid-frame). */
static int read_request(int fd, uint64_t *id, char **task, void **payload, uint64_t *plen,
                        gptps_submit_ext *opts, int *has_opts)
{
    uint32_t tlen = 0, olen = 0;
    *task = NULL; *payload = NULL; *plen = 0; *has_opts = 0;
    if (sock_read_all(fd, id, sizeof *id) != 0) return -1;
    if (sock_read_all(fd, &tlen, sizeof tlen) != 0) return -1;
    if (tlen > GPTPS_XPORT_MAX_MSG) return -1;
    *task = (char *)malloc((size_t)tlen + 1);
    if (!*task || sock_read_all(fd, *task, tlen) != 0) { free(*task); *task = NULL; return -1; }
    (*task)[tlen] = 0;
    if (sock_read_all(fd, plen, sizeof *plen) != 0 || *plen > GPTPS_XPORT_MAX_MSG) { free(*task); *task = NULL; return -1; }
    if (*plen) {
        *payload = malloc((size_t)*plen);
        if (!*payload || sock_read_all(fd, *payload, (size_t)*plen) != 0) {
            free(*task); free(*payload); *task = NULL; *payload = NULL; return -1;
        }
    }
    /* Any other length is a frame this binary did not write: the stream is lost. */
    if (sock_read_all(fd, &olen, sizeof olen) != 0 || (olen != 0 && olen != sizeof *opts) ||
        (olen && sock_read_all(fd, opts, olen) != 0)) {
        free(*task); free(*payload); *task = NULL; *payload = NULL; return -1;
    }
    *has_opts = olen != 0;
    return 0;
}

/* ============================================================================
 * WORKER, handler mode (runs in the forked child; never returns)
 * ==========================================================================*/
static void worker_handler_main(int fd, gptps_xport_run_fn run, void *ud)
{
    if (send_hello(fd, GPTPS_OK, XP_STEP_READY, 0) != 0) { close(fd); _exit(0); }
    for (;;) {
        uint64_t id, plen, rl;
        char *task; void *payload, *res = NULL; size_t rlen = 0;
        int32_t st32;
        gptps_submit_ext opts;       /* handler mode has no engine to apply them: unused */
        int has_opts;

        if (read_request(fd, &id, &task, &payload, &plen, &opts, &has_opts) != 0) break;   /* EOF => shut down */
        st32 = (int32_t)run(task, payload, (size_t)plen, &res, &rlen, ud);
        rl = (uint64_t)rlen;
        if (rl > GPTPS_XPORT_MAX_MSG) {
            /* Over the frame cap: shipping it would make the parent abandon the frame
             * mid-way and poison every later reply on this link. Answer IN FRAME with
             * an empty body instead: an honest status, and the channel stays in sync. */
            free(res); res = NULL; st32 = (int32_t)GPTPS_E_BUDGET; rl = 0;
        }
        {   int w = write_reply(fd, id, st32, res, rl, NULL, 0, NULL, 0);
            free(res); free(payload); free(task);
            if (w != 0) break; }
    }
    close(fd);
    _exit(0);
}

/* ============================================================================
 * WORKER, engine mode (runs in the forked child; never returns)
 * ==========================================================================*/
/* An item in flight in the worker's engine, and the measurements of its latest
 * FAILED attempt, kept for the dead letter (or drop) that may follow it. */
typedef struct { gptps_handle h; uint64_t id; unsigned char *meas; uint32_t mlen;
                 char *tail; uint32_t tlen; } inflight;   /* ...and its stderr tail (ABI 2.8) */

/* a copy of an event's stderr tail; NULL when it has none or there is no memory */
static char *tail_copy(const gptps_event *ev, uint32_t *tlen)
{
    char *t;
    size_t n = ev->struct_size >= offsetof(gptps_event, stderr_tail_len) + sizeof ev->stderr_tail_len
             ? ev->stderr_tail_len : 0;
    *tlen = 0;
    if (!n || !ev->stderr_tail) return NULL;
    if (n > XP_TAIL_CAP) n = XP_TAIL_CAP;
    if ((t = (char *)malloc(n)) == NULL) return NULL;
    memcpy(t, ev->stderr_tail, n);
    *tlen = (uint32_t)n;
    return t;
}

typedef struct {
    int             fd;
    apx_mutex       wmu;        /* frame writes: the event callback vs. immediate rejections */
    apx_mutex       mmu;        /* the handle -> id table */
    inflight       *tab;
    size_t          n, cap;
} worker_engine_ctx;

static int is_terminal(const gptps_event *ev)
{
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DROPPED ||
        ev->kind == GPTPS_EV_DEAD_LETTERED) return 1;
    return ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED;
}

/* The reply observer (dispatcher thread). The table lookup can block briefly on mmu while the main
 * thread is inside gptps_submit + insert; that is deliberate (see the main loop) and
 * safe because the core emits events with its own lock released. */
static void worker_engine_ev(const gptps_event *ev, void *ud)
{
    worker_engine_ctx *c = (worker_engine_ctx *)ud;
    size_t i; uint64_t id = 0; int found = 0;
    int32_t st;
    unsigned char *meas = NULL, *mine;
    uint32_t mlen = 0, ml;
    char *tail = NULL, *tmine;
    uint32_t tlen = 0, tl;
    if (!is_terminal(ev)) {
        /* A failed attempt that is not the end: keep its measurements and stderr tail
         * for the dead letter or drop that may close the item, which carries neither. */
        if (ev->kind != GPTPS_EV_FAILED) return;
        mine = meas_encode(ev, &ml);
        tmine = tail_copy(ev, &tl);
        apx_mutex_lock(&c->mmu);
        for (i = 0; i < c->n; ++i)
            if (c->tab[i].h == ev->handle) {
                meas_free(c->tab[i].meas);
                c->tab[i].meas = mine; c->tab[i].mlen = ml; mine = NULL;
                free(c->tab[i].tail);
                c->tab[i].tail = tmine; c->tab[i].tlen = tl; tmine = NULL;
                break;
            }
        apx_mutex_unlock(&c->mmu);
        meas_free(mine);                           /* not ours */
        free(tmine);
        return;
    }

    apx_mutex_lock(&c->mmu);
    for (i = 0; i < c->n; ++i)
        if (c->tab[i].h == ev->handle) {
            id = c->tab[i].id; meas = c->tab[i].meas; mlen = c->tab[i].mlen;
            tail = c->tab[i].tail; tlen = c->tab[i].tlen;
            c->tab[i] = c->tab[--c->n]; found = 1; break;
        }
    apx_mutex_unlock(&c->mmu);
    if (!found) return;                            /* not ours (e.g. child_init's own work) */
    if (ev->kind == GPTPS_EV_FINISHED) { free(tail); tail = NULL; tlen = 0; }   /* success: no evidence */
    else if (ev->kind == GPTPS_EV_FAILED) {        /* the cancelled attempt's own, when it has one */
        uint32_t ol = 0;
        char *own = tail_copy(ev, &ol);
        if (own) { free(tail); tail = own; tlen = ol; }
    }

    /* FINISHED ends an attempt and carries its measurements itself; a dead letter or
     * drop carries the last failed attempt's, kept above. A cancelled FAILED carries
     * the attempt's it cancelled - or none, when the cancel found the item waiting to
     * retry, and then the last attempt is the failed one kept above. */
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_FAILED) {
        uint32_t el = 0;
        unsigned char *own = meas_encode(ev, &el);
        if (own || ev->kind == GPTPS_EV_FINISHED) { meas_free(meas); meas = own; mlen = el; }
    }

    /* FINISHED carries status OK + the result; DEAD_LETTERED / DROPPED carry the
     * failure status (E_TASK, E_TIMEOUT, E_DENIED, E_BUDGET, E_SHUTDOWN, ...);
     * FAILED here is only ever the cancelled case. */
    st = (int32_t)(ev->kind == GPTPS_EV_FINISHED ? GPTPS_OK : ev->status);
    apx_mutex_lock(&c->wmu);
    if (ev->kind == GPTPS_EV_FINISHED && (uint64_t)ev->result_len <= GPTPS_XPORT_MAX_MSG)
        write_reply(c->fd, id, st, ev->result, (uint64_t)ev->result_len, meas, meas ? mlen : 0, NULL, 0);
    else
        write_reply(c->fd, id, ev->kind == GPTPS_EV_FINISHED ? (int32_t)GPTPS_E_BUDGET : st, NULL, 0,
                    meas, meas ? mlen : 0, tail, tail ? tlen : 0);
    apx_mutex_unlock(&c->wmu);
    meas_free(meas);
    free(tail);
    /* A failed write means the parent is gone; the main loop will see EOF and shut
     * down, so there is nothing to do here. */
}

static void worker_engine_main(int fd, const gptps_xport_config *cfg)
{
    worker_engine_ctx c;
    gptps *e = NULL;
    size_t i;
    gptps_status st0;

    memset(&c, 0, sizeof c);
    c.fd = fd;
    apx_mutex_init(&c.wmu);
    apx_mutex_init(&c.mmu);

    /* A FRESH engine, in this process, after the fork. The parent's engines (if any)
     * are never touched from here. */
    /* Every step that can fail says so in the hello, and the parent's open fails. */
    if ((st0 = gptps_open_ex(cfg->engine_cfg, &e)) != GPTPS_OK || !e) {
        send_hello(fd, st0 != GPTPS_OK ? st0 : GPTPS_E_NOMEM, XP_STEP_OPEN, 0);
        close(fd); _exit(2);
    }
    for (i = 0; i < cfg->ntasks; ++i)
        if ((st0 = gptps_register_task(e, &cfg->tasks[i])) != GPTPS_OK) {
            send_hello(fd, st0, XP_STEP_TASK, (uint32_t)i);
            gptps_shutdown(e); close(fd); _exit(3);
        }
    /* An observer, not the event callback: the callback slot is the host's, and
     * child_init may well set it (see the file comment). */
    if ((st0 = gptps_register_observer(e, worker_engine_ev, &c)) != GPTPS_OK) {
        send_hello(fd, st0, XP_STEP_OBSERVER, 0);
        gptps_shutdown(e); close(fd); _exit(4);
    }
    if (cfg->child_init) cfg->child_init(e, cfg->child_init_ud);
    if (cfg->child_init_ex && (st0 = cfg->child_init_ex(e, cfg->child_init_ud)) != GPTPS_OK) {
        send_hello(fd, st0, XP_STEP_INIT, 0);
        gptps_shutdown(e); close(fd); _exit(5);
    }
    if (send_hello(fd, GPTPS_OK, XP_STEP_READY, 0) != 0) { gptps_shutdown(e); close(fd); _exit(0); }

    for (;;) {
        uint64_t id, plen;
        char *task; void *payload;
        gptps_handle h = 0;
        gptps_status st;
        gptps_submit_ext opts;
        int has_opts;

        if (read_request(fd, &id, &task, &payload, &plen, &opts, &has_opts) != 0) break;   /* EOF => drain + exit */

        /* Hold mmu ACROSS the submit and the insert: a fast task could otherwise
         * reach its terminal event before its handle is in the table, and the
         * dispatcher would find nothing to answer. The event callback blocks on mmu
         * for that window; it never holds the engine lock while it does, so the
         * submit cannot deadlock on it. */
        apx_mutex_lock(&c.mmu);
        if (c.n == c.cap) {
            size_t nc = c.cap ? c.cap * 2 : 16;
            inflight *nt = (inflight *)realloc(c.tab, nc * sizeof *nt);
            if (nt) { c.tab = nt; c.cap = nc; }
        }
        if (c.n < c.cap) {
            st = gptps_submit_ex(e, task, payload, (size_t)plen, has_opts ? &opts.base : NULL, &h);
            if (st == GPTPS_OK) {
                c.tab[c.n].h = h; c.tab[c.n].id = id; c.tab[c.n].meas = NULL; c.tab[c.n].mlen = 0; c.tab[c.n].tail = NULL; c.tab[c.n].tlen = 0;
                c.n += 1;
            }
        } else {
            st = GPTPS_E_NOMEM;
        }
        apx_mutex_unlock(&c.mmu);
        free(payload); free(task);                 /* the core copied the payload */

        if (st != GPTPS_OK) {                      /* rejected at submit: answer now */
            int w;
            apx_mutex_lock(&c.wmu);
            w = write_reply(fd, id, (int32_t)st, NULL, 0, NULL, 0, NULL, 0);
            apx_mutex_unlock(&c.wmu);
            if (w != 0) break;
        }
    }

    /* EOF: the parent closed its request side. Drain what is in flight (bounded by
     * the engine's shutdown grace); every terminal event still owed goes out as a
     * reply through the callback above. */
    gptps_shutdown(e);
    close(fd);
    apx_mutex_destroy(&c.wmu);
    apx_mutex_destroy(&c.mmu);
    for (i = 0; i < c.n; ++i) { meas_free(c.tab[i].meas); free(c.tab[i].tail); }
    free(c.tab);
    _exit(0);
}

/* ============================================================================
 * SPAWNER (respawn only; runs in its own forked process, never returns)
 * ==========================================================================*/
/* Requests, parent -> spawner: [u32 op][u32 pad][i64 pid].
 * SPAWN answers [i32 ok][i32 err][i64 pid], with the parent's end of the new link
 * attached (SCM_RIGHTS) when ok, and the errno that stopped it when not. KILL has no
 * answer: close() sends it and must not
 * wait on it. When the parent's side closes, the spawner waits for its children and
 * sends the report: [u32 n][u32 more] then n x [i64 pid][i32 wait status][u32 pad]
 * - the children that did not exit cleanly, the first XP_SPAWN_REPORT of them, and
 * how many more. */
#define XP_OP_SPAWN     1u
#define XP_OP_KILL      2u
#define XP_SPAWN_REPORT 32u

typedef struct { uint32_t op, pad; int64_t pid; } spawn_req;
typedef struct { int32_t ok; int32_t err; int64_t pid; } spawn_ans;
typedef struct { int64_t pid; int32_t st; uint32_t pad; } spawn_exit;

static int send_fd(int s, const void *data, size_t len, int fd)
{
    struct msghdr msg;
    struct iovec iov;
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    struct cmsghdr *c;
    ssize_t w;
    memset(&msg, 0, sizeof msg); memset(&u, 0, sizeof u);
    iov.iov_base = (void *)(uintptr_t)data; iov.iov_len = len;
    msg.msg_iov = &iov; msg.msg_iovlen = 1;
    msg.msg_control = u.buf; msg.msg_controllen = sizeof u.buf;
    c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    do { w = sendmsg(s, &msg, MSG_NOSIGNAL); } while (w < 0 && errno == EINTR);
    if (w < 0) return -1;
    /* The descriptor travelled with the first byte; the rest, if the call was cut
     * short, goes as plain bytes. */
    return (size_t)w == len ? 0 : sock_write_all(s, (const char *)data + w, len - (size_t)w);
}

/* Read `len` bytes, the first of which may carry a descriptor: *fd gets it, or -1. */
static int recv_fd(int s, void *data, size_t len, int *fd)
{
    struct msghdr msg;
    struct iovec iov;
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    struct cmsghdr *c;
    ssize_t r;
    *fd = -1;
    memset(&msg, 0, sizeof msg); memset(&u, 0, sizeof u);
    iov.iov_base = data; iov.iov_len = len;
    msg.msg_iov = &iov; msg.msg_iovlen = 1;
    msg.msg_control = u.buf; msg.msg_controllen = sizeof u.buf;
    do { r = recvmsg(s, &msg, 0); } while (r < 0 && errno == EINTR);
    if (r <= 0) return -1;
    for (c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
            memcpy(fd, CMSG_DATA(c), sizeof *fd);
    if ((size_t)r < len && sock_read_all(s, (char *)data + r, len - (size_t)r) != 0) {
        if (*fd >= 0) { close(*fd); *fd = -1; }
        return -1;
    }
    return 0;
}

typedef struct {
    pid_t      *kids;        /* children not yet reaped: only these may be killed, so a
                              * pid the kernel has handed to someone else never is */
    size_t      n, cap;
    spawn_exit  bad[XP_SPAWN_REPORT];
    uint32_t    nbad, more;
} spawner_state;

static void spawner_note(spawner_state *z, pid_t pid, int st)
{
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return;
    if (z->nbad < XP_SPAWN_REPORT) {
        z->bad[z->nbad].pid = (int64_t)pid; z->bad[z->nbad].st = (int32_t)st; z->bad[z->nbad].pad = 0;
        z->nbad += 1;
    } else {
        z->more += 1;
    }
}

/* Reap children. `block`: wait for every one (the end); else only those already gone. */
static void spawner_reap(spawner_state *z, int block)
{
    size_t i = 0;
    while (i < z->n) {
        int st = 0;
        pid_t r;
        while ((r = waitpid(z->kids[i], &st, block ? 0 : WNOHANG)) < 0 && errno == EINTR) { }
        if (r == z->kids[i] || r < 0) {        /* gone (r < 0: not ours to wait for) */
            if (r == z->kids[i]) spawner_note(z, r, st);
            z->kids[i] = z->kids[--z->n];
        } else {
            ++i;
        }
    }
}

static void spawner_main(int cfd, const gptps_xport_config *cfg, int engine_mode)
{
    spawner_state z;
    memset(&z, 0, sizeof z);
    for (;;) {
        spawn_req q;
        spawner_reap(&z, 0);
        if (sock_read_all(cfd, &q, sizeof q) != 0) break;   /* the parent closed: finish */
        if (q.op == XP_OP_KILL) {
            size_t i;
            for (i = 0; i < z.n; ++i)
                if ((int64_t)z.kids[i] == q.pid) { kill(z.kids[i], SIGKILL); break; }
        } else if (q.op == XP_OP_SPAWN) {
            spawn_ans a;
            int sp[2], sent;
            pid_t pid = -1;
            memset(&a, 0, sizeof a);
            if (z.n == z.cap) {
                size_t nc = z.cap ? z.cap * 2 : 8;
                pid_t *nk = (pid_t *)realloc(z.kids, nc * sizeof *nk);
                if (nk) { z.kids = nk; z.cap = nc; }
            }
            if (z.n == z.cap) {
                a.err = ENOMEM;
            } else if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) {
                a.err = errno;
            } else {
                set_nosigpipe(sp[0]); set_nosigpipe(sp[1]);
                pid = fork();
                if (pid < 0) a.err = errno;
                if (pid == 0) {
                    /* the replacement: keep only its end of the new link */
                    close(cfd); close(sp[0]);
                    free(z.kids);
                    if (engine_mode) worker_engine_main(sp[1], cfg);    /* never returns */
                    else             worker_handler_main(sp[1], cfg->run, cfg->user_data);
                }
                close(sp[1]);
                if (pid > 0) z.kids[z.n++] = pid;
                else         close(sp[0]);
            }
            a.ok = pid > 0; a.pid = (int64_t)pid;
            if (pid > 0) { sent = send_fd(cfd, &a, sizeof a, sp[0]); close(sp[0]); }
            else         sent = sock_write_all(cfd, &a, sizeof a);
            if (sent != 0) break;
        } else {
            break;                                           /* not a frame this binary wrote */
        }
    }
    /* Every link the parent had is closed by now, so a child still running is
     * draining toward its exit (or was killed above): wait for each, then report. */
    spawner_reap(&z, 1);
    {   uint32_t hdr[2];
        hdr[0] = z.nbad; hdr[1] = z.more;
        if (sock_write_all(cfd, hdr, sizeof hdr) == 0 && z.nbad)
            sock_write_all(cfd, z.bad, z.nbad * sizeof z.bad[0]); }
    free(z.kids);
    close(cfd);
    _exit(0);
}

/* ============================================================================
 * PARENT
 * ==========================================================================*/
typedef struct pending {
    uint64_t         id;
    struct pending  *next;
    int              is_async;
    /* blocking: lives on the submitter's stack; completed under pmu */
    apx_cond         cv;        /* signalled once, when `done` is set: this waiter's alone */
    int              done;
    gptps_status     io;        /* GPTPS_OK: answered; GPTPS_E_IO: link died */
    int32_t          st;
    void            *res;
    uint64_t         rlen;
    gptps_measure   *meas;      /* decoded, one block (meas_decode); the waiter's to free */
    size_t           nmeas;
    int              cut;
    char            *tail;      /* ABI 2.8: the stderr tail; the waiter's to free */
    uint32_t         tlen;
    /* async: malloc'd; completed on the reader thread, no lock held */
    gptps_xport_reply_fn    cb;
    gptps_xport_reply_ex_fn cb_ex;   /* the _ex form, when set instead of cb */
    void            *ud;
} pending;

/* Run an async record's callback, in whichever form it asked for. */
static void complete_async(pending *p, gptps_status io, gptps_status st, const void *res,
                           size_t len, const gptps_measure *m, size_t nm, int cut,
                           const char *tail, uint32_t tlen)
{
    if (p->cb_ex) {
        gptps_xport_reply r;
        memset(&r, 0, sizeof r);
        r.struct_size = sizeof r; r.request_id = p->id; r.io = io;
        r.task_status = st; r.result = res; r.result_len = len;
        r.measures = nm ? m : NULL; r.n_measures = nm; r.measures_cut = cut;
        r.stderr_tail = tlen ? tail : NULL; r.stderr_tail_len = tlen;
        p->cb_ex(&r, p->ud);
    } else {
        p->cb(p->id, io, st, res, len, p->ud);
    }
}

typedef struct {
    pid_t       pid;             /* the worker on this slot now (for messages) */
    pid_t       child_pid;       /* the first one, open's own child: close() reaps it; a
                                  * replacement is the spawner's child, reaped there */
    int         fd;              /* parent side of the socketpair; closed in close() */
    apx_mutex   wmu;             /* serialises request frames */
    apx_mutex   pmu;             /* pending list, npend, dead */
    apx_cond    pcv;             /* close() wakes a reader waiting out a respawn backoff */
    pending    *pend;            /* oldest first: replies mostly come in this order */
    pending    *pend_tail;       /* where a new record goes: O(1) append */
    uint32_t    npend;
    int         dead;            /* link retired: reader has failed everything outstanding */
    int         closing;         /* under pmu: gptps_xport_close has begun; an EOF is expected */
    int         reader_started;
    pthread_t   reader;
    /* respawn. `gen` changes under wmu, only while `dead` is set (see send_request).
     * `setup_pid`, under pmu, is a replacement still reading toward its hello, which
     * close() kills rather than wait for. The rest is the reader thread's own. */
    uint64_t    gen;
    pid_t       setup_pid;
    uint32_t    respawns;        /* attempts on this slot */
    uint32_t    streak;          /* attempts since a worker last stayed up a whole backoff_max */
    uint64_t    up_ms;           /* when the current worker came up (gptps_now_ms) */
} xport_worker;

struct gptps_xport {
    xport_worker  *w;
    size_t         n;
    uint32_t       max_in_flight;
    apx_mutex      cursor_lock;
    uint64_t       cursor;
    uint64_t       next_id;      /* under cursor_lock; unique across links */
    /* Liveness, mirrored under cursor_lock so the rotation can read it without
     * taking a worker's pmu. Lock order: nothing is ever acquired while holding
     * cursor_lock. */
    unsigned char *alive;
    size_t         nalive;
    size_t         respawned;    /* under cursor_lock: replacements that came up */
    /* respawn: the spawner, or zfd -1 when respawn is off */
    int            zfd;
    pid_t          zpid;
    apx_mutex      zmu;          /* one request on the spawner's socket at a time */
    int            zdead;        /* under zmu: the spawner is gone; no more respawns */
    uint32_t       respawn_max, backoff_ms, backoff_max_ms;
    gptps_xport_config hcfg;     /* read_hello's view of the config for a replacement:
                                  * the caller's task table is not ours to read after open */
};

static void mark_dead(gptps_xport *xp, size_t idx)
{
    apx_mutex_lock(&xp->cursor_lock);
    if (xp->alive && xp->alive[idx]) { xp->alive[idx] = 0; xp->nalive -= 1; }
    apx_mutex_unlock(&xp->cursor_lock);
}
static void mark_alive(gptps_xport *xp, size_t idx)
{
    apx_mutex_lock(&xp->cursor_lock);
    if (!xp->alive[idx]) { xp->alive[idx] = 1; xp->nalive += 1; }
    xp->respawned += 1;
    apx_mutex_unlock(&xp->cursor_lock);
}

/* Next LIVE worker (scanning at most n slots), or (size_t)-1 if all are retired. */
static size_t next_rr(gptps_xport *xp)
{
    size_t idx = (size_t)-1, i;
    apx_mutex_lock(&xp->cursor_lock);
    if (xp->nalive) {
        for (i = 0; i < xp->n; ++i) {
            size_t cand = (size_t)(xp->cursor++ % xp->n);
            if (!xp->alive || xp->alive[cand]) { idx = cand; break; }
        }
    }
    apx_mutex_unlock(&xp->cursor_lock);
    return idx;
}
static uint64_t new_id(gptps_xport *xp)
{
    uint64_t id;
    apx_mutex_lock(&xp->cursor_lock);
    id = ++xp->next_id;
    apx_mutex_unlock(&xp->cursor_lock);
    return id;
}

/* Append a record (pmu held). */
static void pend_add(xport_worker *w, pending *p)
{
    p->next = NULL;
    if (w->pend_tail) w->pend_tail->next = p; else w->pend = p;
    w->pend_tail = p;
    w->npend += 1;
}

/* Unlink by id, searching from the oldest (pmu held). See the file comment for why
 * that makes the usual reply O(1). */
static pending *pend_take(xport_worker *w, uint64_t id)
{
    pending *p, *prev = NULL;
    for (p = w->pend; p; prev = p, p = p->next)
        if (p->id == id) {
            if (prev) prev->next = p->next; else w->pend = p->next;
            if (w->pend_tail == p) w->pend_tail = prev;
            p->next = NULL; w->npend -= 1;
            return p;
        }
    return NULL;
}

/* Retire a link: everything outstanding fails with E_IO. Runs on the reader thread
 * (after EOF) - which is the only place completions happen, so no completion can
 * race this. */
static void fail_all(gptps_xport *xp, size_t idx)
{
    xport_worker *w = &xp->w[idx];
    pending *p, *async_list = NULL;
    uint32_t lost;
    int expected, again;
    apx_mutex_lock(&w->pmu);
    w->dead = 1;
    lost = w->npend;
    expected = w->closing;
    /* Publish retirement before a blocking submitter can observe completion.
     * cursor_lock is never held while acquiring pmu, so this order is safe. */
    mark_dead(xp, idx);
    /* Split under the lock. A BLOCKING record lives on its submitter's stack and is
     * gone the moment that thread sees done=1, so it must not be touched after the
     * unlock; only the heap-allocated async records survive to the callback loop. */
    while ((p = w->pend) != NULL) {
        w->pend = p->next;
        if (p->is_async) { p->next = async_list; async_list = p; }
        else             { p->next = NULL; p->io = GPTPS_E_IO; p->done = 1; apx_cond_signal(&p->cv); }
    }
    w->pend_tail = NULL;
    w->npend = 0;
    apx_mutex_unlock(&w->pmu);
    if (!expected) {                                /* never silent: a link that died */
        char msg[320];
        again = xp->zfd >= 0 && w->respawns < xp->respawn_max;
        if (again)
            snprintf(msg, sizeof msg, "gptps_xport: worker %lu (pid %ld) broke its link; the %lu "
                     "request(s) outstanding on it failed with GPTPS_E_IO and are not resent, and "
                     "the slot will be respawned (attempt %lu of %lu)",
                     (unsigned long)idx, (long)w->pid, (unsigned long)lost,
                     (unsigned long)w->respawns + 1u, (unsigned long)xp->respawn_max);
        else
            snprintf(msg, sizeof msg, "gptps_xport: worker %lu (pid %ld) broke its link; it is "
                     "retired, not respawned%s, and the %lu request(s) outstanding on it failed with "
                     "GPTPS_E_IO (gptps_xport_close reports how it exited)",
                     (unsigned long)idx, (long)w->pid,
                     xp->zfd >= 0 ? " (its respawn_max is spent)" : "", (unsigned long)lost);
        gptps_log(NULL, GPTPS_LOG_WARN, msg);
    }
    while (async_list) {                            /* callbacks, no lock held */
        pending *n = async_list->next;
        complete_async(async_list, GPTPS_E_IO, GPTPS_E_IO, NULL, 0, NULL, 0, 0, NULL, 0);
        free(async_list);
        async_list = n;
    }
}

typedef struct { gptps_xport *xp; size_t idx; } reader_arg;

/* Ask the spawner for a replacement worker. 0 with its link and pid. 1 when it could
 * not make one now - no process, descriptor or memory to be had, *err says which: a
 * shortage that may pass, so worth another attempt. -1 when the spawner itself is gone,
 * and then it never will again. */
static int spawner_spawn(gptps_xport *xp, int *fd, pid_t *pid, int *err)
{
    spawn_req q;
    spawn_ans a;
    int rc = -1;
    *fd = -1; *pid = -1; *err = 0;
    memset(&q, 0, sizeof q);
    q.op = XP_OP_SPAWN;
    apx_mutex_lock(&xp->zmu);
    if (!xp->zdead) {
        if (sock_write_all(xp->zfd, &q, sizeof q) == 0 && recv_fd(xp->zfd, &a, sizeof a, fd) == 0) {
            rc = a.ok && *fd >= 0 ? 0 : 1;
            if (a.ok) *pid = (pid_t)a.pid;
            *err = a.ok ? EMFILE : a.err;       /* ok, but no link: this process had no
                                                 * descriptor left to receive it in */
            if (rc && *fd >= 0) { close(*fd); *fd = -1; }
        } else {
            xp->zdead = 1;
            gptps_log(NULL, GPTPS_LOG_WARN, "gptps_xport: the respawn process is gone; "
                      "no worker will be respawned from now on");
        }
    }
    apx_mutex_unlock(&xp->zmu);
    return rc;
}

static void spawner_kill(gptps_xport *xp, pid_t pid)
{
    spawn_req q;
    memset(&q, 0, sizeof q);
    q.op = XP_OP_KILL; q.pid = (int64_t)pid;
    apx_mutex_lock(&xp->zmu);
    if (!xp->zdead && sock_write_all(xp->zfd, &q, sizeof q) != 0) xp->zdead = 1;
    apx_mutex_unlock(&xp->zmu);
}

/* After fail_all on a dead link: refill the slot, if respawn allows. 1 when a new
 * link is installed (the reader reads it), 0 when the reader is done. Runs on the
 * slot's reader thread, which is why the backoff is a wait on pcv: close() must be
 * able to cut it short, and joins this thread. */
static int respawn(gptps_xport *xp, size_t idx)
{
    xport_worker *w = &xp->w[idx];
    for (;;) {
        uint64_t delay, now, until;
        uint32_t k;
        int nfd, closing, ok, rc, err;
        pid_t npid;
        char msg[512];

        if (xp->zfd < 0 || w->respawns >= xp->respawn_max) return 0;
        now = gptps_now_ms(NULL);
        /* A worker that stayed up a whole max backoff was healthy: start over. */
        if (w->up_ms && now - w->up_ms >= xp->backoff_max_ms) w->streak = 0;
        w->up_ms = 0;
        delay = xp->backoff_ms;
        for (k = 0; k < w->streak && delay < xp->backoff_max_ms; ++k) delay *= 2u;
        if (delay > xp->backoff_max_ms) delay = xp->backoff_max_ms;
        until = now + delay;

        apx_mutex_lock(&w->pmu);
        while (!w->closing && (now = gptps_now_ms(NULL)) < until)
            apx_cond_wait_ms(&w->pcv, &w->pmu, (unsigned)(until - now));
        closing = w->closing;
        apx_mutex_unlock(&w->pmu);
        if (closing) return 0;

        w->respawns += 1; w->streak += 1;
        rc = spawner_spawn(xp, &nfd, &npid, &err);
        if (rc < 0) return 0;                    /* said so already */
        if (rc > 0) {
            /* A machine short of processes or descriptors for a moment - when a crash is
             * likely, too - used to retire the slot here for good, without a word. */
            if (npid > 0) spawner_kill(xp, npid);    /* it runs, but its link was lost */
            snprintf(msg, sizeof msg, "gptps_xport: no replacement for worker %lu could be started "
                     "(errno %d: no process, descriptor or memory to be had); attempt %lu of %lu, %s",
                     (unsigned long)idx, err,
                     (unsigned long)w->respawns, (unsigned long)xp->respawn_max,
                     w->respawns < xp->respawn_max ? "tried again after a backoff"
                                                   : "so the slot stays retired");
            gptps_log(NULL, GPTPS_LOG_WARN, msg);
            continue;                            /* an attempt spent; back off again */
        }

        apx_mutex_lock(&w->pmu);
        closing = w->closing;
        if (!closing) w->setup_pid = npid;      /* close() kills it rather than wait */
        apx_mutex_unlock(&w->pmu);
        if (closing) { spawner_kill(xp, npid); close(nfd); return 0; }

        ok = read_hello(nfd, idx, &xp->hcfg, "the replacement is discarded", msg, sizeof msg) == 0;

        apx_mutex_lock(&w->pmu);
        w->setup_pid = 0;
        closing = w->closing;
        apx_mutex_unlock(&w->pmu);
        if (!ok || closing) {
            if (!ok && !closing) gptps_log(NULL, GPTPS_LOG_ERROR, msg);
            spawner_kill(xp, npid);              /* it may be alive, stuck in its setup */
            close(nfd);
            if (closing) return 0;
            continue;                            /* an attempt spent; back off again */
        }

        /* Install it. The old fd is shut and nobody writes to it: a writer that
         * registered on the old link sees the generation change and writes nothing. */
        apx_mutex_lock(&w->wmu);
        close(w->fd);
        w->fd = nfd;
        w->gen += 1;
        apx_mutex_unlock(&w->wmu);

        apx_mutex_lock(&w->pmu);
        closing = w->closing;
        if (!closing) { w->dead = 0; w->pid = npid; w->up_ms = gptps_now_ms(NULL); }
        apx_mutex_unlock(&w->pmu);
        if (closing) {
            /* close() may have shut the old fd before the swap: give the replacement
             * its EOF here, and read the link to its end like any other. */
            apx_mutex_lock(&w->wmu);
            shutdown(w->fd, SHUT_WR);
            apx_mutex_unlock(&w->wmu);
            return 1;
        }
        mark_alive(xp, idx);
        return 1;
    }
}

/* Read one link's replies until its EOF or a frame that does not add up. */
static void read_link(xport_worker *w)
{
    for (;;) {
        uint64_t id, rl; int32_t st; void *res = NULL; pending *p;
        uint32_t ml = 0, tl = 0; unsigned char *mb = NULL; char *tail = NULL;
        gptps_measure *meas = NULL; size_t nmeas = 0; int cut = 0;
        if (sock_read_all(w->fd, &id, sizeof id) != 0) break;
        if (sock_read_all(w->fd, &st, sizeof st) != 0) break;
        if (sock_read_all(w->fd, &rl, sizeof rl) != 0) break;
        if (rl > GPTPS_XPORT_MAX_MSG) break;          /* bad reply length: the link is not at a frame boundary */
        if (rl) {
            res = malloc((size_t)rl);
            if (!res || sock_read_all(w->fd, res, (size_t)rl) != 0) { free(res); break; }
        }
        /* The measurements: a frame whose block does not add up is not trusted, and
         * neither is the link after it. */
        if (sock_read_all(w->fd, &ml, sizeof ml) != 0 || ml > XP_MEAS_CAP) { free(res); break; }
        if (ml) {
            mb = (unsigned char *)malloc(ml);
            if (!mb || sock_read_all(w->fd, mb, ml) != 0 ||
                meas_decode(mb, ml, &meas, &nmeas, &cut) != 0) { free(mb); free(res); break; }
            free(mb);
        }
        /* the stderr tail (ABI 2.8): bounded like everything else on the link */
        if (sock_read_all(w->fd, &tl, sizeof tl) != 0 || tl > XP_TAIL_CAP) { free(res); free(meas); break; }
        if (tl) {
            tail = (char *)malloc(tl);
            if (!tail || sock_read_all(w->fd, tail, tl) != 0) { free(tail); free(res); free(meas); break; }
        }
        apx_mutex_lock(&w->pmu);
        p = pend_take(w, id);
        if (p && !p->is_async) {                      /* complete the waiter under pmu */
            p->st = st; p->res = res; p->rlen = rl; p->io = GPTPS_OK; p->done = 1;
            p->meas = meas; p->nmeas = nmeas; p->cut = cut;
            p->tail = tail; p->tlen = tl;
            apx_cond_signal(&p->cv);
            res = NULL; meas = NULL; tail = NULL;
            p = NULL;                                 /* its stack may be gone after the unlock */
        }
        apx_mutex_unlock(&w->pmu);
        if (p) {                                      /* async: callback with no lock held */
            complete_async(p, GPTPS_OK, (gptps_status)st, res, (size_t)rl, meas, nmeas, cut, tail, tl);
            free(p);
        }
        free(res);                                    /* unknown id (should not happen): drop */
        free(meas);
        free(tail);
    }
}

static void *reader_main(void *arg)
{
    reader_arg *ra = (reader_arg *)arg;
    gptps_xport *xp = ra->xp; size_t idx = ra->idx;
    xport_worker *w = &xp->w[idx];
    free(ra);

    do {
        read_link(w);
        /* EOF or a broken frame. Wake a writer that may be blocked on a dead socket
         * and make sure nobody speaks to this link again, then fail what is
         * outstanding. */
        shutdown(w->fd, SHUT_RDWR);
        fail_all(xp, idx);
    } while (respawn(xp, idx));                       /* a replacement: read its link */
    return NULL;
}

/* The config as this build knows it: a caller's older, shorter struct (one ending at
 * child_init_ud, from before child_init_ex) gets the fields it lacks zeroed. */
#define XP_CFG_MIN (offsetof(gptps_xport_config, child_init_ud) + sizeof(void *))

gptps_xport *gptps_xport_open_ex(const gptps_xport_config *ucfg)
{
    gptps_xport *xp;
    gptps_xport_config cfgv, *cfg = &cfgv;
    size_t i;
    int engine_mode;

    if (!ucfg || ucfg->struct_size < XP_CFG_MIN) return NULL;
    memset(&cfgv, 0, sizeof cfgv);
    memcpy(&cfgv, ucfg, ucfg->struct_size < sizeof cfgv ? ucfg->struct_size : sizeof cfgv);
    if (cfg->nworkers < 1) return NULL;
    if (cfg->run && cfg->tasks) return NULL;            /* pick a mode */
    if (!cfg->run && !cfg->tasks) return NULL;
    engine_mode = (cfg->tasks != NULL);

    xp = (gptps_xport *)calloc(1, sizeof *xp);
    if (!xp) return NULL;
    xp->w = (xport_worker *)calloc(cfg->nworkers, sizeof *xp->w);
    xp->alive = (unsigned char *)calloc(cfg->nworkers, 1);
    if (!xp->w || !xp->alive) { free(xp->w); free(xp->alive); free(xp); return NULL; }
    xp->max_in_flight = cfg->max_in_flight ? cfg->max_in_flight : GPTPS_XPORT_DEFAULT_IN_FLIGHT;
    apx_mutex_init(&xp->cursor_lock);
    apx_mutex_init(&xp->zmu);
    xp->zfd = -1;
    xp->respawn_max    = cfg->respawn_max;
    xp->backoff_ms     = cfg->respawn_backoff_ms     ? cfg->respawn_backoff_ms     : 100u;
    xp->backoff_max_ms = cfg->respawn_backoff_max_ms ? cfg->respawn_backoff_max_ms : 10000u;
    if (xp->backoff_max_ms < xp->backoff_ms) xp->backoff_max_ms = xp->backoff_ms;
    xp->hcfg = *cfg;
    xp->hcfg.tasks = NULL; xp->hcfg.ntasks = 0;

    /* Phase 0 (respawn only): the spawner, FIRST - before any worker, so it holds no
     * worker's link, and before any thread of ours, so it is born single-threaded and
     * stays so: every fork it makes later is as safe as these. Its image is this
     * moment's, `cfg` (on this stack frame, which it never leaves) included. */
    if (cfg->respawn_max) {
        int zp[2];
        pid_t zpid;
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, zp) != 0) { gptps_xport_close(xp); return NULL; }
        set_nosigpipe(zp[0]); set_nosigpipe(zp[1]);
        zpid = fork();
        if (zpid < 0) { close(zp[0]); close(zp[1]); gptps_xport_close(xp); return NULL; }
        if (zpid == 0) {
            close(zp[0]);
            spawner_main(zp[1], cfg, engine_mode);              /* never returns */
        }
        close(zp[1]);
        xp->zfd = zp[0]; xp->zpid = zpid;
    }

    /* Phase 1: fork every worker. No xport thread exists yet, so each child is born
     * from a parent that holds none of this module's locks. */
    for (i = 0; i < cfg->nworkers; ++i) {
        int sp[2];
        pid_t pid;
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) { gptps_xport_close(xp); return NULL; }
        set_nosigpipe(sp[0]); set_nosigpipe(sp[1]);
        pid = fork();
        if (pid < 0) { close(sp[0]); close(sp[1]); gptps_xport_close(xp); return NULL; }
        if (pid == 0) {
            /* CHILD i: keep only sp[1]; drop this pair's parent end and every prior
             * worker's parent fd we inherited, so no stray fd holds a link open. */
            size_t j;
            close(sp[0]);
            for (j = 0; j < i; ++j) close(xp->w[j].fd);
            if (xp->zfd >= 0) close(xp->zfd);      /* else the spawner never sees its EOF */
            if (engine_mode) worker_engine_main(sp[1], cfg);            /* never returns */
            else             worker_handler_main(sp[1], cfg->run, cfg->user_data);
        }
        /* PARENT */
        close(sp[1]);
        xp->w[i].pid = pid; xp->w[i].child_pid = pid; xp->w[i].fd = sp[0];
        xp->w[i].up_ms = gptps_now_ms(NULL);
        apx_mutex_init(&xp->w[i].wmu);
        apx_mutex_init(&xp->w[i].pmu);
        apx_cond_init(&xp->w[i].pcv);
        xp->alive[i] = 1; xp->nalive = i + 1;
        xp->n = i + 1;                                   /* keep n consistent for a partial teardown */
    }

    /* Phase 2: each worker's hello. Still no thread of ours, and every worker forked:
     * one whose setup failed fails the open, with the reason, and close() reaps the
     * rest (they see EOF and exit). */
    for (i = 0; i < xp->n; ++i) {
        char msg[512];
        if (read_hello(xp->w[i].fd, i, cfg, "the transport was not opened", msg, sizeof msg) != 0) {
            gptps_log(NULL, GPTPS_LOG_ERROR, msg);
            gptps_xport_close(xp);
            return NULL;
        }
    }

    /* Phase 3: one reader per link. */
    for (i = 0; i < xp->n; ++i) {
        reader_arg *ra = (reader_arg *)malloc(sizeof *ra);
        if (!ra) { gptps_xport_close(xp); return NULL; }
        ra->xp = xp; ra->idx = i;
        if (pthread_create(&xp->w[i].reader, NULL, reader_main, ra) != 0) {
            free(ra); gptps_xport_close(xp); return NULL;
        }
        xp->w[i].reader_started = 1;
    }
    return xp;
}

gptps_xport *gptps_xport_open(size_t nworkers, gptps_xport_run_fn run, void *user_data)
{
    gptps_xport_config cfg;
    if (!run) return NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg;
    cfg.nworkers = nworkers;
    cfg.run = run; cfg.user_data = user_data;
    return gptps_xport_open_ex(&cfg);
}

size_t gptps_xport_count(gptps_xport *xp) { return xp ? xp->n : 0; }

size_t gptps_xport_live(gptps_xport *xp)
{
    size_t n;
    if (!xp) return 0;
    apx_mutex_lock(&xp->cursor_lock);
    n = xp->nalive;
    apx_mutex_unlock(&xp->cursor_lock);
    return n;
}

size_t gptps_xport_respawns(gptps_xport *xp)
{
    size_t n;
    if (!xp) return 0;
    apx_mutex_lock(&xp->cursor_lock);
    n = xp->respawned;
    apx_mutex_unlock(&xp->cursor_lock);
    return n;
}

size_t gptps_xport_in_flight(gptps_xport *xp)
{
    size_t i, n = 0;
    if (!xp) return 0;
    for (i = 0; i < xp->n; ++i) {
        apx_mutex_lock(&xp->w[i].pmu);
        n += xp->w[i].npend;
        apx_mutex_unlock(&xp->w[i].pmu);
    }
    return n;
}

/* Common path: validate, pick a worker, register `p` (bounded), write the frame.
 * On return GPTPS_OK, `p` is owned by the link until completed: normally it is on
 * the wire; if the write failed and the reader's fail_all() claimed `p` before we
 * could take it back, the reader completes it with E_IO instead. Either way the
 * caller gets exactly one outcome - a non-OK return here, or one completion. */
static gptps_status send_request(gptps_xport *xp, const char *task, const void *payload,
                                 size_t len, const gptps_submit_options *opts,
                                 pending *p, xport_worker **out_w, uint64_t *out_id)
{
    xport_worker *w;
    size_t tl, wi;
    uint32_t tlen, olen = 0;
    gptps_submit_ext o;
    uint64_t plen, id, gen;
    int ok, stale, is_async;

    if (!xp || !task) return GPTPS_E_INVAL;
    if (len && !payload) return GPTPS_E_INVAL;   /* would send() from a NULL buffer */
    /* Enforce the cap on the SENDING side: an argument the caller can be told about
     * locally must not cost a worker for the lifetime of the transport. */
    tl = strlen(task);
    if ((uint64_t)tl > GPTPS_XPORT_MAX_MSG) return GPTPS_E_INVAL;
    if ((uint64_t)len > GPTPS_XPORT_MAX_MSG) return GPTPS_E_INVAL;
    tlen = (uint32_t)tl;
    plen = (uint64_t)len;
    if (opts) {
        /* A caller's struct, of whatever version, sent as this binary's full one: the
         * worker is this binary too, and reads exactly that. A gptps_submit_ext (2.12)
         * rather than gptps_submit_options, so a tag or a start time is not cut off;
         * an older caller's shorter struct leaves the rest 0, and its flags for them
         * are cleared so the worker does not read 0 as a value given. */
        size_t n;
        if (opts->struct_size < offsetof(gptps_submit_options, timeout_ms) + sizeof(uint32_t)) return GPTPS_E_INVAL;
        memset(&o, 0, sizeof o);
        n = opts->struct_size < sizeof o ? opts->struct_size : sizeof o;
        memcpy(&o, opts, n);
        if (opts->struct_size < offsetof(gptps_submit_ext, not_before_in_ms) + sizeof(uint64_t))
            o.base.flags &= ~(unsigned)GPTPS_SUBMIT_NOT_BEFORE;
        if (opts->struct_size < offsetof(gptps_submit_ext, tag) + sizeof(uint64_t))
            o.base.flags &= ~(unsigned)GPTPS_SUBMIT_TAG;
        o.base.struct_size = sizeof o;
        olen = (uint32_t)sizeof o;
    }

    wi = next_rr(xp);
    if (wi == (size_t)-1) return GPTPS_E_IO;      /* every worker has been retired */
    w = &xp->w[wi];
    /* Copy out NOW everything needed after registration. Once `p` is on the list
     * the reader may complete it - and, if it is async, free it - at any moment:
     * a worker that dies before reading this frame puts the reader in fail_all(),
     * and that can run before the first byte below is written. So nothing after
     * the unlock reads `p`, not even to write its id. */
    id = new_id(xp);
    p->id = id;
    *out_id = id;
    is_async = p->is_async;

    /* Register BEFORE writing: the reply can only be matched to a record that
     * already exists, and a fast worker can answer before write returns. */
    apx_mutex_lock(&w->pmu);
    if (w->dead) { apx_mutex_unlock(&w->pmu); return GPTPS_E_IO; }
    if (w->npend >= xp->max_in_flight) { apx_mutex_unlock(&w->pmu); return GPTPS_E_FULL; }
    pend_add(w, p);
    /* The link this record is registered on. `gen` only changes while `dead` is set,
     * and dead was clear just now under this lock, so the read is not racy. */
    gen = w->gen;
    apx_mutex_unlock(&w->pmu);

    apx_mutex_lock(&w->wmu);
    /* With respawn, the link may have died AND been replaced since the unlock: its
     * fail_all already failed this record with E_IO. Writing the frame to the
     * replacement would run a request whose caller was told it failed - so a stale
     * writer writes nothing, and must not shut the new link down either. */
    stale = w->gen != gen;
    ok = !stale &&
         sock_write_all(w->fd, &id, sizeof id) == 0 &&
         sock_write_all(w->fd, &tlen, sizeof tlen) == 0 &&
         sock_write_all(w->fd, task, tlen) == 0 &&
         sock_write_all(w->fd, &plen, sizeof plen) == 0 &&
         (len == 0 || sock_write_all(w->fd, payload, len) == 0) &&
         sock_write_all(w->fd, &olen, sizeof olen) == 0 &&
         (olen == 0 || sock_write_all(w->fd, &o, olen) == 0);
    if (!ok && !stale) shutdown(w->fd, SHUT_RDWR);   /* half a frame is on the wire: retire the link */
    apx_mutex_unlock(&w->wmu);

    if (!ok) {
        /* The reader sees the shutdown as EOF and retires the link for everyone
         * else. Who reports THIS request is settled by one fact: whether its record
         * is still on the list. Take it back by id, never through `p`. If the
         * reader's fail_all() got there first it has already unlinked the record,
         * and an async one is then the reader's to report and free - its callback
         * may already have run. This used to read p->done here and return E_IO, so
         * submit_async freed the record too: a use-after-free and a double free in
         * whichever order the two threads got there, and the caller heard of one
         * failure twice. */
        pending *mine;
        apx_mutex_lock(&w->pmu);
        mine = pend_take(w, id);
        apx_mutex_unlock(&w->pmu);
        if (mine || !is_async) return GPTPS_E_IO; /* ours again, or a blocking waiter's */
        /* Claimed by the reader: the callback carries the E_IO, so the submit itself
         * succeeded - reporting it here too would be a second outcome. */
    }
    *out_w = w;
    return GPTPS_OK;
}

/* Is the caller the reader of one of this transport's LIVE links - that is, inside a
 * reply callback that a blocking submit could deadlock? Every reader is started, and
 * its id stored, before open returns, and a callback runs only for a request
 * submitted after that, so the ids are in place.
 *   A dead link's reader is exempt. Its callbacks are fail_all()'s E_IO ones, and by
 * then nothing can be waiting on it: its blocking waiters are already completed and
 * send_request() refuses the link. A blocking submit from there can only land on a
 * live link, whose reader never blocks on the transport, so no cycle can form - and
 * "retry synchronously on E_IO" keeps working. It reads `dead` without the lock:
 * the flag was set by this very thread, in fail_all(). */
static int on_reader_thread(const gptps_xport *xp)
{
    size_t i;
    pthread_t self = pthread_self();
    for (i = 0; i < xp->n; ++i)
        if (xp->w[i].reader_started && pthread_equal(self, xp->w[i].reader))
            return !xp->w[i].dead;
    return 0;
}

gptps_status gptps_xport_submit(gptps_xport *xp, const char *task,
                                const void *payload, size_t len,
                                void **out_result, size_t *out_len,
                                gptps_status *out_task_status)
{
    pending p;
    xport_worker *w = NULL;
    gptps_status st;
    uint64_t id;

    if (out_result) *out_result = NULL;
    if (out_len) *out_len = 0;
    if (out_task_status) *out_task_status = GPTPS_E_IO;
    /* From a reply callback this would wait for a reply that only a reader thread
     * can complete: this very one whenever round-robin picks the callback's own link
     * - every time, with one worker - or another reader that may itself be waiting
     * here on this one. Refuse rather than hang (submit_async is the way in, for a
     * small request - see gptps_xport_reply_fn). */
    if (xp && on_reader_thread(xp)) return GPTPS_E_BUSY;

    memset(&p, 0, sizeof p);
    apx_cond_init(&p.cv);
    st = send_request(xp, task, payload, len, NULL, &p, &w, &id);
    if (st != GPTPS_OK) { apx_cond_destroy(&p.cv); return st; }

    /* Whoever completes the record signals p.cv with pmu held, so once `done` is seen
     * here under pmu the signal is over and the condvar can go. */
    apx_mutex_lock(&w->pmu);
    while (!p.done) apx_cond_wait_ms(&p.cv, &w->pmu, 1000u);   /* periodic re-check only; no timeout */
    apx_mutex_unlock(&w->pmu);
    apx_cond_destroy(&p.cv);

    free(p.meas);                                  /* this form does not report them */
    free(p.tail);
    if (p.io != GPTPS_OK) { free(p.res); return GPTPS_E_IO; }
    if (out_task_status) *out_task_status = (gptps_status)p.st;
    if (out_result) *out_result = p.res; else free(p.res);
    if (out_len) *out_len = (size_t)p.rlen;
    return GPTPS_OK;
}

gptps_status gptps_xport_submit_ex(gptps_xport *xp, const char *task,
                                   const void *payload, size_t len, gptps_xport_reply *out)
{
    return gptps_xport_submit_opts(xp, task, payload, len, NULL, out);
}

gptps_status gptps_xport_submit_opts(gptps_xport *xp, const char *task,
                                     const void *payload, size_t len,
                                     const gptps_submit_options *opts, gptps_xport_reply *out)
{
    pending p;
    xport_worker *w = NULL;
    gptps_status st;
    uint64_t id;
    size_t have;

    /* A caller compiled before the stderr tail (ABI 2.8) has a struct that ends at
     * measures_cut: still accepted, and nothing is written past its end. */
    if (!out || out->struct_size < offsetof(gptps_xport_reply, measures_cut) + sizeof out->measures_cut)
        return GPTPS_E_INVAL;
    have = out->struct_size < sizeof *out ? out->struct_size : sizeof *out;
    memset(out, 0, have);
    out->struct_size = have;
    out->io = GPTPS_E_IO; out->task_status = GPTPS_E_IO;
    if (xp && on_reader_thread(xp)) return GPTPS_E_BUSY;   /* see gptps_xport_submit */

    memset(&p, 0, sizeof p);
    apx_cond_init(&p.cv);
    st = send_request(xp, task, payload, len, opts, &p, &w, &id);
    if (st != GPTPS_OK) { apx_cond_destroy(&p.cv); return st; }

    apx_mutex_lock(&w->pmu);
    while (!p.done) apx_cond_wait_ms(&p.cv, &w->pmu, 1000u);   /* see gptps_xport_submit */
    apx_mutex_unlock(&w->pmu);
    apx_cond_destroy(&p.cv);

    out->request_id = id;
    if (p.io != GPTPS_OK) { free(p.res); free(p.meas); free(p.tail); return GPTPS_E_IO; }
    out->io = GPTPS_OK;
    out->task_status = (gptps_status)p.st;
    out->result = p.res; out->result_len = (size_t)p.rlen;
    out->measures = p.meas; out->n_measures = p.nmeas; out->measures_cut = p.cut;
    if (have >= offsetof(gptps_xport_reply, stderr_tail_len) + sizeof out->stderr_tail_len) {
        out->stderr_tail = p.tlen ? p.tail : NULL; out->stderr_tail_len = p.tlen;
        if (!p.tlen) free(p.tail);
    } else {
        free(p.tail);                              /* nowhere to hand it */
    }
    return GPTPS_OK;
}

void gptps_xport_result_free(gptps_xport_reply *r)
{
    size_t sz;
    if (!r) return;
    sz = r->struct_size;
    free((void *)(uintptr_t)r->result);            /* the caller's, from submit_ex */
    free((void *)(uintptr_t)r->measures);          /* one block: the array and its strings */
    if (sz >= offsetof(gptps_xport_reply, stderr_tail_len) + sizeof r->stderr_tail_len)
        free((void *)(uintptr_t)r->stderr_tail);
    memset(r, 0, sz < sizeof *r ? sz : sizeof *r); /* never past an older caller's struct */
    r->struct_size = sz;
}

gptps_status gptps_xport_submit_async(gptps_xport *xp, const char *task,
                                      const void *payload, size_t len,
                                      gptps_xport_reply_fn cb, void *user_data,
                                      uint64_t *out_request_id)
{
    pending *p;
    xport_worker *w = NULL;
    gptps_status st;
    uint64_t id;

    if (out_request_id) *out_request_id = 0;
    if (!cb) return GPTPS_E_INVAL;
    p = (pending *)calloc(1, sizeof *p);
    if (!p) return GPTPS_E_NOMEM;
    p->is_async = 1; p->cb = cb; p->ud = user_data;
    st = send_request(xp, task, payload, len, NULL, p, &w, &id);
    if (st != GPTPS_OK) { free(p); return st; }
    /* Do not touch `p` from here: the reader may already have completed and freed it. */
    if (out_request_id) *out_request_id = id;
    return GPTPS_OK;
}

gptps_status gptps_xport_submit_async_ex(gptps_xport *xp, const char *task,
                                         const void *payload, size_t len,
                                         gptps_xport_reply_ex_fn cb, void *user_data,
                                         uint64_t *out_request_id)
{
    return gptps_xport_submit_async_opts(xp, task, payload, len, NULL, cb, user_data, out_request_id);
}

gptps_status gptps_xport_submit_async_opts(gptps_xport *xp, const char *task,
                                           const void *payload, size_t len,
                                           const gptps_submit_options *opts,
                                           gptps_xport_reply_ex_fn cb, void *user_data,
                                           uint64_t *out_request_id)
{
    pending *p;
    xport_worker *w = NULL;
    gptps_status st;
    uint64_t id;

    if (out_request_id) *out_request_id = 0;
    if (!cb) return GPTPS_E_INVAL;
    p = (pending *)calloc(1, sizeof *p);
    if (!p) return GPTPS_E_NOMEM;
    p->is_async = 1; p->cb_ex = cb; p->ud = user_data;
    st = send_request(xp, task, payload, len, opts, p, &w, &id);
    if (st != GPTPS_OK) { free(p); return st; }
    if (out_request_id) *out_request_id = id;      /* `p` may already be gone: see above */
    return GPTPS_OK;
}

/* Never silent: how a worker ended, unless cleanly. `slot` is (size_t)-1 for a
 * replacement, whose slot the spawner does not know. */
static void report_exit(size_t slot, pid_t pid, int st)
{
    char msg[200], who[64];
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return;
    if (slot == (size_t)-1) snprintf(who, sizeof who, "a respawned worker (pid %ld)", (long)pid);
    else                    snprintf(who, sizeof who, "worker %lu (pid %ld)", (unsigned long)slot, (long)pid);
    if (WIFSIGNALED(st))
        snprintf(msg, sizeof msg, "gptps_xport: %s was killed by signal %d", who, WTERMSIG(st));
    else
        snprintf(msg, sizeof msg, "gptps_xport: %s exited with status %d", who,
                 WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    gptps_log(NULL, GPTPS_LOG_WARN, msg);
}

void gptps_xport_close(gptps_xport *xp)
{
    size_t i;
    if (!xp) return;
    /* Phase 1: close the REQUEST side of every link. A worker sees EOF, drains
     * (engine mode: gptps_shutdown, bounded by its grace), sends what it still owes,
     * and exits. Retired links are already shut. */
    for (i = 0; i < xp->n; ++i) {
        pid_t setup;
        apx_mutex_lock(&xp->w[i].pmu);
        xp->w[i].closing = 1;                    /* the EOF that follows is expected */
        setup = xp->w[i].setup_pid;
        apx_cond_broadcast(&xp->w[i].pcv);       /* a reader in a respawn backoff stops */
        apx_mutex_unlock(&xp->w[i].pmu);
        /* A replacement still in its setup (child_init, say) is killed, not waited
         * for: its reader is blocked on the hello and close joins that reader. */
        if (setup > 0) spawner_kill(xp, setup);
        apx_mutex_lock(&xp->w[i].wmu);
        if (xp->w[i].fd >= 0) shutdown(xp->w[i].fd, SHUT_WR);
        apx_mutex_unlock(&xp->w[i].wmu);
    }
    /* Phase 2: readers run until the worker's EOF, completing the last replies. */
    for (i = 0; i < xp->n; ++i)
        if (xp->w[i].reader_started) pthread_join(xp->w[i].reader, NULL);
    /* Phase 3: reap and free. A slot's first worker is our child; a replacement is
     * the spawner's, and comes back in its report below. */
    for (i = 0; i < xp->n; ++i) {
        int st = 0;
        pid_t r;
        if (xp->w[i].fd >= 0) close(xp->w[i].fd);
        while ((r = waitpid(xp->w[i].child_pid, &st, 0)) < 0 && errno == EINTR) { }
        if (r == xp->w[i].child_pid) report_exit(i, r, st);
        apx_mutex_destroy(&xp->w[i].wmu);
        apx_mutex_destroy(&xp->w[i].pmu);
        apx_cond_destroy(&xp->w[i].pcv);
    }
    /* Phase 4: the spawner. Its EOF tells it to wait for its children - every link is
     * closed, so each is on its way out - and send back the ones that did not exit
     * cleanly. */
    if (xp->zfd >= 0) {
        uint32_t hdr[2];
        int st = 0;
        shutdown(xp->zfd, SHUT_WR);
        if (sock_read_all(xp->zfd, hdr, sizeof hdr) == 0 && hdr[0] <= XP_SPAWN_REPORT) {
            uint32_t k;
            for (k = 0; k < hdr[0]; ++k) {
                spawn_exit x;
                if (sock_read_all(xp->zfd, &x, sizeof x) != 0) break;
                report_exit((size_t)-1, (pid_t)x.pid, (int)x.st);
            }
            if (hdr[1]) {
                char msg[160];
                snprintf(msg, sizeof msg, "gptps_xport: %lu more respawned worker(s) did not exit "
                         "cleanly", (unsigned long)hdr[1]);
                gptps_log(NULL, GPTPS_LOG_WARN, msg);
            }
        }
        close(xp->zfd);
        while (waitpid(xp->zpid, &st, 0) < 0 && errno == EINTR) { }
    }
    apx_mutex_destroy(&xp->zmu);
    apx_mutex_destroy(&xp->cursor_lock);
    free(xp->alive);
    free(xp->w);
    free(xp);
}

#endif /* !_WIN32 */
