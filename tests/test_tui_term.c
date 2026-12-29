/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_tui_term (1.16.0) - the live dashboard on a real (pseudo) terminal, and what it
 * leaves the terminal as. POSIX only. Each case runs gptps_tui_run in a child whose
 * stdin / stdout / stderr are the slave side of a pty, and drives it from the master:
 *
 *   1) quit with 'q': the first frame enters the alternate screen, quitting leaves it,
 *      and the terminal's modes are what they were;
 *   2) Ctrl-C (the byte, so the terminal's line discipline sends SIGINT) and 3) SIGTERM:
 *      the process still ends by that signal, and first gives the terminal back;
 *   4) a host with its own SIGINT handler: the handler runs, and gptps_tui_run returns;
 *   5) Ctrl-Z under job control (a middle process plays the shell: the dashboard in its
 *      own foreground process group): the terminal is given back before the stop, and
 *      `fg` (SIGCONT) takes it again and repaints the whole frame;
 *   6) RECENT on a tall terminal (no pty: rec_grow itself): a default-size journal that
 *      is full grows to the rows the frame leaves blank, keeping its records; one whose
 *      size was set does not;
 *   7) and the live loop does grow it: a 60-row pty, more work submitted with its hotkey;
 *   8) (1.17) PROBLEMS still takes its half when ACTIVITY filled the screen first (no pty):
 *      a burst then loses nothing it has room for; host-set sizes and the budget hold;
 *   9) (1.18) gptps_tui_log_sink: a WARN during the live loop is a status line and reaches
 *      stderr after the terminal is given back - at once too when stderr is a file.
 *
 * The add-on is compiled in, as in test_tui_fit, so its statics are in reach.
 */
#if !defined(_WIN32)
#  define _XOPEN_SOURCE 700        /* posix_openpt, grantpt, unlockpt, ptsname */
#  define _POSIX_C_SOURCE 200809L  /* as the add-on defines it */
#  define _DARWIN_C_SOURCE 1       /* macOS: TIOCSCTTY and friends beside the POSIX names */
#endif
#include "../addons/gptps_tui.c"   /* first: it sets the feature macros */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static const char ENTER[] = "\x1b[?1049h";
static const char LEAVE[] = "\x1b[?1049l";

static long ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + (long)(ts.tv_nsec / 1000000L);
}

/* ---- the pty and what came out of it -------------------------------------------- */
typedef struct {
    int    master;
    int    keep;               /* the parent's own slave fd: macOS discards what the pty still
                                * holds once the last slave fd closes (the child's exit) */
    char   slave[128];
    char  *out;                /* everything the child wrote, NUL-terminated */
    size_t n, cap;
} term;

static int term_open(term *tm, int rows, int cols)
{
    struct winsize ws;
    const char *sn;
    memset(tm, 0, sizeof *tm);
    tm->keep = -1;
    tm->master = posix_openpt(O_RDWR | O_NOCTTY);
    if (tm->master < 0 || grantpt(tm->master) != 0 || unlockpt(tm->master) != 0) return 0;
    sn = ptsname(tm->master);
    if (!sn) return 0;
    snprintf(tm->slave, sizeof tm->slave, "%s", sn);
    tm->keep = open(tm->slave, O_RDWR | O_NOCTTY);
    memset(&ws, 0, sizeof ws);
    ws.ws_row = (unsigned short)rows; ws.ws_col = (unsigned short)cols;
    ioctl(tm->master, TIOCSWINSZ, &ws);
    tm->cap = 1 << 16;
    tm->out = (char *)malloc(tm->cap);
    if (!tm->out) return 0;
    tm->out[0] = 0;
    return 1;
}

static void term_close(term *tm)
{
    if (tm->keep >= 0) close(tm->keep);
    if (tm->master >= 0) close(tm->master);
    free(tm->out);
    tm->out = NULL;
}

/* Read what the child wrote for up to `ms`; with `until`, stop once it has appeared after
 * offset `from`. Returns whether `until` was seen (1 when there is none). */
static int term_pump(term *tm, long ms, const char *until, size_t from)
{
    long end = ms_now() + ms;
    for (;;) {
        struct pollfd pf;
        long left;
        if (until && from <= tm->n && strstr(tm->out + from, until)) return 1;
        left = end - ms_now();
        if (left <= 0) return until == NULL;
        pf.fd = tm->master; pf.events = POLLIN; pf.revents = 0;
        if (poll(&pf, 1, (int)left) <= 0) continue;
        if (tm->n + 4096 + 1 > tm->cap) {
            char *nb = (char *)realloc(tm->out, tm->cap * 2);
            if (!nb) return 0;
            tm->out = nb; tm->cap *= 2;
        }
        {
            ssize_t r = read(tm->master, tm->out + tm->n, 4096);
            if (r <= 0) { if (until && strstr(tm->out + from, until)) return 1; return until == NULL; }
            tm->n += (size_t)r;
            tm->out[tm->n] = 0;
        }
    }
}

/* the terminal's modes as the slave side has them now: echo and line editing both on */
static int term_cooked(const term *tm)
{
    struct termios tio;
    int fd = open(tm->slave, O_RDWR | O_NOCTTY), ok;
    if (fd < 0) return 0;
    ok = tcgetattr(fd, &tio) == 0 && (tio.c_lflag & ECHO) && (tio.c_lflag & ICANON);
    close(fd);
    return ok;
}

/* the last occurrence of `needle` in the output, or NULL */
static const char *last_of(const term *tm, const char *needle)
{
    const char *p = tm->out, *last = NULL;
    while ((p = strstr(p, needle)) != NULL) { last = p; ++p; }
    return last;
}

/* In the child: the slave becomes the controlling terminal and stdin / stdout / stderr. */
static void child_take_tty(const term *tm)
{
    int fd;
    setsid();
    fd = open(tm->slave, O_RDWR);
    if (fd < 0) _exit(90);
#ifdef TIOCSCTTY
    ioctl(fd, TIOCSCTTY, 0);
#endif
    dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
    if (fd > 2) close(fd);
    close(tm->master);
    if (tm->keep > 2) close(tm->keep);
}

/* fork with nothing of the parent's buffered output in the child (stdout is a pipe under
 * ctest: fully buffered, so the child's first flush would write the parent's lines to the
 * pty) */
static pid_t fork_clean(void)
{
    fflush(stdout); fflush(stderr);
    return fork();
}

/* ---- the dashboard, as a child runs it ------------------------------------------- */
static int  g_warns;             /* case 9: a run of the task logs this many WARNs */
static char g_errfile[64];       /* case 9: stderr goes to this file ("": to the terminal) */
static gptps_status quick(gptps_ctx *ctx, void *ud)
{
    int i;
    char m[64];
    (void)ud;
    for (i = 1; i <= g_warns; ++i) { snprintf(m, sizeof m, "disk nearly full %d.", i); gptps_log(ctx, GPTPS_LOG_WARN, m); }
    return GPTPS_OK;
}

static volatile sig_atomic_t host_got;
static void host_on_int(int s) { (void)s; host_got = 1; }

/* Runs the live dashboard on this process's terminal until it returns, then exits:
 * 0 when gptps_tui_run returned (10 more when a host handler was installed and ran). */
static void child_dashboard(int host_handler)
{
    gptps *e = NULL;
    gptps_tui *t;
    gptps_tui_config c;
    gptps_task_def d;
    gptps_handle h;
    int i;
    if (host_handler) signal(SIGINT, host_on_int);
    if (g_errfile[0]) {              /* unbuffered, as stderr is under 2>file */
        if (!freopen(g_errfile, "w", stderr)) _exit(93);
        setvbuf(stderr, NULL, _IONBF, 0);
    }
    if (g_warns) gptps_set_log_sink(gptps_tui_log_sink, NULL);
    if (gptps_open(NULL, &e) != GPTPS_OK) _exit(91);
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "quick"; d.run = quick; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1u << 10;
    d.default_policy.struct_size = sizeof d.default_policy;
    gptps_register_task(e, &d);
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.title = "term test"; c.refresh_ms = 50;
    c.color = 1; c.unicode = 0; c.interactive = -1;
    t = gptps_tui_install(e, &c);
    if (!t) _exit(92);
    gptps_tui_add_task(t, "quick", "Quick", 'w', NULL, 0);
    if (!g_warns) for (i = 0; i < 4; ++i) gptps_submit(e, "quick", NULL, 0, &h);
    gptps_tui_run(t);
    if (g_warns) gptps_log(NULL, GPTPS_LOG_WARN, "after the loop");
    {   /* after the run, on the main screen: what the ACTIVITY journal holds (case 7) */
        gptps_tui_health_info hi;
        memset(&hi, 0, sizeof hi); hi.struct_size = sizeof hi;
        if (gptps_tui_health(t, &hi) == GPTPS_OK) printf("HELD %llu\n", (unsigned long long)hi.activity_held);
        fflush(stdout);
    }
    gptps_shutdown(e);
    gptps_tui_close(t);
    _exit(host_handler ? (host_got ? 10 : 11) : 0);
}

/* Starts a dashboard child on a fresh pty (rows tall); waits for its first frame. */
static pid_t start_dashboard_rows(term *tm, int host_handler, int rows)
{
    pid_t pid;
    if (!term_open(tm, rows, 80)) { CHECK(!"pty"); return -1; }
    pid = fork_clean();
    if (pid == 0) { child_take_tty(tm); child_dashboard(host_handler); }
    CHECK(pid > 0);
    CHECK(term_pump(tm, 5000, "term test", 0));            /* the first frame's title */
    term_pump(tm, 200, NULL, 0);                            /* and the rest of it */
    return pid;
}
static pid_t start_dashboard(term *tm, int host_handler) { return start_dashboard_rows(tm, host_handler, 24); }

/* Wait for the child to end, reading the terminal meanwhile (what it writes last is read
 * as it comes, not after it has gone), then what is left. */
static int wait_for(term *tm, pid_t pid, long ms, int *status)
{
    long end = ms_now() + ms;
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid) { term_pump(tm, 100, NULL, 0); return 1; }
        if (r < 0 || ms_now() > end) return 0;
        term_pump(tm, 20, NULL, 0);
    }
}

/* the end of what the dashboard wrote gives the terminal back: the main screen, the cursor */
static void check_given_back(const term *tm)
{
    const char *en = last_of(tm, ENTER), *lv = last_of(tm, LEAVE);
    CHECK(strncmp(tm->out, ENTER, sizeof ENTER - 1) == 0);    /* the very first bytes */
    if (strncmp(tm->out, ENTER, sizeof ENTER - 1) != 0) printf("  first bytes: %.120s\n", tm->out);
    CHECK(lv != NULL && (!en || lv > en));                     /* left after the last enter */
    CHECK(lv && lv - tm->out >= 6 && strncmp(lv - 6, "\x1b[?25h", 6) == 0);   /* the cursor shown */
    CHECK(term_cooked(tm));
}

/* 1) */
static void test_quit(void)
{
    term tm; int st = 0; pid_t pid = start_dashboard(&tm, 0);
    if (pid <= 0) { term_close(&tm); return; }
    CHECK(!term_cooked(&tm));                                  /* raw while it runs */
    CHECK(write(tm.master, "q", 1) == 1);
    CHECK(wait_for(&tm, pid, 5000, &st));
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    term_pump(&tm, 100, NULL, 0);
    check_given_back(&tm);
    term_close(&tm);
}

/* 2) 3) the process ends by the signal, as it did before - and the terminal is back */
static void test_signal(int by_byte, int sig)
{
    term tm; int st = 0; pid_t pid = start_dashboard(&tm, 0);
    if (pid <= 0) { term_close(&tm); return; }
    if (by_byte) CHECK(write(tm.master, "\x03", 1) == 1);     /* Ctrl-C: ISIG makes it SIGINT */
    else kill(pid, sig);
    CHECK(wait_for(&tm, pid, 5000, &st));
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == sig);
    term_pump(&tm, 300, NULL, 0);
    check_given_back(&tm);
    term_close(&tm);
}

/* 4) */
static void test_host_handler(void)
{
    term tm; int st = 0; pid_t pid = start_dashboard(&tm, 1);
    if (pid <= 0) { term_close(&tm); return; }
    CHECK(write(tm.master, "\x03", 1) == 1);
    CHECK(wait_for(&tm, pid, 5000, &st));
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 10);             /* run returned, the handler ran */
    term_pump(&tm, 300, NULL, 0);
    check_given_back(&tm);
    term_close(&tm);
}

/* 5) The middle process is the shell: the dashboard runs in a process group of its own,
 * in the foreground, so the terminal's Ctrl-Z stops it (a session leader's group would be
 * orphaned, and the kernel drops a terminal stop sent there). The shell reports what it
 * sees on the terminal ("STOPPED cooked=1"), continues the dashboard as `fg` would, and
 * exits with its status. */
static void test_suspend(void)
{
    term tm; int st = 0; pid_t sh;
    if (!term_open(&tm, 24, 80)) { CHECK(!"pty"); return; }
    sh = fork_clean();
    if (sh == 0) {
        pid_t dash;
        int ds = 0;
        child_take_tty(&tm);
        signal(SIGTTOU, SIG_IGN);                  /* the shell gives and takes the terminal */
        dash = fork_clean();
        if (dash == 0) {
            setpgid(0, 0);
            tcsetpgrp(0, getpgrp());
            signal(SIGTTOU, SIG_DFL);
            child_dashboard(0);
        }
        setpgid(dash, dash);
        tcsetpgrp(0, dash);
        if (waitpid(dash, &ds, WUNTRACED) != dash || !WIFSTOPPED(ds)) _exit(80);
        tcsetpgrp(0, getpgrp());                   /* the shell has the terminal back */
        {
            struct termios tio;
            int cooked = tcgetattr(0, &tio) == 0 && (tio.c_lflag & ECHO) && (tio.c_lflag & ICANON);
            char msg[64];
            int n = snprintf(msg, sizeof msg, "\r\nSTOPPED cooked=%d\r\n", cooked);
            if (write(1, msg, (size_t)n) < 0) { }
        }
        poll(NULL, 0, 200);
        tcsetpgrp(0, dash);                        /* fg */
        kill(-dash, SIGCONT);
        if (waitpid(dash, &ds, 0) != dash) _exit(81);
        _exit(WIFEXITED(ds) ? WEXITSTATUS(ds) : 82);
    }
    CHECK(sh > 0);
    CHECK(term_pump(&tm, 5000, "term test", 0));
    term_pump(&tm, 200, NULL, 0);
    {
        size_t at = tm.n;
        const char *stop;
        CHECK(write(tm.master, "\x1a", 1) == 1);                         /* Ctrl-Z */
        CHECK(term_pump(&tm, 5000, "STOPPED cooked=1", at));
        stop = strstr(tm.out + at, "STOPPED");
        CHECK(stop && strstr(tm.out + at, LEAVE) && strstr(tm.out + at, LEAVE) < stop);   /* given back first */
        at = tm.n;
        CHECK(term_pump(&tm, 5000, ENTER, at));                           /* fg: taken again */
        CHECK(term_pump(&tm, 2000, "term test", at));                     /* the whole frame */
        CHECK(!term_cooked(&tm));
        CHECK(write(tm.master, "q", 1) == 1);
    }
    CHECK(wait_for(&tm, sh, 5000, &st));
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    term_pump(&tm, 200, NULL, 0);
    CHECK(term_cooked(&tm));
    term_close(&tm);
}

/* 7) the live loop grows RECENT on a tall terminal: 60 rows, more work submitted with its
 * hotkey, and the ACTIVITY journal then holds more than its default 8 */
static void test_live_grow(void)
{
    term tm; int st = 0, k; unsigned long long held = 0; const char *h;
    pid_t pid = start_dashboard_rows(&tm, 0, 60);
    if (pid <= 0) { term_close(&tm); return; }
    for (k = 0; k < 6; ++k) { CHECK(write(tm.master, "w", 1) == 1); term_pump(&tm, 80, NULL, 0); }
    term_pump(&tm, 400, NULL, 0);
    CHECK(write(tm.master, "q", 1) == 1);
    CHECK(term_pump(&tm, 5000, "HELD ", 0));
    term_pump(&tm, 200, NULL, 0);
    CHECK(wait_for(&tm, pid, 5000, &st));
    h = strstr(tm.out, "HELD ");
    if (h) held = strtoull(h + 5, NULL, 10);
    CHECK(held > TUI_JOURNAL_DEF);
    if (held <= TUI_JOURNAL_DEF) printf("  activity held: %llu\n", held);
    term_close(&tm);
}

/* ---- 6) RECENT on a tall terminal: rec_grow, no pty ------------------------------- */
static gptps *open_manual(void)
{
    gptps_config cfg; gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1; cfg.limits.max_memory_bytes = 1u << 20;
    cfg.mode = GPTPS_RUN_MANUAL;
    if (gptps_open_ex(&cfg, &e) != GPTPS_OK) return NULL;
    return e;
}

static gptps_tui *install(gptps *e, int activity_lines)
{
    gptps_tui_config c;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.kpi = GPTPS_TUI_KPI_FULL; c.color = 0; c.interactive = 0;
    c.activity_lines = activity_lines;
    return gptps_tui_install(e, &c);
}

static void run_quick(gptps *e, int n)
{
    gptps_handle h; size_t k; int i;
    for (i = 0; i < n; ++i) CHECK(gptps_submit(e, "quick", NULL, 0, &h) == GPTPS_OK);
    while (gptps_step(e, &k) == GPTPS_OK && k) { }
}

static void test_recent_grows(void)
{
    gptps *e = open_manual();
    gptps_tui *t;
    gptps_task_def d;
    tui_act newest;
    static char frame[1 << 16];
    if (!e) { CHECK(!"engine"); return; }
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "quick"; d.run = quick; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1u << 10;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    t = install(e, 0);
    CHECK(t != NULL);
    if (!t) { gptps_shutdown(e); return; }
    CHECK(t->act_auto && t->prob_auto && t->acap == TUI_JOURNAL_DEF);
    run_quick(e, 10);                                           /* 30 records: the 8-line ring is full */
    CHECK(ring_held(t->a_seq, t->a_base, t->acap) == (uint64_t)t->acap);
    newest = t->act[(t->ahead + t->acap - 1) % t->acap];
    /* a terminal exactly as tall as the frame: no row left blank - nothing grows */
    gptps_tui_render(t, frame, sizeof frame);
    {
        int lines = 0; const char *p;
        for (p = frame; *p; ++p) lines += *p == '\n';
        t->rows = lines + 1;
    }
    rec_grow(t, frame);
    CHECK(t->acap == TUI_JOURNAL_DEF);
    /* 60 rows, the frame's 3 lines: 56 blank - ACTIVITY grows by them, PROBLEMS stays (not full) */
    t->rows = 60;
    rec_grow(t, "a\nb\nc\n");
    CHECK(t->acap == TUI_JOURNAL_DEF + 56 && t->act_auto);
    CHECK(t->pcap == TUI_JOURNAL_DEF);
    /* its records were kept, the newest last, and none counted as lost */
    CHECK(ring_held(t->a_seq, t->a_base, t->acap) == (uint64_t)TUI_JOURNAL_DEF);
    CHECK(t->ahead == TUI_JOURNAL_DEF);
    CHECK(memcmp(&t->act[t->ahead - 1], &newest, sizeof newest) == 0);
    {
        gptps_tui_health_info h;
        memset(&h, 0, sizeof h); h.struct_size = sizeof h;
        CHECK(gptps_tui_health(t, &h) == GPTPS_OK && h.activity_held == TUI_JOURNAL_DEF);
    }
    /* not full now: no more growth */
    rec_grow(t, "a\n");
    CHECK(t->acap == TUI_JOURNAL_DEF + 56);
    /* a size set by the host is the host's: no growth past it */
    CHECK(gptps_tui_set_recent(t, -1, 10) == GPTPS_OK && t->acap == 10 && !t->act_auto);
    run_quick(e, 10);
    rec_grow(t, "a\n");
    CHECK(t->acap == 10);
    gptps_shutdown(e);
    gptps_tui_close(t);

    /* a size given at install is not grown either */
    e = open_manual();
    if (!e) { CHECK(!"engine"); return; }
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    t = install(e, 8);
    CHECK(t && !t->act_auto);
    if (t) {
        run_quick(e, 10);
        t->rows = 60;
        rec_grow(t, "a\n");
        CHECK(t->acap == 8);
        gptps_shutdown(e);
        gptps_tui_close(t);
    } else {
        gptps_shutdown(e);
    }
}

/* ---- 8) PROBLEMS gets its half after ACTIVITY took every blank row (1.17) --------- */
static gptps_status refused(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_E_TASK; }

static void run_bad(gptps *e, int n)              /* each: a FAILED and a DEAD, 2 problem events */
{
    size_t k; int i;
    for (i = 0; i < n; ++i) CHECK(gptps_submit(e, "bad", NULL, 0, NULL) == GPTPS_OK);
    while (gptps_step(e, &k) == GPTPS_OK && k) { }
}
static void live_frame(gptps_tui *t)              /* what the live loop does after each frame */
{
    static char frame[1 << 17];
    gptps_tui_render(t, frame, sizeof frame);
    rec_grow(t, frame);
}
static uint64_t problems_lost(gptps_tui *t)
{
    gptps_tui_health_info h;
    memset(&h, 0, sizeof h); h.struct_size = sizeof h;
    CHECK(gptps_tui_health(t, &h) == GPTPS_OK);
    return h.problems_not_shown;
}
/* a 75-row dashboard whose ACTIVITY has filled the screen before anything failed */
static gptps *open_filled(gptps_tui **out, int recent_lines, int budget_kb)
{
    gptps *e = open_manual();
    gptps_task_def d;
    gptps_tui_config c;
    *out = NULL;
    if (!e) { CHECK(!"engine"); return NULL; }
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "quick"; d.run = quick; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    d.name = "bad"; d.run = refused;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.color = 0; c.interactive = 0; c.recent_lines = recent_lines; c.budget_kb = budget_kb;
    *out = gptps_tui_install(e, &c);
    CHECK(*out != NULL);
    if (!*out) { gptps_shutdown(e); return NULL; }
    (*out)->rows = 75; (*out)->cols = 240;
    run_quick(e, 10); live_frame(*out);
    run_quick(e, 60); live_frame(*out); live_frame(*out);
    return e;
}
static void test_problems_share(void)
{
    gptps_tui *t;
    gptps *e = open_filled(&t, 0, 0);
    int k, grown;
    if (!e) return;
    CHECK(t->acap > 50 && t->pcap == TUI_JOURNAL_DEF);        /* the blank rows are gone */
    grown = t->acap;
    run_bad(e, 1); live_frame(t);
    CHECK(t->pcap == (t->acap + 1) / 2);                       /* its share, before it is full */
    for (k = 0; k < 8; ++k) { run_bad(e, 1); live_frame(t); }
    run_bad(e, 9); live_frame(t);                              /* 18 in one frame */
    CHECK(problems_lost(t) == 0);
    run_bad(e, 40); live_frame(t);                             /* 80 in one frame: what really went */
    CHECK(problems_lost(t) == (uint64_t)(80 - t->pcap));
    live_frame(t); live_frame(t);
    CHECK(problems_lost(t) == (uint64_t)(80 - t->pcap));       /* and it stays that */
    CHECK(t->acap >= grown && t->pcap <= (t->acap + 1) / 2);
    gptps_shutdown(e); gptps_tui_close(t);

    /* a size the host set stays */
    e = open_filled(&t, 8, 0);
    if (!e) return;
    run_bad(e, 20); live_frame(t); live_frame(t);
    CHECK(t->pcap == 8 && !t->prob_auto);
    gptps_shutdown(e); gptps_tui_close(t);

    /* within the budget: refused quietly, once, and the dashboard goes on */
    e = open_filled(&t, 0, 112);
    if (!e) return;
    run_bad(e, 20); live_frame(t); live_frame(t);
    {
        gptps_tui_health_info h;
        memset(&h, 0, sizeof h); h.struct_size = sizeof h;
        CHECK(gptps_tui_health(t, &h) == GPTPS_OK && h.footprint_request_bytes <= 112u * 1024u);
        CHECK(h.problems_held > 0);
    }
    gptps_shutdown(e); gptps_tui_close(t);
}

/* 9) `n` WARNs from a worker thread while the loop runs, then quit. */
static void test_log_sink(int n, int to_file)
{
    term tm;
    pid_t pid;
    int st = 0, i;
    const char *lv, *p;
    char want[64], file[4096] = "";
    g_warns = n;
    if (to_file) snprintf(g_errfile, sizeof g_errfile, "test_tui_term_%ld.err", (long)getpid());
    pid = start_dashboard(&tm, 0);
    if (pid > 0) {
        CHECK(write(tm.master, "w", 1) == 1);                    /* submit it: the hotkey */
        snprintf(want, sizeof want, "disk nearly full %d.", n);
        CHECK(term_pump(&tm, 5000, want, 0));                    /* the newest, on the dashboard */
        if (n > 1) CHECK(term_pump(&tm, 1, "log (+", 0));
        else       CHECK(term_pump(&tm, 1, "log: disk", 0));
        CHECK(write(tm.master, "q", 1) == 1);
        CHECK(wait_for(&tm, pid, 5000, &st) && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        check_given_back(&tm);
        lv = last_of(&tm, LEAVE);
        p = strstr(tm.out, "[gptps]");
        if (to_file) {
            FILE *f = fopen(g_errfile, "r");
            CHECK(p == NULL && f != NULL);
            if (f) { file[fread(file, 1, sizeof file - 1, f)] = 0; fclose(f); }
            p = file;
        } else CHECK(p != NULL && lv != NULL && p > lv);         /* never into the frame */
        for (i = 1; p && i <= n; ++i) {                          /* each once, in order, the last 16 */
            const char *q;
            snprintf(want, sizeof want, "[gptps] disk nearly full %d.", i);
            q = strstr(p, want);
            if (!to_file && i <= n - 16) { CHECK(q == NULL); continue; }
            CHECK(q != NULL);
            if (q) { p = q + 1; CHECK(strstr(p, want) == NULL); }
        }
        if (!to_file && n > 16) CHECK(strstr(lv, "[gptps] (4 earlier messages") != NULL);
        CHECK(p && strstr(p, "[gptps] after the loop") != NULL);  /* the default again */
    }
    term_close(&tm);
    if (to_file) remove(g_errfile);
    g_warns = 0; g_errfile[0] = 0;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    test_recent_grows();
    test_problems_share();
    test_quit();
    test_signal(1, SIGINT);
    test_signal(0, SIGTERM);
    test_host_handler();
    test_suspend();
    test_live_grow();
    test_log_sink(1, 0);
    test_log_sink(20, 0);
    test_log_sink(3, 1);
    if (fails) { printf("test_tui_term: %d FAILED\n", fails); return 1; }
    printf("test_tui_term: all passed\n");
    return 0;
}
