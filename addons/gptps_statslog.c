/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_statslog.c - statistics history on disk (see gptps_statslog.h).
 *
 * Structure: two mutexes of the add-on's own. `io` serializes gptps_statslog_write - the
 * snapshot, the line, the file, rotation and retention all run under it, on the host's
 * thread. `mu` guards the configuration (which the settings accessors change) and the
 * health counters; it is only ever held for a copy, so a health call or a settings
 * change never waits for file I/O. Order: io -> mu; the engine's settings lock comes
 * before both (a write accessor runs holding it). WARNs are composed while a lock is
 * held and logged after both are released.
 *
 * Time: the wall clock (SL_WALL_MS) decides the line's stamp, the periods and
 * retention; the engine's monotonic clock (SL_MONO_MS) gives uptime_ms and paces the
 * WARNs. Local time comes from SL_LOCAL_SECS. All three are macros a test defines first,
 * so periods, DST and the once-a-minute WARNs are driven deterministically. Calendar
 * arithmetic is done here (days <-> civil date), so UTC needs no gmtime at all and
 * nothing depends on time_t's range beyond the local-time call.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps_statslog.h"
#include "addon_compat.h"   /* portable mutex, apx_fseek / apx_ftell, apx_file_info */

#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if !defined(_WIN32)
#  include <dirent.h>
#  include <sys/stat.h>
#endif

/* ---- the clocks (a test defines these before including this file) ---- */
#ifndef SL_WALL_MS
#  define SL_WALL_MS() sl_wall_ms()
#endif
#ifndef SL_MONO_MS
#  define SL_MONO_MS() gptps_now_ms(NULL)
#endif
#ifndef SL_LOCAL_SECS
#  define SL_LOCAL_SECS(t, out) sl_local_secs((t), (out))
#endif

#define SL_WARN_MS      60000u                 /* a condition WARNs at most once in this long */
#define SL_MAX_SECS     3155760000LL           /* 100 years of 365.25 days */
#define SL_MAX_MONTHS   1200
#define SL_ANCHOR       (4LL * 86400)          /* Monday 1970-01-05 00:00 (1970-01-01 was a Thursday) */
#define SL_MAX_UNIX     253402300799LL         /* 9999-12-31T23:59:59Z: four-digit years */
#define SL_ROWS_INIT    64u
#define SL_ROWS_TRIES   4
#define SL_SCAN_MAX     (1u << 20)
#define SL_SEQ_MAX      999999u
#define SL_DUR_TEXT     16                     /* the longest valid value is 11 characters */
#define SL_DEF_PREFIX   "gptps-stats"
#define SL_PATH_MAX     (GPTPS_STATSLOG_DIR_MAX + GPTPS_STATSLOG_NAME_MAX + 8)
#define SL_WARN_LEN     1400
#define SL_WARNS        8
#define SL_NONE         INT64_MAX               /* next_due: no file will age out */

enum { W_CLOCK = 0, W_OPEN, W_ROTATE, W_WRITE, W_SCAN, W_TRUNC, W_DELETE, W_ROWS, W_NOMEM, W_N };
enum { D_NONE = 0, D_SECS, D_MONTHS };

typedef struct {
    int     kind;                  /* D_NONE, D_SECS, D_MONTHS */
    int64_t n;                     /* seconds, or months */
    char    text[SL_DUR_TEXT];     /* exactly as given (the setting reads it back) */
} sl_dur;

/* What one write works from: a copy of the live configuration, taken under mu. */
typedef struct {
    sl_dur   rotate, keep;
    uint64_t rotate_bytes;
    uint32_t keep_files;
    int      localtime;
    unsigned gen;                  /* bumped by a rotate / localtime change */
    unsigned rgen;                 /* bumped by a change that makes retention due */
} sl_cfg;

typedef struct {
    int64_t  stamp;                /* UTC seconds, from the name */
    uint32_t seq;
    uint8_t  reg;                  /* a regular file */
    uint8_t  del;                  /* marked by retention */
} sl_ent;

typedef struct { sl_ent *v; size_t n, cap; int truncated; } sl_list;

typedef struct { int n; char m[SL_WARNS][SL_WARN_LEN]; } sl_warns;

struct gptps_statslog {
    gptps       *e;
    gptps_stats *s;
    apx_mutex    io, mu;

    /* configuration (mu) */
    char     dir[GPTPS_STATSLOG_DIR_MAX];
    char     prefix[GPTPS_STATSLOG_PREFIX_MAX + 1];
    sl_cfg   c;
    int      installing;           /* open is registering: dir / prefix may take a file's value */

    /* health (mu) */
    gptps_statslog_health_info h;
    uint64_t w_last[W_N];
    unsigned char w_any[W_N];
    uint64_t open_ms;
    uint64_t line_no;

    /* the file and the buffers (io) */
    FILE    *f;
    char     cur_name[GPTPS_STATSLOG_NAME_MAX];
    int64_t  cur_stamp, cur_k;
    uint32_t cur_seq;
    int      cur_valid;            /* cur_stamp / cur_seq name the last file written, even after a
                                    * failure dropped its handle: retention never deletes it */
    unsigned cur_gen;
    uint64_t cur_size;
    int      ret_init;
    unsigned ret_gen;
    int64_t  next_due;             /* unix seconds at which a file ages out, or SL_NONE */
    gptps_stats_row *rows;
    size_t   rows_cap;
    char    *line;
    size_t   line_cap;
};

/* ======================================================================== clocks */

static APX_UNUSED uint64_t sl_wall_ms(void)
{
#if defined(_WIN32)
    FILETIME ft;
    uint64_t t;
    GetSystemTimeAsFileTime(&ft);                       /* 100 ns ticks since 1601 */
    t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return t / 10000u - 11644473600000ull;
#elif defined(CLOCK_REALTIME)
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
    return (uint64_t)time(NULL) * 1000u;
#else
    return (uint64_t)time(NULL) * 1000u;
#endif
}

static int64_t sl_floordiv(int64_t a, int64_t b)       /* b > 0 */
{
    int64_t q = a / b;
    if ((a % b) < 0) --q;
    return q;
}

/* Days since 1970-01-01 of a proleptic Gregorian date, and back (H. Hinnant's algorithms). */
static int64_t sl_days(int64_t y, unsigned m, unsigned d)
{
    int64_t era;
    unsigned yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153u * (m > 2 ? m - 3 : m + 9) + 2u) / 5u + d - 1u;
    doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
static void sl_civil(int64_t z, int64_t *y, unsigned *m, unsigned *d)
{
    int64_t era;
    unsigned doe, yoe, doy, mp;
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);
    yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    mp = (5u * doy + 2u) / 153u;
    *d = doy - (153u * mp + 2u) / 5u + 1u;
    *m = mp < 10u ? mp + 3u : mp - 9u;
    *y = (int64_t)yoe + era * 400 + (*m <= 2u);
}
static unsigned sl_mdays(int64_t y, unsigned m)
{
    static const unsigned char D[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    if (m < 1 || m > 12) return 0;                  /* no such month: no day fits it */
    return (m == 2 && leap) ? 29u : D[m - 1];
}

/* Broken-down fields of a UTC (or local-wall) second count. */
typedef struct { int64_t y; unsigned mo, d, h, mi, s; } sl_tm;
static void sl_split(int64_t t, sl_tm *o)
{
    int64_t days = sl_floordiv(t, 86400), sod = t - days * 86400;
    sl_civil(days, &o->y, &o->mo, &o->d);
    o->h = (unsigned)(sod / 3600); o->mi = (unsigned)(sod / 60 % 60); o->s = (unsigned)(sod % 60);
}

/* Local wall-clock seconds (the local date and time, counted as if it were UTC) of the
 * UTC instant t. 0, or -1 when the platform cannot tell. */
static APX_UNUSED int sl_local_secs(int64_t t, int64_t *out)
{
#if defined(_WIN32)
    FILETIME ft;
    SYSTEMTIME su, sl;
    uint64_t u;
    if (t < -11644473600LL) return -1;
    u = (uint64_t)(t + 11644473600LL) * 10000000u;
    ft.dwLowDateTime = (DWORD)(u & 0xffffffffu); ft.dwHighDateTime = (DWORD)(u >> 32);
    if (!FileTimeToSystemTime(&ft, &su) || !SystemTimeToTzSpecificLocalTime(NULL, &su, &sl)) return -1;
    *out = sl_days((int64_t)sl.wYear, sl.wMonth, sl.wDay) * 86400 +
           (int64_t)sl.wHour * 3600 + (int64_t)sl.wMinute * 60 + (int64_t)sl.wSecond;
    return 0;
#else
    time_t tt = (time_t)t;
    struct tm tm;
    if ((int64_t)tt != t || !localtime_r(&tt, &tm)) return -1;
    *out = sl_days((int64_t)tm.tm_year + 1900, (unsigned)tm.tm_mon + 1u, (unsigned)tm.tm_mday) * 86400 +
           (int64_t)tm.tm_hour * 3600 + (int64_t)tm.tm_min * 60 + (int64_t)tm.tm_sec;
    return 0;
#endif
}

static int sl_local(int lt, int64_t t, int64_t *out)
{
    if (!lt) { *out = t; return 0; }
    return SL_LOCAL_SECS(t, out);
}

/* The UTC instant of the local wall time PL (t is an instant near it, Lt its local time). */
static int64_t sl_to_utc(int lt, int64_t PL, int64_t t, int64_t Lt)
{
    int64_t g, Lg;
    if (!lt) return PL;
    g = PL - (Lt - t);
    if (sl_local(lt, g, &Lg) != 0) return g;
    return PL - (Lg - g);
}

/* The period t falls in: its index k and its start P (UTC). -1 if local time is unknown. */
static int sl_period(const sl_cfg *c, int64_t t, int64_t *k, int64_t *P)
{
    int64_t L, PL;
    if (sl_local(c->localtime, t, &L) != 0) return -1;
    if (c->rotate.kind == D_SECS) {
        *k = sl_floordiv(L - SL_ANCHOR, c->rotate.n);
        PL = SL_ANCHOR + *k * c->rotate.n;
    } else {
        int64_t y, mi, smi, sy;
        unsigned m, d;
        sl_civil(sl_floordiv(L, 86400), &y, &m, &d);
        mi = (y - 1970) * 12 + (int64_t)m - 1;
        *k = sl_floordiv(mi, c->rotate.n);
        smi = *k * c->rotate.n;
        sy = sl_floordiv(smi, 12);
        PL = sl_days(1970 + sy, (unsigned)(smi - sy * 12) + 1u, 1u) * 86400;
    }
    *P = sl_to_utc(c->localtime, PL, t, L);
    return 0;
}

/* The local wall time L plus n calendar months, the day of month cut to the month's length. */
static int64_t sl_add_months(int64_t L, int64_t n)
{
    int64_t days = sl_floordiv(L, 86400), sod = L - days * 86400, y, mi, ny;
    unsigned m, d, nm, dim;
    sl_civil(days, &y, &m, &d);
    mi = y * 12 + (int64_t)m - 1 + n;
    ny = sl_floordiv(mi, 12);
    nm = (unsigned)(mi - ny * 12) + 1u;
    dim = sl_mdays(ny, nm);
    return sl_days(ny, nm, d < dim ? d : dim) * 86400 + sod;
}

/* When a file whose period ended at `end` (UTC) has been over for `keep`. */
static int64_t sl_deadline(const sl_cfg *c, int64_t end)
{
    int64_t L;
    if (c->keep.kind == D_SECS) return end + c->keep.n;
    if (sl_local(c->localtime, end, &L) != 0) return SL_NONE;   /* unknown: never by age */
    return sl_to_utc(c->localtime, sl_add_months(L, c->keep.n), end, L);
}

/* ======================================================================== WARNs */

static int sl_warn_due(gptps_statslog *l, int k)     /* mu held */
{
    uint64_t now = SL_MONO_MS();
    if (l->w_any[k] && now >= l->w_last[k] && now - l->w_last[k] < SL_WARN_MS) return 0;
    l->w_any[k] = 1; l->w_last[k] = now;
    return 1;
}
static void sl_warn_flush(const sl_warns *w)
{
    int i;
    for (i = 0; i < w->n; ++i) gptps_log(NULL, GPTPS_LOG_WARN, w->m[i]);
}
static void sl_logf(const char *fmt, ...)
{
    char msg[SL_WARN_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    gptps_log(NULL, GPTPS_LOG_WARN, msg);
}

/* Count a failure, remember it as the last error, and queue its WARN if the condition
 * has not spoken in the last minute. Called with io held (or nothing), never mu. */
static void sl_fail(gptps_statslog *l, sl_warns *w, int cond, gptps_status st, uint64_t *ctr,
                    const char *fmt, ...)
{
    char msg[SL_WARN_LEN];
    va_list ap;
    int due;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    apx_mutex_lock(&l->mu);
    if (ctr) ++*ctr;
    l->h.last_error = (int32_t)st;
    memcpy(l->h.last_error_text, msg, sizeof l->h.last_error_text - 1);
    l->h.last_error_text[sizeof l->h.last_error_text - 1] = 0;
    due = sl_warn_due(l, cond);
    apx_mutex_unlock(&l->mu);
    if (due && w->n < SL_WARNS) memcpy(w->m[w->n++], msg, sizeof msg);
}

/* A value as it may be shown in a message: printable ASCII, at most 64 characters. */
static void sl_quote(char *out, size_t cap, const char *v)
{
    size_t i, n = 0;
    if (!v) { snprintf(out, cap, "(null)"); return; }
    for (i = 0; v[i] && n + 4 < cap && i < 64; ++i) {
        unsigned char ch = (unsigned char)v[i];
        out[n++] = (ch < 0x20 || ch > 0x7e || ch == '"' || ch == '\\') ? '?' : (char)ch;
    }
    if (v[i] && n + 4 < cap) { out[n++] = '.'; out[n++] = '.'; out[n++] = '.'; }
    out[n] = 0;
}

/* ======================================================================== validation */

#define SL_DUR_FORMS "a whole number from 1 (no sign, no leading zero, no space) followed by s, m (minutes), " \
                     "h, d or w - such as 30s, 15m, 6h, 1d, 36h, 1w - or month / Nmonth (N from 1 to 1200) for " \
                     "calendar months; at most 100 years"

/* 0 and *out set, or -1 (out untouched). NULL and "" are D_NONE. */
static int sl_parse_dur(const char *v, sl_dur *out)
{
    sl_dur d;
    const char *p = v;
    int64_t n = 0;
    memset(&d, 0, sizeof d);
    if (!v || !*v) { *out = d; return 0; }
    if (strlen(v) >= sizeof d.text) return -1;
    if (strcmp(v, "month") == 0) { d.kind = D_MONTHS; d.n = 1; }
    else {
        if (*p < '1' || *p > '9') return -1;
        while (*p >= '0' && *p <= '9') {
            n = n * 10 + (*p - '0');
            if (n > SL_MAX_SECS) return -1;
            ++p;
        }
        if (strcmp(p, "month") == 0) {
            if (n > SL_MAX_MONTHS) return -1;
            d.kind = D_MONTHS; d.n = n;
        } else {
            int64_t unit;
            if (!p[0] || p[1]) return -1;
            switch (p[0]) {
                case 's': unit = 1; break;
                case 'm': unit = 60; break;
                case 'h': unit = 3600; break;
                case 'd': unit = 86400; break;
                case 'w': unit = 604800; break;
                default: return -1;
            }
            if (n > SL_MAX_SECS / unit) return -1;
            d.kind = D_SECS; d.n = n * unit;
        }
    }
    memcpy(d.text, v, strlen(v) + 1);
    *out = d;
    return 0;
}

static int sl_prefix_ok(const char *p)
{
    size_t i, n = p ? strlen(p) : 0;
    if (n < 1 || n > GPTPS_STATSLOG_PREFIX_MAX) return 0;
    for (i = 0; i < n; ++i) {
        char c = p[i];
        int alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (i == 0 ? !alnum : !(alnum || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

static int sl_is_sep(char c)
{
#if defined(_WIN32)
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

/* Copy dir into out without its trailing separators (but a root keeps its own). 0, or -1
 * when it is empty or too long. */
static int sl_norm_dir(const char *dir, char *out)
{
    size_t n = dir ? strlen(dir) : 0;
    if (n == 0 || n >= GPTPS_STATSLOG_DIR_MAX) return -1;
    while (n > 1 && sl_is_sep(dir[n - 1])) {
#if defined(_WIN32)
        if (n == 3 && dir[1] == ':') break;             /* "C:\" is a root; "C:" is not */
#endif
        --n;
    }
    memcpy(out, dir, n);
    out[n] = 0;
    return 0;
}

static int sl_is_dir(const char *dir)
{
#if defined(_WIN32)
    DWORD a = GetFileAttributesA(dir);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

/* "" when dir is usable, else why not. */
static const char *sl_dir_problem(const char *dir, char *norm)
{
    if (!dir || !*dir) return "is required (an existing directory)";
    if (sl_norm_dir(dir, norm) != 0) return "is longer than GPTPS_STATSLOG_DIR_MAX - 1 bytes";
    if (!sl_is_dir(norm)) return "is not an existing directory (it is not created)";
    return "";
}

#define SL_PREFIX_RULE "1 to 64 characters of A-Z a-z 0-9 . _ -, beginning with a letter or digit"

/* ======================================================================== names */

/* "<prefix>-YYYYMMDDTHHMMSSZ[.<seq>].jsonl". Every field is reduced to its digits'
 * range first, so the length is provably bounded (94 bytes). */
static void sl_name(char *buf, size_t cap, const char *prefix, int64_t stamp, uint32_t seq)
{
    sl_tm t;
    sl_split(stamp, &t);
    if (seq)
        snprintf(buf, cap, "%.64s-%04u%02u%02uT%02u%02u%02uZ.%u.jsonl", prefix,
                 (unsigned)(t.y % 10000), t.mo % 100u, t.d % 100u, t.h % 100u, t.mi % 100u, t.s % 100u,
                 (unsigned)(seq % 1000000u));
    else
        snprintf(buf, cap, "%.64s-%04u%02u%02uT%02u%02u%02uZ.jsonl", prefix,
                 (unsigned)(t.y % 10000), t.mo % 100u, t.d % 100u, t.h % 100u, t.mi % 100u, t.s % 100u);
}

static void sl_path(char *buf, size_t cap, const char *dir, const char *name)
{
    size_t n = strlen(dir);
    snprintf(buf, cap, "%.1023s%s%.127s", dir, (n && sl_is_sep(dir[n - 1])) ? "" : "/", name);
}

static int sl_digits(const char *p, int n, unsigned *out)
{
    int i;
    unsigned v = 0;
    for (i = 0; i < n; ++i) {
        if (p[i] < '0' || p[i] > '9') return 0;
        v = v * 10u + (unsigned)(p[i] - '0');
    }
    *out = v;
    return 1;
}

/* The strict parse: 1 and the stamp and seq when `name` is exactly one of this prefix's
 * names, else 0. Every character is checked; nothing is skipped or globbed. */
static int sl_parse_name(const char *name, const char *prefix, int64_t *stamp, uint32_t *seq)
{
    size_t pl = strlen(prefix);
    const char *p;
    unsigned y, mo, d, h, mi, s, n = 0;
    if (strncmp(name, prefix, pl) != 0) return 0;
    p = name + pl;
    if (*p++ != '-') return 0;
    if (!sl_digits(p, 4, &y) || !sl_digits(p + 4, 2, &mo) || !sl_digits(p + 6, 2, &d)) return 0;
    if (p[8] != 'T' || !sl_digits(p + 9, 2, &h) || !sl_digits(p + 11, 2, &mi) || !sl_digits(p + 13, 2, &s)) return 0;
    if (p[15] != 'Z') return 0;
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > sl_mdays((int64_t)y, mo) || h > 23 || mi > 59 || s > 59)
        return 0;
    p += 16;
    if (strcmp(p, ".jsonl") != 0) {
        int k = 0;
        if (p[0] != '.' || p[1] < '1' || p[1] > '9') return 0;
        for (++p; *p >= '0' && *p <= '9'; ++p) {
            if (++k > 6) return 0;
            n = n * 10u + (unsigned)(*p - '0');
        }
        if (strcmp(p, ".jsonl") != 0) return 0;
    }
    *stamp = sl_days((int64_t)y, mo, d) * 86400 + (int64_t)h * 3600 + (int64_t)mi * 60 + (int64_t)s;
    *seq = n;
    return 1;
}

/* ======================================================================== listing */

static int sl_ent_cmp(const void *a, const void *b)
{
    const sl_ent *x = (const sl_ent *)a, *y = (const sl_ent *)b;
    if (x->stamp != y->stamp) return x->stamp < y->stamp ? -1 : 1;
    if (x->seq != y->seq) return x->seq < y->seq ? -1 : 1;
    return 0;
}

/* Add one; 0, or -1 when memory ran out (the list stays valid). Past SL_SCAN_MAX it is
 * marked truncated and the entry is left out. */
static int sl_list_add(sl_list *L, int64_t stamp, uint32_t seq, int reg)
{
    if (L->n == L->cap) {
        size_t nc = L->cap ? L->cap * 2 : 64;
        sl_ent *v;
        if (L->cap >= SL_SCAN_MAX) { L->truncated = 1; return 0; }
        if (nc > SL_SCAN_MAX) nc = SL_SCAN_MAX;
        v = (sl_ent *)realloc(L->v, nc * sizeof *v);
        if (!v) { L->truncated = 1; return -1; }
        L->v = v; L->cap = nc;
    }
    L->v[L->n].stamp = stamp; L->v[L->n].seq = seq;
    L->v[L->n].reg = (uint8_t)(reg ? 1 : 0); L->v[L->n].del = 0;
    ++L->n;
    return 0;
}

/* List this prefix's names in dir, sorted oldest first. 0, or -1 (counted, WARNed). */
static int sl_scan(gptps_statslog *l, const char *dir, const char *prefix, sl_list *L, sl_warns *w)
{
    int oom = 0;
    apx_mutex_lock(&l->mu); ++l->h.retention_passes; apx_mutex_unlock(&l->mu);
#if defined(_WIN32)
    {
        char pat[SL_PATH_MAX];
        WIN32_FIND_DATAA fd;
        HANDLE hf;
        sl_path(pat, sizeof pat, dir, "*");
        hf = FindFirstFileA(pat, &fd);
        if (hf == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES) return 0;
            sl_fail(l, w, W_SCAN, GPTPS_E_IO, &l->h.scan_failures,
                    "gptps_statslog: cannot list %.1023s (Windows error %lu): no retention or resume this "
                    "pass", dir, (unsigned long)err);
            return -1;
        }
        do {
            int64_t stamp; uint32_t seq;
            if (sl_parse_name(fd.cFileName, prefix, &stamp, &seq)) {
                int reg = !(fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                                                   FILE_ATTRIBUTE_DEVICE));
                if (sl_list_add(L, stamp, seq, reg) != 0) oom = 1;
            }
        } while (FindNextFileA(hf, &fd));
        FindClose(hf);
    }
#else
    {
        DIR *d = opendir(dir);
        struct dirent *de;
        if (!d) {
            int err = errno;
            sl_fail(l, w, W_SCAN, GPTPS_E_IO, &l->h.scan_failures,
                    "gptps_statslog: cannot list %.1023s (%s): no retention or resume this pass", dir, strerror(err));
            return -1;
        }
        while ((de = readdir(d)) != NULL) {
            int64_t stamp; uint32_t seq;
            if (sl_parse_name(de->d_name, prefix, &stamp, &seq)) {
                char path[SL_PATH_MAX];
                struct stat st;
                sl_path(path, sizeof path, dir, de->d_name);
                if (sl_list_add(L, stamp, seq, lstat(path, &st) == 0 && S_ISREG(st.st_mode)) != 0) oom = 1;
            }
        }
        closedir(d);
    }
#endif
    if (oom)
        sl_fail(l, w, W_NOMEM, GPTPS_E_NOMEM, &l->h.nomem,
                "gptps_statslog: no memory to list %.1023s past %lu files; this pass sees only those, which "
                "can only make it delete less", dir, (unsigned long)L->n);
    if (L->truncated) {
        apx_mutex_lock(&l->mu); ++l->h.scan_truncated; apx_mutex_unlock(&l->mu);
        if (!oom)
            sl_fail(l, w, W_TRUNC, GPTPS_E_FULL, NULL,
                    "gptps_statslog: %.1023s holds more than %lu files of prefix %.64s; this pass sees only "
                    "the first %lu listed, which can only make it delete less", dir,
                    (unsigned long)SL_SCAN_MAX, prefix, (unsigned long)SL_SCAN_MAX);
    }
    if (L->n > 1) qsort(L->v, L->n, sizeof *L->v, sl_ent_cmp);
    return 0;
}

/* ======================================================================== the line */

typedef struct { gptps_statslog *l; size_t n; int oom; } sl_buf;

static void b_put(sl_buf *b, const char *s, size_t n)
{
    gptps_statslog *l = b->l;
    if (b->oom) return;
    if (l->line_cap - b->n < n + 1) {
        size_t nc = l->line_cap ? l->line_cap : 4096;
        char *p;
        while (nc - b->n < n + 1) nc *= 2;
        p = (char *)realloc(l->line, nc);
        if (!p) { b->oom = 1; return; }
        l->line = p; l->line_cap = nc;
    }
    memcpy(l->line + b->n, s, n);
    b->n += n;
    l->line[b->n] = 0;
}
static void b_s(sl_buf *b, const char *s) { b_put(b, s, strlen(s)); }
static void b_u64(sl_buf *b, const char *key, uint64_t v)
{
    char t[96];
    int k = snprintf(t, sizeof t, ",\"%.48s\":%llu", key, (unsigned long long)v);
    if (k > 0) b_put(b, t, (size_t)k);
}
static void b_bool(sl_buf *b, const char *key, int v)
{
    char t[80];
    int k = snprintf(t, sizeof t, ",\"%.48s\":%s", key, v ? "true" : "false");
    if (k > 0) b_put(b, t, (size_t)k);
}

/* A JSON string: escapes ", \ and controls, and replaces bytes that are not well-formed
 * UTF-8 (overlongs, surrogates, past U+10FFFF, cut sequences) with U+FFFD. At most n bytes. */
static void b_jstr(sl_buf *b, const char *s, size_t n)
{
    size_t i = 0;
    b_put(b, "\"", 1);
    while (i < n && s[i]) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            if (c == '"' || c == '\\') { char e[2]; e[0] = '\\'; e[1] = (char)c; b_put(b, e, 2); }
            else if (c < 0x20) { char e[8]; snprintf(e, sizeof e, "\\u%04x", (unsigned)c); b_put(b, e, 6); }
            else b_put(b, (const char *)&s[i], 1);
            ++i;
        } else {
            size_t len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 0, k;
            unsigned long cp = len == 4 ? (c & 0x07u) : len == 3 ? (c & 0x0Fu) : (c & 0x1Fu);
            int ok = len >= 2 && c < 0xF5 && i + len <= n;
            for (k = 1; ok && k < len; ++k) {
                unsigned char cc = (unsigned char)s[i + k];
                if ((cc & 0xC0u) != 0x80u) ok = 0;
                else cp = (cp << 6) | (cc & 0x3Fu);
            }
            if (ok && ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
                       cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))) ok = 0;
            if (ok) { b_put(b, s + i, len); i += len; }
            else { b_put(b, "\xEF\xBF\xBD", 3); ++i; }
        }
    }
    b_put(b, "\"", 1);
}

/* A row's p50 / p90 / p99 of one histogram, as "<what>_p50_ms" ... (gptps_stats_percentile:
 * the largest value of the bucket, so never under the true figure and under 25% over it).
 * Absent when the row has no sample in that histogram - no histogram table, or nothing
 * measured yet: a 0 there would read as "instant". */
static void b_pcts(sl_buf *b, const gptps_stats_counters *c, unsigned which, const char *what)
{
    static const double q[3] = { 0.50, 0.90, 0.99 };
    static const char *const nm[3] = { "p50", "p90", "p99" };
    char key[32];
    uint64_t v;
    int i;
    for (i = 0; i < 3; ++i) {
        if (gptps_stats_percentile(c, which, q[i], &v) != GPTPS_OK) return;
        snprintf(key, sizeof key, "%s_%s_ms", what, nm[i]);
        b_u64(b, key, v);
    }
}

/* The counters as "key":value pairs; the first without a leading comma when !lead. */
static void b_counters(sl_buf *b, const gptps_stats_counters *c, int lead)
{
    char t[64];
    int k = snprintf(t, sizeof t, "%s\"queued\":%llu", lead ? "," : "", (unsigned long long)c->queued);
    if (k > 0) b_put(b, t, (size_t)k);
    b_u64(b, "started", c->started);
    b_u64(b, "finished", c->finished);       b_u64(b, "failed", c->failed);
    b_u64(b, "retried", c->retried);         b_u64(b, "dead_lettered", c->dead_lettered);
    b_u64(b, "dropped", c->dropped);         b_u64(b, "cancelled", c->cancelled);
    b_u64(b, "terminal", c->terminal);       b_u64(b, "pending", c->pending);
    b_u64(b, "in_flight", c->in_flight);     b_u64(b, "wait_samples", c->wait_samples);
    b_u64(b, "wait_ms_sum", c->wait_ms_sum); b_u64(b, "wait_ms_max", c->wait_ms_max);
    b_u64(b, "run_samples", c->run_samples); b_u64(b, "run_ms_sum", c->run_ms_sum);
    b_u64(b, "run_ms_max", c->run_ms_max);   b_u64(b, "measures_dropped", c->measures_dropped);
    b_u64(b, "oldest_pending_age_ms", c->oldest_pending_age_ms);
    b_pcts(b, c, GPTPS_STATS_LAT_WAIT, "wait");
    b_pcts(b, c, GPTPS_STATS_LAT_RUN, "run");
}

/* One snapshot into l->rows, growing it (bounded tries) while the stats object has more
 * rows than fit. The stats lock is the snapshot's own and is released when it returns,
 * so every allocation here is outside it. *n: rows written; *missing: rows not. */
static gptps_status sl_snapshot(gptps_statslog *l, gptps_stats_counters *tot, gptps_stats_health_info *h,
                                size_t *n, size_t *missing, sl_warns *w)
{
    int tries;
    size_t needed = 0;
    gptps_status st = GPTPS_OK;
    *n = 0; *missing = 0;
    if (!l->rows) {
        l->rows = (gptps_stats_row *)malloc(SL_ROWS_INIT * sizeof *l->rows);
        l->rows_cap = l->rows ? SL_ROWS_INIT : 0;
    }
    for (tries = 0; ; ++tries) {
        size_t nc;
        gptps_stats_row *p;
        memset(tot, 0, sizeof *tot); tot->struct_size = sizeof *tot;
        memset(h, 0, sizeof *h); h->struct_size = sizeof *h;
        st = gptps_stats_snapshot(l->s, tot, h, l->rows, sizeof *l->rows, l->rows_cap, &needed);
        if (st == GPTPS_OK) { *n = needed; return GPTPS_OK; }
        if (st != GPTPS_E_FULL) return st;
        if (tries + 1 >= SL_ROWS_TRIES) break;
        nc = needed + needed / 4 + 8;
        p = (gptps_stats_row *)realloc(l->rows, nc * sizeof *p);
        if (!p) {
            sl_fail(l, w, W_NOMEM, GPTPS_E_NOMEM, &l->h.nomem,
                    "gptps_statslog: no memory for %lu task rows; this line carries %lu (tasks_missing says how "
                    "many are not in it)", (unsigned long)nc, (unsigned long)l->rows_cap);
            break;
        }
        l->rows = p; l->rows_cap = nc;
    }
    *n = l->rows_cap < needed ? l->rows_cap : needed;
    *missing = needed - *n;
    sl_fail(l, w, W_ROWS, GPTPS_E_NOMEM, &l->h.rows_missing,
            "gptps_statslog: %lu of %lu task rows are not in line %llu (tasks_missing says so in the line)",
            (unsigned long)*missing, (unsigned long)needed, (unsigned long long)l->line_no);
    return GPTPS_E_NOMEM;
}

/* Build the line into l->line. Its length, or 0 when memory ran out. */
static size_t sl_build(gptps_statslog *l, uint64_t now_ms, uint64_t uptime, uint64_t line_no,
                       const gptps_stats_counters *tot, const gptps_stats_health_info *h,
                       size_t nrows, size_t missing, const gptps_statslog_health_info *me)
{
    sl_buf b;
    sl_tm t;
    char head[160];
    size_t i;
    int k;
    b.l = l; b.n = 0; b.oom = 0;
    sl_split((int64_t)(now_ms / 1000u), &t);
    k = snprintf(head, sizeof head, "{\"v\":1,\"ts\":\"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ\"",
                 (unsigned)(t.y % 10000), t.mo % 100u, t.d % 100u, t.h % 100u, t.mi % 100u, t.s % 100u,
                 (unsigned)(now_ms % 1000u));
    if (k > 0) b_put(&b, head, (size_t)k);
    b_u64(&b, "unix_ms", now_ms);
    b_u64(&b, "uptime_ms", uptime);
    b_u64(&b, "line", line_no);
    b_s(&b, ",\"totals\":{");
    b_counters(&b, tot, 0);
    b_s(&b, "}");
    b_s(&b, ",\"stats\":{\"enabled\":");
    b_s(&b, h->enabled ? "true" : "false");
    b_u64(&b, "resumes", h->resumes);                 b_u64(&b, "gauges_since_ms", h->gauges_since_ms);
    b_u64(&b, "handles_untracked", h->handles_untracked); b_u64(&b, "orphans_dropped", h->orphans_dropped);
    b_u64(&b, "late_absorbed", h->late_absorbed);     b_u64(&b, "tasks", h->tasks);
    b_u64(&b, "tasks_cap", h->tasks_cap);             b_u64(&b, "types_folded", h->types_folded);
    b_bool(&b, "types_folded_more", (int)h->types_folded_more);
    b_u64(&b, "measure_tables_refused", h->measure_tables_refused);
    b_u64(&b, "nomem", h->nomem);
    b_u64(&b, "handles_peak", h->handles_peak);       b_u64(&b, "handles_needed", h->handles_needed);
    b_u64(&b, "hist_tables_refused", h->hist_tables_refused);
    b_s(&b, "}");
    b_u64(&b, "tasks_total", (uint64_t)(nrows + missing));
    b_u64(&b, "tasks_missing", (uint64_t)missing);
    b_s(&b, ",\"tasks\":[");
    for (i = 0; i < nrows; ++i) {
        const gptps_stats_row *r = &l->rows[i];
        size_t nl = 0;
        while (nl < sizeof r->name && r->name[nl]) ++nl;
        b_s(&b, i ? ",{\"name\":" : "{\"name\":");
        b_jstr(&b, r->name, nl);
        b_bool(&b, "other", (r->flags & GPTPS_STATS_ROW_OTHER) != 0);
        b_counters(&b, &r->c, 1);
        b_s(&b, "}");
    }
    b_s(&b, "]");
    k = snprintf(head, sizeof head, ",\"log\":{\"lines_lost\":%llu", (unsigned long long)me->lines_lost);
    if (k > 0) b_put(&b, head, (size_t)k);
    b_u64(&b, "write_failures", me->write_failures);   b_u64(&b, "open_failures", me->open_failures);
    b_u64(&b, "rotate_failures", me->rotate_failures); b_u64(&b, "delete_failures", me->delete_failures);
    b_u64(&b, "scan_failures", me->scan_failures);     b_u64(&b, "rows_missing", me->rows_missing);
    b_u64(&b, "nomem", me->nomem);
    b_s(&b, "}}\n");
    return b.oom ? 0 : b.n;
}

/* ======================================================================== files */

static void sl_set_current(gptps_statslog *l, const char *name)
{
    apx_mutex_lock(&l->mu);
    snprintf(l->h.current_file, sizeof l->h.current_file, "%.127s", name);
    apx_mutex_unlock(&l->mu);
}

static void sl_drop_file(gptps_statslog *l)
{
    if (l->f) fclose(l->f);
    l->f = NULL;
    l->cur_name[0] = 0;
    sl_set_current(l, "");
}

/* Open (create or resume) the file (stamp, seq) and make it current. 0, or -1 with errno
 * in *err and nothing changed. */
static int sl_open_file(gptps_statslog *l, const char *dir, const char *prefix, int64_t stamp, uint32_t seq,
                        int *err, int *created)
{
    char name[GPTPS_STATSLOG_NAME_MAX], path[SL_PATH_MAX];
    long long size = 0, mt = 0;
    int existed, need_nl = 0;
    apx_off end = 0;
    FILE *f;
    sl_name(name, sizeof name, prefix, stamp, seq);
    sl_path(path, sizeof path, dir, name);
    existed = apx_file_info(path, &size, &mt) == 1;
    if (existed && size > 0) {                         /* a crash mid-line leaves no newline */
        FILE *r = fopen(path, "rb");
        if (r) {
            if (apx_fseek(r, -1, SEEK_END) == 0) { int ch = fgetc(r); if (ch != EOF && ch != '\n') need_nl = 1; }
            fclose(r);
        }
    }
    errno = 0;
    f = fopen(path, "ab");
    if (!f) { *err = errno; return -1; }
    if (apx_fseek(f, 0, SEEK_END) != 0 || (end = apx_ftell(f)) < 0) { *err = errno; fclose(f); return -1; }
    if (need_nl) {
        if (fputc('\n', f) == EOF || fflush(f) != 0) { *err = errno; fclose(f); return -1; }
        ++end;
        apx_mutex_lock(&l->mu); ++l->h.bytes; apx_mutex_unlock(&l->mu);
    }
    if (l->f) fclose(l->f);
    l->f = f;
    l->cur_stamp = stamp; l->cur_seq = seq; l->cur_size = (uint64_t)end; l->cur_valid = 1;
    memcpy(l->cur_name, name, sizeof name);
    *created = !existed;
    apx_mutex_lock(&l->mu);
    if (existed) ++l->h.files_resumed; else ++l->h.files_started;
    snprintf(l->h.current_file, sizeof l->h.current_file, "%.127s", name);
    apx_mutex_unlock(&l->mu);
    return 0;
}

/* The highest seq the list has for stamp among regular files, and whether there is one. */
static int sl_maxseq(const sl_list *L, int64_t stamp, uint32_t *seq)
{
    size_t i;
    int found = 0;
    for (i = 0; i < L->n; ++i)
        if (L->v[i].stamp == stamp && L->v[i].reg && (!found || L->v[i].seq > *seq)) { *seq = L->v[i].seq; found = 1; }
    return found;
}

static uint64_t sl_file_size(const char *dir, const char *prefix, int64_t stamp, uint32_t seq)
{
    char name[GPTPS_STATSLOG_NAME_MAX], path[SL_PATH_MAX];
    long long size = 0, mt = 0;
    sl_name(name, sizeof name, prefix, stamp, seq);
    sl_path(path, sizeof path, dir, name);
    return apx_file_info(path, &size, &mt) == 1 && size > 0 ? (uint64_t)size : 0;
}

/* Make l->f the file this line goes in (see FILES / ALIGNMENT / SIZE in the header).
 * *listed: L holds the directory, for retention. *started: the file changed. */
static gptps_status sl_place(gptps_statslog *l, const sl_cfg *c, const char *dir, const char *prefix,
                             int64_t t, size_t len, sl_list *L, int *listed, int *started, sl_warns *w)
{
    int64_t k = 0, P = t;
    uint32_t seq = 0, ms = 0;
    int resume, rotating, err = 0, created = 0, have;
    if (c->rotate.kind != D_NONE && sl_period(c, t, &k, &P) != 0) {
        if (l->f) {                                     /* stay in the current file */
            sl_fail(l, w, W_CLOCK, GPTPS_E_IO, &l->h.rotate_failures,
                    "gptps_statslog: the local time of %lld is unknown to the platform; lines go on into "
                    "%.127s", (long long)t, l->cur_name);
            return GPTPS_E_IO;
        }
        sl_fail(l, w, W_CLOCK, GPTPS_E_IO, &l->h.lines_lost,
                "gptps_statslog: the local time of %lld is unknown to the platform; this line is lost",
                (long long)t);
        return GPTPS_E_IO;
    }
    resume = !l->f || c->gen != l->cur_gen || (c->rotate.kind != D_NONE && k != l->cur_k);
    if (!resume && !(c->rotate_bytes && l->cur_size > 0 && l->cur_size + len > c->rotate_bytes))
        return GPTPS_OK;
    rotating = l->f != NULL;                            /* a file to fall back on */
    if (sl_scan(l, dir, prefix, L, w) == 0) *listed = 1;
    if (resume) {
        if (c->rotate.kind == D_NONE) {
            size_t i = L->n;
            while (i > 0 && !L->v[i - 1].reg) --i;      /* the newest regular file of the prefix */
            if (i > 0) { P = L->v[i - 1].stamp; seq = L->v[i - 1].seq; have = 1; }
            else have = 0;
        } else {
            have = sl_maxseq(L, P, &seq);
        }
        if (have && c->rotate_bytes) {
            uint64_t sz = sl_file_size(dir, prefix, P, seq);
            if (sz > 0 && sz + len > c->rotate_bytes) {
                if (c->rotate.kind == D_NONE && t > P) { P = t; have = sl_maxseq(L, P, &ms); seq = have ? ms + 1 : 0; }
                else ++seq;
            }
        }
    } else {                                            /* the size limit, same period */
        if (c->rotate.kind == D_NONE && t > l->cur_stamp) P = t;
        else P = l->cur_stamp;
        have = sl_maxseq(L, P, &ms);
        if (P == l->cur_stamp) seq = (have && ms > l->cur_seq ? ms : l->cur_seq) + 1;
        else seq = have ? ms + 1 : 0;
    }
    if (seq > SL_SEQ_MAX) {
        if (rotating) {
            sl_fail(l, w, W_ROTATE, GPTPS_E_IO, &l->h.rotate_failures,
                    "gptps_statslog: %.127s: no file number is left in this period (the most is %u); lines go "
                    "on into the current file", l->cur_name, (unsigned)SL_SEQ_MAX);
            l->cur_k = k; l->cur_gen = c->gen;
            return GPTPS_E_IO;
        }
        seq = SL_SEQ_MAX;
    }
    if (rotating && P == l->cur_stamp && seq == l->cur_seq) {   /* the same file after all */
        l->cur_k = k; l->cur_gen = c->gen;
        return GPTPS_OK;
    }
    if (sl_open_file(l, dir, prefix, P, seq, &err, &created) != 0) {
        char name[GPTPS_STATSLOG_NAME_MAX];
        sl_name(name, sizeof name, prefix, P, seq);
        if (rotating) {
            sl_fail(l, w, W_ROTATE, GPTPS_E_IO, &l->h.rotate_failures,
                    "gptps_statslog: cannot start %.1023s/%.127s (%s); lines go on into %.127s, and the next "
                    "write tries again", dir, name, strerror(err), l->cur_name);
            return GPTPS_E_IO;
        }
        sl_fail(l, w, W_OPEN, GPTPS_E_IO, &l->h.open_failures,
                "gptps_statslog: cannot open %.1023s/%.127s (%s); this line is lost, and the next write tries "
                "again", dir, name, strerror(err));
        apx_mutex_lock(&l->mu); ++l->h.lines_lost; apx_mutex_unlock(&l->mu);
        return GPTPS_E_IO;
    }
    l->cur_k = k; l->cur_gen = c->gen;
    *started = 1;
    if (*listed && created && sl_list_add(L, P, seq, 1) == 0 && L->n > 1)
        qsort(L->v, L->n, sizeof *L->v, sl_ent_cmp);
    return GPTPS_OK;
}

/* RETENTION (see the header). L sorted oldest first. */
static gptps_status sl_retain(gptps_statslog *l, const sl_cfg *c, const char *dir, const char *prefix,
                              int64_t t, sl_list *L, sl_warns *w)
{
    gptps_status ret = GPTPS_OK;
    int64_t next = SL_NONE;
    size_t i;
    if (c->keep_files && L->n > c->keep_files)
        for (i = 0; i < L->n - c->keep_files; ++i) L->v[i].del = 1;
    if (c->keep.kind != D_NONE && L->n > 1) {
        int64_t above = 0;                              /* the stamp of the next newer group */
        int have_above = 0;
        i = L->n;
        while (i > 0) {
            size_t j = i;
            int64_t s = L->v[i - 1].stamp;
            while (j > 0 && L->v[j - 1].stamp == s) --j;    /* [j, i) share stamp s */
            if (have_above) {
                int64_t dl = sl_deadline(c, above);
                size_t q;
                for (q = j; q < i; ++q) {
                    if (dl != SL_NONE && t > dl) L->v[q].del = 1;
                    else if (!L->v[q].del && dl != SL_NONE && dl < next) next = dl + 1;
                }
            }
            above = s; have_above = 1;
            i = j;
        }
    }
    for (i = 0; i < L->n; ++i) {
        char name[GPTPS_STATSLOG_NAME_MAX], path[SL_PATH_MAX];
        if (!L->v[i].del) continue;
        if (l->cur_valid && L->v[i].stamp == l->cur_stamp && L->v[i].seq == l->cur_seq) continue;  /* never the current */
        sl_name(name, sizeof name, prefix, L->v[i].stamp, L->v[i].seq);
        sl_path(path, sizeof path, dir, name);
        if (!L->v[i].reg) {
            sl_fail(l, w, W_DELETE, GPTPS_E_IO, &l->h.delete_failures,
                    "gptps_statslog: retention would delete %.1023s/%.127s but it is not a regular file; it is left "
                    "alone (something else is using this add-on's names)", dir, name);
            if (ret == GPTPS_OK) ret = GPTPS_E_IO;
            continue;
        }
        errno = 0;
        if (remove(path) != 0) {
            int err = errno;
            sl_fail(l, w, W_DELETE, GPTPS_E_IO, &l->h.delete_failures,
                    "gptps_statslog: retention cannot delete %.1023s/%.127s (%s)", dir, name, strerror(err));
            if (ret == GPTPS_OK) ret = GPTPS_E_IO;
            continue;
        }
        apx_mutex_lock(&l->mu); ++l->h.files_deleted; apx_mutex_unlock(&l->mu);
    }
    l->next_due = next;
    return ret;
}

/* ======================================================================== write */

gptps_status gptps_statslog_write(gptps_statslog *l)
{
    sl_warns w;
    sl_cfg c;
    sl_list L;
    char dir[GPTPS_STATSLOG_DIR_MAX], prefix[GPTPS_STATSLOG_PREFIX_MAX + 1];
    gptps_stats_counters tot;
    gptps_stats_health_info sh;
    gptps_statslog_health_info me;
    gptps_status ret = GPTPS_OK, st;
    uint64_t now_ms, mono, line_no, uptime;
    size_t nrows = 0, missing = 0, len;
    int64_t t;
    int listed = 0, started = 0;
    if (!l) return GPTPS_E_INVAL;
    w.n = 0;
    memset(&L, 0, sizeof L);
    apx_mutex_lock(&l->io);
    apx_mutex_lock(&l->mu);
    c = l->c;
    memcpy(dir, l->dir, sizeof dir);
    memcpy(prefix, l->prefix, sizeof prefix);
    line_no = ++l->line_no;
    mono = SL_MONO_MS();
    uptime = mono >= l->open_ms ? mono - l->open_ms : 0;
    apx_mutex_unlock(&l->mu);

    now_ms = SL_WALL_MS();
    t = (int64_t)(now_ms / 1000u);
    if (now_ms / 1000u > (uint64_t)SL_MAX_UNIX) {
        sl_fail(l, &w, W_CLOCK, GPTPS_E_IO, &l->h.lines_lost,
                "gptps_statslog: the wall clock reads %llu ms, past year 9999; line %llu is lost",
                (unsigned long long)now_ms, (unsigned long long)line_no);
        ret = GPTPS_E_IO;
        goto out;
    }
    st = sl_snapshot(l, &tot, &sh, &nrows, &missing, &w);
    if (st != GPTPS_OK && st != GPTPS_E_NOMEM) {
        sl_fail(l, &w, W_ROWS, st, &l->h.lines_lost, "gptps_statslog: the stats snapshot failed (%s); line %llu "
                "is lost", gptps_strerror(st), (unsigned long long)line_no);
        ret = st;
        goto out;
    }
    if (st != GPTPS_OK) ret = st;
    apx_mutex_lock(&l->mu); me = l->h; apx_mutex_unlock(&l->mu);
    len = sl_build(l, now_ms, uptime, line_no, &tot, &sh, nrows, missing, &me);
    if (!len) {
        sl_fail(l, &w, W_NOMEM, GPTPS_E_NOMEM, &l->h.nomem, "gptps_statslog: no memory for line %llu; it is lost",
                (unsigned long long)line_no);
        apx_mutex_lock(&l->mu); ++l->h.lines_lost; apx_mutex_unlock(&l->mu);
        ret = GPTPS_E_NOMEM;
        goto out;
    }
    st = sl_place(l, &c, dir, prefix, t, len, &L, &listed, &started, &w);
    if (st != GPTPS_OK && ret == GPTPS_OK) ret = st;
    if (l->f) {
        errno = 0;
        if (fwrite(l->line, 1, len, l->f) != len || fflush(l->f) != 0) {
            int err = errno;
            sl_fail(l, &w, W_WRITE, GPTPS_E_IO, &l->h.write_failures,
                    "gptps_statslog: cannot write line %llu to %.1023s/%.127s (%s); it is lost, and the next "
                    "write opens the file again", (unsigned long long)line_no, dir, l->cur_name,
                    err ? strerror(err) : "short write");
            apx_mutex_lock(&l->mu); ++l->h.lines_lost; apx_mutex_unlock(&l->mu);
            sl_drop_file(l);
            ret = GPTPS_E_IO;
        } else {
            l->cur_size += len;
            apx_mutex_lock(&l->mu); ++l->h.lines; l->h.bytes += len; apx_mutex_unlock(&l->mu);
        }
    }
    if ((c.keep.kind != D_NONE || c.keep_files) &&
        (started || !l->ret_init || c.rgen != l->ret_gen || (l->next_due != SL_NONE && t >= l->next_due))) {
        if (!listed) {
            L.n = 0; L.truncated = 0;
            if (sl_scan(l, dir, prefix, &L, &w) == 0) listed = 1;
            else if (ret == GPTPS_OK) ret = GPTPS_E_IO;
        }
        if (listed) {
            st = sl_retain(l, &c, dir, prefix, t, &L, &w);
            if (st != GPTPS_OK && ret == GPTPS_OK) ret = st;
            l->ret_init = 1; l->ret_gen = c.rgen;
        }
    }
out:
    apx_mutex_unlock(&l->io);
    free(L.v);
    sl_warn_flush(&w);
    return ret;
}

/* ======================================================================== health */

#define SL_HEALTH_MIN sizeof(gptps_statslog_health_info)   /* the 1.15 layout */

gptps_status gptps_statslog_health(gptps_statslog *l, gptps_statslog_health_info *out)
{
    gptps_statslog_health_info h;
    size_t n;
    if (!l || !out || out->struct_size < SL_HEALTH_MIN) return GPTPS_E_INVAL;
    n = out->struct_size < sizeof h ? out->struct_size : sizeof h;
    apx_mutex_lock(&l->mu);
    h = l->h;
    apx_mutex_unlock(&l->mu);
    h.struct_size = n;
    memcpy(out, &h, n);
    return GPTPS_OK;
}

/* ======================================================================== settings */

static int sl_provisional(gptps_statslog *l, const char *key) { return gptps_settings_provisional(l->e, key); }

static size_t sl_rd_dur(gptps_statslog *l, int keep, char *b, size_t c)
{
    char t[SL_DUR_TEXT];
    apx_mutex_lock(&l->mu);
    memcpy(t, keep ? l->c.keep.text : l->c.rotate.text, sizeof t);
    apx_mutex_unlock(&l->mu);
    return (size_t)snprintf(b, c, "%.15s", t);
}
static gptps_status sl_wr_dur(gptps_statslog *l, int keep, const char *v)
{
    const char *key = keep ? "statslog.keep" : "statslog.rotate";
    sl_dur d;
    if (sl_parse_dur(v, &d) != 0) {
        if (!sl_provisional(l, key)) {
            char q[80];
            sl_quote(q, sizeof q, v);
            sl_logf("gptps_statslog: %s \"%s\" is refused, nothing changed: use %s; or \"\" for %s", key, q,
                    SL_DUR_FORMS, keep ? "no age limit" : "no period");
        }
        return GPTPS_E_INVAL;
    }
    apx_mutex_lock(&l->mu);
    if (keep) {
        if (strcmp(l->c.keep.text, d.text) != 0) { l->c.keep = d; ++l->c.rgen; }
    } else if (strcmp(l->c.rotate.text, d.text) != 0) {
        l->c.rotate = d; ++l->c.gen; ++l->c.rgen;
    }
    apx_mutex_unlock(&l->mu);
    return GPTPS_OK;
}
static size_t sl_rd_rotate(void *p, char *b, size_t c) { return sl_rd_dur((gptps_statslog *)p, 0, b, c); }
static size_t sl_rd_keep(void *p, char *b, size_t c)   { return sl_rd_dur((gptps_statslog *)p, 1, b, c); }
static gptps_status sl_wr_rotate(void *p, const char *v) { return sl_wr_dur((gptps_statslog *)p, 0, v); }
static gptps_status sl_wr_keep(void *p, const char *v)   { return sl_wr_dur((gptps_statslog *)p, 1, v); }

/* A whole number the registry has checked; 0, or -1 if it does not fit 64 bits. */
static int sl_u64(const char *v, uint64_t *out)
{
    uint64_t n = 0;
    if (!v || !*v) return -1;
    for (; *v; ++v) {
        if (*v < '0' || *v > '9') return -1;
        if (n > (UINT64_MAX - (uint64_t)(*v - '0')) / 10u) return -1;
        n = n * 10u + (uint64_t)(*v - '0');
    }
    *out = n;
    return 0;
}

static size_t sl_rd_rbytes(void *p, char *b, size_t c)
{
    gptps_statslog *l = (gptps_statslog *)p;
    unsigned long long n;
    apx_mutex_lock(&l->mu); n = (unsigned long long)l->c.rotate_bytes; apx_mutex_unlock(&l->mu);
    return (size_t)snprintf(b, c, "%llu", n);
}
static gptps_status sl_wr_rbytes(void *p, const char *v)
{
    gptps_statslog *l = (gptps_statslog *)p;
    uint64_t n;
    if (sl_u64(v, &n) != 0) {
        if (!sl_provisional(l, "statslog.rotate_bytes")) {
            char q[80];
            sl_quote(q, sizeof q, v);
            sl_logf("gptps_statslog: statslog.rotate_bytes \"%s\" is refused, nothing changed: a whole number of "
                    "bytes that fits 64 bits; 0 = no size limit", q);
        }
        return GPTPS_E_INVAL;
    }
    apx_mutex_lock(&l->mu); l->c.rotate_bytes = n; apx_mutex_unlock(&l->mu);
    return GPTPS_OK;
}
static size_t sl_rd_kfiles(void *p, char *b, size_t c)
{
    gptps_statslog *l = (gptps_statslog *)p;
    unsigned long n;
    apx_mutex_lock(&l->mu); n = (unsigned long)l->c.keep_files; apx_mutex_unlock(&l->mu);
    return (size_t)snprintf(b, c, "%lu", n);
}
static gptps_status sl_wr_kfiles(void *p, const char *v)
{
    gptps_statslog *l = (gptps_statslog *)p;
    uint64_t n;
    if (sl_u64(v, &n) != 0 || n > GPTPS_STATSLOG_KEEP_FILES_MAX) {
        if (!sl_provisional(l, "statslog.keep_files")) {
            char q[80];
            sl_quote(q, sizeof q, v);
            sl_logf("gptps_statslog: statslog.keep_files \"%s\" is refused, nothing changed: a whole number from 0 "
                    "(no count limit) to %lu", q, (unsigned long)GPTPS_STATSLOG_KEEP_FILES_MAX);
        }
        return GPTPS_E_INVAL;
    }
    apx_mutex_lock(&l->mu);
    if (l->c.keep_files != (uint32_t)n) { l->c.keep_files = (uint32_t)n; ++l->c.rgen; }
    apx_mutex_unlock(&l->mu);
    return GPTPS_OK;
}
static size_t sl_rd_local(void *p, char *b, size_t c)
{
    gptps_statslog *l = (gptps_statslog *)p;
    int lt;
    apx_mutex_lock(&l->mu); lt = l->c.localtime; apx_mutex_unlock(&l->mu);
    return (size_t)snprintf(b, c, "%s", lt ? "true" : "false");
}
static gptps_status sl_wr_local(void *p, const char *v)
{
    gptps_statslog *l = (gptps_statslog *)p;
    int lt;
    if (strcmp(v, "true") == 0) lt = 1;
    else if (strcmp(v, "false") == 0) lt = 0;
    else return GPTPS_E_INVAL;                       /* the registry checks a BOOL first: not reached */
    apx_mutex_lock(&l->mu);
    if (l->c.localtime != lt) { l->c.localtime = lt; ++l->c.gen; ++l->c.rgen; }
    apx_mutex_unlock(&l->mu);
    return GPTPS_OK;
}

/* dir and prefix: a config file may set them while open registers them; later only the
 * value they have is accepted (a reload of the same file). */
static size_t sl_rd_dir(void *p, char *b, size_t c)
{
    gptps_statslog *l = (gptps_statslog *)p;
    size_t n;
    apx_mutex_lock(&l->mu); n = (size_t)snprintf(b, c, "%s", l->dir); apx_mutex_unlock(&l->mu);
    return n;
}
static gptps_status sl_wr_dir(void *p, const char *v)
{
    gptps_statslog *l = (gptps_statslog *)p;
    char norm[GPTPS_STATSLOG_DIR_MAX], q[80];
    const char *why = sl_dir_problem(v, norm);
    int installing, same;
    apx_mutex_lock(&l->mu);
    installing = l->installing;
    same = !*why && strcmp(norm, l->dir) == 0;
    if (installing && !*why) memcpy(l->dir, norm, sizeof norm);
    apx_mutex_unlock(&l->mu);
    if (same || (installing && !*why)) return GPTPS_OK;
    if (!sl_provisional(l, "statslog.dir")) {
        sl_quote(q, sizeof q, v);
        if (*why) sl_logf("gptps_statslog: statslog.dir \"%s\" is refused, nothing changed: it %s", q, why);
        else sl_logf("gptps_statslog: statslog.dir \"%s\" is refused, nothing changed: the directory is fixed "
                     "while the log is open (retention deletes in it); it applies at the next "
                     "gptps_statslog_open", q);
    }
    return GPTPS_E_INVAL;
}
static size_t sl_rd_prefix(void *p, char *b, size_t c)
{
    gptps_statslog *l = (gptps_statslog *)p;
    size_t n;
    apx_mutex_lock(&l->mu); n = (size_t)snprintf(b, c, "%s", l->prefix); apx_mutex_unlock(&l->mu);
    return n;
}
static gptps_status sl_wr_prefix(void *p, const char *v)
{
    gptps_statslog *l = (gptps_statslog *)p;
    char q[80];
    int ok = sl_prefix_ok(v), installing, same;
    apx_mutex_lock(&l->mu);
    installing = l->installing;
    same = ok && strcmp(v, l->prefix) == 0;
    if (installing && ok) memcpy(l->prefix, v, strlen(v) + 1);
    apx_mutex_unlock(&l->mu);
    if (same || (installing && ok)) return GPTPS_OK;
    if (!sl_provisional(l, "statslog.prefix")) {
        sl_quote(q, sizeof q, v);
        if (!ok) sl_logf("gptps_statslog: statslog.prefix \"%s\" is refused, nothing changed: use " SL_PREFIX_RULE, q);
        else sl_logf("gptps_statslog: statslog.prefix \"%s\" is refused, nothing changed: the prefix is fixed "
                     "while the log is open (retention deletes by it); it applies at the next "
                     "gptps_statslog_open", q);
    }
    return GPTPS_E_INVAL;
}

static void sl_register(gptps *e, gptps_statslog *l)
{
    static const struct {
        const char *key; gptps_setting_type type; int hot; const char *desc;
        size_t (*read)(void *, char *, size_t); gptps_status (*write)(void *, const char *);
        int has_range; double min, max;
    } S[] = {
        { "statslog.rotate", GPTPS_SETTING_STRING, 1,
          "start a new statistics-history file each period: a duration (30s, 15m, 6h, 1d, 36h, 1w - m is "
          "minutes) or month / Nmonth, aligned to the clock (gptps_statslog.h, ALIGNMENT); \"\" = one file, "
          "never rotated by time", sl_rd_rotate, sl_wr_rotate, 0, 0, 0 },
        { "statslog.rotate_bytes", GPTPS_SETTING_UINT, 1,
          "start a new statistics-history file when the next line would take the current one past this many "
          "bytes; 0 = no size limit", sl_rd_rbytes, sl_wr_rbytes, 0, 0, 0 },
        { "statslog.keep", GPTPS_SETTING_STRING, 1,
          "delete statistics-history files whose period ended more than this long ago: a duration or "
          "month / Nmonth; \"\" = no age limit", sl_rd_keep, sl_wr_keep, 0, 0, 0 },
        { "statslog.keep_files", GPTPS_SETTING_UINT, 1,
          "keep at most this many statistics-history files, the newest; 0 = no count limit",
          sl_rd_kfiles, sl_wr_kfiles, 1, 0, (double)GPTPS_STATSLOG_KEEP_FILES_MAX },
        { "statslog.localtime", GPTPS_SETTING_BOOL, 1,
          "align statistics-history periods to local time instead of UTC (file names stay UTC)",
          sl_rd_local, sl_wr_local, 0, 0, 0 },
        { "statslog.dir", GPTPS_SETTING_STRING, 0,
          "the existing directory statistics-history files go in (fixed while the log is open)",
          sl_rd_dir, sl_wr_dir, 0, 0, 0 },
        { "statslog.prefix", GPTPS_SETTING_STRING, 0,
          "the statistics-history file names' prefix, which retention deletes by (fixed while the log is open)",
          sl_rd_prefix, sl_wr_prefix, 0, 0, 0 },
    };
    size_t i;
    gptps_setting_def d;
    gptps_status hs;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d; d.target = l;
    hs = gptps_settings_hold(e, 1);
    for (i = 0; i < sizeof S / sizeof S[0]; ++i) {
        gptps_status st;
        d.key = S[i].key; d.type = S[i].type; d.hot = S[i].hot; d.desc = S[i].desc;
        d.read = S[i].read; d.write = S[i].write;
        d.has_range = S[i].has_range; d.min = S[i].min; d.max = S[i].max;
        st = gptps_register_setting(e, &d);
        if (st != GPTPS_OK)                          /* never silent: the log runs, the key does not */
            sl_logf("gptps_statslog: setting %s was not registered (%s); the log runs on its config, but this "
                    "knob cannot be read or changed through the settings registry", S[i].key, gptps_strerror(st));
    }
    if (hs == GPTPS_OK) (void)gptps_settings_hold(e, 0);   /* applies a config file's statslog values */
}

/* ======================================================================== open / close */

gptps_statslog *gptps_statslog_open(gptps *e, gptps_stats *s, const gptps_statslog_config *cfg)
{
    gptps_statslog_config c;
    gptps_statslog *l;
    sl_dur rot, keep;
    char norm[GPTPS_STATSLOG_DIR_MAX], q[80];
    const char *why, *prefix;
    if (!e || !s || !cfg) {
        sl_logf("gptps_statslog_open: refused: %s is NULL (the engine, its gptps_stats and a config are required)",
                !e ? "the engine" : !s ? "the stats object" : "cfg");
        return NULL;
    }
    if (cfg->struct_size < sizeof c) {
        sl_logf("gptps_statslog_open: refused: cfg->struct_size is %lu; set it to sizeof(gptps_statslog_config) "
                "(%lu)", (unsigned long)cfg->struct_size, (unsigned long)sizeof c);
        return NULL;
    }
    memcpy(&c, cfg, sizeof c);                      /* min(caller, current) = current */
    why = sl_dir_problem(c.dir, norm);
    if (*why) {
        sl_quote(q, sizeof q, c.dir);
        sl_logf("gptps_statslog_open: refused: dir \"%s\" %s", q, why);
        return NULL;
    }
    prefix = (c.prefix && *c.prefix) ? c.prefix : SL_DEF_PREFIX;
    if (!sl_prefix_ok(prefix)) {
        sl_quote(q, sizeof q, prefix);
        sl_logf("gptps_statslog_open: refused: prefix \"%s\" is not " SL_PREFIX_RULE, q);
        return NULL;
    }
    if (sl_parse_dur(c.rotate, &rot) != 0) {
        sl_quote(q, sizeof q, c.rotate);
        sl_logf("gptps_statslog_open: refused: rotate \"%s\" is not a period: use %s; or NULL / \"\" for no "
                "period", q, SL_DUR_FORMS);
        return NULL;
    }
    if (sl_parse_dur(c.keep, &keep) != 0) {
        sl_quote(q, sizeof q, c.keep);
        sl_logf("gptps_statslog_open: refused: keep \"%s\" is not an age: use %s; or NULL / \"\" for no age "
                "limit", q, SL_DUR_FORMS);
        return NULL;
    }
    if (c.keep_files > GPTPS_STATSLOG_KEEP_FILES_MAX) {
        sl_logf("gptps_statslog_open: refused: keep_files %lu is past the most, %lu (0 = no count limit)",
                (unsigned long)c.keep_files, (unsigned long)GPTPS_STATSLOG_KEEP_FILES_MAX);
        return NULL;
    }
    if (c.flags & ~GPTPS_STATSLOG_LOCALTIME) {
        sl_logf("gptps_statslog_open: refused: flags 0x%lx has bits this library does not know (only "
                "GPTPS_STATSLOG_LOCALTIME, 0x1)", (unsigned long)c.flags);
        return NULL;
    }
    l = (gptps_statslog *)calloc(1, sizeof *l);
    if (!l) {
        sl_logf("gptps_statslog_open: refused: no memory for the object");
        return NULL;
    }
    l->e = e; l->s = s;
    apx_mutex_init(&l->io);
    apx_mutex_init(&l->mu);
    memcpy(l->dir, norm, sizeof norm);
    memcpy(l->prefix, prefix, strlen(prefix) + 1);
    l->c.rotate = rot; l->c.keep = keep;
    l->c.rotate_bytes = c.rotate_bytes; l->c.keep_files = c.keep_files;
    l->c.localtime = (c.flags & GPTPS_STATSLOG_LOCALTIME) != 0;
    l->h.struct_size = sizeof l->h;
    l->h.last_error = GPTPS_OK;
    l->next_due = SL_NONE;
    l->open_ms = SL_MONO_MS();
#if !defined(_WIN32)
    tzset();                                        /* localtime_r need not read TZ itself */
#endif
    l->installing = 1;
    sl_register(e, l);
    apx_mutex_lock(&l->mu); l->installing = 0; apx_mutex_unlock(&l->mu);
    return l;
}

void gptps_statslog_close(gptps_statslog *l)
{
    if (!l) return;
    if (l->f) fclose(l->f);
    free(l->rows);
    free(l->line);
    apx_mutex_destroy(&l->io);
    apx_mutex_destroy(&l->mu);
    free(l);
}
