/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_statslog.h - statistics history on disk: a gptps_stats snapshot appended as one
 * JSON line to a file, each time the host asks, with optional rotation and retention.
 *
 * GPTPS keeps every statistic in memory. This add-on is the optional way to keep their
 * history: the host calls gptps_statslog_write() as often as it wants a point in the
 * history (every minute, say), and each call appends one line. It is MECHANISM ONLY:
 * the host chooses every value, nothing runs unless the host installs it, and nothing
 * runs on the engine's event path - the add-on observes no event, owns no thread,
 * installs no signal handler and keeps no global state. All its work (the snapshot,
 * the line, the file, rotation, retention) happens inside the host's own calls:
 * gptps_statslog_write, gptps_statslog_health, the settings accessors, open and close.
 * The engine pays nothing; the snapshot is gptps_stats_snapshot's one lock acquisition.
 *
 *   gptps_stats     *st = gptps_stats_install(e);            BEFORE submitting work
 *   gptps_statslog_config c = { sizeof c };  c.dir = "/var/log/myapp";
 *   c.rotate = "1d";  c.keep = "30d";
 *   gptps_statslog  *lg = gptps_statslog_open(e, st, &c);    NULL + a WARN on a bad value
 *   ... every minute: gptps_statslog_write(lg);
 *   gptps_shutdown(e);
 *   gptps_statslog_write(lg);                                optional: the final totals
 *   gptps_statslog_close(lg);                                AFTER shutdown,
 *   gptps_stats_close(st);                                   and BEFORE the stats object
 *
 * ORDER. open after gptps_stats_install (it reads that object) on a live engine (it
 * registers its settings). close AFTER gptps_shutdown, as gptps_tui and gptps_gpu_quota:
 * the engine has no way to unregister a setting, so its statslog.* entries point at this
 * object until the engine is gone. close BEFORE gptps_stats_close: every write reads the
 * stats object. write and health touch neither the engine nor its settings, so they may
 * be called after gptps_shutdown - a last write records the final totals.
 *
 * THREADS. write, health and the settings accessors may be called from any thread at
 * any time between open and close: the add-on serializes them with mutexes of its own
 * (portable, as the other add-ons do - no HAL atomics). One write runs at a time; a
 * health call or a settings change waits only for a short copy, never for file I/O.
 * close must not race any of them. The lock order is the engine's: settings lock ->
 * this add-on's locks; a write never calls the settings API.
 *
 * NEVER SILENT. Every failure - a file that cannot be opened, a line that cannot be
 * written in full, a rotation that cannot start the next file, a directory that cannot
 * be listed, a file retention cannot delete, rows the snapshot could not hold, memory
 * that ran out - is counted (gptps_statslog_health) and WARNed through gptps_log, at
 * most once a minute per condition (on the engine's monotonic clock), and the write
 * that met it returns an error status. A line that could not be written is counted in
 * lines_lost; nothing is dropped without a count. Invalid values are REFUSED, at open
 * and through the settings, with a message that names the field, the value and what is
 * accepted - never clamped, never silently replaced.
 *
 * ---------------------------------------------------------------------------------
 * FILES. Every file this add-on writes is named
 *
 *     <prefix>-YYYYMMDDTHHMMSSZ.jsonl          the first file of a period
 *     <prefix>-YYYYMMDDTHHMMSSZ.<n>.jsonl      the n-th more in it (n = 1..999999, no
 *                                              leading zero), started by rotate_bytes
 *
 * in `dir`, where the stamp is a UTC instant, always (the trailing Z): the period's
 * start when `rotate` is set; with no `rotate`, the second the file was started. With
 * GPTPS_STATSLOG_LOCALTIME the periods are aligned to the LOCAL calendar, but the name
 * still carries the UTC instant of the period's start (a local midnight in UTC+2 is
 * ...T220000Z of the day before): a UTC stamp cannot collide at a daylight-saving
 * fall-back, cannot be mis-read in another zone, and sorts in time order. Names are
 * built only from the validated prefix and digits, so they are portable.
 *
 * A restart appends: the first write after open lists the directory and continues the
 * file it would be writing - with `rotate`, the newest file of the current period (if
 * it has room under rotate_bytes); without, the newest file of the prefix. A file whose
 * last byte is not a newline (a crash mid-line) gets one first, so every line parses.
 * The file is kept open between writes and flushed (fflush) after every line; not
 * fsync'd - a statistics history is not a journal. One writer per dir and prefix: two
 * statslogs (or processes) with the same pair interleave and delete each other's files.
 *
 * THE LINE (format v1). One JSON object per line, keys in this order, numbers as JSON
 * integers, no white space:
 *
 *   v               1, the format version (a later one only appends keys)
 *   ts              wall-clock time of the write, UTC ISO-8601 with milliseconds:
 *                   "2026-12-03T10:15:30.123Z"
 *   unix_ms         the same instant, ms since 1970-01-01T00:00:00Z
 *   uptime_ms       ms since gptps_statslog_open on the engine's monotonic clock
 *                   (gptps_now_ms) - open it with the engine and it is the engine's uptime
 *   line            this line's number since open, from 1: a gap is a lost line
 *   totals          the engine's counters (gptps_stats_counters): queued, started,
 *                   finished, failed, retried, dead_lettered, dropped, cancelled,
 *                   terminal, pending, in_flight, wait_samples, wait_ms_sum, wait_ms_max,
 *                   run_samples, run_ms_sum, run_ms_max, measures_dropped, then (appended
 *                   with ABI 2.12) oldest_pending_age_ms, and wait_p50_ms, wait_p90_ms,
 *                   wait_p99_ms, run_p50_ms, run_p90_ms, run_p99_ms - the latency
 *                   percentiles (gptps_stats_percentile: never under the true figure,
 *                   under 25% over it, exact below 8 ms), each group of three present
 *                   only when that histogram has a sample (a row with no histogram table
 *                   or nothing measured has none: a 0 would read as "instant")
 *   stats           what the stats object could not count, from the same snapshot
 *                   (gptps_stats_health_info) - enough to know how far to trust it:
 *                   enabled (true/false), resumes, gauges_since_ms, handles_untracked,
 *                   orphans_dropped, late_absorbed, tasks, tasks_cap, types_folded,
 *                   types_folded_more (true/false), measure_tables_refused, nomem,
 *                   handles_peak, handles_needed, hist_tables_refused (appended with
 *                   ABI 2.12)
 *   tasks_total     task rows the snapshot has
 *   tasks_missing   rows not in this line (0 unless memory ran out; counted, WARNed)
 *   tasks           an array, one object per row in the snapshot's order: name (the task
 *                   type, escaped as JSON; a byte that is not valid UTF-8 becomes U+FFFD),
 *                   other (true for the '(other)' row), then the counters as in totals
 *   log             this add-on's own health so far: lines_lost, write_failures,
 *                   open_failures, rotate_failures, delete_failures, scan_failures,
 *                   rows_missing, nomem
 *
 * The totals, the health and the rows come from ONE gptps_stats_snapshot, so the rows
 * add up to the totals. Rows that do not fit the add-on's buffer (GPTPS_E_FULL) make it
 * grow the buffer - outside the stats object's lock, which the snapshot releases before
 * it returns - and snapshot again, up to 4 times; rows still missing are counted in
 * tasks_missing, rows_missing and a WARN, never cut silently.
 *
 * ---------------------------------------------------------------------------------
 * DURATIONS (rotate, keep). Strict grammar, nothing else is accepted:
 *
 *     N<unit>       N a whole number from 1, no sign, no leading zero, no space, no
 *                   fraction; unit s (seconds), m (MINUTES), h, d (24 h), w (7 d).
 *                   At most 100 years (3155760000 s): "30s" "15m" "6h" "1d" "36h" "1w"
 *     month         one calendar month; Nmonth: N calendar months, N from 1 to 1200
 *                   ("3month", "12month")
 *
 * Refused, with a WARN that names the value and these forms: "", where a value is
 * required, "0h", "h", "-1d", "+1d", "1.5h", "5x", "1 d", "1D", "01h", "1mo", "0month",
 * and anything past 100 years. NULL or "" for rotate means NO period, and for keep NO
 * age limit; they are the only spellings of "none".
 *
 * ALIGNMENT (rotate). Periods are measured on the wall clock (time(), not the engine's
 * monotonic one) in UTC, or with GPTPS_STATSLOG_LOCALTIME in local time (the platform's
 * time zone, daylight saving included). The rule, exactly:
 *   - a duration of D seconds: periods are [A + kD, A + (k+1)D) for whole k, where A is
 *     Monday 1970-01-05 00:00:00 in the chosen zone. So a D that divides a day starts
 *     on the clock: "6h" at 00, 06, 12, 18; "15m" on the quarter hour; "90m" at 00:00,
 *     01:30, 03:00...; "1d" at midnight. A D that divides a week starts on Mondays:
 *     "1w" Monday 00:00. Any other D ("36h", "7m", "10d") is a multiple of D from that
 *     Monday - fixed, not from whenever the host started.
 *   - Nmonth: periods start on the 1st at 00:00 of the months whose index since January
 *     1970 is a multiple of N: "month" every month, "3month" Jan / Apr / Jul / Oct,
 *     "12month" January.
 *   In local time a period is a span of LOCAL wall-clock time: a day across a daylight
 *   saving change is 23 or 25 hours long, and a "1h" period whose wall-clock hour
 *   repeats at fall-back holds both. A file is started when a write finds the period
 *   it falls in differs from the current file's (a write per period at most starts
 *   one: periods with no write have no file). A changed rotate, or localtime, takes
 *   effect at the next write: it starts a new file unless the period's start is the
 *   current file's.
 *
 * SIZE (rotate_bytes). 0: no size limit. Else, when the next line would take the
 * current file past rotate_bytes, a new file is started first (the next <n> in the same
 * period; with no rotate, a file stamped now). A line longer than rotate_bytes on its
 * own still goes in whole, alone in its file: a line is never split.
 *
 * RETENTION (keep, keep_files). After a write that started a file, at the first write,
 * after a keep / keep_files / rotate change, and when the next file becomes old enough
 * (computed at the last pass, so the directory is not listed on every write), the add-on
 * lists `dir` and deletes:
 *   - by AGE (keep): a file whose period ended more than `keep` ago. A file's period
 *     ends when the next newer file of the prefix with a later stamp begins (by the
 *     stamps in the names, never mtime); a file with no such newer file has not ended
 *     and is not deleted by age. "Ended more than keep ago": now > end + keep, where a
 *     duration is elapsed time and Nmonth is calendar months in the chosen zone (one
 *     month after Jan 31 is Feb 28, or 29). A gap while the host was down only makes a
 *     file live longer, never shorter.
 *   - by COUNT (keep_files): all but the keep_files newest files of the prefix (the
 *     order is by stamp, then <n>).
 *   Either limit deletes; 0 / NULL / "" switches that one off.
 *
 * SAFETY. Retention deletes ONLY entries of `dir` itself (no recursion) whose names
 * parse EXACTLY as above for THIS prefix - a strict parse of every character, not a
 * glob: prefix, '-', a valid date and time, 'Z', an optional '.' and <n>, ".jsonl", end
 * of name. Other prefixes (even one that begins with this one), near misses ("x.jsonl.1",
 * a 13th month, "...Z.jsonl.tmp", a leading zero in <n>, another case) are never
 * touched. It never deletes the file it is writing. A matching name that is not a
 * regular file (a directory, a symbolic link, a device) is never removed: when retention
 * would delete it, that is counted as a delete failure and WARNed - something else is
 * using this add-on's names. Deletion is remove(); between the check and the remove
 * another process could swap the entry - the directory is the host's to protect.
 *
 * MEMORY. Bounded: the object, a rows buffer the size of the stats object's rows, a
 * line buffer the size of one line, and during a retention pass a list of the prefix's
 * files (16 bytes each, at most 1048576 of them, freed after the pass; past that the
 * pass sees only those it listed, which can only make it delete less - counted in
 * scan_truncated and WARNed).
 *
 * PLATFORMS. POSIX (opendir / readdir / lstat, localtime_r, clock_gettime) and Windows
 * (FindFirstFileA, SystemTimeToTzSpecificLocalTime, GetSystemTimeAsFileTime; paths in
 * the ANSI code page). C99.
 *
 * ---------------------------------------------------------------------------------
 * SETTINGS. open registers these keys in the engine's settings registry (under
 * gptps_settings_hold, so a config file's statslog values apply together, at open, over
 * the cfg passed - as every add-on's keys do):
 *
 *   statslog.rotate        STRING  a duration, "month"/"Nmonth", or "" (no period)  live
 *   statslog.rotate_bytes  UINT    0 = no size limit                                live
 *   statslog.keep          STRING  a duration, "month"/"Nmonth", or "" (no age limit) live
 *   statslog.keep_files    UINT    0 = no count limit; at most 1000000              live
 *   statslog.localtime     BOOL    align periods to local time (the flag)           live
 *   statslog.dir           STRING  install-time                               next start
 *   statslog.prefix        STRING  install-time                               next start
 *
 * Live keys take effect at the next write and read back exactly what was set ("1d"
 * stays "1d"). An invalid value is refused - GPTPS_E_INVAL from the accessor, so
 * gptps_settings_set_ex's `why` says "<value> was refused (invalid argument)" - and a
 * WARN gives the reason; nothing changes. dir and prefix decide what retention may
 * delete, so they are fixed while the object lives: a config file may set them at open
 * (validated as cfg is), a later set of the value they have is accepted (so a reload of
 * the same file is clean), any other value is refused with a WARN saying they apply at
 * the next gptps_statslog_open. None of the checks reads another key, so the order of
 * a file's keys does not matter; a refusal while the engine tries a file's value
 * provisionally (gptps_settings_provisional) is not WARNed twice. With two statslogs on
 * one engine the second one's keys are taken already: it runs on its cfg, with a WARN.
 */
#ifndef GPTPS_STATSLOG_H
#define GPTPS_STATSLOG_H

#include "gptps.h"
#include "gptps_stats.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gptps_statslog gptps_statslog;

#define GPTPS_STATSLOG_LOCALTIME   0x1u     /* flags: align periods to local time (default UTC) */

#define GPTPS_STATSLOG_DIR_MAX     1024     /* dir, with its NUL */
#define GPTPS_STATSLOG_PREFIX_MAX  64       /* prefix, characters (without the NUL) */
#define GPTPS_STATSLOG_NAME_MAX    128      /* a file name this add-on makes, with its NUL */
#define GPTPS_STATSLOG_KEEP_FILES_MAX 1000000u

/* What to open with. struct_size is required: at least sizeof this 1.15 layout; fields
 * appended later are read only when it covers them. Every string is copied. */
typedef struct {
    size_t      struct_size;   /* = sizeof(gptps_statslog_config) */
    const char *dir;           /* REQUIRED: an existing directory (it is not created - a
                                * typo must not quietly make a new tree); shorter than
                                * GPTPS_STATSLOG_DIR_MAX. Trailing separators are dropped. */
    const char *prefix;        /* NULL or "": "gptps-stats". 1..64 characters of
                                * A-Z a-z 0-9 . _ - beginning with a letter or digit */
    const char *rotate;        /* NULL or "": one file, never rotated by time. Else a
                                * duration or "month" / "Nmonth" (see DURATIONS) */
    uint64_t    rotate_bytes;  /* 0: no size limit. Else start a new file when the next
                                * line would take the current one past this many bytes */
    const char *keep;          /* NULL or "": no age limit. Else a duration or
                                * "month" / "Nmonth": delete files whose period ended
                                * more than this long ago (see RETENTION) */
    uint32_t    keep_files;    /* 0: no count limit. Else keep this many newest files
                                * (at most GPTPS_STATSLOG_KEEP_FILES_MAX) */
    uint32_t    flags;         /* GPTPS_STATSLOG_LOCALTIME; any other bit is refused */
} gptps_statslog_config;

/* Validate cfg, then register the statslog.* settings. NULL, with ONE WARN naming the
 * field, the value and why, for: a NULL e, s or cfg; a struct_size below this layout; a
 * missing, too long or not-a-directory dir; a bad prefix, rotate or keep; keep_files
 * past the maximum; an unknown flag - or when memory runs out. Nothing is opened or
 * written until the first gptps_statslog_write. */
gptps_statslog *gptps_statslog_open(gptps *e, gptps_stats *s, const gptps_statslog_config *cfg);

/* Take one gptps_stats_snapshot and append it as one line (THE LINE), fflush'd; start a
 * new file first if the period or the size limit says so; then retention if it is due.
 * GPTPS_OK when everything this call did succeeded. Otherwise the status of the first
 * thing that failed, every failure counted and WARNed (gptps_statslog_health says which):
 * GPTPS_E_IO - the line could not be written (lost: counted in lines_lost), or it was
 * written but a rotation, the directory listing or a deletion failed; GPTPS_E_NOMEM -
 * memory ran out (for the line: lost; for rows: the line is written with tasks_missing);
 * GPTPS_E_INVAL - a NULL l. */
gptps_status gptps_statslog_write(gptps_statslog *l);

/* What the add-on did and what failed, since open. */
typedef struct {
    size_t   struct_size;      /* = sizeof(gptps_statslog_health_info); at least the 1.15 size */
    uint64_t lines;            /* lines written whole */
    uint64_t lines_lost;       /* writes whose line is not in a file (could not open a file,
                                * a short write, no memory for the line, no wall clock) */
    uint64_t bytes;            /* bytes written (lines, and a newline put after a cut line) */
    uint64_t files_started;    /* files this object created */
    uint64_t files_resumed;    /* existing files it went on appending to (a restart) */
    uint64_t files_deleted;    /* files retention removed */
    uint64_t write_failures;   /* a write or fflush that failed (the line may be cut short:
                                * the next file opened gets a newline first) */
    uint64_t open_failures;    /* a file that could not be opened (first write, resume) */
    uint64_t rotate_failures;  /* a due rotation that could not open the next file: the line
                                * went on into the current one, and the next write tries again */
    uint64_t delete_failures;  /* a remove() that failed, or a matching name that is not a
                                * regular file (never removed) */
    uint64_t scan_failures;    /* the directory could not be listed (no retention that pass) */
    uint64_t scan_truncated;   /* passes that listed only the first 1048576 matching files */
    uint64_t rows_missing;     /* lines written without every task row (tasks_missing > 0) */
    uint64_t nomem;            /* allocations that failed */
    uint64_t retention_passes; /* directory listings made for retention / resume */
    int32_t  last_error;       /* gptps_status of the latest failure, GPTPS_OK if none */
    char     last_error_text[256];             /* what it was, as WARNed ("" if none) */
    char     current_file[GPTPS_STATSLOG_NAME_MAX]; /* the file name (no directory) being
                                * written, "" before the first write or after a failure */
} gptps_statslog_health_info;

/* Fill *out as far as out->struct_size covers (it must be at least the 1.15 size, else
 * GPTPS_E_INVAL), and store the size written back in struct_size. */
gptps_status gptps_statslog_health(gptps_statslog *l, gptps_statslog_health_info *out);

/* Close the file and free. AFTER gptps_shutdown, BEFORE gptps_stats_close (see ORDER).
 * NULL is a no-op. */
void gptps_statslog_close(gptps_statslog *l);

#ifdef __cplusplus
}
#endif
#endif /* GPTPS_STATSLOG_H */
