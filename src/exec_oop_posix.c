/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * exec_oop_posix.c - out-of-process executor (T13, POSIX).
 *
 * fork() the engine, run the task in the child under an OS memory cap
 * (setrlimit RLIMIT_AS), and stream [status][len][bytes] back over a pipe. The
 * PARENT enforces the deadline with poll() + a hard SIGKILL - the genuinely
 * enforced path that the cooperative in-process executor cannot offer.
 *
 * Caveats (documented):
 *  - fork() in a multithreaded process: only the calling worker survives in the
 *    child. OOP tasks must be fork-safe / self-contained (CPU/memory-bound work,
 *    or untrusted code you want isolated + killable). glibc keeps malloc fork-safe.
 *  - RLIMIT_AS caps VIRTUAL address space, not RSS - a blunt approximation. The
 *    accurate answer (cgroups v2 memory.max) is a later increment; only applied
 *    when mem_cap is large enough (>= floor) to leave room for the base image.
 *  - timeout_s==0 => no deadline of its own, but NOT unstoppable: the parent polls
 *    the cancel flag in bounded slices, so gptps_cancel / task removal / the
 *    shutdown grace still hard-kill the child. Nothing here waits forever.
 *
 * Measurements (docs/MEASUREMENTS.md): the child is collected with wait4(), which
 * returns its resource usage in the same call, and in cgroup mode the job's own
 * cgroup files are read before the cgroup is removed. Both executors report them
 * through the engine's gptps_exec_meter, best method first.
 */

/* feature-test macros before any system header (see hal_posix.c) */
#if !defined(_WIN32) /* POSIX backend; compiles to nothing on Windows (exec_win.c is used) */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#endif

#include "gptps.h"
#include "gptps_internal.h"

#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <pthread.h>   /* pthread_sigmask: per-thread SIGPIPE block (program executor) */
#include <time.h>      /* struct timespec for the sigtimedwait drain */
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/stat.h>
#if defined(__APPLE__)
#  include <crt_externs.h>            /* a shared library cannot link `environ` directly */
#  define gptps_environ (*_NSGetEnviron())
#else
extern char **environ;
#  define gptps_environ environ
#endif
#if defined(__linux__)
#  include <dirent.h>    /* /sys/block: the devices io.max is written for; /proc: a job's group */
#  include <sys/prctl.h> /* PR_SET_PDEATHSIG: GPTPS_TASK_DIE_WITH_HOST */
#  include <sys/syscall.h> /* SYS_close_range: the DIE_WITH_HOST watcher sheds the host's fds */
#endif
#if defined(__FreeBSD__)
#  include <sys/procctl.h> /* PROC_PDEATHSIG_CTL: GPTPS_TASK_DIE_WITH_HOST */
#endif
#if defined(__APPLE__)
#  include <libproc.h>   /* proc_pidinfo: a running child's resident memory (samples) */
#endif

/* wait4() hands back the reaped child's struct rusage. Not POSIX, but every system
 * this backend targets has it; elsewhere children are reaped with waitpid() and
 * nothing is measured (docs/MEASUREMENTS.md, rule 2: measured, or absent). */
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || \
    defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)
#  define GPTPS_HAVE_WAIT4 1
#else
#  define GPTPS_HAVE_WAIT4 0
#endif

#define GPTPS_OOP_MEMCAP_FLOOR (16ull * 1024ull * 1024ull) /* below this, a mem cap is meaningless */

/* Max bytes either enforced executor will buffer from a child. The OOP child runs
 * our own code, but a torn or corrupted record can still declare an arbitrary
 * length - and on a 32-bit host `(size_t)len64` would silently TRUNCATE, so the
 * parent would allocate a short buffer and then read the rest of the record as if
 * it were the next one. Both executors share one bound. */
#define GPTPS_EXEC_RESULT_CAP (16u * 1024u * 1024u)

/* How long an OOP child that has sent its whole result gets to exit on its own
 * before we escalate to SIGKILL (see reap_bounded). Only the OOP child: it is our own
 * code and _exits right after the record. A PROGRAM's stdout EOF says nothing about
 * whether it is done, so it gets no such limit - only its deadline and cancel. */
#define GPTPS_EXEC_EXIT_GRACE_MS 2000

/* waitpid(), plus the child's resource usage where the system reports it: *have_ru
 * is set when `ru` was filled for the child this call reaped. */
static pid_t wait_child(pid_t pid, int *wstatus, int options, struct rusage *ru, int *have_ru)
{
#if GPTPS_HAVE_WAIT4
    pid_t r = wait4(pid, wstatus, options, ru);
    if (r == pid) *have_ru = 1;
    return r;
#else
    (void)ru; (void)have_ru;
    return waitpid(pid, wstatus, options);
#endif
}

/* ABI 2.7: a PROGRAM's captured stderr - only its last `cap` bytes are kept, and
 * everything is read, so a chatty program never blocks on a full pipe. fd < 0 = none. */
typedef struct { int fd; char *buf; size_t len, cap; } err_tail;

static void err_keep(err_tail *t, const char *p, size_t n)
{
    if (!t->buf) return;
    if (n >= t->cap) { memcpy(t->buf, p + (n - t->cap), t->cap); t->len = t->cap; return; }
    if (t->len + n > t->cap) {                     /* drop the oldest */
        size_t drop = t->len + n - t->cap;
        memmove(t->buf, t->buf + drop, t->len - drop);
        t->len -= drop;
    }
    memcpy(t->buf + t->len, p, n);
    t->len += n;
}

/* Read what is there now (the fd is non-blocking); close it at EOF or on an error. */
static void err_drain(err_tail *t)
{
    char chunk[4096];
    if (!t || t->fd < 0) return;
    for (;;) {
        ssize_t r = read(t->fd, chunk, sizeof chunk);
        if (r > 0) { err_keep(t, chunk, (size_t)r); continue; }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN) return;
        close(t->fd); t->fd = -1;                  /* EOF, or nothing more to be had */
        return;
    }
}

static void nap_ms(long ms) { struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = ms * 1000000L; nanosleep(&ts, NULL); }

/* Is anything of process group `pgid` still running? Zombies do not count: the
 * group's leader stays unreaped while this is asked - which also keeps the group's
 * ID from being reused under us - so it is there until the caller reaps it.
 * Linux reads /proc, macOS asks libproc; elsewhere only the leader can be seen. */
static int group_alive(pid_t pgid)
{
#if defined(__linux__)
    DIR *d = opendir("/proc");
    struct dirent *de;
    int alive = 0;
    if (!d) goto leader;
    while (!alive && (de = readdir(d)) != NULL) {
        char path[64], st[512], *rp, state = 0;
        int fd, ppid = 0, pgrp = 0;
        ssize_t n;
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        snprintf(path, sizeof path, "/proc/%.20s/stat", de->d_name);
        if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) continue;
        n = read(fd, st, sizeof st - 1);
        close(fd);
        if (n <= 0) continue;
        st[n] = 0;
        if (!(rp = strrchr(st, ')'))) continue;     /* the name may hold spaces and ')' */
        if (sscanf(rp + 1, " %c %d %d", &state, &ppid, &pgrp) == 3 &&
            pgrp == (int)pgid && state != 'Z' && state != 'X') alive = 1;
    }
    closedir(d);
    return alive;
leader:
#elif defined(__APPLE__)
    pid_t pids[512];
    int bytes = proc_listpids(PROC_PGRP_ONLY, (uint32_t)pgid, pids, (int)sizeof pids), i;
    if (bytes > 0) {
        int n = bytes / (int)sizeof pids[0];
        if (n >= (int)(sizeof pids / sizeof pids[0])) return 1;   /* too many to list: running */
        for (i = 0; i < n; ++i) {
            struct proc_bsdinfo bi;
            if (pids[i] <= 0) continue;
            if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &bi, (int)sizeof bi) == (int)sizeof bi &&
                bi.pbi_status != 5 /* SZOMB */) return 1;
        }
        return 0;
    }
#endif
    {   /* the leader alone, seen without reaping it */
        siginfo_t si;
        memset(&si, 0, sizeof si);
        while (waitid(P_PID, (id_t)pgid, &si, WEXITED | WNOHANG | WNOWAIT) != 0)
            if (errno != EINTR) return 0;          /* reaped elsewhere (SIGCHLD ignored): gone */
        return si.si_pid != pgid;
    }
}

/* Read and drop what is waiting on a non-blocking descriptor: a program that is
 * cleaning up must never block writing to us. */
static void fd_discard(int fd)
{
    char chunk[4096];
    if (fd < 0) return;
    for (;;) {
        ssize_t r = read(fd, chunk, sizeof chunk);
        if (r > 0) continue;
        if (r < 0 && errno == EINTR) continue;
        return;                                    /* EAGAIN, EOF or an error */
    }
}

/* How to stop a PROGRAM job's process group (ABI 2.7 stop_grace_ms). */
typedef struct {
    pid_t     pid;       /* the leader; also the group's ID */
    uint32_t  grace_ms;  /* 0 = SIGKILL at once */
    err_tail *et;        /* its captured stderr, kept reading */
    int       out_fd;    /* its stdout, kept draining (the result is dropped: it was stopped) */
} stop_ctx;

/* SIGTERM to the group, then until the WHOLE group is gone or the grace is over -
 * a launcher that exits at once must not cost its workers their clean-up - reading
 * every pipe it writes to; then SIGKILL to the group, whatever is left. Bounded, and
 * by the clock: each pass also drains the pipes and (Linux) scans /proc, which takes
 * longer the more processes the machine runs, so counting naps instead of reading the
 * clock let the documented bound stretch with the host's load. */
static void stop_group(const stop_ctx *sc)
{
    if (sc->grace_ms) {
        const uint64_t end = gptps_hal_monotonic_ms() + sc->grace_ms;
        if (sc->out_fd >= 0) (void)fcntl(sc->out_fd, F_SETFL, fcntl(sc->out_fd, F_GETFL) | O_NONBLOCK);
        kill(-sc->pid, SIGTERM);
        for (;;) {
            uint64_t now;
            err_drain(sc->et);
            fd_discard(sc->out_fd);
            if (!group_alive(sc->pid)) break;
            now = gptps_hal_monotonic_ms();
            if (now >= end) break;
            nap_ms(end - now < 10u ? (long)(end - now) : 10L);
        }
    }
    kill(-sc->pid, SIGKILL);
}

/* Create a pipe with both ends close-on-exec so a concurrently-forked child that
 * goes on to exec() (a PROGRAM child) cannot inherit and pin open another
 * executor's pipe ends - which would hang that executor's parent waiting for EOF.
 * O_CLOEXEC only fires AT exec(), so it does nothing for the OOP child, which
 * never execs; that case is handled by the fd registry below. */
static int make_pipe_cloexec(int fds[2])
{
#if defined(__linux__) && defined(O_CLOEXEC)
    if (pipe2(fds, O_CLOEXEC) == 0) return 0;
    /* fall through if pipe2 is unavailable on this (old) kernel */
#endif
    if (pipe(fds) != 0) return -1;
    (void)fcntl(fds[0], F_SETFD, fcntl(fds[0], F_GETFD) | FD_CLOEXEC);
    (void)fcntl(fds[1], F_SETFD, fcntl(fds[1], F_GETFD) | FD_CLOEXEC);
    return 0;
}

/* ---- executor fd registry -------------------------------------------------
 * The OOP child never exec()s - it runs the host's task function in-process - so
 * FD_CLOEXEC cannot protect anyone from it. Every descriptor open at fork time
 * stays open in that child for the WHOLE OOP task, including a concurrent PROGRAM
 * executor's stdin write end: `cat` then never sees EOF and that executor pumps to
 * its deadline, returning GPTPS_E_TIMEOUT with an empty result instead of the
 * payload. (It equally swallows POLLHUP on another OOP executor's write end, which
 * turns a child that crashed early into a full-timeout E_TIMEOUT and skips the
 * cgroup OOM check.) A blanket "close everything above 2" is not an option:
 * docs/SECURITY.md promises a forked child may keep using host-opened descriptors.
 * So each executor publishes exactly the ends IT owns and the child closes only
 * those. The lock is held across BOTH pipe creation and fork(), which is what
 * removes the window where a pipe exists but is not yet published. */
#define GPTPS_EXEC_MAX_FDS 256
static pthread_mutex_t g_execfd_m = PTHREAD_MUTEX_INITIALIZER;
static int             g_execfd[GPTPS_EXEC_MAX_FDS];
static unsigned        g_execfd_n = 0;

/* Move a pipe end above fds 0-2, still close-on-exec. Returns the descriptor to use
 * (`fd` itself when it is above 2 already), or -1 when no higher one is free. Runs
 * with g_execfd_m held and before the end is published, so no other executor's
 * fork() can catch the copy unregistered. */
static int fd_above_stdio(int fd)
{
    int n;
    if (fd > 2) return fd;
#if defined(F_DUPFD_CLOEXEC)
    n = fcntl(fd, F_DUPFD_CLOEXEC, 3);
#else
    n = fcntl(fd, F_DUPFD, 3);
    if (n >= 0) (void)fcntl(n, F_SETFD, fcntl(n, F_GETFD) | FD_CLOEXEC);
#endif
    if (n >= 0) close(fd);
    return n;
}

/* Create a pipe and publish both ends, atomically w.r.t. another executor's fork.
 * On overflow the end simply goes unpublished - degraded to the old behaviour for
 * that one descriptor rather than failing a task. With `high`, both ends are moved
 * above fd 2 first (gptps_oop_execute says why); a pipe that cannot be kept there
 * fails as a failed pipe() would. */
static int exec_pipe(int fds[2], int high)
{
    int rc;
    pthread_mutex_lock(&g_execfd_m);
    rc = make_pipe_cloexec(fds);
    if (rc == 0 && high) {
        int r0 = fd_above_stdio(fds[0]);
        int r1 = (r0 < 0) ? -1 : fd_above_stdio(fds[1]);
        if (r1 < 0) {                      /* no descriptor above 2 left */
            close(r0 < 0 ? fds[0] : r0);
            close(fds[1]);
            rc = -1;
        } else {
            fds[0] = r0; fds[1] = r1;
        }
    }
    if (rc == 0) {
        if (g_execfd_n < GPTPS_EXEC_MAX_FDS) g_execfd[g_execfd_n++] = fds[0];
        if (g_execfd_n < GPTPS_EXEC_MAX_FDS) g_execfd[g_execfd_n++] = fds[1];
    }
    pthread_mutex_unlock(&g_execfd_m);
    return rc;
}

/* Unpublish and close as ONE step: closing first would free the fd number while it
 * is still listed, and a concurrent thread could be handed it - after which the
 * next OOP child would close a descriptor that is not ours. */
static void exec_close(int fd)
{
    unsigned i;
    pthread_mutex_lock(&g_execfd_m);
    for (i = 0; i < g_execfd_n; ++i)
        if (g_execfd[i] == fd) { g_execfd[i] = g_execfd[--g_execfd_n]; break; }
    close(fd);
    pthread_mutex_unlock(&g_execfd_m);
}

/* fork() with the registry locked; in the CHILD, close every published descriptor
 * except this task's own `keep` ends, then drop the inherited list so a nested
 * engine opened in the child starts clean. Only close() runs before the unlock,
 * and unlocking a mutex this very thread holds is the standard pthread_atfork
 * child-handler discipline. Returns as fork() does. */
static pid_t exec_fork_sweep(const int *keep, unsigned nkeep)
{
    pid_t pid;
    pthread_mutex_lock(&g_execfd_m);
    pid = fork();
    if (pid == 0) {
        unsigned i, k;
        for (i = 0; i < g_execfd_n; ++i) {
            for (k = 0; k < nkeep; ++k) if (keep[k] == g_execfd[i]) break;
            if (k == nkeep) close(g_execfd[i]);
        }
        g_execfd_n = 0;
    }
    pthread_mutex_unlock(&g_execfd_m);
    return pid;
}

/* Coarse fallback cap: bound the child's virtual address space. Approximate
 * (caps VSZ not RSS; absent on macOS) but needs no privileges - used whenever
 * the accurate cgroup v2 path below is unavailable. */
static void apply_as_cap(uint64_t mem_cap)
{
#if defined(RLIMIT_AS)
    if (mem_cap >= GPTPS_OOP_MEMCAP_FLOOR) {
        struct rlimit rl; rl.rlim_cur = (rlim_t)mem_cap; rl.rlim_max = (rlim_t)mem_cap;
        setrlimit(RLIMIT_AS, &rl); /* best-effort */
    }
#else
    (void)mem_cap;
#endif
}

/* ---- accurate memory enforcement via cgroup v2 (Linux, opt-in) -------------
 * If GPTPS_CGROUP_PARENT names a cgroup whose subtree has the memory controller
 * delegated (e.g. a systemd Delegate=yes scope), each forked task gets its own
 * child cgroup with memory.max + memory.swap.max=0 - so exceeding the cap is an
 * actual RSS-based OOM-kill, not the coarse VSZ approximation RLIMIT_AS gives.
 * Every step is best-effort: any failure falls back to apply_as_cap(). */
#if defined(__linux__)
static unsigned cgroup_seq(void)
{
    static unsigned n = 0; /* unique suffix per concurrent task */
    return __atomic_add_fetch(&n, 1u, __ATOMIC_SEQ_CST);
}

static int cg_write_file(const char *dir, const char *file, const char *val)
{
    char path[512];   /* stack, not malloc: cgroup_self_join() calls this in the CHILD
                       * between fork and work/exec, where allocating in a threaded
                       * process can deadlock. Cgroup paths are short; bail if not. */
    int fd, n; ssize_t w;
    /* Bound via snprintf's return value rather than a separate strlen sum: same
     * guarantee, but it is the form the compiler can actually verify (the sum
     * version trips -Wformat-truncation at -O2, which blocks a -Werror build). */
    n = snprintf(path, sizeof path, "%s/%s", dir, file);
    if (n < 0 || (size_t)n >= sizeof path) return -1;   /* would truncate: refuse */
    fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    w = write(fd, val, strlen(val));
    close(fd);
    return (w < 0) ? -1 : 0;
}

static long read_small(const char *dir, const char *file, char *buf, size_t cap);
static void cgroup_left_retry(void);

/* The CPU cap as cpu.max: "<quota> <period>" in microseconds, so `millicpus` of one
 * CPU is a quota of millicpus/1000 periods. The kernel refuses a quota under 1 ms, so a
 * smaller cap is raised to that rather than lost. 0 if the controller took it. */
#define GPTPS_CG_CPU_PERIOD_US 100000u
static int cgroup_cpu_max(const char *dir, uint64_t millicpus)
{
    char val[64];
    uint64_t quota;
    if (millicpus > ((uint64_t)1 << 40)) millicpus = (uint64_t)1 << 40;   /* a billion CPUs: no overflow below */
    quota = millicpus * (GPTPS_CG_CPU_PERIOD_US / 1000u);
    if (quota < 1000u) quota = 1000u;
    snprintf(val, sizeof val, "%llu %u", (unsigned long long)quota, GPTPS_CG_CPU_PERIOD_US);
    return cg_write_file(dir, "cpu.max", val);
}

/* The I/O caps as io.max, which the kernel keys by block device: one line per whole
 * disk in /sys/block. A cap the host gives in bytes per second therefore holds on each
 * device separately - the documented meaning. A device the io controller does not
 * throttle (a loop or ram disk can refuse) is skipped; the cap is in force if any
 * device took it. Returns how many did. Parent side, before fork. */
static unsigned cgroup_io_max(const char *dir, uint64_t rbps, uint64_t wbps)
{
    DIR *d = opendir("/sys/block");
    struct dirent *de;
    unsigned took = 0;
    char line[128], r[24], w[24], dev[32];
    if (!d) return 0;
    if (rbps) snprintf(r, sizeof r, "%llu", (unsigned long long)rbps); else strcpy(r, "max");
    if (wbps) snprintf(w, sizeof w, "%llu", (unsigned long long)wbps); else strcpy(w, "max");
    while ((de = readdir(d)) != NULL) {
        char sub[300];
        long len;
        if (de->d_name[0] == '.') continue;
        if (snprintf(sub, sizeof sub, "/sys/block/%s", de->d_name) >= (int)sizeof sub) continue;
        len = read_small(sub, "dev", dev, sizeof dev);      /* "MAJ:MIN\n" */
        if (len <= 0) continue;
        dev[strcspn(dev, "\n")] = 0;
        if (!strchr(dev, ':')) continue;
        snprintf(line, sizeof line, "%s rbps=%s wbps=%s", dev, r, w);
        if (cg_write_file(dir, "io.max", line) == 0) ++took;
    }
    closedir(d);
    return took;
}

/* Create a child cgroup under $GPTPS_CGROUP_PARENT holding the job's caps, and record
 * in caps->applied which ones it holds. Returns a malloc'd path (caller frees +
 * rmdirs) or NULL when there is nothing for a cgroup to do.
 *
 * Each cap stands on its own: a parent that delegates cpu but not memory still gets
 * its CPU cap, and the memory cap then falls back to RLIMIT_AS in the child, exactly
 * as it does with no cgroup (GPTPS_CAP_MEM_CG tells the child which). Before ABI 2.6
 * the memory cap was the only thing a cgroup was made for, so a parent without the
 * memory controller meant no cgroup at all - and that is still the outcome when
 * memory is the only cap asked for. */
static char *cgroup_create(gptps_exec_caps *caps)
{
    const char *parent = getenv("GPTPS_CGROUP_PARENT");
    char val[32]; char *dir; size_t n;
    int want_mem = caps->mem >= GPTPS_OOP_MEMCAP_FLOOR;
    int want_cpu = caps->cpu_millicpus != 0;
    int want_io  = caps->io_rbps != 0 || caps->io_wbps != 0;
    if (!parent || !*parent) return NULL;
    if (!want_mem && !want_cpu && !want_io) return NULL;
    cgroup_left_retry();                          /* earlier jobs' leftovers that have gone */
    n = strlen(parent) + 48;
    dir = (char *)gptps_malloc(n);
    if (!dir) return NULL;
    snprintf(dir, n, "%s/gptps.%ld.%u", parent, (long)getpid(), cgroup_seq());
    if (mkdir(dir, 0700) != 0) { gptps_free(dir); return NULL; }
    if (want_mem) {
        snprintf(val, sizeof val, "%llu", (unsigned long long)caps->mem);
        if (cg_write_file(dir, "memory.max", val) == 0) {   /* else: controller not delegated here */
            cg_write_file(dir, "memory.swap.max", "0");      /* make the cap a hard ceiling, not swap */
            caps->applied |= GPTPS_CAP_MEM_CG;
        }
    }
    if (want_cpu && cgroup_cpu_max(dir, caps->cpu_millicpus) == 0) caps->applied |= GPTPS_CAP_CPU;
    if (want_io && cgroup_io_max(dir, caps->io_rbps, caps->io_wbps) > 0) caps->applied |= GPTPS_CAP_IO;
    if (!caps->applied) { rmdir(dir); gptps_free(dir); return NULL; }   /* holds nothing */
    return dir;
}

/* Child moves itself into the cgroup (its first act, before allocating). */
static int cgroup_self_join(const char *dir)
{
    char pid[32];
    snprintf(pid, sizeof pid, "%ld", (long)getpid());
    return cg_write_file(dir, "cgroup.procs", pid);
}

/* Did the kernel OOM-kill anything in this cgroup? (memory.events: oom_kill N) */
static int cgroup_oom_killed(const char *dir)
{
    size_t n = strlen(dir) + 16;
    char *path = (char *)gptps_malloc(n), key[32];
    long v; int killed = 0;
    FILE *f;
    if (!path) return 0;
    snprintf(path, n, "%s/memory.events", dir);
    f = fopen(path, "r");
    gptps_free(path);
    if (!f) return 0;
    while (fscanf(f, "%31s %ld", key, &v) == 2)
        if (strcmp(key, "oom_kill") == 0 && v > 0) killed = 1;
    fclose(f);
    return killed;
}

/* ---- removing a job's cgroup ----------------------------------------------
 * Reaping the job's leader does not empty its cgroup. A job GPTPS stopped may still
 * have members on their way out of a SIGKILL - or members the group kill never
 * reached, having left the process group (setsid) - and a job that ended on its own
 * may have left a process running (`notifier &`). The first is the job, so it is
 * killed whole (cgroup.kill, Linux 5.14+; else every listed process) and waited
 * for. The second is not GPTPS's to kill ("report, never act"): its cgroup cannot
 * be removed while it runs, so it is kept on a short list, removed once it is empty
 * (tried again whenever a job's cgroup is made or removed), and said with one WARN. */
static int kv_find(const char *text, const char *key, uint64_t *out);
static void os_errtext(int err, char *buf, size_t n);

/* 1 = processes in it, 0 = none, -1 = cannot tell (cgroup.events is 4.13+) */
static int cgroup_populated(const char *dir)
{
    char buf[256];
    uint64_t v;
    if (read_small(dir, "cgroup.events", buf, sizeof buf) > 0 && kv_find(buf, "populated", &v))
        return v != 0;
    return -1;
}

/* Up to `ms` for it to empty; 1 once it is empty or cannot be asked. */
static int cgroup_wait_empty(const char *dir, unsigned ms)
{
    const uint64_t end = gptps_hal_monotonic_ms() + ms;
    for (;;) {
        int p = cgroup_populated(dir);
        if (p <= 0) return 1;
        if (gptps_hal_monotonic_ms() >= end) return 0;
        nap_ms(5);
    }
}

/* A stopped job, all of it: what is left in its cgroup after the group SIGKILL. */
static void cgroup_kill_all(const char *dir)
{
    char buf[4096];
    int round;
    if (cg_write_file(dir, "cgroup.kill", "1") == 0) return;
    for (round = 0; round < 50; ++round) {        /* before 5.14: each listed process */
        char *p, *end;
        int any = 0;
        if (read_small(dir, "cgroup.procs", buf, sizeof buf) <= 0) return;
        for (p = buf; *p; p = end) {
            long v = strtol(p, &end, 10);
            if (end == p) break;
            if (v > 0) { kill((pid_t)v, SIGKILL); any = 1; }
        }
        if (!any) return;
        nap_ms(10);
    }
}

#define GPTPS_CG_LEFT_MAX 16
static pthread_mutex_t g_cg_left_m = PTHREAD_MUTEX_INITIALIZER;
static char            g_cg_left[GPTPS_CG_LEFT_MAX][512];   /* static: no allocator is
                                                            * held past the engine */
static unsigned        g_cg_left_n = 0;
static uint32_t        g_cg_left_warned = 0;

/* Remove the kept ones that have emptied since. */
static void cgroup_left_retry(void)
{
    unsigned i = 0;
    pthread_mutex_lock(&g_cg_left_m);
    while (i < g_cg_left_n) {
        if (rmdir(g_cg_left[i]) == 0 || errno == ENOENT) {
            if (i != --g_cg_left_n) memcpy(g_cg_left[i], g_cg_left[g_cg_left_n], sizeof g_cg_left[i]);
        } else {
            ++i;
        }
    }
    pthread_mutex_unlock(&g_cg_left_m);
}

static void cgroup_left_keep(const char *dir, int err)
{
    char msg[900], why[128];
    int kept = 0;
    pthread_mutex_lock(&g_cg_left_m);
    if (g_cg_left_n < GPTPS_CG_LEFT_MAX && strlen(dir) < sizeof g_cg_left[0]) {
        memcpy(g_cg_left[g_cg_left_n], dir, strlen(dir) + 1);
        ++g_cg_left_n;
        kept = 1;
    }
    pthread_mutex_unlock(&g_cg_left_m);
    if (gptps_hal_load_acquire_u32(&g_cg_left_warned)) return;
    gptps_hal_store_release_u32(&g_cg_left_warned, 1u);
    os_errtext(err, why, sizeof why);
    if (err == EBUSY)
        snprintf(msg, sizeof msg, "a job's cgroup %.400s cannot be removed: the job ended and left a "
                 "process running in it, which keeps running under the job's caps; %s (said once)",
                 dir, kept ? "GPTPS removes the cgroup once it is empty" : "remove it once it is empty");
    else
        snprintf(msg, sizeof msg, "a job's cgroup %.400s cannot be removed: %s (error %d); %s (said once)",
                 dir, why, err, kept ? "GPTPS tries again as later jobs end" : "remove it by hand");
    gptps_log(NULL, GPTPS_LOG_WARN, msg);
}

/* `stopped`: GPTPS stopped the job (deadline, cancel, a cap, its own failure) - all
 * of it goes. Otherwise the job ended on its own and whatever it left is let be. */
static void cgroup_destroy(char *dir, int stopped)
{
    int err;
    cgroup_left_retry();
    if (!dir) return;
    if (stopped) { cgroup_kill_all(dir); (void)cgroup_wait_empty(dir, 2000); }
    if (rmdir(dir) == 0 || errno == ENOENT) { gptps_free(dir); return; }
    err = errno;
    if (err == EBUSY) {          /* the last ones may still be on their way out */
        (void)cgroup_wait_empty(dir, stopped ? 0u : 200u);
        if (rmdir(dir) == 0 || errno == ENOENT) { gptps_free(dir); return; }
        err = errno;
    }
    cgroup_left_keep(dir, err);
    gptps_free(dir);
}
#endif /* __linux__ */

/* ---- the child's report on how it started ---------------------------------
 * The child writes fixed-size records on a close-on-exec pipe of its own:
 *  - REPORT_STARTED, once it is set up and before it runs anything: whether it joined
 *    the job's cgroup. Only then do the cgroup's files describe the job. A child that
 *    could not join falls back to RLIMIT_AS and leaves the cgroup empty, and reading
 *    that would report zeros the job never had.
 *  - REPORT_EXEC, a program's, the last thing before exec: its resident high-water
 *    mark in KiB (Linux). fork() starts the copy's high-water mark at the host's own
 *    resident size, and exec() carries it into the ru_maxrss wait4 returns, so
 *    ru_maxrss is the program's own peak only where it is above this mark.
 * A program's pipe reaches EOF once exec has replaced the copy of the host, from when
 * a sample of its process describes the program. A record is 16 bytes, under
 * PIPE_BUF, so each write is whole and cannot block on a pipe this empty. A child
 * that cannot write one cannot talk to its parent and gives up, as it does when its
 * result cannot be written. */
#define REPORT_STARTED     1u
#define REPORT_EXEC        2u
/* ABI 2.8: the program could not be started. `joined` carries which step failed
 * (GPTPS_START_*), `hwm_kb` the errno - so the parent can tell "never started" from
 * a program that ran and exited 127. */
#define REPORT_FAILED      3u
#define GPTPS_HWM_UNKNOWN  UINT64_MAX
/* exec may fault in a few pages after the mark is read - execvp's own code and stack -
 * and they count toward the copy's mark too, so a peak this close above it is not
 * told apart from it. */
#define GPTPS_EXEC_HWM_SLACK_PAGES 64u
typedef struct { uint32_t stage; uint32_t joined; uint64_t hwm_kb; } child_report;

static int write_all(int fd, const void *buf, size_t n);

/* In the child: one record, or _exit. */
static void report_send(int fd, uint32_t stage, int joined, uint64_t hwm_kb)
{
    child_report r;
    memset(&r, 0, sizeof r);
    r.stage = stage; r.joined = joined ? 1u : 0u; r.hwm_kb = hwm_kb;
    if (write_all(fd, &r, sizeof r) != 0) _exit(127);
}

/* In the child: the program cannot be started - say which step and why, then go.
 * Best effort: the exit status (127) still marks it if the record cannot be sent. */
static void report_fail(int fd, unsigned what, int err)
{
    child_report r;
    memset(&r, 0, sizeof r);
    r.stage = REPORT_FAILED; r.joined = what; r.hwm_kb = (uint64_t)(err > 0 ? err : 0);
    (void)write_all(fd, &r, sizeof r);
}

/* ABI 2.8 GPTPS_TASK_DIE_WITH_HOST, in the child before it runs anything of its own:
 * the kernel kills it when the host goes. PR_SET_PDEATHSIG fires when the THREAD that
 * forked it ends; that is safe here, because the worker thread that forks a job waits
 * for it. If the host died before the call took hold, it never will: then go now. */
static int die_with_host_supported(void)
{
#if defined(__linux__) || defined(__FreeBSD__)
    return 1;
#else
    return 0;
#endif
}
static void die_with_host(pid_t host)
{
#if defined(__linux__)
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != host) _exit(127);
#elif defined(__FreeBSD__)
    int sig = SIGKILL;
    (void)procctl(P_PID, 0, PROC_PDEATHSIG_CTL, &sig);
    if (getppid() != host) _exit(127);
#else
    (void)host;
#endif
}

#if defined(NSIG)
#  define GPTPS_NSIG NSIG
#elif defined(_NSIG)
#  define GPTPS_NSIG _NSIG
#else
#  define GPTPS_NSIG 65        /* past every system's last signal: sigaction refuses the rest */
#endif

/* In a PROGRAM child, before anything of its own runs: every signal at its default
 * action and none blocked. Both survive fork and exec, and the worker thread that
 * forks has the mask of the host thread that made it - a host that blocks SIGTERM
 * for a sigwait thread, the standard pattern, would exec every program with SIGTERM
 * blocked, and stop_grace_ms's SIGTERM would wait out the whole grace and end in
 * SIGKILL; a host that ignores SIGPIPE would hand that to every pipeline in the job.
 * This is what posix_spawn's SETSIGMASK / SETSIGDEF exist for, and it touches only
 * the new process. child_setup runs after it, so a host can still choose otherwise.
 * sigaction and sigprocmask are async-signal-safe. (The OOP child is not reset: it is
 * a copy of the host running the host's code, whose signal setup is the host's own,
 * and GPTPS stops it with SIGKILL, which no mask holds back.) */
static void child_signals_default(void)
{
    struct sigaction sa;
    sigset_t none;
    int s;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    for (s = 1; s < GPTPS_NSIG; ++s)
        if (s != SIGKILL && s != SIGSTOP) (void)sigaction(s, &sa, NULL);  /* a libc's own: refused */
    sigemptyset(&none);
    (void)sigprocmask(SIG_SETMASK, &none, NULL);
}

/* ---- GPTPS_TASK_DIE_WITH_HOST for a PROGRAM: the whole job ------------------
 * A parent-death signal reaches only the process it was set in - the kernel clears
 * it in that process's own children - so a launcher's workers would outlive the host
 * it was set for. A PROGRAM job with the flag therefore gets a watcher: a second,
 * tiny child of the host, outside the job, holding the read end of a pipe whose only
 * write end the host holds (close-on-exec, and published so every OOP child sheds
 * it). When the host ends, however it ends, the kernel closes that end; the watcher
 * reads EOF and SIGKILLs the job's process group - and, in cgroup mode, everything in
 * the job's cgroup (cgroup.kill, Linux 5.14+), which a process that left the group
 * cannot escape. It needs no parent-death signal, so it works on every POSIX system,
 * macOS included. When the job ends GPTPS SIGKILLs the watcher, which then does
 * nothing. It runs nothing of the host's: it ignores the signals a terminal or a kill
 * of the host's group sends, leaves the host's process group, and keeps no descriptor
 * of the host's but /dev/null. Only system calls, as in any child of a threaded
 * process.
 *
 * The watcher learns the job's group from the job itself: the leader, in its own
 * group, writes its pid down the pipe before it runs anything of the host's or the
 * program's, then closes its copy of the write end (close-on-exec would too). So
 *   - the HOST never writes to the watcher: a watcher that is gone (killed from
 *     outside, crashed, or out of descriptors at its start) can never raise SIGPIPE
 *     in the host - SIGPIPE is the host's to set, and it may be at its default;
 *   - a host that dies between the leader's fork and that write leaves no gap, on
 *     any POSIX system: the leader's own write end keeps the pipe open, the watcher
 *     still learns the group, then sees EOF and kills it;
 *   - a watcher already gone fails the attempt before the program runs (the
 *     leader's write fails: GPTPS_START_SETUP), as one that cannot be forked does;
 *   - a watcher lost while the job runs is seen when the job ends (it ended by
 *     itself), and the attempt does not report DIE_WITH_HOST as held: one WARN. */
static void sentinel_close_from(int lo)
{
    struct rlimit rl;
    long fd, lim = 65536;
#if defined(__linux__) && defined(SYS_close_range)
    if (syscall(SYS_close_range, (unsigned)lo, ~0u, 0u) == 0) return;
#endif
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && (long)rl.rlim_cur < lim)
        lim = (long)rl.rlim_cur;
    for (fd = lo; fd < lim; ++fd) (void)close((int)fd);
}

static void sentinel_run(int lfd, const char *cgdir)   /* in the watcher; never returns */
{
    struct sigaction sa;
    int s, kfd = -1, nul;
    int32_t pg = 0;
    size_t got = 0;
    char c;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    for (s = 1; s < GPTPS_NSIG; ++s) {
        if (s == SIGKILL || s == SIGSTOP || s == SIGSEGV || s == SIGBUS || s == SIGFPE ||
            s == SIGILL || s == SIGTRAP || s == SIGABRT) continue;
        (void)sigaction(s, &sa, NULL);
    }
    (void)setpgid(0, 0);
#if defined(__linux__)
    if (cgdir) {
        char path[512];
        int n = snprintf(path, sizeof path, "%s/cgroup.kill", cgdir);
        if (n > 0 && (size_t)n < sizeof path) kfd = open(path, O_WRONLY | O_CLOEXEC);
    }
#else
    (void)cgdir;
#endif
    /* our two descriptors to 3 and 4, then nothing else of the host's */
    {
        int top = (lfd > kfd ? lfd : kfd) + 1, a, b = -1;
        a = fcntl(lfd, F_DUPFD, top);
        if (kfd >= 0) b = fcntl(kfd, F_DUPFD, top);
        if (a < 0 || dup2(a, 3) != 3) _exit(0);
        kfd = (b >= 0 && dup2(b, 4) == 4) ? 4 : -1;
        lfd = 3;
        sentinel_close_from(kfd >= 0 ? 5 : 4);
    }
    if ((nul = open("/dev/null", O_RDWR)) >= 0) {
        (void)dup2(nul, 0); (void)dup2(nul, 1); (void)dup2(nul, 2);
        if (nul > 2) close(nul);
    }
    while (got < sizeof pg) {                      /* the job's process group */
        ssize_t r = read(lfd, (char *)&pg + got, sizeof pg - got);
        if (r > 0) { got += (size_t)r; continue; }
        if (r < 0 && errno == EINTR) continue;
        _exit(0);                                  /* no job was started */
    }
    for (;;) {                                     /* until the host's end closes */
        ssize_t r = read(lfd, &c, 1);
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    if (kfd >= 0) { ssize_t w = write(kfd, "1", 1); (void)w; }
    if (pg > 1) kill(-(pid_t)pg, SIGKILL);
    _exit(0);
}

/* The watcher is done with: the job ended while the host lives. Returns 1 when it
 * was still there to the end, 0 when it had gone by itself first (killed from
 * outside, crashed, or out of descriptors at its start): the job then ran for a while
 * with nothing to take it down with the host. */
static int sentinel_end(pid_t spid, int wfd)
{
    int st, held = 0;
    if (spid > 0) {
        pid_t r;
        while ((r = waitpid(spid, &st, WNOHANG)) < 0 && errno == EINTR) { }
        if (r == 0) {                              /* still waiting for the host's end */
            held = 1;
            kill(spid, SIGKILL);                   /* it ignores everything else */
            while (waitpid(spid, &st, 0) < 0 && errno == EINTR) { }
        }
    }
    if (wfd >= 0) exec_close(wfd);
    return held;
}

/* What the parent knows about the job it waits for. */
typedef struct {
    pid_t        pid;
    const char  *cgdir;      /* the job's cgroup in cgroup mode, else NULL */
    int          cpu_capped; /* the cgroup holds the job's CPU cap: report its throttling */
    int          host_fork;  /* an OOP job: a copy of the host that never execs */
    int          fd;         /* the report pipe's read end, non-blocking; -1 after EOF */
    int          failed;     /* reading it failed: the attempt fails with GPTPS_E_IO */
    int          started, joined, at_exec;
    unsigned     start_what; /* ABI 2.8: GPTPS_START_* - the program never started */
    int          start_err;
    uint64_t     hwm_kb;
    size_t       got;
    child_report cur;
} job_watch;

/* Take what the child has reported so far, without blocking. */
static void report_poll(job_watch *jw)
{
    while (jw->fd >= 0) {
        ssize_t n = read(jw->fd, (char *)&jw->cur + jw->got, sizeof jw->cur - jw->got);
        if (n > 0) {
            jw->got += (size_t)n;
            if (jw->got < sizeof jw->cur) continue;
            jw->got = 0;
            if (jw->cur.stage == REPORT_STARTED)   { jw->started = 1; jw->joined = jw->cur.joined != 0; }
            else if (jw->cur.stage == REPORT_EXEC) { jw->at_exec = 1; jw->hwm_kb = jw->cur.hwm_kb; }
            else if (jw->cur.stage == REPORT_FAILED) { jw->start_what = jw->cur.joined; jw->start_err = (int)jw->cur.hwm_kb; }
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n < 0) jw->failed = 1;
        exec_close(jw->fd);          /* EOF - every write end closed - or an error */
        jw->fd = -1;
    }
}

#if defined(__linux__)
/* The job's cgroup describes the job: there is one, and the child joined it. */
static int jw_cgroup(const job_watch *jw) { return jw->cgdir && jw->started && jw->joined; }
#endif

#if defined(__linux__) || defined(__APPLE__)
/* The job's process is the program now, not the copy of the host it began as. */
static int jw_exec_done(const job_watch *jw) { return jw->at_exec && jw->fd < 0 && !jw->failed; }
#endif

/* ---- measurements (docs/MEASUREMENTS.md) ----------------------------------
 * Every name and method below is a string literal, so the meter's entries stay valid
 * after the executor returns. gptps_meter_put keeps the first value per name, so a
 * caller puts the better method first and the fallback after it. */

#if defined(__linux__)
/* Read a small cgroup or /proc file into buf (NUL-terminated); its length, or -1. On
 * the stack, with open/read: these files are a few lines long. Close-on-exec, as the
 * executors' pipes are: another executor may fork and exec while this one reads. */
static long read_small(const char *dir, const char *file, char *buf, size_t cap)
{
    char path[512];
    int fd, n;
    long len = 0;
    n = snprintf(path, sizeof path, "%s/%s", dir, file);
    if (n < 0 || (size_t)n >= sizeof path || cap == 0) return -1;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    for (;;) {
        ssize_t r = read(fd, buf + len, cap - 1 - (size_t)len);
        if (r < 0) { if (errno == EINTR) continue; close(fd); return -1; }
        if (r == 0 || (size_t)(len + r) >= cap - 1) { len += (r > 0 ? r : 0); break; }
        len += r;
    }
    close(fd);
    buf[len] = 0;
    return len;
}

/* The value after `key ` on a line of a "key value" file, e.g. memory.events. */
static int kv_find(const char *text, const char *key, uint64_t *out)
{
    size_t kl = strlen(key);
    const char *p = text;
    while (p && *p) {
        if (strncmp(p, key, kl) == 0 && p[kl] == ' ') {
            *out = (uint64_t)strtoull(p + kl + 1, NULL, 10);
            return 1;
        }
        p = strchr(p, '\n');
        if (p) ++p;
    }
    return 0;
}

/* The job's cgroup: what every process in it used. Read after the child is reaped
 * and before the cgroup is removed, and only once the child said it joined (see the
 * child's report). A file the kernel does not have (memory.peak before 5.19) leaves
 * its names to the fallback. memory.events' `max` counts every time the job reached
 * its cap, page cache filling up to it included; `oom_kill` the times the kernel
 * killed for it. */
static void cgroup_measure(gptps_exec_meter *mt, const char *dir, int cpu_capped)
{
    char buf[4096];
    uint64_t v, w;
    if (!mt || !dir) return;
    if (read_small(dir, "memory.peak", buf, sizeof buf) > 0)
        gptps_meter_put(mt, GPTPS_M_MEM_PEAK, (uint64_t)strtoull(buf, NULL, 10),
                        GPTPS_UNIT_BYTES, GPTPS_MEASURE_PEAK, "cgroup.job.resident");
    if (read_small(dir, "memory.events", buf, sizeof buf) > 0 &&
        kv_find(buf, "max", &v) && kv_find(buf, "oom_kill", &w))
        gptps_meter_put(mt, GPTPS_M_MEM_CAP_HIT, (v > 0 || w > 0) ? 1u : 0u,
                        GPTPS_UNIT_FLAG, GPTPS_MEASURE_FLAG, "cgroup.job");
    if (read_small(dir, "cpu.stat", buf, sizeof buf) > 0 &&
        kv_find(buf, "user_usec", &v) && kv_find(buf, "system_usec", &w)) {
        gptps_meter_put(mt, GPTPS_M_CPU_USER_MS, v / 1000u, GPTPS_UNIT_MS, GPTPS_MEASURE_TOTAL, "cgroup.job");
        gptps_meter_put(mt, GPTPS_M_CPU_SYS_MS,  w / 1000u, GPTPS_UNIT_MS, GPTPS_MEASURE_TOTAL, "cgroup.job");
        /* Only under a CPU cap of the job's own: with the controller on and no cap the
         * figure is a 0 that says nothing, and its presence is documented as the proof
         * that the cap was in force. */
        if (cpu_capped && kv_find(buf, "throttled_usec", &v))
            gptps_meter_put(mt, GPTPS_M_CPU_THROTTLED_MS, v / 1000u, GPTPS_UNIT_MS, GPTPS_MEASURE_TOTAL, "cgroup.job");
    }
}

/* io.stat: one line per device, "MAJ:MIN rbytes=N wbytes=N rios=N ...". It exists
 * only where the io controller is enabled for the job's cgroup, and an empty one means
 * no block I/O at all - a real 0. It counts bytes as they reach the device, so writes
 * still in the page cache when the job ends are not in it: the fallback to wait4's
 * figures, which count a write when it is made (meter_finish). */
static void cgroup_io_measure(gptps_exec_meter *mt, const char *dir)
{
    char buf[4096];
    if (!mt || !dir) return;
    if (read_small(dir, "io.stat", buf, sizeof buf) >= 0) {
        uint64_t rb = 0, wb = 0;
        const char *p = buf;
        while (*p) {
            const char *r = strstr(p, "rbytes="), *wr = strstr(p, "wbytes="), *nl = strchr(p, '\n');
            if (r && (!nl || r < nl))  rb += (uint64_t)strtoull(r + 7, NULL, 10);
            if (wr && (!nl || wr < nl)) wb += (uint64_t)strtoull(wr + 7, NULL, 10);
            if (!nl) break;
            p = nl + 1;
        }
        gptps_meter_put(mt, GPTPS_M_IO_READ_BYTES,  rb, GPTPS_UNIT_BYTES, GPTPS_MEASURE_TOTAL, "cgroup.job.block");
        gptps_meter_put(mt, GPTPS_M_IO_WRITE_BYTES, wb, GPTPS_UNIT_BYTES, GPTPS_MEASURE_TOTAL, "cgroup.job.block");
    }
}

/* ru_inblock / ru_oublock come from per-task I/O accounting, a kernel option: without
 * it they read 0 whatever the job did, so they are reported only where /proc/self/io
 * shows the accounting exists. 0 = not checked yet, 1 = absent, 2 = present. */
static uint32_t g_task_io = 0;
static int task_io_accounting(void)
{
    uint32_t v = gptps_hal_load_acquire_u32(&g_task_io);
    if (v == 0) {
        v = (access("/proc/self/io", R_OK) == 0) ? 2u : 1u;
        gptps_hal_store_release_u32(&g_task_io, v);
    }
    return v == 2u;
}

/* The value after `key` in a /proc/self file of "Key:   N kB" lines, or -1. */
static int64_t self_kb(const char *file, const char *key)
{
    char buf[4096];
    const char *p;
    if (read_small("/proc/self", file, buf, sizeof buf) <= 0) return -1;
    p = strstr(buf, key);
    return p ? (int64_t)strtoll(p + strlen(key), NULL, 10) : -1;
}

/* The most this process can bring to exec as its resident high-water mark, in KiB, or
 * GPTPS_HWM_UNKNOWN. Runs in the forked child: open and read, on the stack.
 * The mark exec takes is the larger of the one recorded at fork (VmHWM, which also
 * covers pages reclaimed since) and the resident size at exec. The kernel's resident
 * counters are per-CPU and approximate, so that size can sit above VmHWM as read a
 * moment earlier; it cannot sit above the exact resident size smaps_rollup counts,
 * except by the pages faulted in after this read (GPTPS_EXEC_HWM_SLACK_PAGES). */
static uint64_t self_hwm_kb(void)
{
    int64_t hwm = self_kb("status", "\nVmHWM:"), rss = self_kb("smaps_rollup", "\nRss:");
    if (hwm < 0 || rss < 0) return GPTPS_HWM_UNKNOWN;
    return (uint64_t)(hwm > rss ? hwm : rss);
}
#endif /* __linux__ */

#if GPTPS_HAVE_WAIT4
/* wait4's rusage: the job's process and the children it waited for. ru_maxrss is the
 * resident peak of the largest of those processes, not their sum: in KiB on Linux and
 * the BSDs, in bytes on macOS.
 *  - An OOP job's process is a fork of the host and its resident set holds host pages
 *    (on Linux all the fork copied, from the start), so it has its own method.
 *  - On Linux a program's ru_maxrss also covers the copy of the host it was forked
 *    as, before exec: it is the program's own only above that copy's high-water mark
 *    (the child's report), and absent otherwise. */
static void rusage_measure(gptps_exec_meter *mt, const struct rusage *ru, const job_watch *jw)
{
    uint64_t rss;
    int own = 1;
    if (!mt) return;
#if defined(__APPLE__)
    rss = (uint64_t)ru->ru_maxrss;
#else
    rss = (uint64_t)ru->ru_maxrss * 1024u;
#endif
#if defined(__linux__)
    if (!jw->host_fork) {
        uint64_t slack_kb = (uint64_t)GPTPS_EXEC_HWM_SLACK_PAGES * (uint64_t)sysconf(_SC_PAGESIZE) / 1024u;
        own = jw->at_exec && jw->hwm_kb != GPTPS_HWM_UNKNOWN &&
              (uint64_t)ru->ru_maxrss > jw->hwm_kb + slack_kb;
    }
#elif !defined(__APPLE__)
    own = 0;   /* macOS starts a program's count afresh at exec (test_measure checks it);
                * on the BSDs that is not checked, so it is not reported (rule 2) */
#endif
    if (jw->host_fork)
        gptps_meter_put(mt, GPTPS_M_MEM_PEAK, rss, GPTPS_UNIT_BYTES, GPTPS_MEASURE_PEAK,
                        "rusage.host_fork.resident");
    else if (own)
        gptps_meter_put(mt, GPTPS_M_MEM_PEAK, rss, GPTPS_UNIT_BYTES, GPTPS_MEASURE_PEAK,
                        "rusage.largest_process.resident");
    gptps_meter_put(mt, GPTPS_M_CPU_USER_MS,
                    (uint64_t)ru->ru_utime.tv_sec * 1000u + (uint64_t)ru->ru_utime.tv_usec / 1000u,
                    GPTPS_UNIT_MS, GPTPS_MEASURE_TOTAL, "rusage.process");
    gptps_meter_put(mt, GPTPS_M_CPU_SYS_MS,
                    (uint64_t)ru->ru_stime.tv_sec * 1000u + (uint64_t)ru->ru_stime.tv_usec / 1000u,
                    GPTPS_UNIT_MS, GPTPS_MEASURE_TOTAL, "rusage.process");
#if defined(__linux__)
    /* Linux counts these in 512-byte units of block-device I/O; elsewhere they are
     * counts of operations, which are not bytes, so they are not reported. */
    if (task_io_accounting()) {
        gptps_meter_put(mt, GPTPS_M_IO_READ_BYTES, (uint64_t)ru->ru_inblock * 512u,
                        GPTPS_UNIT_BYTES, GPTPS_MEASURE_TOTAL, "rusage.process.block");
        gptps_meter_put(mt, GPTPS_M_IO_WRITE_BYTES, (uint64_t)ru->ru_oublock * 512u,
                        GPTPS_UNIT_BYTES, GPTPS_MEASURE_TOTAL, "rusage.process.block");
    }
#endif
}
#endif

/* Everything an ended attempt reports, best method first: the cgroup's memory, cap
 * and CPU (the whole job), then wait4's (the process), then the cgroup's I/O as the
 * fallback for wait4's, which counts writes when they are made. */
static void meter_finish(gptps_exec_meter *mt, const job_watch *jw, const struct rusage *ru, int have_ru)
{
    if (!mt) return;
#if defined(__linux__)
    if (jw_cgroup(jw)) cgroup_measure(mt, jw->cgdir, jw->cpu_capped);
#endif
#if GPTPS_HAVE_WAIT4
    if (have_ru) rusage_measure(mt, ru, jw);
#else
    (void)ru; (void)have_ru;
#endif
#if defined(__linux__)
    if (jw_cgroup(jw)) cgroup_io_measure(mt, jw->cgdir);
#else
    (void)jw;
#endif
}

/* Samples of a running job, about every sample_ms (at least 10), driven by the
 * executor's own wait loop: sampler_slice shortens a wait to the next sample, and
 * sampler_tick takes it when it is due. */
typedef struct { gptps_exec_meter *mt; uint64_t next; uint32_t iv; } sampler;

static void sampler_init(sampler *sm, gptps_exec_meter *mt)
{
    sm->mt = (mt && mt->sample_ms && mt->sample) ? mt : NULL;
    sm->iv = sm->mt ? (mt->sample_ms < 10u ? 10u : mt->sample_ms) : 0;
    sm->next = sm->mt ? gptps_hal_monotonic_ms() + sm->iv : 0;
}

static int sampler_slice(const sampler *sm, int slice)
{
    uint64_t now;
    if (!sm->mt) return slice;
    now = gptps_hal_monotonic_ms();
    if (now >= sm->next) return 0;
    return (sm->next - now < (uint64_t)slice) ? (int)(sm->next - now) : slice;
}

/* The job's memory now: its cgroup's on Linux in cgroup mode, else its main
 * process's - a program's only once it has exec'd, an OOP job's under its own method
 * (rusage_measure says why). Nothing where none of that can be read yet. */
static void sampler_tick(sampler *sm, job_watch *jw)
{
    gptps_measure cur[1];
    size_t n = 0;
    uint64_t now;
    if (!sm->mt) return;
    now = gptps_hal_monotonic_ms();
    if (now < sm->next) return;
    sm->next = now + sm->iv;
    report_poll(jw);
#if defined(__linux__)
    {
        char buf[256];
        if (jw_cgroup(jw)) {
            if (read_small(jw->cgdir, "memory.current", buf, sizeof buf) > 0) {
                cur[0].value = (uint64_t)strtoull(buf, NULL, 10);
                cur[0].method = "cgroup.job.resident";
                n = 1;
            }
        } else if (jw->cgdir && !jw->started && jw->fd >= 0) {
            /* not known yet whether the child is in its cgroup: no sample this time */
        } else if (jw->host_fork || jw_exec_done(jw)) {
            char dir[64], *end;
            long size, pages;
            snprintf(dir, sizeof dir, "/proc/%ld", (long)jw->pid);
            /* statm: "size resident shared ...", in pages. A process that has exited
             * and not been reaped yet reads all zeros: it has no memory left to
             * sample, so a size of 0 is no sample rather than a sample of 0. */
            if (read_small(dir, "statm", buf, sizeof buf) > 0) {
                size = strtol(buf, &end, 10);
                pages = (end != buf) ? strtol(end, NULL, 10) : -1;
                if (size > 0 && pages >= 0) {
                    cur[0].value = (uint64_t)pages * (uint64_t)sysconf(_SC_PAGESIZE);
                    cur[0].method = jw->host_fork ? "procfs.host_fork.resident" : "procfs.process.resident";
                    n = 1;
                }
            }
        }
    }
#elif defined(__APPLE__)
    {
        struct proc_taskinfo ti;
        if ((jw->host_fork || jw_exec_done(jw)) &&
            proc_pidinfo(jw->pid, PROC_PIDTASKINFO, 0, &ti, (int)sizeof ti) == (int)sizeof ti) {
            cur[0].value = (uint64_t)ti.pti_resident_size;
            cur[0].method = jw->host_fork ? "libproc.host_fork.resident" : "libproc.process.resident";
            n = 1;
        }
    }
#endif
    if (n) {
        cur[0].name = GPTPS_M_MEM_CURRENT;
        cur[0].unit = GPTPS_UNIT_BYTES; cur[0].kind = GPTPS_MEASURE_CURRENT; cur[0].flags = 0;
        sm->mt->sample(sm->mt, cur, n);
    }
}

/* Reap `pid` WITHOUT blocking in waitpid() - one that never returns would pin this
 * worker, the hang these executors promise never to have. Polls with WNOHANG in short
 * slices (1 ms, doubling to 100 ms: a child that is exiting is reaped at once, one
 * that runs on costs ~10 wake-ups a second), honouring the deadline and the cancel
 * flag - a gptps_cancel, a task removal and the shutdown grace all raise it - and
 * escalates to SIGKILL (unblockable, so the loop terminates).
 *  - `exit_grace_ms` (0 = none) is a limit of its own on top: an OOP child that has
 *    delivered its result and does not exit. A PROGRAM passes 0. Its stdout EOF only
 *    means it closed stdout - `exec >>job.log 2>&1` in a wrapper, a daemon-style
 *    program, a clean-up after fclose(stdout) - and it runs, as it would on Windows,
 *    until it exits, its deadline passes or it is cancelled. (Up to 1.9 it was killed
 *    2 s after the EOF and reported as a timeout nobody had set.)
 *  - `sc` (PROGRAM): stop the job's process group (stop_grace_ms), and keep reading
 *    its stderr meanwhile; NULL: SIGKILL the one process.
 *  - `sm` / `jw`: the job is still running, so it is still sampled.
 * `*reaped` reports whether *wstatus was actually filled in: a host that runs
 * `signal(SIGCHLD, SIG_IGN)` (or a wait-any reaper) auto-reaps our children, so
 * waitpid() fails with ECHILD and wstatus keeps its initialiser. WIFEXITED(0) is
 * then true with exit status 0 - i.e. the caller would read a FAILING program as a
 * success. Callers must refuse to interpret wstatus when *reaped is 0.
 * Returns GPTPS_OK if the child exited on its own, else why it had to be killed. */
static gptps_status reap_bounded(pid_t pid, int *wstatus, int *reaped, uint32_t exit_grace_ms,
                                 uint64_t deadline, const uint32_t *cancel,
                                 struct rusage *ru, int *have_ru, const stop_ctx *sc,
                                 sampler *sm, job_watch *jw)
{
    gptps_status why = GPTPS_OK;
    const uint64_t give_up = exit_grace_ms ? gptps_hal_monotonic_ms() + exit_grace_ms : 0;
    int nap = 1;
    *reaped = 0;
    for (;;) {
        uint64_t now;
        int slice;
        pid_t r = wait_child(pid, wstatus, WNOHANG, ru, have_ru);
        if (r == pid) { *reaped = 1; return why; }
        /* Not an error we can act on (the host already reaped it): keep returning
         * GPTPS_OK - both call sites map a non-OK return onto "we had to kill it",
         * which would turn every successful task into a spurious failure. */
        if (r < 0 && errno != EINTR) return why;
        now = gptps_hal_monotonic_ms();
        if (why == GPTPS_OK) {
            if (deadline && now >= deadline)                         why = GPTPS_E_TIMEOUT;
            else if (cancel && gptps_hal_load_acquire_u32(cancel))   why = GPTPS_E_CANCELLED;
            else if (give_up && now >= give_up)                      why = GPTPS_E_TIMEOUT;
            if (why != GPTPS_OK) {
                if (sc) stop_group(sc); else kill(pid, SIGKILL);
                nap = 1;                                   /* SIGKILLed: it goes at once */
                continue;
            }
            sampler_tick(sm, jw);
        }
        slice = nap;
        if (why == GPTPS_OK) {
            if (deadline && deadline - now < (uint64_t)slice) slice = (int)(deadline - now);
            if (give_up && give_up - now < (uint64_t)slice) slice = (int)(give_up - now);
            slice = sampler_slice(sm, slice);
        }
        if (sc && sc->et && sc->et->fd >= 0) {             /* a program past its stdout may still log */
            struct pollfd pf;
            pf.fd = sc->et->fd; pf.events = POLLIN; pf.revents = 0;
            if (poll(&pf, 1, slice) > 0) err_drain(sc->et);
        } else if (slice > 0) {
            nap_ms(slice);
        }
        nap = (nap >= 50) ? 100 : nap * 2;
    }
}

static int write_all(int fd, const void *buf, size_t n)
{
    const char *p = (const char *)buf; size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t n)
{
    char *p = (char *)buf; size_t off = 0;
    while (off < n) {
        ssize_t r = read(fd, p + off, n - off);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return -1; /* EOF before full record => child died early */
        off += (size_t)r;
    }
    return 0;
}

gptps_status gptps_oop_execute(const gptps_task_def *def, const void *payload, size_t plen,
                               gptps_exec_caps *caps, uint32_t timeout_s, const uint32_t *cancel,
                               void **out_result, size_t *out_len, gptps_exec_meter *meter)
{
    const uint64_t mem_cap = caps->mem;
    const pid_t oop_host = getpid();   /* ABI 2.8: GPTPS_TASK_DIE_WITH_HOST */
    int p[2], rp[2];
    pid_t pid;
#if defined(__linux__)
    char *cgdir = cgroup_create(caps);
#endif

    *out_result = NULL; *out_len = 0;
    /* Both ends above fd 2. A host that daemonised - closed its stdin and stdout, a
     * standard step - gets them back from pipe() as fds 0 and 1, and the child's end
     * was then the task's own stdout: whatever the task printed went into the result
     * record ahead of it, the parent read that text as the record's header, and the
     * task failed with GPTPS_E_IO. (The PROGRAM child moves its own ends off 0-2,
     * before its dup2s.) */
    if (exec_pipe(p, 1) != 0) {
#if defined(__linux__)
        cgroup_destroy(cgdir, 0);
#endif
        return GPTPS_E_IO;
    }
    if (exec_pipe(rp, 1) != 0) {   /* the child's report: above fd 2 for the same reason */
        exec_close(p[0]); exec_close(p[1]);
#if defined(__linux__)
        cgroup_destroy(cgdir, 0);
#endif
        return GPTPS_E_IO;
    }

    {
        int keep[4];
        keep[0] = p[0]; keep[1] = p[1]; keep[2] = rp[0]; keep[3] = rp[1];
        pid = exec_fork_sweep(keep, 4);   /* keep our own ends; shed every other executor's */
    }
    if (pid < 0) {
        exec_close(p[0]); exec_close(p[1]); exec_close(rp[0]); exec_close(rp[1]);
#if defined(__linux__)
        cgroup_destroy(cgdir, 0);
#endif
        return GPTPS_E_IO;
    }

    if (pid == 0) {
        /* ---- CHILD ---- */
        void *res = NULL; size_t rlen = 0;
        int32_t st32; uint64_t len64;
        gptps_status st;
        int joined = 0;
        signal(SIGPIPE, SIG_IGN);
        close(p[0]); close(rp[0]);
        if (def->flags & GPTPS_TASK_DIE_WITH_HOST) die_with_host(oop_host);
#if defined(__linux__)
        if (cgdir && cgroup_self_join(cgdir) == 0) joined = 1; /* accurate RSS cap */
#endif
        if (!joined || !(caps->applied & GPTPS_CAP_MEM_CG))
            apply_as_cap(mem_cap);                             /* coarse fallback */
        report_send(rp[1], REPORT_STARTED, joined, GPTPS_HWM_UNKNOWN);
        close(rp[1]);                                          /* nothing more to report */
        if (def->child_setup) def->child_setup(def->user_data); /* host hardening hook */
        st = gptps_run_capture_item(def, payload, plen, caps->handle, caps->tag, &res, &rlen);
        st32 = (int32_t)st;
        /* Never let a child declare more than the parent will accept - the parent
         * rejects an oversize record, so sending it would just desynchronise. */
        len64 = (rlen > GPTPS_EXEC_RESULT_CAP) ? 0 : (uint64_t)rlen;
        if (rlen > GPTPS_EXEC_RESULT_CAP) st32 = (int32_t)GPTPS_E_IO;
        /* Stop at the first write that fails. Nothing makes the write after a failed
         * one fail too - a pipe write fails with ENOMEM when no page can be had for
         * the buffer, and the next may find one - and the record has nothing to
         * resync on: had the length gone missing and the payload still followed, the
         * parent would read the payload's first 8 bytes AS the length, and a payload
         * that starts with a small number parses as a whole record - a FINISHED with
         * the wrong bytes. Cut short, it is a torn record the parent rejects. */
        if (write_all(p[1], &st32, sizeof st32) == 0 &&
            write_all(p[1], &len64, sizeof len64) == 0 && len64)
            (void)write_all(p[1], res, (size_t)len64);
        /* Deliberately no free() and no allocator call on this path: we are in a
         * forked child of a threaded process, so a host allocator installed via
         * gptps_set_allocator may hold a mutex locked by a thread that did not
         * survive the fork. _exit() reclaims everything. */
        close(p[1]);
        _exit(0);
    }

    /* ---- PARENT ---- */
    {
        struct pollfd pfd;
        int killed = 0, pr, wstatus = 0, reaped = 0;
        int32_t st32 = (int32_t)GPTPS_E_TASK;
        uint64_t len64 = 0;
        void *res = NULL;
        gptps_status eff;
        gptps_status kill_st = GPTPS_E_TIMEOUT;   /* why we killed the child, if we did */
        uint64_t deadline = timeout_s ? gptps_hal_monotonic_ms() + (uint64_t)timeout_s * 1000u : 0;
        struct rusage ru;                          /* the child's, from wait4 */
        int have_ru = 0;
        sampler sm;
        job_watch jw;
        memset(&jw, 0, sizeof jw);
        jw.pid = pid; jw.host_fork = 1; jw.fd = rp[0];
#if defined(__linux__)
        jw.cgdir = cgdir;
        jw.cpu_capped = (caps->applied & GPTPS_CAP_CPU) != 0;
#endif
        memset(&ru, 0, sizeof ru);
        sampler_init(&sm, meter);

        exec_close(p[1]); exec_close(rp[1]);
        (void)fcntl(rp[0], F_SETFL, fcntl(rp[0], F_GETFL) | O_NONBLOCK);
        pfd.fd = p[0]; pfd.events = POLLIN; pfd.revents = 0;

        /* Wait for the child's result in bounded slices so a raised cancel flag (a
         * gptps_cancel / shutdown / task removal) OR the deadline hard-kills the child
         * instead of blocking this worker forever - including when timeout_s==0. */
        for (;;) {
            int slice = 200;
            sampler_tick(&sm, &jw);                /* a sample, when one is due */
            if (deadline) {
                uint64_t now = gptps_hal_monotonic_ms();
                if (now >= deadline) { kill(pid, SIGKILL); killed = 1; kill_st = GPTPS_E_TIMEOUT; break; }
                if (deadline - now < (uint64_t)slice) slice = (int)(deadline - now);
            }
            slice = sampler_slice(&sm, slice);
            pr = poll(&pfd, 1, slice);
            /* An explicit gptps_cancel / shutdown / task removal is NOT a deadline
             * breach - report the two apart so an operator can tell which happened. */
            if (cancel && gptps_hal_load_acquire_u32(cancel)) { kill(pid, SIGKILL); killed = 1; kill_st = GPTPS_E_CANCELLED; break; }
            /* a genuine poll error must kill (killed=1 skips the blocking read_all below,
             * which would otherwise hang this worker on a still-live child). */
            if (pr < 0) { if (errno == EINTR) continue; kill(pid, SIGKILL); killed = 1; kill_st = GPTPS_E_IO; break; }
            if (pr == 0) continue;                            /* slice elapsed: re-check */
            break;                                            /* readable: read the record */
        }

        if (!killed) {
            if (read_all(p[0], &st32, sizeof st32) == 0 &&
                read_all(p[0], &len64, sizeof len64) == 0) {
                if (len64 > (uint64_t)GPTPS_EXEC_RESULT_CAP) {
                    /* Torn or corrupted record. Do not allocate what it asks for and
                     * do not trust the rest of the stream (on 32-bit, (size_t)len64
                     * would truncate and desynchronise the read). */
                    len64 = 0; st32 = (int32_t)GPTPS_E_IO;
                } else if (len64) {
                    res = gptps_malloc((size_t)len64);
                    if (!res || read_all(p[0], res, (size_t)len64) != 0) {
                        gptps_free(res); res = NULL; len64 = 0; st32 = (int32_t)GPTPS_E_IO;
                    }
                }
            } else {
                st32 = (int32_t)GPTPS_E_TASK; /* child died before writing a record */
            }
        }
        exec_close(p[0]);
        if (killed) {
            while (wait_child(pid, &wstatus, 0, &ru, &have_ru) < 0 && errno == EINTR) { /* SIGKILLed: bounded */ }
        } else {
            /* The child owes us nothing more, but it has not necessarily exited. */
            gptps_status why = reap_bounded(pid, &wstatus, &reaped, GPTPS_EXEC_EXIT_GRACE_MS,
                                            deadline, cancel, &ru, &have_ru, NULL, &sm, &jw);
            if (why != GPTPS_OK) { killed = 1; kill_st = why; }
        }

        if (killed) {
            eff = kill_st;
        } else if (reaped && WIFSIGNALED(wstatus)) {
            /* `reaped` gate: with an unreapable child wstatus is untouched, so the
             * signal-death inference would be a guess. Fall through to st32, which
             * the child reported over the pipe and is already authoritative. */
            gptps_free(res); res = NULL; len64 = 0;   /* crash / OOM-kill */
            eff = GPTPS_E_TASK;
#if defined(__linux__)
            if (cgdir && cgroup_oom_killed(cgdir)) eff = GPTPS_E_NOMEM; /* exceeded the memory cap */
#endif
        } else {
            eff = (gptps_status)st32;
        }
        report_poll(&jw);                          /* the child is gone: all of it */
        if (jw.fd >= 0) exec_close(jw.fd);         /* a write end lives on elsewhere */
        if (jw.failed && eff == GPTPS_OK) {        /* our own pipe failed us */
            gptps_free(res); res = NULL; len64 = 0; eff = GPTPS_E_IO;
        }
        meter_finish(meter, &jw, &ru, have_ru);   /* before the cgroup goes */
        /* A child that said it could not join its cgroup ran under none of its caps. One
         * that never said (killed before it could) keeps what the cgroup held: the
         * caps were not refused, so there is nothing to warn about. */
        if (jw.started && !jw.joined) caps->applied = 0;
        if ((def->flags & GPTPS_TASK_DIE_WITH_HOST) && die_with_host_supported()) caps->applied |= GPTPS_CAP_DIE;
#if defined(__linux__)
        cgroup_destroy(cgdir, killed);
#endif
        *out_result = res; *out_len = (size_t)len64;
        return eff;
    }
}

#define GPTPS_PROG_RESULT_CAP GPTPS_EXEC_RESULT_CAP /* max captured stdout */

/* length of the name in "NAME=value" (or of a bare "NAME") */
static size_t env_name_len(const char *s) { const char *q = strchr(s, '='); return q ? (size_t)(q - s) : strlen(s); }

/* The program's environment (ABI 2.7 gptps_task_def.env): the host's, with each
 * "NAME=value" replacing or adding NAME and each bare "NAME" removing it. Built in the
 * PARENT - the child may not allocate - as an array of pointers into the host's
 * environment and def->env, both of which outlive the fork; NULL when out of memory. */
static char **env_merge(const char *const *over)
{
    char **host = gptps_environ, **out;
    size_t nh = 0, no = 0, n = 0, i, j;
    while (host && host[nh]) ++nh;
    while (over[no]) ++no;
    out = (char **)gptps_calloc(nh + no + 1, sizeof *out);
    if (!out) return NULL;
    for (i = 0; i < nh; ++i) {
        size_t L = env_name_len(host[i]);
        int replaced = 0;
        for (j = 0; j < no && !replaced; ++j)
            replaced = env_name_len(over[j]) == L && strncmp(over[j], host[i], L) == 0;
        if (!replaced) out[n++] = host[i];
    }
    for (j = 0; j < no; ++j) {
        size_t k, L = env_name_len(over[j]);
        int later = 0;          /* the last entry for a name wins, as setenv twice would */
        if (!strchr(over[j], '=')) continue;               /* a removal */
        for (k = j + 1; k < no && !later; ++k)
            later = env_name_len(over[k]) == L && strncmp(over[k], over[j], L) == 0;
        if (!later) out[n++] = (char *)over[j];
    }
    out[n] = NULL;
    return out;
}

/* errno as text, thread-safely: glibc's GNU strerror_r returns its string, the XSI one
 * (musl, the BSDs, macOS) fills the buffer */
static void os_errtext(int err, char *buf, size_t n)
{
    if (!n) return;
    buf[0] = 0;
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
    {
        const char *m = strerror_r(err, buf, n);
        if (m && m != buf) { strncpy(buf, m, n - 1); buf[n - 1] = 0; }
    }
#else
    if (strerror_r(err, buf, n) != 0) snprintf(buf, n, "error %d", err);
#endif
}

/* async-signal-safe: a line on the child's stderr before it gives up */
static void child_say(const char *what, const char *arg)
{
    ssize_t w;
    w = write(STDERR_FILENO, "gptps: ", 7);
    w = write(STDERR_FILENO, what, strlen(what));
    if (arg) w = write(STDERR_FILENO, arg, strlen(arg));
    w = write(STDERR_FILENO, "\n", 1);
    (void)w;
}

gptps_status gptps_program_execute(const gptps_task_def *def, const void *payload, size_t plen,
                                   gptps_exec_caps *caps, uint32_t timeout_s, const uint32_t *cancel,
                                   void **out_result, size_t *out_len, gptps_exec_meter *meter)
{
    const uint64_t mem_cap = caps->mem;
    const char *const *argv = def ? def->argv : NULL;
    char **envm = NULL;          /* ABI 2.7: the merged environment, when def->env is set */
    const pid_t host_pid = getpid();
    const int die = (def->flags & GPTPS_TASK_DIE_WITH_HOST) != 0;
    int inp[2], outp[2], rp[2];
    int errp[2] = { -1, -1 };    /* ABI 2.7: the program's stderr, when its tail is kept */
    int life[2] = { -1, -1 };    /* ABI 2.8 DIE_WITH_HOST: the watcher's pipe (sentinel_run) */
    pid_t spid = -1;             /* ... and the watcher */
    err_tail et;
    pid_t pid;
#if defined(__linux__)
    char *cgdir = cgroup_create(caps);
#endif

    *out_result = NULL; *out_len = 0;
    if (!argv || !argv[0]) {
#if defined(__linux__)
        cgroup_destroy(cgdir, 0);
#endif
        return GPTPS_E_INVAL;
    }
    if (exec_pipe(inp, 0) != 0) {
#if defined(__linux__)
        cgroup_destroy(cgdir, 0);
#endif
        return GPTPS_E_IO;
    }
    if (exec_pipe(outp, 0) != 0) {
        exec_close(inp[0]); exec_close(inp[1]);
#if defined(__linux__)
        cgroup_destroy(cgdir, 0);
#endif
        return GPTPS_E_IO;
    }
    /* The child's report, above fd 2: its ends are not among those the child hoists
     * before its dup2s, and close-on-exec takes the write end away at exec. */
    if (exec_pipe(rp, 1) != 0) {
        exec_close(inp[0]); exec_close(inp[1]); exec_close(outp[0]); exec_close(outp[1]);
#if defined(__linux__)
        cgroup_destroy(cgdir, 0);
#endif
        return GPTPS_E_IO;
    }

    memset(&et, 0, sizeof et); et.fd = -1;
    if (meter && meter->err_cap) {
        et.cap = meter->err_cap;
        et.buf = (char *)gptps_malloc(et.cap);
        if (!et.buf || exec_pipe(errp, 0) != 0) {
            gptps_status why = et.buf ? GPTPS_E_IO : GPTPS_E_NOMEM;
            gptps_free(et.buf);
            exec_close(inp[0]); exec_close(inp[1]); exec_close(outp[0]); exec_close(outp[1]);
            exec_close(rp[0]); exec_close(rp[1]);
#if defined(__linux__)
            cgroup_destroy(cgdir, 0);
#endif
            return why;
        }
    }
    if (def->env && !(envm = env_merge(def->env))) {
        gptps_free(et.buf);
        if (errp[0] >= 0) { exec_close(errp[0]); exec_close(errp[1]); }
        exec_close(inp[0]); exec_close(inp[1]); exec_close(outp[0]); exec_close(outp[1]);
        exec_close(rp[0]); exec_close(rp[1]);
#if defined(__linux__)
        cgroup_destroy(cgdir, 0);
#endif
        return GPTPS_E_NOMEM;
    }

    /* ABI 2.8 DIE_WITH_HOST: the watcher first, so a job is never started without
     * one. A watcher that cannot be had fails the attempt as a pipe that cannot be
     * had does: the host asked that no job outlive it. */
    if (die) {
        if (exec_pipe(life, 1) == 0) {
            int keep[1];
            keep[0] = life[0];
            spid = exec_fork_sweep(keep, 1);
#if defined(__linux__)
            if (spid == 0) sentinel_run(life[0], cgdir);
#else
            if (spid == 0) sentinel_run(life[0], NULL);
#endif
            exec_close(life[0]); life[0] = -1;
            if (spid < 0) { exec_close(life[1]); life[1] = -1; }
        }
        if (spid < 0) {
            gptps_free(et.buf); gptps_free(envm);
            if (errp[0] >= 0) { exec_close(errp[0]); exec_close(errp[1]); }
            exec_close(inp[0]); exec_close(inp[1]); exec_close(outp[0]); exec_close(outp[1]);
            exec_close(rp[0]); exec_close(rp[1]);
#if defined(__linux__)
            cgroup_destroy(cgdir, 0);
#endif
            return GPTPS_E_IO;
        }
    }

    {
        int keep[9], nk = 6;
        keep[0] = inp[0]; keep[1] = inp[1]; keep[2] = outp[0]; keep[3] = outp[1];
        keep[4] = rp[0]; keep[5] = rp[1];
        if (errp[0] >= 0) { keep[6] = errp[0]; keep[7] = errp[1]; nk = 8; }
        if (life[1] >= 0) keep[nk++] = life[1];   /* the leader tells the watcher its group */
        pid = exec_fork_sweep(keep, nk);
    }
    if (pid != 0) gptps_free(envm);   /* the parent's copy; the child has its own */
    if (pid < 0) {
        (void)sentinel_end(spid, life[1]); /* EOF before a group: it just goes */
        gptps_free(et.buf);
        if (errp[0] >= 0) { exec_close(errp[0]); exec_close(errp[1]); }
        exec_close(inp[0]); exec_close(inp[1]); exec_close(outp[0]); exec_close(outp[1]);
        exec_close(rp[0]); exec_close(rp[1]);
#if defined(__linux__)
        cgroup_destroy(cgdir, 0);
#endif
        return GPTPS_E_IO;
    }

    if (pid == 0) {
        /* ---- CHILD: wire stdin/stdout to the pipes, cap memory, exec ---- */
        int joined = 0;
        int i, nends = 4, *ends[6];
        /* Hoist EVERY pipe end above fd 2 first. A host that daemonised (closed its
         * stdin, a standard step) leaves fd 0 free, so pipe() hands back inp[0]==0:
         * dup2(inp[0], 0) is then a no-op that does not even clear FD_CLOEXEC, and
         * the close() below shuts fd 0 outright - the program execs with no stdin
         * and the payload is silently dropped. With 0 and 1 both free it is worse:
         * inp=={0,1}, so close(inp[1]) closes the stdout we just dup2'd onto fd 1.
         * Any of the four ends can alias, hence all four; closing the low original
         * keeps it from aliasing a dup2 target below. */
        ends[0] = &inp[0]; ends[1] = &inp[1]; ends[2] = &outp[0]; ends[3] = &outp[1];
        if (errp[0] >= 0) { ends[4] = &errp[0]; ends[5] = &errp[1]; nends = 6; }
        for (i = 0; i < nends; ++i) {
            if (*ends[i] < 3) {
                int n = fcntl(*ends[i], F_DUPFD, 3);  /* the copy is closed below, so
                                                       * plain F_DUPFD is enough and
                                                       * stays POSIX.1-2001-portable */
                if (n < 0) { report_fail(rp[1], GPTPS_START_SETUP, errno); _exit(127); }
                close(*ends[i]);
                *ends[i] = n;
            }
        }
        if (dup2(inp[0], STDIN_FILENO) < 0 || dup2(outp[1], STDOUT_FILENO) < 0) {
            report_fail(rp[1], GPTPS_START_SETUP, errno); _exit(127);
        }
        if (errp[0] >= 0) {
            if (dup2(errp[1], STDERR_FILENO) < 0) { report_fail(rp[1], GPTPS_START_SETUP, errno); _exit(127); }
            close(errp[0]); close(errp[1]);
        }
        close(inp[0]); close(inp[1]); close(outp[0]); close(outp[1]); close(rp[0]);
        setpgid(0, 0); /* own process group: a timeout kill takes down the program AND its children */
        if (life[1] >= 0) {
            /* DIE_WITH_HOST: the watcher learns the group from us, before anything
             * runs. SIGPIPE ignored for this one write - a watcher that is gone is
             * an EPIPE we report, not a death by signal; child_signals_default puts
             * it back, and an ignored signal leaves nothing pending. */
            struct sigaction ign;
            int32_t pg = (int32_t)getpid();
            memset(&ign, 0, sizeof ign);
            ign.sa_handler = SIG_IGN;
            sigemptyset(&ign.sa_mask);
            (void)sigaction(SIGPIPE, &ign, NULL);
            if (write_all(life[1], &pg, sizeof pg) != 0) { report_fail(rp[1], GPTPS_START_SETUP, errno); _exit(127); }
            close(life[1]);   /* only the host's end holds the pipe open now */
        }
        child_signals_default();   /* not the worker thread's blocked / ignored signals */
        if (die) die_with_host(host_pid);
#if defined(__linux__)
        if (cgdir && cgroup_self_join(cgdir) == 0) joined = 1; /* accurate RSS cap before exec */
#endif
        if (!joined || !(caps->applied & GPTPS_CAP_MEM_CG))
            apply_as_cap(mem_cap);                             /* coarse fallback */
        report_send(rp[1], REPORT_STARTED, joined, GPTPS_HWM_UNKNOWN);
        /* ABI 2.7: where it starts and what it sees - before the host's hook, so the
         * hook can still change either */
        if (def->work_dir && chdir(def->work_dir) != 0) {
            int er = errno;
            report_fail(rp[1], GPTPS_START_WORKDIR, er);
            child_say("cannot enter work_dir ", def->work_dir);
            _exit(127);
        }
        if (envm) gptps_environ = envm;   /* execvp passes, and PATH-resolves from, environ */
        if (def->child_setup) def->child_setup(def->user_data); /* host hardening hook (seccomp/drop-privs/...) */
#if defined(__linux__)
        report_send(rp[1], REPORT_EXEC, joined, self_hwm_kb()); /* the last thing before exec */
#else
        report_send(rp[1], REPORT_EXEC, joined, GPTPS_HWM_UNKNOWN);
#endif
        execvp(argv[0], (char *const *)argv); /* PATH-resolves a bare name (e.g. "wasmtime") */
        {   /* exec failed: say so, for the parent and for whoever reads stderr */
            int er = errno;
            report_fail(rp[1], GPTPS_START_EXEC, er);
            child_say("cannot start ", argv[0]);
            _exit(127);
        }
    }

    /* ---- PARENT: pump payload->stdin and stdout->buf CONCURRENTLY, up to the
     * deadline / until cancelled. A single poll loop over both pipes is what avoids
     * the deadlock the old "write all of stdin, THEN read stdout" had: a streaming
     * child that emits output while still reading a large input would fill its stdout
     * pipe (parent not yet reading) while the parent blocked filling its stdin pipe. */
    {
        gptps_status eff = GPTPS_OK;
        int killed = 0, oversize = 0, nomem = 0, wstatus = 0, reaped = 0;
        gptps_status kill_st = GPTPS_E_TIMEOUT;   /* why we killed the child, if we did */
        char *buf = NULL; size_t cap = 0, len = 0;
        const char *wp = (const char *)payload;   /* unwritten payload cursor */
        size_t wleft = plen;
        int in_open = 1;                           /* inp[1] still open for writing */
        uint64_t deadline = timeout_s ? gptps_hal_monotonic_ms() + (uint64_t)timeout_s * 1000u : 0;
        struct rusage ru;                          /* the child's, from wait4 */
        int have_ru = 0;
        sampler sm;
        job_watch jw;
#if !defined(F_SETNOSIGPIPE)
        sigset_t sp_old; int sp_masked = 0;
#endif
        memset(&jw, 0, sizeof jw);
        jw.pid = pid; jw.fd = rp[0];
#if defined(__linux__)
        jw.cgdir = cgdir;
        jw.cpu_capped = (caps->applied & GPTPS_CAP_CPU) != 0;
#endif
        memset(&ru, 0, sizeof ru);
        sampler_init(&sm, meter);

        exec_close(inp[0]); exec_close(outp[1]); exec_close(rp[1]);
        (void)fcntl(rp[0], F_SETFL, fcntl(rp[0], F_GETFL) | O_NONBLOCK);
        if (errp[0] >= 0) {
            exec_close(errp[1]);
            et.fd = errp[0];
            (void)fcntl(et.fd, F_SETFL, fcntl(et.fd, F_GETFL) | O_NONBLOCK);
        }
        setpgid(pid, pid);                         /* idempotent with the child: race-free group setup */
        /* The watcher learns the job's group from the leader (sentinel_run): the
         * host never writes to it, so a watcher that is gone cannot SIGPIPE us. */
        /* A write to the child's closed stdin must EPIPE, not kill us - but suppress
         * SIGPIPE WITHOUT mutating the host's process-wide disposition: per-fd on
         * macOS/BSD (F_SETNOSIGPIPE), else per-THREAD (block SIGPIPE now; drain any it
         * leaves pending and restore after the pump - see below). */
#if defined(F_SETNOSIGPIPE)
        (void)fcntl(inp[1], F_SETNOSIGPIPE, 1);
#else
        {
            sigset_t sp; sigemptyset(&sp); sigaddset(&sp, SIGPIPE);
            sp_masked = (pthread_sigmask(SIG_BLOCK, &sp, &sp_old) == 0);
        }
#endif
        /* non-blocking stdin so a POLLOUT-guarded write never stalls the read side */
        (void)fcntl(inp[1], F_SETFL, fcntl(inp[1], F_GETFL) | O_NONBLOCK);
        if (!wleft) { exec_close(inp[1]); in_open = 0; } /* no payload: EOF the child's stdin now */

        for (;;) {
            struct pollfd pfd[3]; int nfd = 0, oidx, iidx = -1, eidx = -1, pr; int slice = 200;

            oidx = nfd; pfd[nfd].fd = outp[0]; pfd[nfd].events = POLLIN;  pfd[nfd].revents = 0; nfd++;
            if (in_open) { iidx = nfd; pfd[nfd].fd = inp[1]; pfd[nfd].events = POLLOUT; pfd[nfd].revents = 0; nfd++; }
            if (et.fd >= 0) { eidx = nfd; pfd[nfd].fd = et.fd; pfd[nfd].events = POLLIN; pfd[nfd].revents = 0; nfd++; }

            /* Every pass, not only on an idle slice: a program that writes all the
             * time would otherwise never be sampled. */
            sampler_tick(&sm, &jw);
            if (deadline) {
                uint64_t now = gptps_hal_monotonic_ms();
                if (now >= deadline) { killed = 1; kill_st = GPTPS_E_TIMEOUT; break; }
                if (deadline - now < (uint64_t)slice) slice = (int)(deadline - now);
            }
            slice = sampler_slice(&sm, slice);
            pr = poll(pfd, (nfds_t)nfd, slice);
            /* An explicit gptps_cancel / shutdown / task removal is NOT a deadline
             * breach - report the two apart so an operator can tell which happened. */
            if (cancel && gptps_hal_load_acquire_u32(cancel)) { killed = 1; kill_st = GPTPS_E_CANCELLED; break; }
            /* a genuine poll error (e.g. ENOMEM) must still kill the child, or the
             * blocking waitpid below would hang this worker on a still-live child -
             * the very thing this executor promises never to do. */
            if (pr < 0) { if (errno == EINTR) continue; killed = 1; kill_st = GPTPS_E_IO; kill(-pid, SIGKILL); break; }
            if (pr == 0) continue;                 /* slice elapsed: re-check deadline/cancel */
            if (eidx >= 0 && (pfd[eidx].revents & (POLLIN | POLLHUP | POLLERR))) err_drain(&et);

            /* drain stdout */
            if (pfd[oidx].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t r;
                char probe;                        /* where a byte past the cap lands */
                int full = 0;                      /* the buffer is at the cap */
                if (len == cap) {
                    size_t ncap = cap ? cap * 2 : 65536;
                    char *nb;
                    if (ncap > GPTPS_PROG_RESULT_CAP) ncap = GPTPS_PROG_RESULT_CAP;
                    full = (ncap == cap);
                    if (!full) {
                        nb = (char *)gptps_realloc(buf, ncap);
                        if (!nb) { nomem = 1; kill(-pid, SIGKILL); break; }
                        buf = nb; cap = ncap;
                    }
                }
                /* At the cap, read one byte into `probe`: EOF there is a result of
                 * exactly the cap, which is allowed (the OOP executor takes one too),
                 * and only a byte past it is oversize. Refusing as soon as the buffer
                 * filled turned a result of exactly 16 MiB into GPTPS_E_IO. */
                r = full ? read(outp[0], &probe, 1) : read(outp[0], buf + len, cap - len);
                if (r > 0 && full) { oversize = 1; kill(-pid, SIGKILL); break; } /* >16 MiB */
                else if (r > 0) len += (size_t)r;
                else if (r == 0) break;            /* stdout EOF: child is done */
                else if (errno != EINTR && errno != EAGAIN) { killed = 1; kill_st = GPTPS_E_IO; kill(-pid, SIGKILL); break; } /* I/O error: kill so waitpid can't hang */
            }
            /* feed stdin */
            if (in_open && (pfd[iidx].revents & (POLLOUT | POLLERR | POLLHUP))) {
                if (pfd[iidx].revents & (POLLERR | POLLHUP)) {   /* child closed its stdin */
                    exec_close(inp[1]); in_open = 0;
                } else {
                    ssize_t w = write(inp[1], wp, wleft);
                    if (w > 0) { wp += w; wleft -= (size_t)w; if (!wleft) { exec_close(inp[1]); in_open = 0; } }
                    else if (w < 0 && errno == EPIPE) { exec_close(inp[1]); in_open = 0; } /* child closed its stdin */
                    /* Any other error (ENOMEM: no page for the pipe buffer) means the payload
                     * cannot be delivered. Closing stdin as for EPIPE would hand the program
                     * a truncated payload as if it were all of it, and a program that exits 0
                     * on that is a FINISHED with the wrong result. Fail it, as a read error does. */
                    else if (w < 0 && errno != EINTR && errno != EAGAIN) { killed = 1; kill_st = GPTPS_E_IO; kill(-pid, SIGKILL); break; }
                }
            }
        }
        /* A stop GPTPS decided (deadline, cancel): the job gets its grace now, with its
         * stdin at EOF and every pipe it writes to still read, so cleaning up cannot
         * block on us. Our own I/O failures and the caps stop it at once, above. */
        if (in_open) { exec_close(inp[1]); in_open = 0; }
        if (killed && (kill_st == GPTPS_E_TIMEOUT || kill_st == GPTPS_E_CANCELLED)) {
            stop_ctx sc;
            sc.pid = pid; sc.grace_ms = caps->stop_grace_ms; sc.et = &et; sc.out_fd = outp[0];
            stop_group(&sc);
        }
        exec_close(outp[0]);
#if !defined(F_SETNOSIGPIPE)
        if (sp_masked) {
            /* consume a SIGPIPE our blocked writes may have left pending (else it
             * would fire on restore), then restore this thread's original mask. */
            struct timespec z; sigset_t sp;
            z.tv_sec = 0; z.tv_nsec = 0;
            sigemptyset(&sp); sigaddset(&sp, SIGPIPE);
            while (sigtimedwait(&sp, NULL, &z) >= 0) { }
            pthread_sigmask(SIG_SETMASK, &sp_old, NULL);
        }
#endif
        if (killed || oversize || nomem) {
            while (wait_child(pid, &wstatus, 0, &ru, &have_ru) < 0 && errno == EINTR) { /* SIGKILLed: bounded */ }
        } else {
            /* Loop exited on stdout EOF - which says the program closed its stdout, NOT
             * that it exited: `exec >>job.log 2>&1` does that and runs for an hour. It
             * runs on until it exits, its deadline passes or it is cancelled (shutdown
             * and task removal raise the flag too), never in an unbounded waitpid(). */
            stop_ctx sc;
            gptps_status why;
            sc.pid = pid; sc.grace_ms = caps->stop_grace_ms; sc.et = &et; sc.out_fd = -1;   /* stdout is at EOF */
            why = reap_bounded(pid, &wstatus, &reaped, 0, deadline, cancel, &ru, &have_ru, &sc, &sm, &jw);
            if (why != GPTPS_OK) { killed = 1; kill_st = why; }
        }

        if (killed)                  eff = kill_st;
        else if (oversize)           eff = GPTPS_E_IO;
        else if (nomem)              eff = GPTPS_E_NOMEM;
        /* Someone else reaped the child (host ignores SIGCHLD, or runs a wait-any
         * reaper), so wstatus is untouched and WIFEXITED(0)/WEXITSTATUS(0) would
         * report every FAILING program as a success. An unknowable exit status is
         * a task error - that keeps retries, failure policy and dead-lettering
         * working instead of silently inverting the "non-zero => E_TASK" contract. */
        else if (!reaped)            eff = GPTPS_E_TASK;
        else if (WIFEXITED(wstatus)) eff = (WEXITSTATUS(wstatus) == 0) ? GPTPS_OK : GPTPS_E_TASK;
        else                         eff = GPTPS_E_TASK; /* killed by a signal */
#if defined(__linux__)
        if (cgdir && eff != GPTPS_OK && eff != GPTPS_E_TIMEOUT && cgroup_oom_killed(cgdir))
            eff = GPTPS_E_NOMEM;     /* exceeded the memory cap */
#endif
        /* the engine says why, once - when the cap is why the attempt failed */
        if (oversize && !killed && eff == GPTPS_E_IO) caps->out_capped = GPTPS_PROG_RESULT_CAP;
        err_drain(&et);                            /* what it wrote last; a grandchild may hold the pipe */
        if (et.fd >= 0) { exec_close(et.fd); et.fd = -1; }
        if (meter && et.len) { meter->err = et.buf; meter->err_len = et.len; }
        else gptps_free(et.buf);
        report_poll(&jw);                          /* the child is gone: all of it */
        if (jw.fd >= 0) exec_close(jw.fd);         /* a write end lives on elsewhere */
        if (jw.failed && eff == GPTPS_OK) eff = GPTPS_E_IO;   /* our own pipe failed us */
        /* ABI 2.7: how it ended, when it ended on its own (GPTPS killed it otherwise,
         * and the status says why) */
        if (jw.start_what) {                        /* ABI 2.8: it never started */
            gptps_meter_put(meter, GPTPS_M_START_ERROR, (uint64_t)jw.start_err, GPTPS_UNIT_CODE,
                            GPTPS_MEASURE_CURRENT,
                            jw.start_what == GPTPS_START_WORKDIR ? "posix.chdir" :
                            jw.start_what == GPTPS_START_EXEC ? "posix.exec" : "posix.setup");
            caps->start_what = jw.start_what;
            caps->start_err = jw.start_err;
            os_errtext(jw.start_err, caps->start_msg, sizeof caps->start_msg);
        } else if (reaped && !killed && !oversize && !nomem) {
            if (WIFEXITED(wstatus))
                gptps_meter_put(meter, GPTPS_M_EXIT_CODE, (uint64_t)WEXITSTATUS(wstatus),
                                GPTPS_UNIT_CODE, GPTPS_MEASURE_CURRENT, "posix.wait");
            else if (WIFSIGNALED(wstatus))
                gptps_meter_put(meter, GPTPS_M_EXIT_SIGNAL, (uint64_t)WTERMSIG(wstatus),
                                GPTPS_UNIT_CODE, GPTPS_MEASURE_CURRENT, "posix.wait");
        }
        meter_finish(meter, &jw, &ru, have_ru);   /* before the cgroup goes */
        /* A child that said it could not join its cgroup ran under none of its caps. One
         * that never said (killed before it could) keeps what the cgroup held: the
         * caps were not refused, so there is nothing to warn about. */
        if (jw.started && !jw.joined) caps->applied = 0;
        /* POSIX always has SIGTERM, and the program gets it unblocked (child_signals_default) */
        if (caps->stop_grace_ms) caps->applied |= GPTPS_CAP_GRACE;
        /* the watcher held the whole job - unless it went first, which is said once */
        if (sentinel_end(spid, life[1]) && die) caps->applied |= GPTPS_CAP_DIE;
#if defined(__linux__)
        cgroup_destroy(cgdir, killed || oversize || nomem);
#endif

        if (eff == GPTPS_OK) { *out_result = buf; *out_len = len; }
        else gptps_free(buf);
        return eff;
    }
}

#else
/* The POSIX executor compiles to nothing on Windows (exec_win.c is used). ISO C forbids an empty
 * translation unit (-pedantic), so one file-scope typedef keeps this one non-empty: a
 * typedef has no linkage and emits no code or symbol. */
typedef int gptps_exec_posix_not_this_platform;
#endif /* !_WIN32 */
