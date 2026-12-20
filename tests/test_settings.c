/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_settings.c - the unified settings registry (Phase 1): registration,
 * introspection, typed get/set with validation, and hot-apply (observed by
 * reading the live value back). Headless / portable.
 */
#include "gptps.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static gptps_status noop(gptps_ctx *ctx, void *ud) { (void)ctx; (void)ud; return GPTPS_OK; }

/* change-watch capture */
static int  w_fired;
static char w_key[128], w_val[128];
static void on_change(const char *key, const char *value, void *ud)
{
    (void)ud; ++w_fired;
    snprintf(w_key, sizeof w_key, "%s", key);
    snprintf(w_val, sizeof w_val, "%s", value);
}

static void reg(gptps *e, const char *name)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = noop; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static int has_key(gptps *e, const char *key)
{
    size_t i, n = gptps_settings_count(e);
    for (i = 0; i < n; ++i) {
        gptps_setting_info info; memset(&info, 0, sizeof info); info.struct_size = sizeof info;
        if (gptps_settings_get_info(e, i, &info) == GPTPS_OK && strcmp(info.key, key) == 0) return 1;
    }
    return 0;
}


/* ---- 1.1.0 regressions: numeric range enforcement, and the escaped-quote round
 * trip. Its own engine and its own files, so nothing above depends on it. ---- */
static void test_range_and_escape(void)
{
    gptps *e = NULL;
    char b[GPTPS_SETTINGS_VALUE_MAX];
    FILE *f;

    CHECK(gptps_open(NULL, &e) == GPTPS_OK);
    if (!e) return;

    /* (1) A value that fits unsigned long long but NOT the uint32_t its write
     * callback casts to. It used to validate fine and then truncate to 0 - so the
     * intake bound the operator had just set silently became "unbounded", the exact
     * opposite of what was asked for. Assert the refusal AND that the bound already
     * in force survived it. */
    CHECK(gptps_settings_set(e, "limits.max_intake_depth", "4096") == GPTPS_OK);
    CHECK(gptps_settings_set(e, "limits.max_intake_depth", "4294967296") != GPTPS_OK);
    CHECK(gptps_settings_get(e, "limits.max_intake_depth", b, sizeof b) == GPTPS_OK);
    CHECK(strcmp(b, "4096") == 0);

    /* (2) A value strtoull/strtoll SATURATES on. errno == ERANGE was not checked,
     * so the clamped result was applied as if it had been written - and
     * ULLONG_MAX/LLONG_MAX is precisely the value that reads as "no limit". */
    CHECK(gptps_settings_set(e, "limits.max_memory_bytes", "1048576") == GPTPS_OK);
    CHECK(gptps_settings_set(e, "limits.max_memory_bytes", "99999999999999999999999") != GPTPS_OK);
    CHECK(gptps_settings_get(e, "limits.max_memory_bytes", b, sizeof b) == GPTPS_OK);
    CHECK(strcmp(b, "1048576") == 0);

    /* the same on a signed knob, at both ends */
    CHECK(gptps_define_global(e, "app.signed", GPTPS_SETTING_INT, "7", NULL, 0) == GPTPS_OK);
    CHECK(gptps_settings_set(e, "app.signed", "99999999999999999999999") != GPTPS_OK);
    CHECK(gptps_settings_set(e, "app.signed", "-99999999999999999999999") != GPTPS_OK);
    CHECK(gptps_settings_get(e, "app.signed", b, sizeof b) == GPTPS_OK && strcmp(b, "7") == 0);
    /* not over-strict: it is a range check, not a digit-count check */
    CHECK(gptps_settings_set(e, "app.signed", "-2147483648") == GPTPS_OK);

    /* (3) the engine keeps its own copy of that grammar to validate a
     * gptps_define_global default; it had the same gap. */
    CHECK(gptps_define_global(e, "app.huge", GPTPS_SETTING_INT,
                              "99999999999999999999999", NULL, 0) == GPTPS_E_CONFIG);
    CHECK(gptps_define_global(e, "app.hugeu", GPTPS_SETTING_UINT,
                              "99999999999999999999999", NULL, 0) == GPTPS_E_CONFIG);

    /* (4) strip_comment() ignored backslash escapes, so a string value carrying an
     * escaped quote ahead of a '#' was cut at the '#' when the file was read back.
     * The save side was always correct, which is what made it a silent data loss:
     * it only appeared one reload later. */
    CHECK(gptps_define_global(e, "app.motd", GPTPS_SETTING_STRING, "x", NULL, 0) == GPTPS_OK);
    CHECK(gptps_settings_set(e, "app.motd", "a\"b#c") == GPTPS_OK);
    CHECK(gptps_settings_save(e, "settings_esc.toml") == GPTPS_OK);
    CHECK(gptps_settings_set(e, "app.motd", "clobbered") == GPTPS_OK);   /* so the reload must do work */
    CHECK(gptps_settings_reload(e, "settings_esc.toml") == GPTPS_OK);
    CHECK(gptps_settings_get(e, "app.motd", b, sizeof b) == GPTPS_OK);
    CHECK(strcmp(b, "a\"b#c") == 0);                                     /* used to be "a" */
    remove("settings_esc.toml");

    /* (5) the reload path must refuse an out-of-range file value too, and leave the
     * live value standing - it used to install LLONG_MAX over it. */
    f = fopen("settings_range.toml", "wb");
    CHECK(f != NULL);
    if (f) {
        fputs("[limits]\nmax_memory_bytes = 99999999999999999999999\n", f);
        fclose(f);
        CHECK(gptps_settings_reload(e, "settings_range.toml") == GPTPS_E_CONFIG);
        CHECK(gptps_settings_get(e, "limits.max_memory_bytes", b, sizeof b) == GPTPS_OK);
        CHECK(strcmp(b, "1048576") == 0);
        remove("settings_range.toml");
    }

    gptps_shutdown(e);
}

/* Exercise the same contract through the global registry, the task's registry
 * entry, and the in-task getter. Manual mode keeps the callback deterministic. */
typedef struct buffer_case {
    gptps *engine;
    const char *expected;
    int calls;
} buffer_case;

static void check_string_buffers(gptps *e, gptps_ctx *ctx, const char *key,
                                 const char *expected)
{
    size_t len = strlen(expected), i, j;
    size_t caps[] = {0, 1, 3, len, len + 1, GPTPS_SETTINGS_VALUE_MAX};
    char scratch[GPTPS_SETTINGS_VALUE_MAX];
    if (ctx) {
        CHECK(gptps_task_setting_str(NULL, key, scratch, sizeof scratch) == GPTPS_E_INVAL);
        CHECK(gptps_task_setting_str(ctx, NULL, scratch, sizeof scratch) == GPTPS_E_INVAL);
        CHECK(gptps_task_setting_str(ctx, key, NULL, sizeof scratch) == GPTPS_E_INVAL);
        CHECK(gptps_task_setting_str(ctx, "missing", scratch, sizeof scratch) == GPTPS_E_NOTFOUND);
    } else {
        CHECK(gptps_settings_get(NULL, key, scratch, sizeof scratch) == GPTPS_E_INVAL);
        CHECK(gptps_settings_get(e, NULL, scratch, sizeof scratch) == GPTPS_E_INVAL);
        CHECK(gptps_settings_get(e, key, NULL, sizeof scratch) == GPTPS_E_INVAL);
        CHECK(gptps_settings_get(e, "missing", scratch, sizeof scratch) == GPTPS_E_NOTFOUND);
    }
    for (i = 0; i < sizeof caps / sizeof caps[0]; ++i) {
        unsigned char guarded[GPTPS_SETTINGS_VALUE_MAX + 2];
        char *buf = (char *)guarded + 1;
        size_t cap = caps[i], copied = cap ? cap - 1 : 0;
        gptps_status st;
        memset(guarded, 0xa5, sizeof guarded);
        st = ctx ? gptps_task_setting_str(ctx, key, buf, cap)
                 : gptps_settings_get(e, key, buf, cap);
        CHECK(st == (cap ? GPTPS_OK : GPTPS_E_INVAL));
        CHECK(guarded[0] == 0xa5);
        for (j = cap + 1; j < sizeof guarded; ++j)
            CHECK(guarded[j] == 0xa5);
        if (cap) {
            if (copied > len) copied = len;
            CHECK(memcmp(buf, expected, copied) == 0);
            CHECK(buf[copied] == '\0');
        }
    }
}

static gptps_status read_string_buffers(gptps_ctx *ctx, void *ud)
{
    buffer_case *c = (buffer_case *)ud;
    ++c->calls;
    check_string_buffers(c->engine, ctx, "label", c->expected);
    return GPTPS_OK;
}

static void test_string_buffers(void)
{
    gptps *e = NULL;
    gptps_config cfg;
    gptps_task_def def;
    buffer_case c;
    char longest[GPTPS_SETTINGS_VALUE_MAX];
    char oversized[GPTPS_SETTINGS_VALUE_MAX + 1];
    const char *values[4];
    size_t i;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.mode = GPTPS_RUN_MANUAL;
    cfg.limits.struct_size = sizeof cfg.limits;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return;
    for (i = 0; i < sizeof longest - 1; ++i)
        longest[i] = (char)('a' + i % 26);
    longest[sizeof longest - 1] = '\0';
    memset(oversized, 'x', sizeof oversized - 1);
    oversized[sizeof oversized - 1] = '\0';
    CHECK(gptps_define_global(e, "app.label", GPTPS_SETTING_STRING, longest, NULL, 0) == GPTPS_OK);
    CHECK(gptps_define_task_setting(e, "label", GPTPS_SETTING_STRING, longest, NULL, 0) == GPTPS_OK);
    CHECK(gptps_define_global(e, "app.too_long", GPTPS_SETTING_STRING, oversized, NULL, 0) == GPTPS_E_CONFIG);
    CHECK(gptps_define_task_setting(e, "too_long", GPTPS_SETTING_STRING, oversized, NULL, 0) == GPTPS_E_CONFIG);
    memset(&def, 0, sizeof def);
    def.struct_size = sizeof def; def.name = "buffer_reader";
    def.run = read_string_buffers; def.exec = GPTPS_EXEC_INPROC;
    def.user_data = &c;
    def.default_cost.struct_size = sizeof def.default_cost;
    def.default_policy.struct_size = sizeof def.default_policy;
    CHECK(gptps_register_task(e, &def) == GPTPS_OK);
    values[0] = longest; values[1] = "abcdef"; values[2] = "";
    values[3] = longest; /* Also cover the maximum-length set path. */
    c.engine = e; c.calls = 0;
    for (i = 0; i < sizeof values / sizeof values[0]; ++i) {
        gptps_handle handle;
        size_t ran = 0;
        c.expected = values[i];
        /* First iteration checks the maximum-length defaults; later ones set. */
        if (i) {
            CHECK(gptps_settings_set(e, "app.label", values[i]) == GPTPS_OK);
            CHECK(gptps_settings_set(e, "tasks.buffer_reader.label", values[i]) == GPTPS_OK);
        }
        CHECK(gptps_settings_set(e, "app.label", oversized) == GPTPS_E_CONFIG);
        CHECK(gptps_settings_set(e, "tasks.buffer_reader.label", oversized) == GPTPS_E_CONFIG);
        check_string_buffers(e, NULL, "app.label", values[i]);
        check_string_buffers(e, NULL, "tasks.buffer_reader.label", values[i]);
        CHECK(gptps_submit(e, "buffer_reader", NULL, 0, &handle) == GPTPS_OK);
        CHECK(gptps_step(e, &ran) == GPTPS_OK);
        CHECK(c.calls == (int)i + 1);
    }
    CHECK(gptps_shutdown(e) == GPTPS_OK);
}

/* limits.max_concurrent_tasks sizes the worker pool once, at open, and is flagged
 * restart-only - but a live write went straight into the limit admission reads.
 * Raised past the pool, the dispatcher admitted items no worker was free to run,
 * which sat in `ready` holding their memory and named-resource budget, ahead of
 * anything submitted after them. The write is kept for reads and save only. */
static int g_hold_go, g_hold_running, g_hold_peak;

static gptps_status task_hold(gptps_ctx *c, void *u)
{
    int now = __atomic_add_fetch(&g_hold_running, 1, __ATOMIC_SEQ_CST);
    int peak = __atomic_load_n(&g_hold_peak, __ATOMIC_SEQ_CST);
    (void)u;
    while (peak < now &&
           !__atomic_compare_exchange_n(&g_hold_peak, &peak, now, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { }
    while (!__atomic_load_n(&g_hold_go, __ATOMIC_SEQ_CST) && !gptps_is_cancelled(c)) { }
    __atomic_sub_fetch(&g_hold_running, 1, __ATOMIC_SEQ_CST);
    return GPTPS_OK;
}

static void test_pool_size_is_restart_only(void)
{
    gptps_config cfg;
    gptps *e = NULL;
    gptps_task_def d;
    char b[GPTPS_SETTINGS_VALUE_MAX];
    uint64_t reserved = 0, budget = 0, t0;
    int i;

    memset(&cfg, 0, sizeof cfg); cfg.struct_size = sizeof cfg;
    cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 2;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (!e) return;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "hold"; d.run = task_hold; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    CHECK(gptps_define_resource(e, "slot", 100) == GPTPS_OK);
    CHECK(gptps_set_task_resource_cost(e, "hold", "slot", 1) == GPTPS_OK);

    CHECK(gptps_settings_set(e, "limits.max_concurrent_tasks", "8") == GPTPS_OK);
    CHECK(gptps_settings_get(e, "limits.max_concurrent_tasks", b, sizeof b) == GPTPS_OK &&
          strcmp(b, "8") == 0);                 /* kept: what save writes, the next open uses */

    __atomic_store_n(&g_hold_go, 0, __ATOMIC_SEQ_CST);
    for (i = 0; i < 6; ++i) CHECK(gptps_submit(e, "hold", NULL, 0, NULL) == GPTPS_OK);
    t0 = gptps_now_ms(NULL);
    while (__atomic_load_n(&g_hold_running, __ATOMIC_SEQ_CST) < 2 && gptps_now_ms(NULL) - t0 < 5000) { }
    t0 = gptps_now_ms(NULL);
    while (gptps_now_ms(NULL) - t0 < 150) { }  /* the dispatcher's chance to over-admit */
    CHECK(gptps_resource_usage(e, "slot", &reserved, &budget) == GPTPS_OK);
    CHECK(reserved == 2);                       /* was 6: four admitted with no worker to run them */

    __atomic_store_n(&g_hold_go, 1, __ATOMIC_SEQ_CST);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
    CHECK(__atomic_load_n(&g_hold_peak, __ATOMIC_SEQ_CST) == 2);
}

/* ---- ABI 2.8: gptps_setting_info carries COPIES of key and desc ----
 * `key` and `desc` are borrowed from the registry and freed when the task they belong
 * to is unregistered - by another thread, possibly, while a dashboard is still
 * printing them. The copies stay: read them after the task is gone (an ASan build
 * flags any use of the borrowed ones here). A struct sized to the 1.0 layout is still
 * accepted (the floor was `sizeof`, which would have refused every older caller the
 * day the struct grew) and nothing past it is written. A key too long for the copy
 * gives "", never a shortened key; a long description is cut at a character. */
static size_t dummy_rd(void *t, char *b, size_t c) { (void)t; return (size_t)snprintf(b, c, "1"); }
static gptps_status dummy_wr(void *t, const char *v) { (void)t; (void)v; return GPTPS_OK; }

static void test_info_copies(void)
{
    gptps *e = NULL;
    gptps_setting_info info;
    size_t i, n, at = (size_t)-1;
    char longkey[GPTPS_SETTINGS_VALUE_MAX + 40], desc[GPTPS_SETTINGS_VALUE_MAX + 40];
    gptps_setting_def d;
    CHECK(gptps_open(NULL, &e) == GPTPS_OK);
    if (!e) return;
    reg(e, "gone");
    n = gptps_settings_count(e);
    for (i = 0; i < n; ++i) {
        memset(&info, 0, sizeof info); info.struct_size = sizeof info;
        if (gptps_settings_get_info(e, i, &info) == GPTPS_OK && strncmp(info.key, "tasks.gone.", 11) == 0) { at = i; break; }
    }
    CHECK(at != (size_t)-1);
    {   /* gptps_task_info.name_copy (ABI 2.8), the same way */
        gptps_task_info ti;
        size_t k, nt = gptps_task_count(e);
        for (k = 0; k < nt; ++k) {
            memset(&ti, 0, sizeof ti); ti.struct_size = sizeof ti;
            if (gptps_task_get_info(e, k, &ti) == GPTPS_OK && strcmp(ti.name, "gone") == 0) break;
        }
        CHECK(k < nt && strcmp(ti.name_copy, "gone") == 0);
    }
    CHECK(strncmp(info.key_copy, "tasks.gone.", 11) == 0);
    CHECK(strcmp(info.key_copy, info.key) == 0);
    CHECK(gptps_unregister_task(e, "gone", GPTPS_REMOVE_REJECT_IF_BUSY) == GPTPS_OK);   /* frees info.key */
    CHECK(strncmp(info.key_copy, "tasks.gone.", 11) == 0);                             /* the copy stays */

    /* the 1.0 layout: accepted, and nothing past defval touched */
    {
        unsigned char raw[sizeof(gptps_setting_info)];
        gptps_setting_info *old = (gptps_setting_info *)(void *)raw;
        size_t floor = offsetof(gptps_setting_info, defval) + sizeof old->defval;
        memset(raw, 0xAB, sizeof raw);
        old->struct_size = floor;
        CHECK(gptps_settings_get_info(e, 0, old) == GPTPS_OK);
        for (i = floor; i < sizeof raw; ++i) if (raw[i] != 0xAB) break;
        CHECK(i == sizeof raw);
        old->struct_size = floor - 1;
        CHECK(gptps_settings_get_info(e, 0, old) == GPTPS_E_INVAL);
    }

    /* a key that does not fit the copy, and a description cut inside a character */
    memset(longkey, 'k', sizeof longkey - 1); longkey[sizeof longkey - 1] = 0;
    memcpy(longkey, "app.", 4);
    desc[0] = 'x'; desc[1] = 'x';                         /* then u-umlauts: byte 255 is a lead byte */
    for (i = 2; i + 2 < sizeof desc; i += 2) { desc[i] = (char)0xC3; desc[i + 1] = (char)0xBC; }
    desc[i] = 0;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.key = longkey; d.type = GPTPS_SETTING_UINT; d.desc = desc; d.hot = 1;
    d.read = dummy_rd; d.write = dummy_wr;
    CHECK(gptps_register_setting(e, &d) == GPTPS_OK);
    n = gptps_settings_count(e);
    for (i = 0; i < n; ++i) {
        memset(&info, 0, sizeof info); info.struct_size = sizeof info;
        if (gptps_settings_get_info(e, i, &info) == GPTPS_OK && strcmp(info.key, longkey) == 0) break;
    }
    CHECK(i < n);
    CHECK(info.key_copy[0] == 0);                         /* not a shortened key */
    {
        size_t dl = strlen(info.desc_copy);
        CHECK(dl > 0 && dl < sizeof info.desc_copy);
        CHECK(dl == sizeof info.desc_copy - 2);           /* 254: the character at 254..255 left out whole */
        CHECK(memcmp(info.desc_copy, desc, dl) == 0);
        CHECK(((unsigned char)info.desc_copy[dl - 1] & 0xC0u) == 0x80u);   /* ends on a whole character */
    }
    gptps_shutdown(e);
}

int main(void)
{
    gptps *e = NULL;
    char buf[GPTPS_SETTINGS_VALUE_MAX];
    size_t i, n, core_n;

    CHECK(gptps_open(NULL, &e) == GPTPS_OK);
    if (!e) return 1;

    /* Core settings present before any task. Asserted by KEY plus a per-task DELTA
     * rather than an absolute total: the total is not a contract, so pinning it made
     * every new core knob look like a regression here. What must hold is that the
     * documented keys exist and that each task contributes exactly six. */
    core_n = gptps_settings_count(e);
    CHECK(core_n >= 4);
    CHECK(has_key(e, "limits.max_memory_bytes"));
    CHECK(has_key(e, "limits.max_concurrent_tasks"));
    CHECK(has_key(e, "limits.max_intake_depth"));
    CHECK(has_key(e, "limits.shutdown_grace_ms"));
    CHECK(has_key(e, "limits.max_dead_letters"));
    CHECK(has_key(e, "stats.dead_letters_evicted"));
    CHECK(has_key(e, "scheduler.reserve_after_skips"));

    /* a task adds its twelve knobs: six, the three process caps of ABI 2.6, (1.10)
     * the two PROGRAM numbers of ABI 2.7, and the 2.12 intake cap */
    reg(e, "work");
    CHECK(gptps_settings_count(e) == core_n + 12);
    CHECK(has_key(e, "tasks.work.max_queued"));
    CHECK(has_key(e, "tasks.work.timeout_seconds"));
    CHECK(has_key(e, "tasks.work.on_failure"));
    CHECK(has_key(e, "tasks.work.cpu_max_millicpus"));
    CHECK(has_key(e, "tasks.work.io_max_read_bps"));
    CHECK(has_key(e, "tasks.work.io_max_write_bps"));
    CHECK(has_key(e, "tasks.work.stop_grace_ms"));
    CHECK(has_key(e, "tasks.work.stderr_tail_bytes"));
    reg(e, "bulk");
    CHECK(gptps_settings_count(e) == core_n + 24);
    /* their ranges are the executor's caps: past them a value is refused, not clamped */
    CHECK(gptps_settings_set(e, "tasks.work.stop_grace_ms", "300000") == GPTPS_OK);
    CHECK(gptps_settings_set(e, "tasks.work.stop_grace_ms", "300001") != GPTPS_OK);
    CHECK(gptps_settings_set(e, "tasks.work.stderr_tail_bytes", "65536") == GPTPS_OK);
    CHECK(gptps_settings_set(e, "tasks.work.stderr_tail_bytes", "65537") != GPTPS_OK);
    CHECK(gptps_settings_get(e, "tasks.work.stop_grace_ms", buf, sizeof buf) == GPTPS_OK && strcmp(buf, "300000") == 0);
    CHECK(gptps_settings_get(e, "tasks.work.stderr_tail_bytes", buf, sizeof buf) == GPTPS_OK && strcmp(buf, "65536") == 0);

    /* get a default */
    CHECK(gptps_settings_get(e, "scheduler.reserve_after_skips", buf, sizeof buf) == GPTPS_OK);
    CHECK(strcmp(buf, "8") == 0);

    /* set + hot-apply (read back the live value) */
    CHECK(gptps_settings_set(e, "scheduler.reserve_after_skips", "3") == GPTPS_OK);
    CHECK(gptps_settings_get(e, "scheduler.reserve_after_skips", buf, sizeof buf) == GPTPS_OK);
    CHECK(strcmp(buf, "3") == 0);

    /* per-task set + read back */
    CHECK(gptps_settings_set(e, "tasks.work.priority", "5") == GPTPS_OK);
    CHECK(gptps_settings_get(e, "tasks.work.priority", buf, sizeof buf) == GPTPS_OK);
    CHECK(strcmp(buf, "5") == 0);
    CHECK(gptps_settings_set(e, "tasks.work.on_failure", "drop") == GPTPS_OK);
    CHECK(gptps_settings_get(e, "tasks.work.on_failure", buf, sizeof buf) == GPTPS_OK);
    CHECK(strcmp(buf, "drop") == 0);

    /* validation: bad enum / bad type / out-of-range / unknown key are rejected,
     * and a rejected set leaves the value unchanged */
    CHECK(gptps_settings_set(e, "tasks.work.on_failure", "bogus") == GPTPS_E_CONFIG);
    CHECK(gptps_settings_get(e, "tasks.work.on_failure", buf, sizeof buf) == GPTPS_OK);
    CHECK(strcmp(buf, "drop") == 0);                                  /* unchanged */
    CHECK(gptps_settings_set(e, "scheduler.reserve_after_skips", "abc") == GPTPS_E_CONFIG);
    /* 0 is auto at the next open, as in a config file (it used to be refused, so
     * reloading a file that says 0 failed); the ceiling still holds */
    CHECK(gptps_settings_set(e, "limits.max_concurrent_tasks", "0") == GPTPS_OK);
    CHECK(gptps_settings_get(e, "limits.max_concurrent_tasks", buf, sizeof buf) == GPTPS_OK && strcmp(buf, "0") == 0);
    CHECK(gptps_settings_set(e, "limits.max_concurrent_tasks", "65537") == GPTPS_E_CONFIG);
    CHECK(gptps_settings_set(e, "nope.nope", "1") == GPTPS_E_NOTFOUND);
    CHECK(gptps_settings_get(e, "nope.nope", buf, sizeof buf) == GPTPS_E_NOTFOUND);

    /* introspection metadata: hot flags + value/defval populated */
    n = gptps_settings_count(e);
    for (i = 0; i < n; ++i) {
        gptps_setting_info info; memset(&info, 0, sizeof info); info.struct_size = sizeof info;
        CHECK(gptps_settings_get_info(e, i, &info) == GPTPS_OK);
        CHECK(info.key && info.key[0]);
        if (strcmp(info.key, "scheduler.reserve_after_skips") == 0) {
            CHECK(info.hot == 1);
            CHECK(strcmp(info.value, "3") == 0);     /* current */
            CHECK(strcmp(info.defval, "8") == 0);    /* default snapshotted at registration */
        }
        if (strcmp(info.key, "limits.max_concurrent_tasks") == 0)
            CHECK(info.hot == 0);                    /* restart-only */
    }

    /* ---- change-watch: fires on a successful set, not on a rejected one ---- */
    CHECK(gptps_settings_watch(e, on_change, NULL) == GPTPS_OK);
    w_fired = 0;
    CHECK(gptps_settings_set(e, "tasks.bulk.timeout_seconds", "42") == GPTPS_OK);
    CHECK(w_fired == 1);
    CHECK(strcmp(w_key, "tasks.bulk.timeout_seconds") == 0 && strcmp(w_val, "42") == 0);
    w_fired = 0;
    CHECK(gptps_settings_set(e, "tasks.bulk.timeout_seconds", "-1") == GPTPS_E_CONFIG); /* uint rejects */
    CHECK(w_fired == 0);

    /* ---- Phase 2: persistence round-trip ---- */
    CHECK(gptps_settings_set(e, "limits.max_memory_bytes", "12345678") == GPTPS_OK);
    CHECK(gptps_settings_save(e, "settings_rt.toml") == GPTPS_OK);
    CHECK(gptps_settings_save(e, NULL) == GPTPS_E_INVAL);   /* engine opened without a path */
    {
        FILE *f = fopen("settings_rt.toml", "rb"); char rd[8192]; size_t got = 0;
        CHECK(f != NULL);
        if (f) { got = fread(rd, 1, sizeof rd - 1, f); rd[got] = 0; fclose(f); }
        CHECK(strstr(rd, "[scheduler]") != NULL);
        CHECK(strstr(rd, "reserve_after_skips = 3") != NULL);
        CHECK(strstr(rd, "[tasks.work]") != NULL);
        CHECK(strstr(rd, "priority = 5") != NULL);
        CHECK(strstr(rd, "on_failure = \"drop\"") != NULL);
        CHECK(strstr(rd, "max_memory_bytes = 12345678") != NULL);
    }
    { FILE *t = fopen("settings_rt.toml.tmp", "rb"); CHECK(t == NULL); if (t) fclose(t); } /* atomic: no temp left */
    gptps_shutdown(e);

    /* reopen a fresh engine on the saved file => values applied; then reload reverts a live edit */
    {
        gptps *e2 = NULL; char b[GPTPS_SETTINGS_VALUE_MAX];
        CHECK(gptps_open("settings_rt.toml", &e2) == GPTPS_OK);
        if (e2) {
            reg(e2, "work");   /* registering applies [tasks.work] from the reopened file */
            CHECK(gptps_settings_get(e2, "scheduler.reserve_after_skips", b, sizeof b) == GPTPS_OK && strcmp(b, "3") == 0);
            CHECK(gptps_settings_get(e2, "limits.max_memory_bytes", b, sizeof b) == GPTPS_OK && strcmp(b, "12345678") == 0);
            CHECK(gptps_settings_get(e2, "tasks.work.priority", b, sizeof b) == GPTPS_OK && strcmp(b, "5") == 0);
            CHECK(gptps_settings_get(e2, "tasks.work.on_failure", b, sizeof b) == GPTPS_OK && strcmp(b, "drop") == 0);
            CHECK(gptps_settings_set(e2, "scheduler.reserve_after_skips", "99") == GPTPS_OK);
            CHECK(gptps_settings_reload(e2, NULL) == GPTPS_OK);   /* uses the open path */
            CHECK(gptps_settings_get(e2, "scheduler.reserve_after_skips", b, sizeof b) == GPTPS_OK && strcmp(b, "3") == 0);
            CHECK(gptps_settings_save(e2, NULL) == GPTPS_OK);     /* default-path save works */
            gptps_shutdown(e2);
        }
        remove("settings_rt.toml");
    }

    test_range_and_escape();
    test_string_buffers();
    test_pool_size_is_restart_only();
    test_info_copies();

    if (fails) { printf("%d settings check(s) FAILED\n", fails); return 1; }
    printf("all settings checks passed\n");
    return 0;
}
