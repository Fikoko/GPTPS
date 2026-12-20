/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_statslog.c - gptps_statslog (1.15), with the add-on compiled in so its clocks,
 * its local time, its allocator and its fwrite are the test's. Every case runs in its
 * own directory under the build tree, removed at the end. Headless; POSIX and Windows.
 *
 *  1) open refuses each bad field with a WARN naming it (nothing clamped)
 *  2) the duration grammar: every accepted form, every refused one - at open and
 *     through the settings (GPTPS_E_INVAL, the registry's why, a WARN, nothing changed)
 *  3) the line: valid JSON, every key, the values of the snapshot it came from, the
 *     exact ts / unix_ms / uptime_ms, names escaped, invalid UTF-8 replaced
 *  4) rotation at exact boundaries: s, m, h, d, w, 36h, 90m, month (Jan 31 -> Feb,
 *     leap Feb 29, Dec -> Jan), 3month; by size, with and without a period
 *  5) a restart appends; a cut last line gets its newline first
 *  6) retention by age (and its next-due recheck), by count, both; only this prefix's
 *     exact names are deleted (decoys), never the current file; a matching directory
 *     is never removed, counted as a delete failure
 *  7) settings: readback exact, live changes at the next write, dir / prefix fixed,
 *     a config file's values (and one refused value WARNed once, not per retry)
 *  8) failures counted and WARNed once a minute: a missing directory, a squatted next
 *     file (rotation), a short write, no wall clock, no local time
 *  9) more task rows than the first buffer: all present; when memory runs out the line
 *     says how many are missing
 * 10) local time: a 23 h day and a repeated hour at the daylight-saving changes
 * 11) threads: writers, health readers and settings changes at once (TSan)
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#if defined(_WIN32)
#  include <windows.h>
#  include <direct.h>
#  include <process.h>
#else
#  include <dirent.h>
#  include <pthread.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

/* ---- the add-on's clocks, local time, allocator and fwrite are ours ---- */
static uint64_t t_wall_ms = 1;
static uint64_t t_mono_ms = 1000;
static int t_tz = 0;                 /* 0: local = UTC; 1: the fake US-Eastern zone below; 2: unknown */
static int t_realloc_rows_fail = 0;  /* fail growing the rows buffer */
static int t_fwrite_short = 0;       /* the next fwrite writes half and fails */
static int64_t T_DST_ON, T_DST_OFF;  /* the fake zone's daylight-saving span (UTC) */

static int t_local(int64_t t, int64_t *out)
{
    if (t_tz == 2) return -1;
    if (t_tz == 0) { *out = t; return 0; }
    *out = t + ((t >= T_DST_ON && t < T_DST_OFF) ? -4 * 3600 : -5 * 3600);
    return 0;
}
static void *t_realloc(void *p, size_t n);
static size_t t_fwrite(const void *p, size_t s, size_t n, FILE *f);

#define SL_WALL_MS() (t_wall_ms)
#define SL_MONO_MS() (t_mono_ms)
#define SL_LOCAL_SECS(t, out) t_local((t), (out))
#define realloc(p, n) t_realloc((p), (n))
#define fwrite(p, s, n, f) t_fwrite((p), (s), (n), (f))
#include "../addons/gptps_statslog.c"
#undef realloc
#undef fwrite

static void *t_realloc(void *p, size_t n)
{
    if (t_realloc_rows_fail && n % sizeof(gptps_stats_row) == 0) return NULL;
    return realloc(p, n);
}
static size_t t_fwrite(const void *p, size_t s, size_t n, FILE *f)
{
    if (t_fwrite_short && s * n > 1) {
        t_fwrite_short = 0;
        fwrite(p, 1, s * n / 2, f);
        return 0;
    }
    return fwrite(p, s, n, f);
}

static int fails = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

/* ---- the log ---- */
static apx_mutex g_logmu;
static char g_log[1 << 16];
static size_t g_log_n;
static void sink(gptps_log_level lvl, const char *msg, void *ud)
{
    size_t n = strlen(msg);
    (void)ud;
    if (lvl < GPTPS_LOG_WARN) return;
    apx_mutex_lock(&g_logmu);
    if (g_log_n + n + 2 < sizeof g_log) { memcpy(g_log + g_log_n, msg, n); g_log_n += n; g_log[g_log_n++] = '\n'; g_log[g_log_n] = 0; }
    apx_mutex_unlock(&g_logmu);
}
static void log_reset(void) { apx_mutex_lock(&g_logmu); g_log_n = 0; g_log[0] = 0; apx_mutex_unlock(&g_logmu); }
static int log_count(const char *needle)
{
    int n = 0;
    const char *p = g_log;
    while ((p = strstr(p, needle)) != NULL) { ++n; p += strlen(needle); }
    return n;
}

/* ---- time, independent of the add-on's arithmetic ---- */
static int leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
static int mdays(int y, int m) { static const int D[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 }; return m == 2 && leap(y) ? 29 : D[m - 1]; }
static int64_t ut(int y, int mo, int d, int h, int mi, int s)
{
    int64_t days = 0;
    int k;
    for (k = 1970; k < y; ++k) days += leap(k) ? 366 : 365;
    for (k = 1; k < mo; ++k) days += mdays(y, k);
    days += d - 1;
    return days * 86400 + h * 3600 + mi * 60 + s;
}
static void clk(int64_t secs, unsigned ms) { t_wall_ms = (uint64_t)secs * 1000u + ms; }
/* "<prefix>-YYYYMMDDTHHMMSSZ[.n].jsonl" for a UTC second */
static const char *nm(const char *prefix, int64_t t, unsigned seq)
{
    static char b[4][200];
    static int which;
    char *o = b[which++ & 3];
    int y = 1970, mo = 1;
    int64_t days = t / 86400, sod = t % 86400;
    while (days >= (leap(y) ? 366 : 365)) { days -= leap(y) ? 366 : 365; ++y; }
    while (days >= mdays(y, mo)) { days -= mdays(y, mo); ++mo; }
    if (seq) sprintf(o, "%s-%04d%02d%02dT%02d%02d%02dZ.%u.jsonl", prefix, y, mo, (int)days + 1, (int)(sod / 3600), (int)(sod / 60 % 60), (int)(sod % 60), seq);
    else sprintf(o, "%s-%04d%02d%02dT%02d%02d%02dZ.jsonl", prefix, y, mo, (int)days + 1, (int)(sod / 3600), (int)(sod / 60 % 60), (int)(sod % 60));
    return o;
}

/* ---- the file system ---- */
static char g_root[1024];
static int mk(const char *p)
{
#if defined(_WIN32)
    return _mkdir(p);
#else
    return mkdir(p, 0700);
#endif
}
static int is_dir(const char *p)
{
#if defined(_WIN32)
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}
static int exists(const char *dir, const char *name)
{
    char p[1400];
    FILE *f;
    snprintf(p, sizeof p, "%.1100s/%.199s", dir, name);
    if (is_dir(p)) return 1;
    f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}
/* The names in dir (no . or ..), sorted. */
static int list(const char *dir, char names[][200], int cap)
{
    int n = 0, i, j;
#if defined(_WIN32)
    char pat[1400];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof pat, "%s/*", dir);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        if (n < cap) snprintf(names[n++], 200, "%.199s", fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    struct dirent *de;
    if (!d) return 0;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (n < cap) snprintf(names[n++], 200, "%.199s", de->d_name);
    }
    closedir(d);
#endif
    for (i = 1; i < n; ++i)
        for (j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; --j) {
            char t[200]; memcpy(t, names[j], 200); memcpy(names[j], names[j - 1], 200); memcpy(names[j - 1], t, 200);
        }
    return n;
}
static void rm_tree(const char *dir)
{
    static char names[512][200];
    char sub[512][200];
    int n = list(dir, names, 512), i;
    for (i = 0; i < n; ++i) memcpy(sub[i], names[i], 200);
    for (i = 0; i < n; ++i) {
        char p[1400];
        snprintf(p, sizeof p, "%.1100s/%.199s", dir, sub[i]);
        if (is_dir(p)) rm_tree(p);
        else remove(p);
    }
#if defined(_WIN32)
    _rmdir(dir);
#else
    rmdir(dir);
#endif
}
static int g_case;
static const char *newdir(char *out, size_t cap)
{
    snprintf(out, cap, "%s/c%02d", g_root, ++g_case);
    CHECK(mk(out) == 0);
    return out;
}
static void put_file(const char *dir, const char *name, const char *text)
{
    char p[1400];
    FILE *f;
    snprintf(p, sizeof p, "%.1100s/%.199s", dir, name);
    f = fopen(p, "wb");
    CHECK(f != NULL);
    if (f) { fputs(text, f); fclose(f); }
}
static char *slurp(const char *dir, const char *name)
{
    char p[1400];
    FILE *f;
    long n;
    char *b;
    snprintf(p, sizeof p, "%.1100s/%.199s", dir, name);
    f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    b = (char *)malloc((size_t)n + 1);
    if (b) { b[fread(b, 1, (size_t)n, f)] = 0; }
    fclose(f);
    return b;
}
static int nlines(const char *s) { int n = 0; for (; s && *s; ++s) if (*s == '\n') ++n; return n; }

/* ---- a strict JSON syntax check: one value, nothing after it but the newline ---- */
static const char *jvalue(const char *p);
static const char *jstring(const char *p)
{
    if (*p != '"') return NULL;
    for (++p; *p && *p != '"'; ++p) {
        if ((unsigned char)*p < 0x20) return NULL;
        if (*p == '\\') {
            ++p;
            if (*p == 'u') { int i; for (i = 1; i <= 4; ++i) if (!strchr("0123456789abcdefABCDEF", p[i]) || !p[i]) return NULL; p += 4; }
            else if (!*p || !strchr("\"\\/bfnrt", *p)) return NULL;
        }
    }
    return *p == '"' ? p + 1 : NULL;
}
static const char *jnumber(const char *p)
{
    if (*p == '-') ++p;
    if (*p == '0') return p + 1;
    if (*p < '1' || *p > '9') return NULL;
    while (*p >= '0' && *p <= '9') ++p;
    return p;
}
static const char *jvalue(const char *p)
{
    if (!p) return NULL;
    if (*p == '"') return jstring(p);
    if (*p == '{') {
        ++p;
        if (*p == '}') return p + 1;
        for (;;) {
            p = jstring(p); if (!p || *p != ':') return NULL;
            p = jvalue(p + 1); if (!p) return NULL;
            if (*p == '}') return p + 1;
            if (*p != ',') return NULL;
            ++p;
        }
    }
    if (*p == '[') {
        ++p;
        if (*p == ']') return p + 1;
        for (;;) {
            p = jvalue(p); if (!p) return NULL;
            if (*p == ']') return p + 1;
            if (*p != ',') return NULL;
            ++p;
        }
    }
    if (!strncmp(p, "true", 4)) return p + 4;
    if (!strncmp(p, "false", 5)) return p + 5;
    if (!strncmp(p, "null", 4)) return p + 4;
    return jnumber(p);
}
static int json_line(const char *line)
{
    const char *e = jvalue(line);
    return e && *e == '\n';
}
/* The number after `key` (a literal piece of the line), or ~0. */
static uint64_t jnum(const char *line, const char *key)
{
    const char *p = strstr(line, key);
    return p ? strtoull(p + strlen(key), NULL, 10) : ~(uint64_t)0;
}
/* Line k (from 0) of a file's text, NUL-terminated in a static buffer, with its '\n'. */
static const char *line_at(const char *text, int k)
{
    static char b[1 << 17];
    const char *p = text, *e;
    while (k-- > 0 && p && (p = strchr(p, '\n')) != NULL) ++p;
    if (!p || !*p) return "";
    e = strchr(p, '\n');
    e = e ? e + 1 : p + strlen(p);
    if ((size_t)(e - p) >= sizeof b) return "";
    memcpy(b, p, (size_t)(e - p)); b[e - p] = 0;
    return b;
}

/* ---- an engine to log ---- */
typedef struct { gptps *e; gptps_stats *s; } env;
static gptps_status run_ok(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }
static gptps_status run_bad(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_E_TASK; }
static void reg(gptps *e, const char *name, gptps_run_fn fn)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost; d.default_cost.mem_bytes = 1;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}
static env env_open(const char *config_path)
{
    env v;
    gptps_config cfg;
    memset(&v, 0, sizeof v);
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1; cfg.limits.max_memory_bytes = 1024;
    cfg.mode = GPTPS_RUN_MANUAL; cfg.config_path = config_path;
    CHECK(gptps_open_ex(&cfg, &v.e) == GPTPS_OK && v.e);
    v.s = gptps_stats_install(v.e);
    CHECK(v.s != NULL);
    return v;
}
static void env_run(env *v, const char *task, int n)
{
    int i;
    size_t k;
    gptps_handle h;
    for (i = 0; i < n; ++i) CHECK(gptps_submit(v->e, task, NULL, 0, &h) == GPTPS_OK);
    do { CHECK(gptps_step(v->e, &k) == GPTPS_OK); } while (k);
}
static void env_close(env *v, gptps_statslog *l)
{
    CHECK(gptps_shutdown(v->e) == GPTPS_OK);
    gptps_statslog_close(l);                 /* after shutdown, before the stats */
    gptps_stats_close(v->s);
}
static gptps_statslog_config conf(const char *dir, const char *rotate, const char *keep)
{
    gptps_statslog_config c;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.dir = dir; c.rotate = rotate; c.keep = keep;
    return c;
}
static gptps_statslog_health_info health(gptps_statslog *l)
{
    gptps_statslog_health_info h;
    memset(&h, 0, sizeof h);
    h.struct_size = sizeof h;
    CHECK(gptps_statslog_health(l, &h) == GPTPS_OK);
    return h;
}
static gptps_status wr(gptps_statslog *l, int64_t secs, unsigned ms) { clk(secs, ms); return gptps_statslog_write(l); }
static const char *sget(gptps *e, const char *key)
{
    static char b[GPTPS_SETTINGS_VALUE_MAX];
    if (gptps_settings_get(e, key, b, sizeof b) != GPTPS_OK) return "(none)";
    return b;
}

/* ======================================================================== 1 */
static void test_open_refusals(void)
{
    char dir[1100], file[1200], longdir[1200];
    env v = env_open(NULL);
    gptps_statslog_config c;
    static const char *const bad_prefix[] = { ".hidden", "-x", "a/b", "a b", "a\\b", "x*", "\xc3\xa9t\xc3\xa9", NULL };
    int i;
    newdir(dir, sizeof dir);
    snprintf(file, sizeof file, "%s/plain", dir);
    put_file(dir, "plain", "x");

    log_reset();
    c = conf(dir, NULL, NULL);
    CHECK(gptps_statslog_open(NULL, v.s, &c) == NULL && log_count("the engine is NULL") == 1);
    CHECK(gptps_statslog_open(v.e, NULL, &c) == NULL && log_count("the stats object is NULL") == 1);
    CHECK(gptps_statslog_open(v.e, v.s, NULL) == NULL && log_count("cfg is NULL") == 1);
    c.struct_size = sizeof c - 1;
    CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL && log_count("cfg->struct_size") == 1);
    c = conf(NULL, NULL, NULL);
    CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL && log_count("dir \"(null)\" is required") == 1);
    c = conf("", NULL, NULL);
    CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL && log_count("dir \"\" is required") == 1);
    {
        char missing[1200];
        snprintf(missing, sizeof missing, "%s/nope", dir);
        c = conf(missing, NULL, NULL);
        CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL && log_count("is not an existing directory") == 1);
        CHECK(!exists(dir, "nope"));                     /* not created */
    }
    c = conf(file, NULL, NULL);
    CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL && log_count("is not an existing directory") == 2);
    memset(longdir, 'a', GPTPS_STATSLOG_DIR_MAX); longdir[GPTPS_STATSLOG_DIR_MAX] = 0;
    c = conf(longdir, NULL, NULL);
    CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL && log_count("is longer than") == 1);
    for (i = 0; bad_prefix[i]; ++i) {
        log_reset();
        c = conf(dir, NULL, NULL); c.prefix = bad_prefix[i];
        CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL && log_count("refused: prefix") == 1);
    }
    {
        char p65[80];
        memset(p65, 'p', 65); p65[65] = 0;
        log_reset();
        c = conf(dir, NULL, NULL); c.prefix = p65;
        CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL && log_count("refused: prefix") == 1);
    }
    log_reset();
    c = conf(dir, NULL, NULL); c.keep_files = GPTPS_STATSLOG_KEEP_FILES_MAX + 1;
    CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL && log_count("refused: keep_files 1000001") == 1);
    c = conf(dir, NULL, NULL); c.flags = 0x2;
    CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL && log_count("refused: flags 0x2") == 1);
    CHECK(gptps_settings_get(v.e, "statslog.rotate", longdir, sizeof longdir) == GPTPS_E_NOTFOUND);  /* nothing registered */
    {
        gptps_statslog_health_info h;
        h.struct_size = sizeof h - 1;
        CHECK(gptps_statslog_health(NULL, &h) == GPTPS_E_INVAL);
    }
    CHECK(gptps_statslog_write(NULL) == GPTPS_E_INVAL);
    gptps_statslog_close(NULL);
    CHECK(gptps_shutdown(v.e) == GPTPS_OK);
    gptps_stats_close(v.s);
}

/* ======================================================================== 2 */
static const char *const BAD_DUR[] = {
    "0h", "h", "-1d", "+1d", "1.5h", "5x", "1 d", " 1d", "1d ", "1D", "01h", "1mo", "0month", "1201month",
    "00s", "0", "1", "month1", "1months", "1hh", "3155760001s", "52596001m", "876601h", "36526d", "5218w",
    "99999999999999999999s", "1e3s", "0x10s", NULL
};
static void test_durations(void)
{
    static const struct { const char *v; int kind; int64_t n; } OK[] = {
        { "1s", D_SECS, 1 }, { "30s", D_SECS, 30 }, { "15m", D_SECS, 900 }, { "6h", D_SECS, 21600 },
        { "1d", D_SECS, 86400 }, { "1w", D_SECS, 604800 }, { "36h", D_SECS, 129600 }, { "90m", D_SECS, 5400 },
        { "3155760000s", D_SECS, 3155760000LL }, { "52596000m", D_SECS, 3155760000LL }, { "36525d", D_SECS, 3155760000LL },
        { "month", D_MONTHS, 1 }, { "1month", D_MONTHS, 1 }, { "3month", D_MONTHS, 3 }, { "1200month", D_MONTHS, 1200 },
        { "", D_NONE, 0 },
    };
    char dir[1100];
    size_t i;
    env v = env_open(NULL);
    gptps_statslog *l;
    gptps_statslog_config c;
    sl_dur d;
    for (i = 0; i < sizeof OK / sizeof OK[0]; ++i) {
        memset(&d, 0x55, sizeof d);
        CHECK(sl_parse_dur(OK[i].v, &d) == 0 && d.kind == OK[i].kind && d.n == OK[i].n && !strcmp(d.text, OK[i].v));
    }
    CHECK(sl_parse_dur(NULL, &d) == 0 && d.kind == D_NONE);
    for (i = 0; BAD_DUR[i]; ++i) CHECK(sl_parse_dur(BAD_DUR[i], &d) != 0);

    newdir(dir, sizeof dir);
    for (i = 0; BAD_DUR[i]; ++i) {            /* at open: each refused, the WARN names the value */
        char want[128];
        log_reset();
        c = conf(dir, BAD_DUR[i], NULL);
        CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL);
        sl_quote(want, sizeof want, BAD_DUR[i]);
        CHECK(strstr(g_log, "refused: rotate \"") && strstr(g_log, want) && strstr(g_log, "30s, 15m, 6h, 1d"));
        log_reset();
        c = conf(dir, NULL, BAD_DUR[i]);
        CHECK(gptps_statslog_open(v.e, v.s, &c) == NULL);
        CHECK(strstr(g_log, "refused: keep \"") && strstr(g_log, want) && strstr(g_log, "month / Nmonth"));
    }
    /* through the settings: refused, why says so, a WARN, nothing changed */
    c = conf(dir, "1d", "30d");
    l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(l != NULL);
    for (i = 0; BAD_DUR[i]; ++i) {
        char why[256], want[128];
        unsigned gen = l->c.gen, rgen = l->c.rgen;
        sl_quote(want, sizeof want, BAD_DUR[i]);
        log_reset();
        CHECK(gptps_settings_set_ex(v.e, "statslog.rotate", BAD_DUR[i], why, sizeof why) == GPTPS_E_INVAL);
        CHECK(strstr(why, "was refused") != NULL);
        CHECK(log_count("statslog.rotate \"") == 1 && strstr(g_log, want) && strstr(g_log, "nothing changed"));
        CHECK(gptps_settings_set_ex(v.e, "statslog.keep", BAD_DUR[i], why, sizeof why) == GPTPS_E_INVAL);
        CHECK(log_count("statslog.keep \"") == 1);
        CHECK(!strcmp(sget(v.e, "statslog.rotate"), "1d") && !strcmp(sget(v.e, "statslog.keep"), "30d"));
        CHECK(l->c.gen == gen && l->c.rgen == rgen);
    }
    for (i = 0; i < sizeof OK / sizeof OK[0]; ++i) {        /* each accepted form reads back as set */
        CHECK(gptps_settings_set(v.e, "statslog.rotate", OK[i].v) == GPTPS_OK);
        CHECK(!strcmp(sget(v.e, "statslog.rotate"), OK[i].v));
        CHECK(gptps_settings_set(v.e, "statslog.keep", OK[i].v) == GPTPS_OK);
        CHECK(!strcmp(sget(v.e, "statslog.keep"), OK[i].v));
    }
    env_close(&v, l);
}

/* ======================================================================== 3 */
static void test_line(void)
{
    char dir[1100];
    env v = env_open(NULL);
    gptps_statslog *l;
    gptps_statslog_config c;
    gptps_stats_counters tot, ta, tq;
    char *text, want[256];
    const char *ln;
    int64_t t0 = ut(2026, 12, 3, 10, 15, 30);
    reg(v.e, "alpha", run_ok);
    reg(v.e, "q\"uo\\te", run_bad);
    newdir(dir, sizeof dir);
    c = conf(dir, "1d", NULL);
    t_mono_ms = 5000;
    l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(l != NULL);
    CHECK(health(l).current_file[0] == 0 && !exists(dir, nm("gptps-stats", ut(2026, 12, 3, 0, 0, 0), 0)));  /* nothing before a write */
    env_run(&v, "alpha", 3);
    env_run(&v, "q\"uo\\te", 2);
    t_mono_ms = 5000 + 12345;
    CHECK(wr(l, t0, 123) == GPTPS_OK);
    tot.struct_size = sizeof tot; ta.struct_size = sizeof ta; tq.struct_size = sizeof tq;
    CHECK(gptps_stats_total(v.s, &tot) == GPTPS_OK);
    CHECK(gptps_stats_task(v.s, "alpha", &ta) == GPTPS_OK);
    CHECK(gptps_stats_task(v.s, "q\"uo\\te", &tq) == GPTPS_OK);
    text = slurp(dir, nm("gptps-stats", ut(2026, 12, 3, 0, 0, 0), 0));
    CHECK(text != NULL && nlines(text) == 1);
    ln = line_at(text, 0);
    CHECK(json_line(ln));
    CHECK(!strncmp(ln, "{\"v\":1,\"ts\":\"2026-12-03T10:15:30.123Z\",\"unix_ms\":", 49));
    CHECK(jnum(ln, "\"unix_ms\":") == (uint64_t)t0 * 1000u + 123u);
    CHECK(jnum(ln, "\"uptime_ms\":") == 12345 && jnum(ln, "\"line\":") == 1);
    CHECK(jnum(ln, "\"totals\":{\"queued\":") == tot.queued && tot.queued == 5);
    snprintf(want, sizeof want, "\"finished\":%llu,\"failed\":%llu,\"retried\":%llu,\"dead_lettered\":%llu",
             (unsigned long long)tot.finished, (unsigned long long)tot.failed, (unsigned long long)tot.retried,
             (unsigned long long)tot.dead_lettered);
    CHECK(strstr(ln, want) != NULL && tot.finished == 3 && tot.dead_lettered == 2);
    CHECK(strstr(ln, "\"stats\":{\"enabled\":true,\"resumes\":0,") != NULL);
    CHECK(strstr(ln, "\"handles_untracked\":0") && strstr(ln, "\"types_folded_more\":false") && strstr(ln, "\"handles_needed\":"));
    CHECK(strstr(ln, "\"tasks_total\":2,\"tasks_missing\":0,\"tasks\":[{\"name\":\"alpha\",\"other\":false,\"queued\":3,") != NULL);
    CHECK(strstr(ln, "{\"name\":\"q\\\"uo\\\\te\",\"other\":false,\"queued\":2,\"started\":2,\"finished\":0,\"failed\":2") != NULL);
    CHECK(jnum(ln, "\"alpha\",\"other\":false,\"queued\":") == ta.queued);
    {   /* (ABI 2.12) the percentiles are gptps_stats_percentile's, and the oldest wait is there */
        uint64_t p99 = 0;
        CHECK(gptps_stats_percentile(&tot, GPTPS_STATS_LAT_RUN, 0.99, &p99) == GPTPS_OK);
        CHECK(jnum(ln, "\"run_p99_ms\":") == p99 && jnum(ln, "\"oldest_pending_age_ms\":") == 0);
        CHECK(jnum(ln, "\"hist_tables_refused\":") == 0); }
    CHECK(strstr(ln, ",\"log\":{\"lines_lost\":0,\"write_failures\":0,\"open_failures\":0,\"rotate_failures\":0,"
                     "\"delete_failures\":0,\"scan_failures\":0,\"rows_missing\":0,\"nomem\":0}}\n") != NULL);
    {   /* every key of the format, in order */
        static const char *const K[] = { "\"v\"", "\"ts\"", "\"unix_ms\"", "\"uptime_ms\"", "\"line\"", "\"totals\"",
            "\"queued\"", "\"started\"", "\"finished\"", "\"failed\"", "\"retried\"", "\"dead_lettered\"", "\"dropped\"",
            "\"cancelled\"", "\"terminal\"", "\"pending\"", "\"in_flight\"", "\"wait_samples\"", "\"wait_ms_sum\"",
            "\"wait_ms_max\"", "\"run_samples\"", "\"run_ms_sum\"", "\"run_ms_max\"", "\"measures_dropped\"",
            "\"oldest_pending_age_ms\"", "\"wait_p50_ms\"", "\"wait_p90_ms\"", "\"wait_p99_ms\"",
            "\"run_p50_ms\"", "\"run_p90_ms\"", "\"run_p99_ms\"", "\"stats\"", "\"enabled\"", "\"resumes\"", "\"gauges_since_ms\"", "\"handles_untracked\"",
            "\"orphans_dropped\"", "\"late_absorbed\"", "\"tasks\"", "\"tasks_cap\"", "\"types_folded\"",
            "\"types_folded_more\"", "\"measure_tables_refused\"", "\"nomem\"", "\"handles_peak\"",
            "\"handles_needed\"", "\"hist_tables_refused\"", "\"tasks_total\"", "\"tasks_missing\"", "\"tasks\":[", "\"log\"", "\"lines_lost\"",
            "\"write_failures\"", "\"open_failures\"", "\"rotate_failures\"", "\"delete_failures\"",
            "\"scan_failures\"", "\"rows_missing\"", "\"nomem\"", NULL };
        const char *p = ln;
        int i;
        for (i = 0; K[i]; ++i) { const char *q = strstr(p, K[i]); CHECK(q != NULL); if (q) p = q + 1; }
    }
    free(text);
    t_mono_ms += 1000;
    CHECK(wr(l, t0 + 1, 0) == GPTPS_OK);
    text = slurp(dir, nm("gptps-stats", ut(2026, 12, 3, 0, 0, 0), 0));
    CHECK(text && nlines(text) == 2 && json_line(line_at(text, 1)) && jnum(line_at(text, 1), "\"line\":") == 2);
    CHECK(text && strstr(line_at(text, 1), "\"ts\":\"2026-12-03T10:15:31.000Z\""));
    free(text);
    {
        gptps_statslog_health_info h = health(l);
        CHECK(h.lines == 2 && h.lines_lost == 0 && h.files_started == 1 && h.files_resumed == 0);
        CHECK(!strcmp(h.current_file, nm("gptps-stats", ut(2026, 12, 3, 0, 0, 0), 0)) && h.last_error == GPTPS_OK);
        CHECK(h.bytes > 400 && h.struct_size == sizeof h);
    }
    {   /* JSON strings: controls escaped; bytes that are not UTF-8 become U+FFFD */
        sl_buf b;
        b.l = l; b.n = 0; b.oom = 0;
        b_jstr(&b, "a\x01\n\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80|\xc0\xaf|\xed\xa0\x80|\xff|\xe2\x82|\xf4\x90\x80\x80", 64);
        CHECK(!strcmp(l->line, "\"a\\u0001\\u000a\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80|\xef\xbf\xbd\xef\xbf\xbd|"
                               "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd|\xef\xbf\xbd|\xef\xbf\xbd\xef\xbf\xbd|"
                               "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\""));
    }
    env_close(&v, l);
}

/* ======================================================================== 4 */
/* One log on a fresh directory; the writes at `at` (seconds, ms), then the names. */
typedef struct { int64_t s; unsigned ms; } at_t;
static int rot_case(const char *rotate, int flags, uint64_t rbytes, const at_t *at, int n, char names[][200], int cap)
{
    char dir[1100];
    env v = env_open(NULL);
    gptps_statslog_config c;
    gptps_statslog *l;
    int i, k;
    newdir(dir, sizeof dir);
    c = conf(dir, rotate, NULL); c.flags = (uint32_t)flags; c.rotate_bytes = rbytes;
    l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(l != NULL);
    for (i = 0; l && i < n; ++i) CHECK(wr(l, at[i].s, at[i].ms) == GPTPS_OK);
    k = list(dir, names, cap);
    env_close(&v, l);
    return k;
}
static void test_rotation(void)
{
    char f[16][200];
    int n;
    const char *P = "gptps-stats";
    {   /* 10s: [00,10) [10,20) */
        int64_t b = ut(2026, 6, 1, 12, 0, 0);
        at_t at[] = { { b + 5, 0 }, { b + 9, 999 }, { b + 10, 0 }, { b + 19, 999 }, { b + 20, 0 } };
        n = rot_case("10s", 0, 0, at, 5, f, 16);
        CHECK(n == 3 && !strcmp(f[0], nm(P, b, 0)) && !strcmp(f[1], nm(P, b + 10, 0)) && !strcmp(f[2], nm(P, b + 20, 0)));
    }
    {   /* 15m: on the quarter hour */
        int64_t b = ut(2026, 6, 1, 10, 0, 0);
        at_t at[] = { { b + 7 * 60, 0 }, { b + 14 * 60 + 59, 999 }, { b + 15 * 60, 0 } };
        n = rot_case("15m", 0, 0, at, 3, f, 16);
        CHECK(n == 2 && !strcmp(f[0], nm(P, b, 0)) && !strcmp(f[1], nm(P, b + 900, 0)));
    }
    {   /* 6h: 00, 06, 12, 18 */
        int64_t d = ut(2026, 3, 10, 0, 0, 0);
        at_t at[] = { { d + 5 * 3600 + 3599, 999 }, { d + 6 * 3600, 0 }, { d + 17 * 3600, 0 }, { d + 18 * 3600, 0 } };
        n = rot_case("6h", 0, 0, at, 4, f, 16);
        CHECK(n == 4 && !strcmp(f[0], nm(P, d, 0)) && !strcmp(f[1], nm(P, d + 6 * 3600, 0)) &&
              !strcmp(f[2], nm(P, d + 12 * 3600, 0)) && !strcmp(f[3], nm(P, d + 18 * 3600, 0)));
    }
    {   /* 1d: midnight */
        int64_t d = ut(2026, 12, 31, 0, 0, 0);
        at_t at[] = { { d + 1, 0 }, { d + 86399, 999 }, { d + 86400, 0 } };
        n = rot_case("1d", 0, 0, at, 3, f, 16);
        CHECK(n == 2 && !strcmp(f[0], nm(P, d, 0)) && !strcmp(f[1], "gptps-stats-20270101T000000Z.jsonl"));
    }
    {   /* 1w: Monday 00:00 (2026-11-30 is a Monday) */
        int64_t mon = ut(2026, 11, 30, 0, 0, 0);
        at_t at[] = { { mon - 1, 0 }, { mon, 0 }, { mon + 6 * 86400 + 86399, 999 }, { mon + 7 * 86400, 0 } };
        n = rot_case("1w", 0, 0, at, 4, f, 16);
        CHECK(n == 3 && !strcmp(f[0], nm(P, mon - 7 * 86400, 0)) && !strcmp(f[1], nm(P, mon, 0)) &&
              !strcmp(f[2], nm(P, mon + 7 * 86400, 0)));
    }
    {   /* 36h: multiples of 36 h from Monday 1970-01-05 00:00 */
        int64_t A = 4 * 86400, D = 36 * 3600, t = ut(2026, 6, 1, 12, 0, 0);
        int64_t s = A + ((t - A) / D) * D;
        at_t at[] = { { s, 0 }, { s + D - 1, 999 }, { s + D, 0 } };
        n = rot_case("36h", 0, 0, at, 3, f, 16);
        CHECK(n == 2 && !strcmp(f[0], nm(P, s, 0)) && !strcmp(f[1], nm(P, s + D, 0)));
        CHECK((s - A) % D == 0 && (s % 86400) != ((s + D) % 86400));   /* not a daily clock time */
    }
    {   /* 90m divides a day: 00:00, 01:30, ..., 22:30, then 00:00 */
        int64_t d = ut(2026, 6, 1, 0, 0, 0);
        at_t at[] = { { d + 5399, 0 }, { d + 5400, 0 }, { d + 86399, 0 }, { d + 86400, 0 } };
        n = rot_case("90m", 0, 0, at, 4, f, 16);
        CHECK(n == 4 && !strcmp(f[0], nm(P, d, 0)) && !strcmp(f[1], nm(P, d + 5400, 0)) &&
              !strcmp(f[2], nm(P, d + 22 * 3600 + 1800, 0)) && !strcmp(f[3], nm(P, d + 86400, 0)));
    }
    {   /* month: Jan 31 -> Feb 1; leap Feb 29 -> Mar 1; Dec 31 -> Jan 1 */
        at_t at[] = { { ut(2027, 1, 31, 23, 59, 59), 999 }, { ut(2027, 2, 1, 0, 0, 0), 0 },
                      { ut(2028, 2, 29, 12, 0, 0), 0 }, { ut(2028, 2, 29, 23, 59, 59), 999 }, { ut(2028, 3, 1, 0, 0, 0), 0 },
                      { ut(2028, 12, 31, 23, 59, 59), 0 }, { ut(2029, 1, 1, 0, 0, 0), 0 } };
        n = rot_case("month", 0, 0, at, 7, f, 16);
        CHECK(n == 6);
        CHECK(!strcmp(f[0], "gptps-stats-20270101T000000Z.jsonl") && !strcmp(f[1], "gptps-stats-20270201T000000Z.jsonl"));
        CHECK(!strcmp(f[2], "gptps-stats-20280201T000000Z.jsonl") && !strcmp(f[3], "gptps-stats-20280301T000000Z.jsonl"));
        CHECK(!strcmp(f[4], "gptps-stats-20281201T000000Z.jsonl") && !strcmp(f[5], "gptps-stats-20290101T000000Z.jsonl"));
    }
    {   /* 3month: Jan / Apr / Jul / Oct */
        at_t at[] = { { ut(2026, 5, 15, 0, 0, 0), 0 }, { ut(2026, 6, 30, 23, 59, 59), 0 }, { ut(2026, 7, 1, 0, 0, 0), 0 } };
        n = rot_case("3month", 0, 0, at, 3, f, 16);
        CHECK(n == 2 && !strcmp(f[0], "gptps-stats-20260401T000000Z.jsonl") && !strcmp(f[1], "gptps-stats-20260701T000000Z.jsonl"));
    }
    {   /* size: a second line would pass the limit -> the next <n> of the period */
        int64_t d = ut(2026, 6, 1, 0, 0, 0);
        at_t at[] = { { d + 1, 0 }, { d + 2, 0 }, { d + 3, 0 }, { d + 86400, 0 } };
        n = rot_case("1d", 0, 1000, at, 4, f, 16);
        CHECK(n == 4 && !strcmp(f[0], nm(P, d, 1)) && !strcmp(f[1], nm(P, d, 2)) && !strcmp(f[2], nm(P, d, 0)) &&
              !strcmp(f[3], nm(P, d + 86400, 0)));
    }
    {   /* size with no period: a file stamped when it starts (the same second: the next <n>) */
        int64_t d = ut(2026, 6, 1, 8, 0, 0);
        at_t at[] = { { d, 0 }, { d, 500 }, { d + 7, 0 }, { d + 9, 0 } };
        n = rot_case(NULL, 0, 1000, at, 4, f, 16);
        CHECK(n == 4 && !strcmp(f[0], nm(P, d, 1)) && !strcmp(f[1], nm(P, d, 0)) && !strcmp(f[2], nm(P, d + 7, 0)) &&
              !strcmp(f[3], nm(P, d + 9, 0)));
    }
    {   /* no period, no size: one file, whatever the time */
        at_t at[] = { { ut(2026, 1, 1, 0, 0, 0), 0 }, { ut(2027, 6, 1, 0, 0, 0), 0 } };
        n = rot_case("", 0, 0, at, 2, f, 16);
        CHECK(n == 1 && !strcmp(f[0], "gptps-stats-20260101T000000Z.jsonl"));
    }
}

/* ======================================================================== 5 */
static void test_restart(void)
{
    char dir[1100];
    gptps_statslog_config c;
    gptps_statslog *l;
    env v;
    char *text;
    int64_t d = ut(2026, 6, 1, 0, 0, 0);
    const char *name = nm("gptps-stats", d, 0);
    newdir(dir, sizeof dir);
    c = conf(dir, "1d", NULL);
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(wr(l, d + 100, 0) == GPTPS_OK);
    env_close(&v, l);
    {   /* a crash cut the last line: the restart puts a newline first */
        char p[1400]; FILE *f;
        snprintf(p, sizeof p, "%.1100s/%.199s", dir, name);
        f = fopen(p, "ab"); CHECK(f != NULL); if (f) { fputs("{\"v\":1,\"ts\":\"cut", f); fclose(f); }
    }
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(wr(l, d + 200, 0) == GPTPS_OK);
    {
        gptps_statslog_health_info h = health(l);
        CHECK(h.files_resumed == 1 && h.files_started == 0 && !strcmp(h.current_file, name));
    }
    env_close(&v, l);
    text = slurp(dir, name);
    CHECK(text && nlines(text) == 3 && json_line(line_at(text, 0)) && json_line(line_at(text, 2)));
    CHECK(text && !strcmp(line_at(text, 1), "{\"v\":1,\"ts\":\"cut\n"));
    free(text);
    /* with a size limit: a restart goes on in the period's highest <n>, or the next one */
    newdir(dir, sizeof dir);
    c = conf(dir, "1d", NULL); c.rotate_bytes = 1000;
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(wr(l, d + 1, 0) == GPTPS_OK && wr(l, d + 2, 0) == GPTPS_OK && !strcmp(health(l).current_file, nm("gptps-stats", d, 1)));
    env_close(&v, l);
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(wr(l, d + 3, 0) == GPTPS_OK && !strcmp(health(l).current_file, nm("gptps-stats", d, 2)));
    env_close(&v, l);
    /* no period: the newest file of the prefix goes on */
    newdir(dir, sizeof dir);
    c = conf(dir, NULL, NULL);
    put_file(dir, nm("gptps-stats", d - 86400, 0), "");
    put_file(dir, nm("gptps-stats", d, 3), "{}\n");
    put_file(dir, nm("gptps-stats", d, 2), "");
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(wr(l, d + 5000, 0) == GPTPS_OK);
    CHECK(!strcmp(health(l).current_file, nm("gptps-stats", d, 3)));
    env_close(&v, l);
    text = slurp(dir, nm("gptps-stats", d, 3));
    CHECK(text && nlines(text) == 2);
    free(text);
}

/* ======================================================================== 6 */
static const char *const DECOYS[] = {
    "other-20200101T000000Z.jsonl", "gptps-stats-extra-20200101T000000Z.jsonl", "xgptps-stats-20200101T000000Z.jsonl",
    "gptps-stats-20200101T000000Z.jsonl.tmp", "gptps-stats-20200101T000000Z.json", "gptps-stats-20200101T000000Z.jsonl.1",
    "gptps-stats-20201301T000000Z.jsonl", "gptps-stats-20200230T000000Z.jsonl", "gptps-stats-20200101T240000Z.jsonl",
    "gptps-stats-20200101T000000Z.01.jsonl", "gptps-stats-20200101T000000Z.0.jsonl", "gptps-stats-20200101T000000Z.1234567.jsonl",
    "gptps-stats-20200101T000000.jsonl", "gptps-stats-2020010T1000000Z.jsonl", "gptps-stats-20200101t000000z.jsonl",
    "gptps-stats_20200101T000000Z.jsonl", "gptps-stats-20200101T000000Z-1.jsonl", "gptps-stats-19690101T000000Z.jsonl",
    "gptps-stats-20200101T000000Z..jsonl", "gptps-stats-20200101T000000Z.1.", "gptps-stats--20200101T000000Z.jsonl",
    NULL
};
static void plant_decoys(const char *dir)
{
    int i;
    for (i = 0; DECOYS[i]; ++i) put_file(dir, DECOYS[i], "decoy\n");
}
static int decoys_intact(const char *dir)
{
    int i, ok = 1;
    for (i = 0; DECOYS[i]; ++i) if (!exists(dir, DECOYS[i])) { printf("  decoy gone: %s\n", DECOYS[i]); ok = 0; }
    return ok;
}
static void test_retention(void)
{
    char dir[1100], sq[1400];
    gptps_statslog_config c;
    gptps_statslog *l;
    env v;
    int64_t d1 = ut(2026, 6, 1, 0, 0, 0), D = 86400;
    int i;
    const char *P = "gptps-stats";

    /* by age: keep 2d, a file a day; a file's period ends where the next begins */
    newdir(dir, sizeof dir); plant_decoys(dir);
    c = conf(dir, "1d", "2d");
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    for (i = 0; i < 4; ++i) CHECK(wr(l, d1 + i * D + 43200, 0) == GPTPS_OK);   /* day 1..4 at noon */
    /* day1 ended at day2 00:00; +2d = day4 00:00 < day4 noon: gone. day2 ended day3: due day5 */
    CHECK(!exists(dir, nm(P, d1, 0)) && exists(dir, nm(P, d1 + D, 0)) && exists(dir, nm(P, d1 + 2 * D, 0)) && exists(dir, nm(P, d1 + 3 * D, 0)));
    CHECK(health(l).files_deleted == 1 && l->next_due == d1 + 4 * D + 1);
    CHECK(wr(l, d1 + 3 * D + 50000, 0) == GPTPS_OK);   /* same period, not due: nothing listed */
    {
        uint64_t passes = health(l).retention_passes;
        CHECK(wr(l, d1 + 3 * D + 60000, 0) == GPTPS_OK && health(l).retention_passes == passes);
    }
    CHECK(wr(l, d1 + 4 * D + 43200, 0) == GPTPS_OK);   /* day 5 noon: day2 (due day5 00:00) goes */
    CHECK(!exists(dir, nm(P, d1 + D, 0)) && exists(dir, nm(P, d1 + 2 * D, 0)) && health(l).files_deleted == 2);
    CHECK(decoys_intact(dir));
    env_close(&v, l);

    /* the next-due recheck, inside one period: 1w files, keep 1d */
    newdir(dir, sizeof dir); plant_decoys(dir);
    {
        int64_t mon = ut(2026, 11, 30, 0, 0, 0), W = 7 * D;
        c = conf(dir, "1w", "1d");
        v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
        CHECK(wr(l, mon - W + 10, 0) == GPTPS_OK && wr(l, mon + 10, 0) == GPTPS_OK);
        CHECK(exists(dir, nm(P, mon - W, 0)) && l->next_due == mon + D + 1);
        CHECK(wr(l, mon + D, 0) == GPTPS_OK && exists(dir, nm(P, mon - W, 0)));      /* exactly keep: not more */
        CHECK(wr(l, mon + D + 1, 0) == GPTPS_OK && !exists(dir, nm(P, mon - W, 0)));  /* more: gone, same period */
        CHECK(l->next_due == SL_NONE && decoys_intact(dir));
        env_close(&v, l);
    }

    /* months: keep 1month; a file ending Jan 31 is over after Feb 28 (2027) */
    newdir(dir, sizeof dir);
    c = conf(dir, "1d", "month");
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(wr(l, ut(2027, 1, 30, 12, 0, 0), 0) == GPTPS_OK && wr(l, ut(2027, 1, 31, 12, 0, 0), 0) == GPTPS_OK);
    CHECK(wr(l, ut(2027, 2, 28, 0, 0, 0), 0) == GPTPS_OK && exists(dir, "gptps-stats-20270130T000000Z.jsonl"));
    CHECK(wr(l, ut(2027, 2, 28, 0, 0, 1), 0) == GPTPS_OK && !exists(dir, "gptps-stats-20270130T000000Z.jsonl"));
    CHECK(exists(dir, "gptps-stats-20270131T000000Z.jsonl"));
    env_close(&v, l);

    /* by count: keep 2 (the decoys and other prefixes are not counted or touched) */
    newdir(dir, sizeof dir); plant_decoys(dir);
    c = conf(dir, "1d", NULL); c.keep_files = 2;
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    for (i = 0; i < 5; ++i) CHECK(wr(l, d1 + i * D, 0) == GPTPS_OK);
    CHECK(!exists(dir, nm(P, d1, 0)) && !exists(dir, nm(P, d1 + 2 * D, 0)) && exists(dir, nm(P, d1 + 3 * D, 0)) && exists(dir, nm(P, d1 + 4 * D, 0)));
    CHECK(health(l).files_deleted == 3 && decoys_intact(dir));
    /* never the current file: the clock goes back to day 2; keep 1 keeps the newest AND the current */
    CHECK(gptps_settings_set(v.e, "statslog.keep_files", "1") == GPTPS_OK);
    CHECK(wr(l, d1 + D + 5, 0) == GPTPS_OK);
    CHECK(exists(dir, nm(P, d1 + D, 0)) && !strcmp(health(l).current_file, nm(P, d1 + D, 0)));
    CHECK(exists(dir, nm(P, d1 + 4 * D, 0)) && !exists(dir, nm(P, d1 + 3 * D, 0)));
    env_close(&v, l);

    /* both: keep 3d and 3 files - each limit deletes */
    newdir(dir, sizeof dir);
    c = conf(dir, "1d", "3d"); c.keep_files = 3;
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    for (i = 0; i < 4; ++i) CHECK(wr(l, d1 + i * D, 0) == GPTPS_OK);      /* count: day1 goes */
    CHECK(!exists(dir, nm(P, d1, 0)) && exists(dir, nm(P, d1 + D, 0)));
    CHECK(wr(l, d1 + 10 * D, 0) == GPTPS_OK);   /* age: day2 (end day3 +3d), day3 (end day4 + 3d) go; day4's end is day11 */
    CHECK(!exists(dir, nm(P, d1 + D, 0)) && !exists(dir, nm(P, d1 + 2 * D, 0)) && exists(dir, nm(P, d1 + 3 * D, 0)));
    CHECK(health(l).files_deleted == 3);
    env_close(&v, l);

    /* a matching name that is a directory: never removed; a delete failure, WARNed once a minute */
    newdir(dir, sizeof dir);
    snprintf(sq, sizeof sq, "%.1100s/%.199s", dir, nm(P, d1 - 30 * D, 0));
    CHECK(mk(sq) == 0);
    put_file(sq, "inside", "x");
    c = conf(dir, "1d", NULL); c.keep_files = 1;
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    log_reset();
    t_mono_ms = 100000;
    CHECK(wr(l, d1, 0) == GPTPS_E_IO);
    CHECK(is_dir(sq) && exists(sq, "inside") && health(l).delete_failures == 1);
    CHECK(log_count("is not a regular file") == 1);
    t_mono_ms += 30000;
    CHECK(wr(l, d1 + D, 0) == GPTPS_E_IO && health(l).delete_failures == 2 && log_count("is not a regular file") == 1);
    t_mono_ms += 30000;
    CHECK(wr(l, d1 + 2 * D, 0) == GPTPS_E_IO && health(l).delete_failures == 3 && log_count("is not a regular file") == 2);
    CHECK(is_dir(sq) && health(l).last_error == GPTPS_E_IO && strstr(health(l).last_error_text, "not a regular file"));
    CHECK(health(l).lines == 3);                            /* the lines went in all the same */
    env_close(&v, l);
}

/* ======================================================================== 7 */
static void test_settings(void)
{
    char dir[1100], other[1100], cfgpath[1400], toml[3000], why[256];
    gptps_statslog_config c;
    gptps_statslog *l;
    env v;
    int64_t d = ut(2026, 6, 1, 0, 0, 0);
    FILE *f;
    newdir(dir, sizeof dir);
    newdir(other, sizeof other);
    c = conf(dir, "1d", "30d"); c.rotate_bytes = 5000000; c.keep_files = 7; c.prefix = "app";
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(!strcmp(sget(v.e, "statslog.rotate"), "1d") && !strcmp(sget(v.e, "statslog.keep"), "30d"));
    CHECK(!strcmp(sget(v.e, "statslog.rotate_bytes"), "5000000") && !strcmp(sget(v.e, "statslog.keep_files"), "7"));
    CHECK(!strcmp(sget(v.e, "statslog.localtime"), "false") && !strcmp(sget(v.e, "statslog.dir"), dir));
    CHECK(!strcmp(sget(v.e, "statslog.prefix"), "app"));
    CHECK(gptps_settings_set(v.e, "statslog.rotate_bytes", "0") == GPTPS_OK && !strcmp(sget(v.e, "statslog.rotate_bytes"), "0"));
    CHECK(gptps_settings_set(v.e, "statslog.rotate_bytes", "18446744073709551615") == GPTPS_OK);
    CHECK(!strcmp(sget(v.e, "statslog.rotate_bytes"), "18446744073709551615"));
    CHECK(gptps_settings_set(v.e, "statslog.rotate_bytes", "0") == GPTPS_OK);
    CHECK(gptps_settings_set_ex(v.e, "statslog.keep_files", "1000001", why, sizeof why) != GPTPS_OK && *why);
    CHECK(gptps_settings_set(v.e, "statslog.keep_files", "1000000") == GPTPS_OK && !strcmp(sget(v.e, "statslog.keep_files"), "1000000"));
    CHECK(gptps_settings_set(v.e, "statslog.keep_files", "0") == GPTPS_OK);
    /* dir and prefix are fixed: another value refused with a WARN; the same one accepted */
    log_reset();
    CHECK(gptps_settings_set_ex(v.e, "statslog.dir", other, why, sizeof why) == GPTPS_E_INVAL && strstr(why, "was refused"));
    CHECK(log_count("statslog.dir \"") == 1 && log_count("fixed while the log is open") == 1);
    CHECK(gptps_settings_set(v.e, "statslog.dir", dir) == GPTPS_OK && !strcmp(sget(v.e, "statslog.dir"), dir));
    CHECK(gptps_settings_set(v.e, "statslog.prefix", "other") == GPTPS_E_INVAL && log_count("statslog.prefix \"other\"") == 1);
    CHECK(gptps_settings_set(v.e, "statslog.prefix", "a/b") == GPTPS_E_INVAL);
    CHECK(gptps_settings_set(v.e, "statslog.prefix", "app") == GPTPS_OK && !strcmp(sget(v.e, "statslog.prefix"), "app"));
    /* live: rotate 1d -> 1h at the next write */
    CHECK(wr(l, d + 10 * 3600 + 5, 0) == GPTPS_OK && exists(dir, nm("app", d, 0)));
    CHECK(gptps_settings_set(v.e, "statslog.rotate", "1h") == GPTPS_OK && !strcmp(sget(v.e, "statslog.rotate"), "1h"));
    CHECK(exists(dir, nm("app", d, 0)) && !exists(dir, nm("app", d + 36000, 0)));       /* nothing until a write */
    CHECK(wr(l, d + 10 * 3600 + 6, 0) == GPTPS_OK && exists(dir, nm("app", d + 36000, 0)));
    {   /* a changed rotate starts a new file even when the period's index happens to be the same */
        char d2[1100];
        env v2 = env_open(NULL);
        gptps_statslog *l2;
        gptps_statslog_config c2;
        newdir(d2, sizeof d2);
        c2 = conf(d2, "3155760000s", NULL);                 /* 100 years from Monday 1970-01-05: index 0 */
        l2 = gptps_statslog_open(v2.e, v2.s, &c2);
        CHECK(wr(l2, d, 0) == GPTPS_OK && exists(d2, "gptps-stats-19700105T000000Z.jsonl"));
        CHECK(gptps_settings_set(v2.e, "statslog.rotate", "1200month") == GPTPS_OK);   /* index 0 too */
        CHECK(wr(l2, d + 1, 0) == GPTPS_OK && exists(d2, "gptps-stats-19700101T000000Z.jsonl"));
        CHECK(sl_wr_kfiles(l2, "1000001") == GPTPS_E_INVAL && sl_wr_kfiles(l2, "1000000") == GPTPS_OK);
        env_close(&v2, l2);
    }
    /* live: rotate_bytes; then keep_files 1 at the next write */
    CHECK(gptps_settings_set(v.e, "statslog.rotate_bytes", "100") == GPTPS_OK);
    CHECK(wr(l, d + 10 * 3600 + 7, 0) == GPTPS_OK && exists(dir, nm("app", d + 36000, 1)));
    CHECK(gptps_settings_set(v.e, "statslog.keep_files", "1") == GPTPS_OK);
    CHECK(exists(dir, nm("app", d, 0)));
    CHECK(wr(l, d + 10 * 3600 + 8, 0) == GPTPS_OK);
    {
        char names[16][200];
        CHECK(list(dir, names, 16) == 1 && !strcmp(names[0], nm("app", d + 36000, 2)));
    }
    /* rotate "" at the next write: one file from now on (the newest goes on) */
    CHECK(gptps_settings_set(v.e, "statslog.rotate_bytes", "0") == GPTPS_OK);
    CHECK(gptps_settings_set(v.e, "statslog.rotate", "") == GPTPS_OK && !strcmp(sget(v.e, "statslog.rotate"), ""));
    CHECK(wr(l, d + 20 * 3600, 0) == GPTPS_OK && !strcmp(health(l).current_file, nm("app", d + 36000, 2)));
    CHECK(gptps_settings_set(v.e, "statslog.localtime", "true") == GPTPS_OK && !strcmp(sget(v.e, "statslog.localtime"), "true"));
    env_close(&v, l);

    /* a config file's values apply at open, over cfg; a refused one is WARNed once */
    newdir(dir, sizeof dir);
    snprintf(cfgpath, sizeof cfgpath, "%s/gptps.toml", other);
    snprintf(toml, sizeof toml,
             "[statslog]\nkeep = \"5x\"\nkeep_files = 4\nrotate = \"6h\"\nprefix = \"fromfile\"\ndir = \"%s\"\n"
             "rotate_bytes = 123456\nlocaltime = false\n", dir);
    f = fopen(cfgpath, "wb"); CHECK(f != NULL); if (f) { fputs(toml, f); fclose(f); }
    v = env_open(cfgpath);
    c = conf(other, "1d", "2d"); c.prefix = "fromcfg";
    log_reset();
    l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(l != NULL);
    CHECK(!strcmp(sget(v.e, "statslog.rotate"), "6h") && !strcmp(sget(v.e, "statslog.prefix"), "fromfile"));
    CHECK(!strcmp(sget(v.e, "statslog.dir"), dir) && !strcmp(sget(v.e, "statslog.keep_files"), "4"));
    CHECK(!strcmp(sget(v.e, "statslog.rotate_bytes"), "123456"));
    CHECK(!strcmp(sget(v.e, "statslog.keep"), "2d"));                     /* refused: cfg's stays */
    CHECK(log_count("statslog.keep \"5x\" is refused") == 1);            /* once, not once per try */
    CHECK(wr(l, d + 7 * 3600, 0) == GPTPS_OK && exists(dir, nm("fromfile", d + 6 * 3600, 0)));
    CHECK(gptps_settings_reload(v.e, NULL) != GPTPS_OK);                  /* the 5x again */
    CHECK(!strcmp(sget(v.e, "statslog.dir"), dir) && !strcmp(sget(v.e, "statslog.prefix"), "fromfile"));
    env_close(&v, l);
    remove(cfgpath);
}

/* ======================================================================== 8 */
static void test_failures(void)
{
    char dir[1100], gone[1200], sq[1400];
    gptps_statslog_config c;
    gptps_statslog *l;
    env v;
    gptps_statslog_health_info h;
    int64_t d = ut(2026, 6, 1, 0, 0, 0);
    char *text;

    /* a directory that went away: counted, lost, WARNed once a minute; back again: written */
    newdir(dir, sizeof dir);
    snprintf(gone, sizeof gone, "%s/gone", dir);
    CHECK(mk(gone) == 0);
    c = conf(gone, "1d", NULL);
    v = env_open(NULL); l = gptps_statslog_open(v.e, v.s, &c);
#if defined(_WIN32)
    CHECK(_rmdir(gone) == 0);
#else
    CHECK(rmdir(gone) == 0);
#endif
    log_reset();
    t_mono_ms = 1000000;
    CHECK(wr(l, d + 1, 0) == GPTPS_E_IO);
    t_mono_ms += 1000;
    CHECK(wr(l, d + 2, 0) == GPTPS_E_IO);
    h = health(l);
    CHECK(h.open_failures == 2 && h.lines_lost == 2 && h.lines == 0 && h.scan_failures == 2);
    CHECK(log_count("cannot open") == 1 && log_count("cannot list") == 1);
    CHECK(h.last_error == GPTPS_E_IO && strstr(h.last_error_text, "cannot open") && h.current_file[0] == 0);
    t_mono_ms += 60000;
    CHECK(wr(l, d + 3, 0) == GPTPS_E_IO && log_count("cannot open") == 2);
    CHECK(mk(gone) == 0);
    CHECK(wr(l, d + 4, 0) == GPTPS_OK && health(l).lines == 1);
    text = slurp(gone, nm("gptps-stats", d, 0));
    CHECK(text && nlines(text) == 1 && jnum(text, "\"line\":") == 4 && jnum(text, "\"lines_lost\":") == 3 &&
          jnum(text, "\"open_failures\":") == 3);                         /* the gap says it */
    free(text);
    /* a rotation that cannot start the next file: the line goes on into the current one */
    snprintf(sq, sizeof sq, "%s/%s", gone, nm("gptps-stats", d + 86400, 0));
    CHECK(mk(sq) == 0);
    log_reset();
    CHECK(wr(l, d + 86400 + 5, 0) == GPTPS_E_IO);
    h = health(l);
    CHECK(h.rotate_failures == 1 && h.lines == 2 && h.lines_lost == 3 && log_count("cannot start") == 1);
    CHECK(!strcmp(h.current_file, nm("gptps-stats", d, 0)));
    text = slurp(gone, nm("gptps-stats", d, 0));
    CHECK(text && nlines(text) == 2);
    free(text);
    rm_tree(sq);
    CHECK(wr(l, d + 86400 + 6, 0) == GPTPS_OK && !strcmp(health(l).current_file, nm("gptps-stats", d + 86400, 0)));
    /* a short write: lost, counted; the next write reopens and ends the cut line first */
    t_fwrite_short = 1;
    log_reset();
    CHECK(wr(l, d + 86400 + 7, 0) == GPTPS_E_IO);
    h = health(l);
    CHECK(h.write_failures == 1 && h.lines_lost == 4 && h.current_file[0] == 0 && log_count("cannot write line") == 1);
    CHECK(wr(l, d + 86400 + 8, 0) == GPTPS_OK && health(l).files_resumed == 1);
    text = slurp(gone, nm("gptps-stats", d + 86400, 0));
    CHECK(text && nlines(text) == 3 && json_line(line_at(text, 0)) && !json_line(line_at(text, 1)) && json_line(line_at(text, 2)));
    CHECK(text && jnum(line_at(text, 2), "\"write_failures\":") == 1);
    free(text);
    /* no wall clock past year 9999; no local time */
    log_reset();
    t_wall_ms = (uint64_t)SL_MAX_UNIX * 1000u + 1000u;
    CHECK(gptps_statslog_write(l) == GPTPS_E_IO && health(l).lines_lost == 5 && log_count("past year 9999") == 1);
    CHECK(gptps_settings_set(v.e, "statslog.localtime", "true") == GPTPS_OK);
    t_tz = 2;
    t_mono_ms += 60000;                                         /* the clock condition spoke just now */
    CHECK(wr(l, d + 86400 + 9, 0) == GPTPS_E_IO);              /* stays in the current file */
    h = health(l);
    CHECK(h.rotate_failures == 2 && h.lines_lost == 5 && log_count("local time of") == 1 && h.lines == 5);
    t_tz = 0;
    env_close(&v, l);
    rm_tree(gone);
}

/* ======================================================================== 9 */
static void test_rows(void)
{
    char dir[1100], name[32];
    gptps_statslog_config c;
    gptps_statslog *l;
    env v = env_open(NULL);
    int64_t d = ut(2026, 6, 1, 0, 0, 0);
    char *text;
    const char *ln;
    int i, all = 1;
    for (i = 0; i < 100; ++i) { snprintf(name, sizeof name, "type%03d", i); reg(v.e, name, run_ok); }
    for (i = 0; i < 100; ++i) { snprintf(name, sizeof name, "type%03d", i); env_run(&v, name, 1 + i % 3); }
    newdir(dir, sizeof dir);
    c = conf(dir, NULL, NULL);
    l = gptps_statslog_open(v.e, v.s, &c);
    CHECK(wr(l, d, 0) == GPTPS_OK && l->rows_cap >= 100);
    text = slurp(dir, nm("gptps-stats", d, 0));
    ln = text ? line_at(text, 0) : "";
    CHECK(json_line(ln) && jnum(ln, "\"tasks_total\":") == 100 && jnum(ln, "\"tasks_missing\":") == 0);
    for (i = 0; i < 100; ++i) {
        char want[64];
        snprintf(want, sizeof want, "{\"name\":\"type%03d\",\"other\":false,\"queued\":%d,", i, 1 + i % 3);
        if (!strstr(ln, want)) all = 0;
    }
    CHECK(all);
    free(text);
    /* memory runs out growing the buffer: the line carries what fits and says what does not */
    for (i = 100; i < 300; ++i) { snprintf(name, sizeof name, "type%03d", i); reg(v.e, name, run_ok); env_run(&v, name, 1); }
    t_realloc_rows_fail = 1;
    log_reset();
    CHECK(wr(l, d + 1, 0) == GPTPS_E_NOMEM);
    t_realloc_rows_fail = 0;
    text = slurp(dir, nm("gptps-stats", d, 0));
    ln = text ? line_at(text, 1) : "";
    CHECK(json_line(ln) && jnum(ln, "\"tasks_total\":") == 257 && jnum(ln, "\"tasks_missing\":") == 257 - l->rows_cap);
    CHECK(health(l).rows_missing == 1 && health(l).nomem == 1 && health(l).lines == 2);
    CHECK(log_count("task rows are not in line 2") == 1 && log_count("no memory for") == 1);
    free(text);
    CHECK(wr(l, d + 2, 0) == GPTPS_OK);
    text = slurp(dir, nm("gptps-stats", d, 0));
    ln = text ? line_at(text, 2) : "";
    CHECK(jnum(ln, "\"tasks_total\":") == 257 && jnum(ln, "\"tasks_missing\":") == 0 && jnum(ln, "\"rows_missing\":") == 1);
    CHECK(strstr(ln, "\"name\":\"(other)\",\"other\":true") != NULL);
    free(text);
    env_close(&v, l);
}

/* ======================================================================== 10 */
static void test_localtime(void)
{
    char f[16][200];
    int n;
    const char *P = "gptps-stats";
    T_DST_ON = ut(2026, 3, 8, 7, 0, 0);     /* 02:00 EST -> 03:00 EDT */
    T_DST_OFF = ut(2026, 11, 1, 6, 0, 0);   /* 02:00 EDT -> 01:00 EST */
    t_tz = 1;
    {   /* 1d: local midnights; the spring day is 23 h */
        at_t at[] = { { ut(2026, 3, 8, 4, 59, 59), 999 }, { ut(2026, 3, 8, 5, 0, 0), 0 },
                      { ut(2026, 3, 9, 3, 59, 59), 999 }, { ut(2026, 3, 9, 4, 0, 0), 0 } };
        n = rot_case("1d", GPTPS_STATSLOG_LOCALTIME, 0, at, 4, f, 16);
        CHECK(n == 3 && !strcmp(f[0], nm(P, ut(2026, 3, 7, 5, 0, 0), 0)) && !strcmp(f[1], nm(P, ut(2026, 3, 8, 5, 0, 0), 0)) &&
              !strcmp(f[2], nm(P, ut(2026, 3, 9, 4, 0, 0), 0)));
    }
    {   /* the first write of the spring day comes after the change: its midnight was still EST */
        at_t at[] = { { ut(2026, 3, 8, 12, 0, 0), 0 } };
        n = rot_case("1d", GPTPS_STATSLOG_LOCALTIME, 0, at, 1, f, 16);
        CHECK(n == 1 && !strcmp(f[0], nm(P, ut(2026, 3, 8, 5, 0, 0), 0)));
    }
    {   /* 1h at fall-back: local 01:00-02:00 happens twice and is one period */
        at_t at[] = { { ut(2026, 11, 1, 5, 30, 0), 0 }, { ut(2026, 11, 1, 6, 30, 0), 0 }, { ut(2026, 11, 1, 7, 0, 0), 0 } };
        n = rot_case("1h", GPTPS_STATSLOG_LOCALTIME, 0, at, 3, f, 16);
        CHECK(n == 2 && !strcmp(f[0], nm(P, ut(2026, 11, 1, 5, 0, 0), 0)) && !strcmp(f[1], nm(P, ut(2026, 11, 1, 7, 0, 0), 0)));
    }
    {   /* month, local: the 1st at local midnight (UTC-5 in winter) */
        at_t at[] = { { ut(2027, 2, 1, 4, 59, 59), 0 }, { ut(2027, 2, 1, 5, 0, 0), 0 } };
        n = rot_case("month", GPTPS_STATSLOG_LOCALTIME, 0, at, 2, f, 16);
        CHECK(n == 2 && !strcmp(f[0], nm(P, ut(2027, 1, 1, 5, 0, 0), 0)) && !strcmp(f[1], nm(P, ut(2027, 2, 1, 5, 0, 0), 0)));
    }
    {   /* the same writes in UTC: one file */
        at_t at[] = { { ut(2027, 2, 1, 4, 59, 59), 0 }, { ut(2027, 2, 1, 5, 0, 0), 0 } };
        n = rot_case("month", 0, 0, at, 2, f, 16);
        CHECK(n == 1 && !strcmp(f[0], "gptps-stats-20270201T000000Z.jsonl"));
    }
    t_tz = 0;
}

/* ======================================================================== 11 */
typedef struct { gptps_statslog *l; int role; int ok; } thr_arg;
#if defined(_WIN32)
static DWORD WINAPI thr(LPVOID p)
#else
static void *thr(void *p)
#endif
{
    thr_arg *a = (thr_arg *)p;
    int i;
    a->ok = 1;
    for (i = 0; i < 200; ++i) {
        if (a->role == 0) { if (gptps_statslog_write(a->l) != GPTPS_OK) a->ok = 0; }
        else if (a->role == 1) {
            gptps_statslog_health_info h;
            h.struct_size = sizeof h;
            if (gptps_statslog_health(a->l, &h) != GPTPS_OK) a->ok = 0;
        } else {
            char b[64];
            if (sl_wr_rotate(a->l, (i & 1) ? "1h" : "1d") != GPTPS_OK) a->ok = 0;
            if (sl_wr_kfiles(a->l, (i & 1) ? "100" : "0") != GPTPS_OK) a->ok = 0;
            sl_rd_rotate(a->l, b, sizeof b);
        }
    }
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}
static void test_threads(void)
{
    char dir[1100];
    gptps_statslog_config c;
    gptps_statslog *l;
    env v = env_open(NULL);
    thr_arg a[4];
    int i;
    char *text;
    char names[8][200];
    newdir(dir, sizeof dir);
    c = conf(dir, "1d", NULL);
    l = gptps_statslog_open(v.e, v.s, &c);
    clk(ut(2026, 6, 1, 12, 0, 0), 0);
    for (i = 0; i < 4; ++i) { a[i].l = l; a[i].role = i == 0 || i == 1 ? 0 : i - 1; a[i].ok = 0; }
#if defined(_WIN32)
    {
        HANDLE th[4];
        for (i = 0; i < 4; ++i) th[i] = CreateThread(NULL, 0, thr, &a[i], 0, NULL);
        for (i = 0; i < 4; ++i) { WaitForSingleObject(th[i], INFINITE); CloseHandle(th[i]); }
    }
#else
    {
        pthread_t th[4];
        for (i = 0; i < 4; ++i) CHECK(pthread_create(&th[i], NULL, thr, &a[i]) == 0);
        for (i = 0; i < 4; ++i) pthread_join(th[i], NULL);
    }
#endif
    for (i = 0; i < 4; ++i) CHECK(a[i].ok);
    CHECK(health(l).lines == 400 && health(l).lines_lost == 0);
    /* every line whole, numbered 1..400 once each, wherever the period put it */
    {
        int n = list(dir, names, 8), k, total = 0, j;
        static unsigned char seen[401];
        memset(seen, 0, sizeof seen);
        for (k = 0; k < n; ++k) {
            text = slurp(dir, names[k]);
            for (j = 0; text && j < nlines(text); ++j) {
                const char *ln = line_at(text, j);
                uint64_t no = jnum(ln, "\"line\":");
                CHECK(json_line(ln) && no >= 1 && no <= 400 && !seen[no]);
                if (no >= 1 && no <= 400) seen[no] = 1;
                ++total;
            }
            free(text);
        }
        CHECK(total == 400);
    }
    env_close(&v, l);
}

int main(void)
{
    apx_mutex_init(&g_logmu);
    gptps_set_log_sink(sink, NULL);
#if defined(_WIN32)
    snprintf(g_root, sizeof g_root, "%s/statslog_tmp_%d", STATSLOG_TMP, (int)_getpid());
#else
    snprintf(g_root, sizeof g_root, "%s/statslog_tmp_%d", STATSLOG_TMP, (int)getpid());
#endif
    rm_tree(g_root);
    if (mk(g_root) != 0) { printf("FAIL: cannot make %s\n", g_root); return 1; }
    test_open_refusals();
    test_durations();
    test_line();
    test_rotation();
    test_restart();
    test_retention();
    test_settings();
    test_failures();
    test_rows();
    test_localtime();
    test_threads();
    rm_tree(g_root);
    CHECK(!is_dir(g_root));
    gptps_set_log_sink(NULL, NULL);
    apx_mutex_destroy(&g_logmu);
    if (fails) { printf("%d of %d statslog checks failed\n", fails, checks); return 1; }
    printf("all %d statslog checks passed\n", checks);
    return 0;
}
