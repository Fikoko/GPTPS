/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_internal.h - internal prototypes shared across core translation units.
 * Not installed; not part of the public ABI.
 */
#ifndef GPTPS_INTERNAL_H
#define GPTPS_INTERNAL_H

#include "gptps.h"
#include "gptps_hal.h"   /* the acquire/release pair (executor cancel), gptps_hal_monotonic_ms */

#include <stddef.h>   /* offsetof, wchar_t */
#include <stdio.h>    /* FILE, for gptps_fopen_path */

/* --- append-safe ABI struct guards ---
 * A caller-extensible struct only ever GROWS by appending (see gptps.h "ABI
 * DISCIPLINE"), so validating an INPUT struct with `struct_size < sizeof(current)`
 * would reject a caller compiled against an OLDER header the moment the core adds a
 * field. Instead validate against a FROZEN minimum (the layout at the point the
 * field became required) and read any later-appended field only when struct_size
 * proves the caller actually has it.
 *
 *   GPTPS_STRUCT_HAS(type, ptr, field): true iff `ptr` is large enough to contain
 *   `field` (guard before reading an appended field).
 *   GPTPS_<STRUCT>_MIN_SIZE: the frozen minimum a caller must supply. Growing a
 *   struct must NOT move its MIN_SIZE (that would be an incompatible change). */
#define GPTPS_STRUCT_HAS(type, ptr, field) \
    ((ptr)->struct_size >= offsetof(type, field) + sizeof((ptr)->field))
/* gptps_task_def froze at the v1.11 prefix: everything through child_setup is
 * required; `flags` (v1.11) and anything appended later is optional. `flags` is a
 * uint64_t and the struct is 8-aligned, so offsetof(flags) == the pre-v1.11 padded
 * sizeof on every ABI (the field sits exactly at the old size boundary, never inside
 * old trailing padding) - so this equals the pre-v1.11 sizeof(gptps_task_def) and
 * every existing caller still validates, while GPTPS_STRUCT_HAS(flags) stays a true
 * distinguisher (a pre-v1.11 struct_size is strictly below its +8 threshold). */
#define GPTPS_TASK_DEF_MIN_SIZE (offsetof(gptps_task_def, flags))
/* Compile-time guard against the tail-padding hazard: `flags` must stay the struct's
 * widest (hence most-aligned) member, so it lands exactly at the pre-v1.11 padded
 * size boundary and never inside old trailing padding (which would let a pre-v1.11
 * struct_size be misread as "has flags"). Enforced portably by keeping it 8 bytes: a
 * uint64_t is the widest scalar in this struct, so on EVERY ABI - i386 (4-aligned
 * uint64) through ARM32/AAPCS (8-aligned) and s390x - it sits at offsetof == the
 * predecessor sizeof. A uint32_t would drop this to 4 and reintroduce the hazard.
 * (Checking `offsetof(flags) % 8` would be wrong: it false-fails on i386, where the
 * struct is only 4-aligned yet perfectly safe.) C99 negative-array-size assertion. */
typedef char gptps__task_def_flags_is_widest[(sizeof(((gptps_task_def *)0)->flags) == 8u) ? 1 : -1];

/* Frozen minimums for the other caller-supplied INPUT structs: the point just past
 * the current LAST field. This does NOT track sizeof (unlike `< sizeof *x`), so
 * appending a field later leaves the minimum where it is and a caller compiled
 * against today's header keeps validating - i.e. it is the append-safe floor. A
 * field appended past here is read via GPTPS_STRUCT_HAS and, to stay unambiguous,
 * must GROW sizeof (not hide in trailing padding - see the task_def note above). */
#define GPTPS_LAST_FIELD_END(type, last) (offsetof(type, last) + sizeof(((type *)0)->last))
#define GPTPS_CONFIG_MIN_SIZE         GPTPS_LAST_FIELD_END(gptps_config, mode)
#define GPTPS_SUBMIT_OPTIONS_MIN_SIZE GPTPS_LAST_FIELD_END(gptps_submit_options, timeout_ms)
#define GPTPS_ALLOCATOR_MIN_SIZE      GPTPS_LAST_FIELD_END(gptps_allocator, user_data)
#define GPTPS_ADDON_MIN_SIZE          GPTPS_LAST_FIELD_END(gptps_addon, teardown)
/* gptps_addon_info is an OUTPUT struct, but the same rule applies for the same
 * reason: validating it with `< sizeof *out` would pin it to today's size, so the
 * day a field is appended every already-compiled caller starts getting E_INVAL. That
 * is exactly the trap this whole section exists to avoid, and it is free to avoid
 * only while the struct is unreleased.
 *
 * gptps_task_info shipped in 1.0.0 with the older `< sizeof` check and was left that
 * way until ABI 2.2 needed to append `flags` to it - at which point the old check WAS
 * the trap, and would have started returning E_INVAL to every caller already compiled.
 * Retrofitting the floor is strictly more permissive (anyone passing sizeof still
 * passes), so it breaks nobody and unblocks the append. Its floor is frozen at the
 * 1.0.0 layout, which ends at `dead`. gptps_setting_info had the old check too, until
 * ABI 2.8 appended `key_copy` / `desc_copy`; its floor is frozen at the 1.0.0 layout,
 * which ends at `defval`. The copies are filled only when struct_size reaches the END
 * of `desc_copy`, so an old struct_size that includes trailing padding past `defval`
 * is never mistaken for one that has them. */
#define GPTPS_ADDON_INFO_MIN_SIZE     GPTPS_LAST_FIELD_END(gptps_addon_info, enabled)
#define GPTPS_TASK_INFO_MIN_SIZE      GPTPS_LAST_FIELD_END(gptps_task_info, dead)
/* gptps_engine_totals (ABI 2.9) was born with a floor: its first layout, ending at
 * `dead`. A field appended later is written only through GPTPS_STRUCT_HAS. */
#define GPTPS_ENGINE_TOTALS_MIN_SIZE  GPTPS_LAST_FIELD_END(gptps_engine_totals, dead)
#define GPTPS_SETTING_INFO_MIN_SIZE   GPTPS_LAST_FIELD_END(gptps_setting_info, defval)
#define GPTPS_SETTING_INFO_COPY_SIZE  GPTPS_LAST_FIELD_END(gptps_setting_info, desc_copy)
/* Same tail-padding hazard as gptps_task_def above, same remedy: `flags` must stay the
 * widest member so offsetof(flags) lands exactly on the pre-2.2 padded sizeof and can
 * never hide inside old trailing padding - otherwise a 1.0.0 struct_size could be
 * misread as "has flags". C99 negative-array-size assertion. */
typedef char gptps__task_info_flags_is_widest[(sizeof(((gptps_task_info *)0)->flags) == 8u) ? 1 : -1];

/* --- core allocator seam (alloc.c) ---
 * Every CORE allocation goes through these; they default to the C library and
 * are redirected process-wide by the public gptps_set_allocator(). gptps_free
 * tolerates NULL; gptps_calloc guards size overflow. (The HAL uses libc directly
 * - it is replaced wholesale on exotic targets.) */
void *gptps_malloc(size_t size);
void *gptps_calloc(size_t n, size_t size);
void *gptps_realloc(void *ptr, size_t size);
void  gptps_free(void *ptr);

/* config model + auto-tune (T6).
 * Resolves a caller's limits against detected hardware:
 *   - max_concurrent_tasks == 0  => detected CPU count
 *   - max_memory_bytes     == 0  => 0.75 * detected RAM (floor if RAM unknown)
 * Any explicit non-zero value is passed through unchanged (explicit wins).
 * `in` may be NULL (treated as "all auto"). */
gptps_status gptps_config_resolve(const gptps_limits *in, gptps_limits *out);

/* Build a ctx, run the task in THIS process, and hand out a BORROWED pointer to its
 * result bytes (NULL/0 if none). The caller must NOT free them: this is called only
 * in the forked OOP child, which must not touch the allocator (a host allocator's
 * lock may have been held by a thread that did not survive fork()) and which _exit()s
 * immediately after writing the bytes to its pipe. */
gptps_status gptps_run_capture(const gptps_task_def *def, const void *payload, size_t plen,
                               void **out_result, size_t *out_len);
/* ABI 2.12: the same, as the item `handle` with `tag` - what gptps_ctx_handle and
 * gptps_ctx_tag answer in the child. gptps_run_capture is this with 0, 0, kept with its
 * signature for an external executor (GPTPS_EXEC_SOURCE) that calls it. */
gptps_status gptps_run_capture_item(const gptps_task_def *def, const void *payload, size_t plen,
                                    gptps_handle handle, uint64_t tag,
                                    void **out_result, size_t *out_len);

/* Out-of-process executor (POSIX): fork, apply an OS memory cap in the child,
 * run the task there, and stream the result back. The parent hard-kills the
 * child on timeout (returns GPTPS_E_TIMEOUT) - real enforcement the in-process
 * path cannot provide. The memory cap is accurate cgroup v2 (memory.max +
 * swap.max=0, exceeding it => GPTPS_E_NOMEM) when GPTPS_CGROUP_PARENT names a
 * memory-delegated cgroup; otherwise a coarse RLIMIT_AS fallback. caps->mem==0 or
 * below a floor => no cap. The CPU and I/O caps exist only in that cgroup (cpu.max,
 * io.max), and have no fallback. `cancel` (may be NULL) is the running item's cooperative
 * cancel flag: the parent waits in bounded slices and hard-kills the child when it is
 * raised, so a cancel / shutdown / task-removal stops even a no-timeout (timeout_s==0)
 * child instead of blocking its worker forever.
 * The kill REASON is reported distinctly: GPTPS_E_CANCELLED for the flag,
 * GPTPS_E_TIMEOUT for the deadline, GPTPS_E_IO for a pump failure - so an operator's
 * cancel is never mistaken for a deadline breach. A child that stops talking without
 * exiting is reaped with a bounded grace period, never an unbounded waitpid(). */
/* What a process executor measured (docs/MEASUREMENTS.md). The engine passes one per
 * attempt; the executor fills m[] as the attempt ends, with at most one entry per name,
 * every name and method a string literal (so the entries stay valid after it returns,
 * and nothing is allocated). While the job runs, and only if sample_ms is non-zero, it
 * calls sample() about every sample_ms with the job's current values. `meter` may be
 * NULL: then nothing is measured. */
#define GPTPS_EXEC_MEASURES_MAX 12
typedef struct gptps_exec_meter {
    gptps_measure m[GPTPS_EXEC_MEASURES_MAX];
    size_t        n;
    uint32_t      sample_ms;                  /* 0 = no samples */
    void        (*sample)(struct gptps_exec_meter *mt, const gptps_measure *cur, size_t n);
    void         *sample_ud;                  /* the engine's, for sample() */
    /* ABI 2.7, PROGRAM only: when err_cap > 0 the executor captures the program's
     * stderr and leaves its last err_cap bytes in err / err_len (gptps_malloc'd, the
     * engine frees or keeps it; NULL when nothing was written). */
    size_t        err_cap;
    char         *err;
    size_t        err_len;
} gptps_exec_meter;

/* Append one measurement to `mt` (no-op when mt is NULL or full). */
void gptps_meter_put(gptps_exec_meter *mt, const char *name, uint64_t value,
                     unsigned unit, unsigned kind, const char *method);

/* What one attempt of a process job may use (ABI 2.6 grew it from a bare mem_cap).
 * Snapshotted into the item at submit, so a live tasks.<name>.* edit cannot change an
 * attempt under the executor. The executor reports back in `applied` the caps it put
 * in force, so the engine can say - once - which ones it could not (see
 * gptps_task_def.cpu_max_millicpus). */
#define GPTPS_CAP_CPU    0x1u   /* cpu_max_millicpus is in force */
#define GPTPS_CAP_IO     0x2u   /* io_max_*_bps is in force on at least one device */
#define GPTPS_CAP_MEM_CG 0x4u   /* the memory cap is the cgroup's, not RLIMIT_AS (POSIX) */
#define GPTPS_CAP_GRACE  0x8u   /* stop_grace_ms is in force */
#define GPTPS_CAP_DIE    0x10u  /* ABI 2.8: GPTPS_TASK_DIE_WITH_HOST is in force */
#define GPTPS_CAP_IO_ONE 0x20u  /* ABI 2.8: the I/O caps hold as ONE read+write figure (Windows) */
#define GPTPS_CAP_START  0x40u  /* engine-side only: a start failure was reported (WARN once) */
#define GPTPS_CAP_OUTCAP 0x80u  /* engine-side only: stdout passed the result cap (WARN once) */
/* ABI 2.8: which step of starting a program failed (gptps_exec_caps.start_what) */
#define GPTPS_START_WORKDIR 1u  /* work_dir could not be entered */
#define GPTPS_START_EXEC    2u  /* the program could not be run (not found, not executable, ...) */
#define GPTPS_START_SETUP   3u  /* the executor's own setup in the child failed */
typedef struct {
    uint64_t mem;              /* bytes; 0 or below the executor's floor = no cap */
    uint64_t cpu_millicpus;    /* 0 = no cap */
    uint64_t io_rbps, io_wbps; /* 0 = no cap, per direction */
    uint32_t stop_grace_ms;    /* ABI 2.7: SIGTERM first, this long, then SIGKILL; 0 = none */
    unsigned start_what;       /* OUT ABI 2.8: 0, or the GPTPS_START_* step that failed */
    int      start_err;        /* OUT: its OS error (errno / GetLastError) */
    char     start_msg[160];   /* OUT: that error as text */
    uint32_t out_capped;       /* OUT: 0, or the result cap (bytes) the program's stdout
                                * ran past - the job was stopped, the attempt is E_IO */
    unsigned applied;          /* OUT: GPTPS_CAP_*; the engine sets it 0 */
    gptps_handle handle;       /* ABI 2.12: the item - its handle and GPTPS_SUBMIT_TAG - for */
    uint64_t     tag;          /* the OOP child's ctx (gptps_ctx_handle / gptps_ctx_tag). Not a
                                * cap: here because both executors already take this struct */
} gptps_exec_caps;

gptps_status gptps_oop_execute(const gptps_task_def *def, const void *payload, size_t plen,
                               gptps_exec_caps *caps, uint32_t timeout_s, const uint32_t *cancel,
                               void **out_result, size_t *out_len, gptps_exec_meter *meter);

/* --- file paths (config_toml.c) ---
 * Paths are UTF-8, as every other string in the API is (argv, work_dir, env). On
 * Windows a path that is valid UTF-8 and not plain ASCII is opened through the UTF-16
 * API (_wfopen, _wremove), so a directory with a Turkish name works on any ANSI
 * code page; one that is not valid UTF-8 goes to the narrow CRT call as before, read
 * in the ANSI code page - the rule exec_win.c's win_wide applies to a program's
 * strings. Elsewhere these are fopen and remove. Both set errno on failure. */
FILE *gptps_fopen_path(const char *path, const char *mode);
int   gptps_remove_path(const char *path);
/* The UTF-16 form of a UTF-8 `path`, for a *W Win32 call (LoadLibraryW, MoveFileExW):
 * 1 with *out set (gptps_free it); 0 when the narrow (*A) call is the one to make -
 * the path is plain ASCII, or not valid UTF-8 and so ANSI; -1 when memory ran out.
 * Only where wchar_t is 16 bits (Windows); elsewhere it always returns 0. */
int   gptps_path_wide(const char *path, wchar_t **out);

/* FNV-1a (32-bit) over n bytes, continuing from `h`: start from GPTPS_HASH_SEED. The
 * settings registry's key index and the parser's index of dotted keys use it; it
 * continues, so a key held in parts (section, ".", key) hashes as the whole would,
 * and a save hashes every dotted prefix of a key in one pass. (config_toml.c) */
#define GPTPS_HASH_SEED 2166136261u
uint32_t gptps_hash_bytes(uint32_t h, const char *s, size_t n);

/* --- minimal TOML-subset config parser (config_toml.c) --- */
/* U+FEFF in UTF-8: the byte order mark a config file may open with. The parser skips
 * it; a save writes it back (settings.c). */
#define GPTPS_UTF8_BOM "\xEF\xBB\xBF"
typedef struct gptps_toml gptps_toml;
gptps_toml *gptps_toml_parse_file(const char *path, char *errbuf, size_t errlen); /* NULL on error */
/* Why parse_file_ex or read_file returned NULL, through their `why` (may be NULL; left
 * alone on success): the caller words its own message, and memory running out is not
 * a mistake in the file, which may be fine. */
#define GPTPS_TOML_BAD    1     /* the text: a line that does not parse, a NUL byte */
#define GPTPS_TOML_UNREAD 2     /* the file cannot be opened, sized or read */
#define GPTPS_TOML_NOMEM  3     /* memory ran out */
gptps_toml *gptps_toml_parse_file_ex(const char *path, char *errbuf, size_t errlen, int *why);
/* The same parse of text already in memory; `path` names it in messages. When it fails
 * because memory ran out, *oom (may be NULL) is set to 1; it is left alone otherwise. */
gptps_toml *gptps_toml_parse_text(const char *path, const char *text, char *errbuf, size_t errlen,
                                  int *oom);
/* The file, read with the checks parse_file makes, NUL-terminated (gptps_free it);
 * NULL with errbuf filled, and *why set, when it cannot be. */
char       *gptps_toml_read_file(const char *path, char *errbuf, size_t errlen, int *why);
void        gptps_toml_free(gptps_toml *t);
int         gptps_toml_int(const gptps_toml *t, const char *section, const char *key, long long *out);
int         gptps_toml_double(const gptps_toml *t, const char *section, const char *key, double *out);
int         gptps_toml_bool(const gptps_toml *t, const char *section, const char *key, int *out);
const char *gptps_toml_str(const gptps_toml *t, const char *section, const char *key);
int         gptps_toml_str_array(const gptps_toml *t, const char *section, const char *key, const char *const **out);
/* Entry-wise access for the loader (docs/CONFIG.md): every entry keeps its line,
 * its value as the text the settings registry validates (NULL for an array), and
 * whether a consumer has claimed it. A dotted key is section + "." + key wherever
 * the dots fall, so [a.b] c = 1 and [a] "b.c" = 1 are both a.b.c. */
const char *gptps_toml_path(const gptps_toml *t);
size_t      gptps_toml_count(const gptps_toml *t);
const char *gptps_toml_section_at(const gptps_toml *t, size_t i);
const char *gptps_toml_key_at(const gptps_toml *t, size_t i);
const char *gptps_toml_text_at(const gptps_toml *t, size_t i);
int         gptps_toml_line_at(const gptps_toml *t, size_t i);
int         gptps_toml_claimed_at(const gptps_toml *t, size_t i);
void        gptps_toml_claim_at(gptps_toml *t, size_t i);
/* Whether the engine refused the entry's value - at the reload that read the file, or
 * when the setting it names was defined since. A save that copies the file writes the
 * engine's own value there instead (gptps_settings_save_to). */
int         gptps_toml_refused_at(const gptps_toml *t, size_t i);
void        gptps_toml_refuse_at(gptps_toml *t, size_t i);
/* An entry put off by the apply `by` (a mark unique while that apply runs, never 0): a
 * value refused by its write accessor, retried once other keys of the file are applied
 * (engine.c, cfg_apply). 0 = not deferred. */
uint64_t    gptps_toml_deferred_at(const gptps_toml *t, size_t i);
void        gptps_toml_defer_at(gptps_toml *t, size_t i, uint64_t by);
void        gptps_toml_dotted_at(const gptps_toml *t, size_t i, char *buf, size_t cap);
/* section + "." + key (just key when section is ""), for a message: whole if it fits
 * `cap`, else its start and its end with "..." between, so what follows the key in
 * the message is not cut off. GPTPS_TOML_SHOWN is the size the messages use. */
#define GPTPS_TOML_SHOWN 160
void        gptps_toml_key_shown(const char *section, const char *key, char *buf, size_t cap);
long        gptps_toml_find_dotted(const gptps_toml *t, const char *dotted);   /* -1 if none; expected O(L) */
/* Whether entry i's dotted key begins with s[0..n), read in place: a test that costs
 * no formatting of the key (cfg_apply_pending runs it on every entry, under e->m). */
int         gptps_toml_dotted_begins(const gptps_toml *t, size_t i, const char *s, size_t n);
/* What a value is, as the file wrote it: the loader holds it to its setting's type. */
typedef enum { GPTPS_TOML_INT, GPTPS_TOML_FLOAT, GPTPS_TOML_BOOL, GPTPS_TOML_STRING, GPTPS_TOML_ARRAY } gptps_toml_kind;
gptps_toml_kind gptps_toml_kind_at(const gptps_toml *t, size_t i);
/* Every [table] line, in file order: its line and its name, quoted parts unquoted. */
size_t      gptps_toml_table_count(const gptps_toml *t);
int         gptps_toml_table_line_at(const gptps_toml *t, size_t i);
const char *gptps_toml_table_at(const gptps_toml *t, size_t i);

/* --- settings registry (settings.c) --- */
typedef struct gptps_settings gptps_settings;
gptps_settings *gptps_settings_create(void);
void            gptps_settings_destroy(gptps_settings *r);
gptps_status    gptps_settings_add(gptps_settings *r, const gptps_setting_def *def);
/* As gptps_settings_add, recording `owner` (a task type's reg) for
 * gptps_settings_remove_task. */
gptps_status    gptps_settings_add_owned(gptps_settings *r, const gptps_setting_def *def,
                                         const void *owner);
size_t          gptps_settings_size(gptps_settings *r);
gptps_status    gptps_settings_get_by(gptps_settings *r, const char *key, char *buf, size_t cap);
gptps_status    gptps_settings_set_by(gptps_settings *r, const char *key, const char *value);
gptps_status    gptps_settings_info_at(gptps_settings *r, size_t index, gptps_setting_info *out);
/* Save (gptps_settings_save): a file that exists is updated in place with the
 * values set live. A new one starts as a copy of `base` - the config file the
 * engine loaded, or NULL - updated the same way; without a usable `base`, it gets
 * the live values and the ones the loaded file set. Only values the engine took go
 * into a new file from the loaded one:
 *   - `in_file` says what the loaded file gives a setting: 1 with its value (as text,
 *     unquoted) in `val`; 2 when it gives one the engine refused, so the setting's own
 *     value is written instead; or 0;
 *   - `refused` is asked of each key a copy of `base` holds: 1 when the engine refused
 *     the value `text` (NULL: a list) the loaded file gives `key`. The copy then
 *     writes the setting's own value, or leaves the key out if no setting has it.
 * Either may be NULL. Both are called with the settings lock held. */
typedef int (*gptps_settings_in_file_fn)(const char *key, void *ud, char *val, size_t cap);
typedef int (*gptps_settings_refused_fn)(const char *key, const char *text, void *ud);
gptps_status    gptps_settings_save_to(gptps_settings *r, const char *path, const char *base,
                                       gptps_settings_in_file_fn in_file,
                                       gptps_settings_refused_fn refused, void *ud);
/* A number as a config file writes it (sign, digits; for !whole a fraction and an
 * exponent): what every numeric setting takes, so a saved value reads back. */
int             gptps_settings_plain_number(const char *v, int whole);
/* strtod and %.17g as the C locale has them, whatever LC_NUMERIC the host set. */
double          gptps_strtod_c(const char *s, char **end);
void            gptps_fmt_double_c(char *buf, size_t cap, double v);
/* Into a buffer whose size the CALLER chose (a `why`, an error buffer, a value
 * buffer of the API): the text cut to cap - 1 bytes and terminated, as snprintf
 * cuts it - cutting is the contract there, never an accident. They exist so the
 * flow-sensitive -Wformat-truncation=2 (which assumes a 1-byte buffer for every such
 * cap) can tell those writes from ones into fixed buffers, where it is kept clean.
 * cap 0 writes nothing. fmt_cut returns what vsnprintf returns; copy_cut the bytes
 * written. */
#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)
#define GPTPS_PRINTF_LIKE(f, a) __attribute__((format(printf, f, a)))
#else
#define GPTPS_PRINTF_LIKE(f, a)
#endif
int             gptps_fmt_cut(char *buf, size_t cap, const char *fmt, ...) GPTPS_PRINTF_LIKE(3, 4);
size_t          gptps_copy_cut(char *buf, size_t cap, const char *src);
/* set_by and set_live are live sets; set_text is a file's. The last two say why on
 * GPTPS_E_CONFIG. */
gptps_status    gptps_settings_set_live(gptps_settings *r, const char *key, const char *value,
                                        char *why, size_t whylen);
gptps_status    gptps_settings_set_text(gptps_settings *r, const char *key, const char *value,
                                        char *why, size_t whylen);
/* As set_text, and *by_write says whether the setting's write accessor answered: a
 * value the registry's own checks (type, range, choices) let through. 0 when they
 * refused it, or no setting has the key. *writing (may be NULL) is 1 exactly while
 * the write accessor runs, 0 before and after it (while watchers run): what
 * gptps_settings_provisional answers from, so a live set a watcher makes meanwhile
 * is never taken for the file's provisional try.
 * `check` (may be NULL) is asked first, with the setting's type, under the registry's
 * lock - it may take the engine's (settings->m -> e->m): 0 refuses the value with
 * GPTPS_E_CONFIG and `why` (by_write 0), 1 lets it on. It saves the loader the lookup
 * gptps_settings_type_of was before every file value, and lets it make the value's
 * preparations only once the setting is known to be there. */
typedef int (*gptps_settings_check_fn)(gptps_setting_type type, void *ud, char *why, size_t cap);
gptps_status    gptps_settings_set_file(gptps_settings *r, const char *key, const char *value,
                                        char *why, size_t whylen, int *by_write, int *writing,
                                        gptps_settings_check_fn check, void *check_ud);
void            gptps_settings_nosave(gptps_settings *r, const char *key);  /* a statistic: never saved */
int             gptps_settings_has(gptps_settings *r, const char *key);
int             gptps_settings_type_of(gptps_settings *r, const char *key, gptps_setting_type *out);
int             gptps_settings_closest(gptps_settings *r, const char *key, char *buf, size_t cap);
size_t          gptps_edit_distance(const char *a, const char *b, size_t cap);
void            gptps_settings_explain(gptps_setting_type type, int has_range, double min, double max,
                                       const char *const *choices, const char *v, char *why, size_t cap);
/* A watcher hears the live sets; with `files`, a config file's values too (an
 * add-on's watcher, registered through its host table). `tag` names the add-on
 * load that registers a watcher or a setting while its setup runs (else NULL);
 * forget_tag switches off that load's watchers and removes its settings, when its
 * setup fails. */
gptps_status    gptps_settings_watch_add(gptps_settings *r, gptps_settings_cb cb, void *ud, int files,
                                         const void *tag);
void            gptps_settings_set_tag(gptps_settings *r, const char *key, const void *tag);
void            gptps_settings_forget_tag(gptps_settings *r, const void *tag);
/* Tear down an unregistered task type's settings: every entry added with this
 * `owner` (the engine's per-task knobs and defined leaves), and - when `prefix` is
 * given - every UNOWNED entry under it (a host's gptps_register_setting key under
 * "tasks.<name>.", removed at unregister as it always was) unless it also lies
 * under one of the `keep` prefixes. By owner, not by prefix alone: a prefix removal
 * of "tasks.resize." also took the keys of a live type named "resize.big", and a
 * namespaced leaf such as "gpuq.units" means a key's shape cannot tell them apart;
 * `keep` holds the live siblings' "tasks.<sibling>." prefixes for the host keys.
 * Returns the count removed. Takes only the settings lock (never the engine lock),
 * so callers must NOT hold the engine lock (preserve settings->m -> engine->m). */
size_t          gptps_settings_remove_task(gptps_settings *r, const void *owner, const char *prefix,
                                           const char *const *keep, size_t nkeep);
/* Settings made first and published at once, for a call that makes many and must make
 * all of them or none: a task's registration, gptps_define_resource,
 * gptps_define_task_setting. prepare() allocates everything one setting needs - its
 * entry, key, description and default, in one block - and nothing can see it yet. It renders the
 * default with def->read unless `defval` gives it, so the caller holds no lock (the
 * read takes the target's own). publish_locked() links it into the registry and
 * cannot fail - it may grow the registry's lookup indexes, and when that memory is
 * refused it drops them for a walk of the list (settings.c) - so a batch of them cannot
 * fail part-way: it returns 1, or 0 when
 * the key is someone else's already, which stays theirs, and `p` is then still the
 * caller's to free. The caller holds the registry's lock (gptps_settings_lock), and
 * may take the engine's under it - settings->m comes first - to publish its own state
 * in the same moment. A prepared setting never published goes with prep_free. */
typedef struct gptps_setting_entry gptps_setting_prep;
gptps_status    gptps_settings_prepare(const gptps_setting_def *def, const void *owner,
                                       const char *defval, gptps_setting_prep **out);
void            gptps_settings_prep_free(gptps_setting_prep *p);
void            gptps_settings_lock(gptps_settings *r);
void            gptps_settings_unlock(gptps_settings *r);
int             gptps_settings_writing(gptps_settings *r);   /* this thread is in a write accessor */
int             gptps_settings_has_held(gptps_settings *r, const char *key);   /* ... then: has the key? */
int             gptps_settings_publish_locked(gptps_settings *r, gptps_setting_prep *p);

/* Out-of-process EXTERNAL PROGRAM executor (POSIX): fork + exec argv[0] under an
 * OS memory cap, feed `payload` on the child's stdin, read its stdout as the
 * result, hard-kill on the deadline. Exit 0 => OK, non-zero => GPTPS_E_TASK. The
 * parent pumps stdin and stdout CONCURRENTLY (a single poll loop), so a large
 * payload through a streaming child does not deadlock. `cancel` (may be NULL) is
 * the item's cooperative cancel flag - the pump kills the child when it is raised,
 * so a no-timeout program can still be cancelled / shut down (reported as
 * GPTPS_E_CANCELLED, distinct from a deadline's GPTPS_E_TIMEOUT). Stdout EOF means the
 * child closed its output, NOT that it exited: a program that goes on running after it
 * runs until it exits, its deadline or a cancel, and is waited for in bounded slices,
 * never in a blocking waitpid(). */
gptps_status gptps_program_execute(const gptps_task_def *def, const void *payload, size_t plen,
                                   gptps_exec_caps *caps, uint32_t timeout_s, const uint32_t *cancel,
                                   void **out_result, size_t *out_len, gptps_exec_meter *meter);

#endif /* GPTPS_INTERNAL_H */
