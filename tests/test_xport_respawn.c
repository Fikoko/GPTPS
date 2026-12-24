/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_xport_respawn.c - xport's opt-in worker respawn (gptps_xport_config.respawn_max,
 * 2.12), and the reply-matching and wakeup paths it shares the reader with:
 *   - a worker that dies is replaced in its slot, by a process the spawner forked (so
 *     not a child of this one), live() climbs back and respawns() counts it
 *   - what the dead worker held fails with E_IO exactly once and is NOT resent: a
 *     request that never ran on it has still not run after the replacement is up
 *   - the cap: past respawn_max the slot stays retired, and says why in the log
 *   - the backoff: a replacement is not up before its delay
 *   - a replacement whose setup fails (child_init_ex refusing) is discarded with an
 *     ERROR, counts as an attempt, and the slot ends up retired
 *   - a spawner short of descriptors for a moment (Linux: its limit is lowered from here)
 *     costs attempts, each logged and followed by the next, not the slot
 *   - close never waits on a respawn: not on a long backoff, and not on a
 *     replacement stuck in its setup (it is killed, and its exit is reported)
 *   - engine mode: the replacement runs a fresh engine with the task table
 *   - an older config struct (ending at child_init_ex) gets no respawn
 *   - many blocking submitters on one link, and a deep window of async requests,
 *     each get their own reply (per-waiter wakeups, tail-appended matching)
 * POSIX only (fork + socketpair).
 */
#if defined(__linux__)
#  define _GNU_SOURCE                  /* prlimit */
#else
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps_xport.h"
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#if defined(__linux__)
#  include <sys/resource.h>
#endif

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static int load(int *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static void bump(int *p) { __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static void nap(long ms) { struct timespec ts; ts.tv_sec = ms / 1000; ts.tv_nsec = (ms % 1000) * 1000000L; nanosleep(&ts, NULL); }

static pid_t g_parent;                 /* this process: a replacement's parent is not it */
static char  g_mark[256];              /* the file "touch" appends a byte to */

/* ---- what the add-on logs -------------------------------------------------- */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_log[16384];
static void sink(gptps_log_level lvl, const char *msg, void *u)
{
    size_t have, add;
    (void)lvl; (void)u;
    pthread_mutex_lock(&g_log_mu);
    have = strlen(g_log); add = strlen(msg);
    if (have + add + 2 < sizeof g_log) { memcpy(g_log + have, msg, add); g_log[have + add] = '\n'; g_log[have + add + 1] = 0; }
    pthread_mutex_unlock(&g_log_mu);
}
static int logged(const char *s)
{   int r; pthread_mutex_lock(&g_log_mu); r = strstr(g_log, s) != NULL; pthread_mutex_unlock(&g_log_mu); return r; }
static int logged_times(const char *s)
{
    int n = 0;
    const char *p;
    pthread_mutex_lock(&g_log_mu);
    for (p = strstr(g_log, s); p; p = strstr(p + 1, s)) ++n;
    pthread_mutex_unlock(&g_log_mu);
    return n;
}
static void log_clear(void)
{   pthread_mutex_lock(&g_log_mu); g_log[0] = 0; pthread_mutex_unlock(&g_log_mu); }

/* ---- handler mode: runs IN THE WORKER ----------------------------------------
 *   "pid"     -> [i32 pid][i32 ppid]
 *   "echo"    -> the payload
 *   "die"     -> exits at once
 *   "slowdie" -> exits after 100 ms, with what was sent behind it still unread
 *   "touch"   -> appends one byte to g_mark: proof that a request ran */
static gptps_status hrun(const char *task, const void *payload, size_t len,
                         void **out, size_t *outlen, void *ud)
{
    (void)ud;
    if (strcmp(task, "die") == 0) _exit(1);
    if (strcmp(task, "slowdie") == 0) { nap(100); _exit(1); }
    if (strcmp(task, "pid") == 0) {
        int32_t v[2];
        v[0] = (int32_t)getpid(); v[1] = (int32_t)getppid();
        *out = malloc(sizeof v); if (!*out) return GPTPS_E_NOMEM;
        memcpy(*out, v, sizeof v); *outlen = sizeof v;
        return GPTPS_OK;
    }
    if (strcmp(task, "echo") == 0) {
        if (!len) return GPTPS_OK;
        *out = malloc(len); if (!*out) return GPTPS_E_NOMEM;
        memcpy(*out, payload, len); *outlen = len;
        return GPTPS_OK;
    }
    if (strcmp(task, "touch") == 0) {
        int fd = open(g_mark, O_WRONLY | O_APPEND | O_CREAT, 0600);
        if (fd < 0) return GPTPS_E_IO;
        if (write(fd, "x", 1) != 1) { close(fd); return GPTPS_E_IO; }
        close(fd);
        return GPTPS_OK;
    }
    return GPTPS_E_NOTFOUND;
}

static long mark_size(void)
{   struct stat st; return stat(g_mark, &st) == 0 ? (long)st.st_size : 0; }

static gptps_xport *open_handler(size_t n, uint32_t max, uint32_t base, uint32_t cap)
{
    gptps_xport_config c;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.nworkers = n; c.run = hrun;
    c.respawn_max = max; c.respawn_backoff_ms = base; c.respawn_backoff_max_ms = cap;
    return gptps_xport_open_ex(&c);
}

/* Wait (up to ms) for live() and respawns() to reach these values. */
static int wait_for(gptps_xport *xp, size_t live, size_t resp, long ms)
{
    long t;
    for (t = 0; t < ms; t += 5) {
        if (gptps_xport_live(xp) == live && gptps_xport_respawns(xp) == resp) return 1;
        nap(5);
    }
    return gptps_xport_live(xp) == live && gptps_xport_respawns(xp) == resp;
}

static int pid_of(gptps_xport *xp, int32_t v[2])
{
    void *r = NULL; size_t rl = 0; gptps_status ts = GPTPS_E_IO;
    gptps_status st = gptps_xport_submit(xp, "pid", NULL, 0, &r, &rl, &ts);
    int ok = st == GPTPS_OK && ts == GPTPS_OK && rl == 2 * sizeof(int32_t);
    if (ok) memcpy(v, r, 2 * sizeof(int32_t));
    free(r);
    return ok;
}

static gptps_status submit_plain(gptps_xport *xp, const char *task)
{
    void *r = NULL; size_t rl = 0; gptps_status ts = GPTPS_E_IO;
    gptps_status st = gptps_xport_submit(xp, task, NULL, 0, &r, &rl, &ts);
    free(r);
    return st;
}

/* ---- async accounting ---------------------------------------------------- */
typedef struct { int calls, io_errs, ok; } tally;
static void on_reply(uint64_t id, gptps_status io, gptps_status ts, const void *res, size_t len, void *u)
{
    tally *t = (tally *)u; (void)id; (void)ts; (void)res; (void)len;
    if (io == GPTPS_E_IO) bump(&t->io_errs); else bump(&t->ok);
    bump(&t->calls);
}

/* One of a window of async echoes: its reply must carry its own payload. */
typedef struct { uint32_t want; int *good, *calls; } echo_req;
static void on_echo(uint64_t id, gptps_status io, gptps_status ts, const void *res, size_t len, void *u)
{
    echo_req *q = (echo_req *)u; (void)id;
    if (io == GPTPS_OK && ts == GPTPS_OK && len == sizeof q->want && memcmp(res, &q->want, len) == 0)
        bump(q->good);
    bump(q->calls);
}

/* Many threads blocking on the same link at once. */
typedef struct { gptps_xport *xp; uint32_t base; int bad; } blk_arg;
static void *blocker(void *a)
{
    blk_arg *b = (blk_arg *)a;
    uint32_t k;
    for (k = 0; k < 50; ++k) {
        uint32_t v = b->base + k;
        void *r = NULL; size_t rl = 0; gptps_status ts = GPTPS_E_IO;
        if (gptps_xport_submit(b->xp, "echo", &v, sizeof v, &r, &rl, &ts) != GPTPS_OK ||
            ts != GPTPS_OK || rl != sizeof v || memcmp(r, &v, sizeof v) != 0) b->bad += 1;
        free(r);
    }
    return NULL;
}

/* ---- engine mode -------------------------------------------------------- */
static gptps_status t_pid(gptps_ctx *c, void *u)
{   int32_t v[2]; (void)u; v[0] = (int32_t)getpid(); v[1] = (int32_t)getppid();
    return gptps_result_set(c, v, sizeof v); }
static gptps_status t_die(gptps_ctx *c, void *u)
{   (void)c; (void)u; _exit(1); }

/* Refuses, or hangs, in a replacement only: a replacement's parent is the spawner. */
static int g_init_mode;                /* 0 accept, 1 refuse replacements, 2 hang in them */
static gptps_status init_ex(gptps *e, void *u)
{
    (void)e; (void)u;
    if (getppid() == g_parent) return GPTPS_OK;
    if (g_init_mode == 1) return GPTPS_E_INVAL;
    if (g_init_mode == 2) {                    /* say it got here (case 8 waits for it), then hang */
        int fd = open(g_mark, O_WRONLY | O_APPEND | O_CREAT, 0600);
        if (fd >= 0) { if (write(fd, "i", 1) != 1) { } close(fd); }
        for (;;) nap(1000);
    }
    return GPTPS_OK;
}

static gptps_xport *open_engine(uint32_t max, uint32_t base, gptps_config *ec, gptps_task_def *td)
{
    gptps_xport_config c;
    memset(ec, 0, sizeof *ec);
    ec->struct_size = sizeof *ec; ec->limits.struct_size = sizeof ec->limits;
    ec->limits.max_concurrent_tasks = 2; ec->limits.max_memory_bytes = 1024;
    ec->shutdown_grace_ms = 2000;
    memset(td, 0, 2 * sizeof *td);
    td[0].struct_size = sizeof *td; td[0].name = "pid"; td[0].run = t_pid; td[0].exec = GPTPS_EXEC_INPROC;
    td[0].default_cost.struct_size = sizeof td[0].default_cost; td[0].default_cost.mem_bytes = 1;
    td[0].default_policy.struct_size = sizeof td[0].default_policy;
    td[1] = td[0]; td[1].name = "die"; td[1].run = t_die;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.nworkers = 1; c.engine_cfg = ec; c.tasks = td; c.ntasks = 2;
    c.child_init_ex = init_ex;
    c.respawn_max = max; c.respawn_backoff_ms = base; c.respawn_backoff_max_ms = base;
    return gptps_xport_open_ex(&c);
}

int main(void)
{
    g_parent = getpid();
    gptps_set_log_sink(sink, NULL);
    snprintf(g_mark, sizeof g_mark, "/tmp/gptps_xport_respawn_%ld", (long)g_parent);
    unlink(g_mark);

    /* 1. A dead worker's slot is refilled by a process this one did not fork. */
    {
        gptps_xport *xp = open_handler(2, 3, 10, 40);
        int32_t a[2], b[2], v[2];
        int k, fresh = 0;
        CHECK(xp); if (!xp) return 1;
        CHECK(pid_of(xp, a) && pid_of(xp, b));
        CHECK(a[1] == (int32_t)g_parent && b[1] == (int32_t)g_parent);
        CHECK(gptps_xport_respawns(xp) == 0);
        CHECK(submit_plain(xp, "die") == GPTPS_E_IO);
        CHECK(wait_for(xp, 2, 1, 5000));
        CHECK(logged("will be respawned (attempt 1 of 3)"));
        for (k = 0; k < 4; ++k) {
            CHECK(pid_of(xp, v));
            if (v[0] != a[0] && v[0] != b[0]) {
                fresh = 1;
                CHECK(v[1] != (int32_t)g_parent);   /* the spawner's child, not ours */
            }
        }
        CHECK(fresh);
        CHECK(gptps_xport_count(xp) == 2);
        gptps_xport_close(xp);
    }

    /* 2. What the dead worker held fails once, with E_IO, and is not resent. */
    {
        gptps_xport *xp = open_handler(1, 3, 10, 40);
        tally t; memset(&t, 0, sizeof t);
        CHECK(xp); if (!xp) return 1;
        CHECK(gptps_xport_submit_async(xp, "slowdie", NULL, 0, on_reply, &t, NULL) == GPTPS_OK);
        CHECK(gptps_xport_submit_async(xp, "touch", NULL, 0, on_reply, &t, NULL) == GPTPS_OK);
        CHECK(gptps_xport_submit_async(xp, "touch", NULL, 0, on_reply, &t, NULL) == GPTPS_OK);
        CHECK(gptps_xport_submit_async(xp, "touch", NULL, 0, on_reply, &t, NULL) == GPTPS_OK);
        CHECK(wait_for(xp, 1, 1, 5000));
        CHECK(load(&t.calls) == 4 && load(&t.io_errs) == 4);
        nap(100);
        CHECK(mark_size() == 0);                     /* none of the three ran, then or since */
        CHECK(load(&t.calls) == 4);                  /* and none was answered twice */
        CHECK(submit_plain(xp, "touch") == GPTPS_OK);
        CHECK(mark_size() == 1);
        gptps_xport_close(xp);
        unlink(g_mark);
    }

    /* 3. The cap, and the backoff before each replacement. */
    {
        gptps_xport *xp = open_handler(1, 2, 150, 150);
        uint64_t t0, t_up = 0;
        log_clear();
        CHECK(xp); if (!xp) return 1;
        t0 = gptps_now_ms(NULL);                     /* before the death: its backoff starts later */
        CHECK(submit_plain(xp, "die") == GPTPS_E_IO);
        CHECK(gptps_xport_live(xp) == 0);            /* retired before the E_IO was reported */
        /* Not up before its 150 ms backoff. The add-on waits it out on this same clock
         * (gptps_now_ms), from a reading taken after t0, so whenever the slot is first
         * seen live the clock reads t0 + 150 or more. A check that it is still down
         * after a nap of 40 ms failed whenever the nap ran past the backoff (a loaded
         * runner, macOS). */
        while (gptps_now_ms(NULL) - t0 < 10000u) {
            int up = gptps_xport_live(xp) == 1;
            uint64_t now = gptps_now_ms(NULL);       /* read after: the replacement came up before it */
            if (up) { t_up = now; break; }
            nap(5);
        }
        if (t_up && t_up - t0 < 150u) printf("  replacement up %lu ms after the death\n", (unsigned long)(t_up - t0));
        CHECK(t_up != 0 && t_up - t0 >= 150u);
        CHECK(wait_for(xp, 1, 1, 5000));
        CHECK(submit_plain(xp, "die") == GPTPS_E_IO);
        CHECK(wait_for(xp, 1, 2, 5000));
        CHECK(submit_plain(xp, "die") == GPTPS_E_IO);
        nap(400);                                    /* longer than any backoff here */
        CHECK(gptps_xport_live(xp) == 0 && gptps_xport_respawns(xp) == 2);
        CHECK(submit_plain(xp, "echo") == GPTPS_E_IO);
        CHECK(logged("respawn_max is spent"));
        gptps_xport_close(xp);
    }

    /* 4. close does not wait out a long backoff. */
    {
        gptps_xport *xp = open_handler(1, 5, 60000, 60000);
        uint64_t t0;
        CHECK(xp); if (!xp) return 1;
        CHECK(submit_plain(xp, "die") == GPTPS_E_IO);
        nap(20);
        t0 = gptps_now_ms(NULL);
        gptps_xport_close(xp);
        CHECK(gptps_now_ms(NULL) - t0 < 3000);
    }

    /* 5. An older config struct (ending at child_init_ex) has no respawn. */
    {
        gptps_xport_config c;
        gptps_xport *xp;
        memset(&c, 0, sizeof c);
        c.struct_size = offsetof(gptps_xport_config, respawn_max);
        c.nworkers = 2; c.run = hrun;
        c.respawn_max = 9;                           /* past the caller's struct: unread */
        xp = gptps_xport_open_ex(&c);
        CHECK(xp); if (!xp) return 1;
        CHECK(submit_plain(xp, "die") == GPTPS_E_IO);
        nap(300);
        CHECK(gptps_xport_live(xp) == 1 && gptps_xport_respawns(xp) == 0);
        gptps_xport_close(xp);
    }

    /* 6. Engine mode: the replacement opens its own engine and runs the table. */
    {
        gptps_config ec; gptps_task_def td[2];
        gptps_xport *xp;
        int32_t a[2], v[2];
        g_init_mode = 0;
        xp = open_engine(2, 10, &ec, td);
        CHECK(xp); if (!xp) return 1;
        CHECK(pid_of(xp, a));
        CHECK(submit_plain(xp, "die") == GPTPS_E_IO);   /* the body took its worker down */
        CHECK(wait_for(xp, 1, 1, 5000));
        CHECK(pid_of(xp, v));
        CHECK(v[0] != a[0] && v[1] != (int32_t)g_parent);
        gptps_xport_close(xp);
    }

    /* 7. A replacement whose setup fails is discarded and counts as an attempt. */
    {
        gptps_config ec; gptps_task_def td[2];
        gptps_xport *xp;
        log_clear();
        g_init_mode = 1;
        xp = open_engine(2, 10, &ec, td);
        CHECK(xp); if (!xp) return 1;
        submit_plain(xp, "die");
        {   /* until both attempts (respawn_max 2) were refused and discarded, rather than
             * for a fixed 500 ms: each is a fork, an engine open and a refused setup,
             * which a loaded or sanitized runner can take longer than that over */
            uint64_t t0 = gptps_now_ms(NULL);
            while (logged_times("the replacement is discarded") < 2 && gptps_now_ms(NULL) - t0 < 20000u) nap(5);
        }
        CHECK(logged_times("the replacement is discarded") == 2);
        CHECK(gptps_xport_live(xp) == 0 && gptps_xport_respawns(xp) == 0);
        CHECK(logged("child_init_ex returned"));
        CHECK(logged("the replacement is discarded"));
        CHECK(submit_plain(xp, "pid") == GPTPS_E_IO);
        gptps_xport_close(xp);
    }

#if defined(__linux__)
    /* 7b. The spawner cannot make a link: no descriptor to be had while its limit is 0.
     * One such answer used to retire the slot for good, without a word. */
    {
        gptps_xport *xp = open_handler(1, 1000, 5, 5);
        struct rlimit none, was;
        int32_t v[2];
        uint64_t t0;
        CHECK(xp); if (!xp) return 1;
        log_clear();
        CHECK(submit_plain(xp, "die") == GPTPS_E_IO);
        CHECK(wait_for(xp, 1, 1, 5000));
        CHECK(pid_of(xp, v) && v[1] != (int32_t)g_parent);        /* v[1]: the spawner */
        if (v[1] != (int32_t)g_parent && prlimit((pid_t)v[1], RLIMIT_NOFILE, NULL, &was) == 0) {
            none = was; none.rlim_cur = 0;
            CHECK(prlimit((pid_t)v[1], RLIMIT_NOFILE, &none, NULL) == 0);
            CHECK(submit_plain(xp, "die") == GPTPS_E_IO);
            t0 = gptps_now_ms(NULL);
            while (logged_times("no replacement for worker 0") < 3 && gptps_now_ms(NULL) - t0 < 10000u) nap(5);
            CHECK(logged_times("no replacement for worker 0") >= 3);
            CHECK(logged("attempt 2 of 1000, tried again after a backoff"));
            CHECK(gptps_xport_live(xp) == 0);
            CHECK(prlimit((pid_t)v[1], RLIMIT_NOFILE, &was, NULL) == 0);
            CHECK(wait_for(xp, 1, 2, 10000));
            CHECK(submit_plain(xp, "pid") == GPTPS_OK);
        }
        gptps_xport_close(xp);
        /* and the attempts it costs are bounded by respawn_max, the last one said */
        xp = open_handler(1, 4, 5, 5);
        CHECK(xp); if (!xp) return 1;
        log_clear();
        CHECK(submit_plain(xp, "die") == GPTPS_E_IO);
        CHECK(wait_for(xp, 1, 1, 5000));
        CHECK(pid_of(xp, v));
        if (v[1] != (int32_t)g_parent && prlimit((pid_t)v[1], RLIMIT_NOFILE, NULL, &was) == 0) {
            none = was; none.rlim_cur = 0;
            CHECK(prlimit((pid_t)v[1], RLIMIT_NOFILE, &none, NULL) == 0);
            CHECK(submit_plain(xp, "die") == GPTPS_E_IO);
            t0 = gptps_now_ms(NULL);
            while (!logged("so the slot stays retired") && gptps_now_ms(NULL) - t0 < 10000u) nap(5);
            CHECK(logged("attempt 4 of 4, so the slot stays retired"));
            CHECK(prlimit((pid_t)v[1], RLIMIT_NOFILE, &was, NULL) == 0);
            nap(50);
            CHECK(logged_times("no replacement for worker 0") == 3);
            CHECK(gptps_xport_live(xp) == 0 && gptps_xport_respawns(xp) == 1);
        }
        gptps_xport_close(xp);
    }
#endif

    /* 8. close kills a replacement stuck in its setup, and reports how it ended. */
    {
        gptps_config ec; gptps_task_def td[2];
        gptps_xport *xp;
        uint64_t t0;
        log_clear();
        unlink(g_mark);
        g_init_mode = 2;
        xp = open_engine(2, 10, &ec, td);
        CHECK(xp); if (!xp) return 1;
        submit_plain(xp, "die");
        {   /* until the replacement is in child_init_ex (it appends to g_mark there),
             * rather than for a fixed 300 ms, which could end before it was even forked:
             * close would then have nothing stuck to kill */
            uint64_t t1 = gptps_now_ms(NULL);
            while (mark_size() < 1 && gptps_now_ms(NULL) - t1 < 20000u) nap(5);
        }
        CHECK(mark_size() == 1);
        CHECK(gptps_xport_live(xp) == 0);
        t0 = gptps_now_ms(NULL);
        gptps_xport_close(xp);
        CHECK(gptps_now_ms(NULL) - t0 < 3000);
        CHECK(logged("a respawned worker"));
        CHECK(logged("killed by signal"));
        g_init_mode = 0;
        unlink(g_mark);
    }

    /* 9. Many blocking submitters on few links, and a deep async window: each reply
     *    reaches its own caller. */
    {
        gptps_xport *xp = open_handler(2, 0, 0, 0);
        pthread_t th[8];
        blk_arg ba[8];
        echo_req q[256];
        int good = 0, calls = 0, k;
        CHECK(xp); if (!xp) return 1;
        for (k = 0; k < 8; ++k) { ba[k].xp = xp; ba[k].base = (uint32_t)k * 1000u; ba[k].bad = 0;
                                  pthread_create(&th[k], NULL, blocker, &ba[k]); }
        for (k = 0; k < 8; ++k) { pthread_join(th[k], NULL); CHECK(ba[k].bad == 0); }
        for (k = 0; k < 120; ++k) {                  /* 60 per link: under the default 64 */
            q[k].want = (uint32_t)k * 7u; q[k].good = &good; q[k].calls = &calls;
            CHECK(gptps_xport_submit_async(xp, "echo", &q[k].want, sizeof q[k].want, on_echo, &q[k], NULL) == GPTPS_OK);
        }
        for (k = 0; k < 5000 && load(&calls) < 120; k += 5) nap(5);
        CHECK(load(&calls) == 120 && load(&good) == 120);
        CHECK(gptps_xport_in_flight(xp) == 0);
        gptps_xport_close(xp);
    }

    unlink(g_mark);
    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("xport respawn: all checks passed\n");
    return 0;
}
