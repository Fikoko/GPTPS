/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_config_header.c - turn a config file into a C header, for a device that
 * has no file system to read one from.
 *
 *   gptps_config_header [--name NAME] [--keep-tui] IN.toml [OUT.h]
 *
 * Tune on a PC (by hand, or with the dashboard and its `w` key), run this on the
 * saved file, and compile the header into the device's program. It holds two
 * functions, called NAME_config and NAME_apply (NAME is gptps_tuned by default):
 *
 *   gptps_tuned_config(&cfg);          before gptps_open_ex: what sizes the engine
 *   gptps_tuned_apply(engine, &key);   once every task is registered and every
 *                                      add-on installed, before the first submit
 *
 * The file is opened by a real engine first (MANUAL: no threads), so whatever
 * gptps_open would refuse is refused here, on the PC, with the same message.
 *
 * The [tui] keys are left out, as a device leaves the dashboard out; --keep-tui
 * keeps them. A file with an `addons` list is refused: those are shared libraries.
 *
 * Exit code: 0 written, 1 the file cannot be used, 2 usage or I/O.
 *
 * Built with the tests (CMake target gptps_config_header). Without CMake:
 *   sh tools/amalgamate.sh out
 *   cc -std=gnu99 -Iinclude -Isrc tools/gptps_config_header.c out/gptps.c -lpthread -ldl
 */
#include "gptps.h"
#include "gptps_internal.h"      /* the engine's own config parser */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KEY_MAX 384              /* the longest key a file can set, with its NUL */

/* `s` as a C string literal. Octal escapes of three digits, so no digit after one
 * joins it, and \? so two of them never start a trigraph. */
static void literal(FILE *f, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    putc('"', f);
    for (; *p; ++p) {
        if (*p == '"' || *p == '\\' || *p == '?') fprintf(f, "\\%c", *p);
        else if (*p < 32 || *p > 126) fprintf(f, "\\%03o", (unsigned)*p);
        else putc(*p, f);
    }
    putc('"', f);
}

static int usage(void)
{
    fprintf(stderr, "usage: gptps_config_header [--name NAME] [--keep-tui] IN.toml [OUT.h]\n");
    return 2;
}

static int is_identifier(const char *s)
{
    if (!isalpha((unsigned char)*s) && *s != '_') return 0;
    for (; *s; ++s) if (!isalnum((unsigned char)*s) && *s != '_') return 0;
    return 1;
}

/* The keys gptps_config carries: read once, when the engine opens. */
static const struct { const char *key, *field, *type; } OPEN_KEYS[] = {
    { "limits.max_concurrent_tasks", "limits.max_concurrent_tasks", "uint32_t" },
    { "limits.max_memory_bytes",     "limits.max_memory_bytes",     "uint64_t" },
    { "limits.max_intake_depth",     "limits.max_intake_depth",     "uint32_t" },
    { "bounded.max_items",           "max_items",                   "uint64_t" },
    { "bounded.max_payload_bytes",   "max_payload_bytes",           "uint32_t" },
    { "bounded.max_result_bytes",    "max_result_bytes",            "uint32_t" }
};
#define N_OPEN (sizeof OPEN_KEYS / sizeof OPEN_KEYS[0])

static const char *text_of(const gptps_toml *t, const char *key)
{
    long j = gptps_toml_find_dotted(t, key);
    return j < 0 ? NULL : gptps_toml_text_at(t, (size_t)j);
}

/* Which table of the header a key goes in; SKIP for one that is written elsewhere. */
enum { RESOURCES, DEFAULTS, SETTINGS, SKIP };
static int table_of(const char *key, int keep_tui)
{
    size_t i;
    if (!strcmp(key, "addons") || !strcmp(key, "limits.max_memory_gb")) return SKIP;
    for (i = 0; i < N_OPEN; ++i) if (!strcmp(key, OPEN_KEYS[i].key)) return SKIP;
    if (!strncmp(key, "tui.", 4) && !keep_tui) return SKIP;
    if (!strncmp(key, "resources.", 10)) return RESOURCES;
    if (!strncmp(key, "task_defaults.", 14)) return DEFAULTS;
    return SETTINGS;
}

static void table(FILE *f, const gptps_toml *t, int which, const char *name, const char *suffix, int keep_tui)
{
    size_t i, n = gptps_toml_count(t);
    char key[KEY_MAX];
    fprintf(f, "static const char *const %s_%s[][2] = {\n", name, suffix);
    for (i = 0; i < n; ++i) {
        gptps_toml_dotted_at(t, i, key, sizeof key);
        if (table_of(key, keep_tui) != which) continue;
        fputs("    { ", f);
        literal(f, key + (which == RESOURCES ? 10 : which == DEFAULTS ? 14 : 0));
        fputs(", ", f);
        literal(f, gptps_toml_text_at(t, i));
        fputs(" },\n", f);
    }
    fputs("    { 0, 0 }\n};\n\n", f);
}

/* The code of the header, with @ for NAME. */
static const char APPLY[] =
"/* Every other value of the file. Call it once every task is registered and every\n"
" * add-on installed, before the first submit. It applies all it can and returns the\n"
" * first failure, with the key in *bad_key (may be NULL): GPTPS_E_NOTFOUND is a key\n"
" * nothing here defines - a task not registered, an add-on not installed. */\n"
"static inline gptps_status @_apply(gptps *e, const char **bad_key)\n"
"{\n"
"    gptps_status st, first = GPTPS_OK;\n"
"    const char *bad = 0;\n"
"    unsigned char done[sizeof @_settings / sizeof @_settings[0]];\n"
"    size_t i, k, n = gptps_task_count(e);\n"
"    int again;\n"
"    for (i = 0; @_resources[i][0]; ++i) {\n"
"        uint64_t v = 0;\n"
"        const char *p = @_resources[i][1];\n"
"        for (; *p >= '0' && *p <= '9'; ++p) v = v * 10u + (uint64_t)(*p - '0');\n"
"        st = gptps_define_resource(e, @_resources[i][0], v);\n"
"        if (st != GPTPS_OK && first == GPTPS_OK) { first = st; bad = @_resources[i][0]; }\n"
"    }\n"
"    for (k = 0; @_defaults[0][0] && k < n; ++k) {       /* [task_defaults], for every task */\n"
"        gptps_task_info ti;\n"
"        memset(&ti, 0, sizeof ti);\n"
"        ti.struct_size = sizeof ti;\n"
"        if (gptps_task_get_info(e, k, &ti) != GPTPS_OK) continue;\n"
"        for (i = 0; @_defaults[i][0]; ++i) {\n"
"            char key[384];\n"
"            size_t a = strlen(ti.name), b = strlen(@_defaults[i][0]);\n"
"            st = GPTPS_E_INVAL;\n"
"            if (a + b + 8 <= sizeof key) {              /* tasks.<name>.<leaf> */\n"
"                memcpy(key, \"tasks.\", 6);\n"
"                memcpy(key + 6, ti.name, a);\n"
"                key[6 + a] = '.';\n"
"                memcpy(key + 7 + a, @_defaults[i][0], b + 1);\n"
"                st = gptps_settings_set(e, key, @_defaults[i][1]);\n"
"            }\n"
"            if (st != GPTPS_OK && first == GPTPS_OK) { first = st; bad = @_defaults[i][0]; }\n"
"        }\n"
"    }\n"
"    /* A value may be valid only once another is set (a size against a budget), so what\n"
"     * is refused is tried again for as long as a pass applies anything. */\n"
"    memset(done, 0, sizeof done);\n"
"    do {\n"
"        again = 0;\n"
"        for (i = 0; @_settings[i][0]; ++i)\n"
"            if (!done[i] && gptps_settings_set(e, @_settings[i][0], @_settings[i][1]) == GPTPS_OK) {\n"
"                done[i] = 1;\n"
"                again = 1;\n"
"            }\n"
"    } while (again);\n"
"    for (i = 0; @_settings[i][0]; ++i) {\n"
"        if (done[i]) continue;\n"
"        st = gptps_settings_set(e, @_settings[i][0], @_settings[i][1]);\n"
"        if (st != GPTPS_OK && first == GPTPS_OK) { first = st; bad = @_settings[i][0]; }\n"
"    }\n"
"    if (bad_key) *bad_key = bad;\n"
"    return first;\n"
"}\n";

static void write_header(FILE *f, const gptps_toml *t, const char *name, int keep_tui)
{
    const char *p, *v;
    size_t i;
    fprintf(f, "/* Generated by gptps_config_header from a GPTPS config file. Do not edit: change\n"
               " * the file and generate it again. How to use it: docs/HAL.md, \"No file system\". */\n"
               "#ifndef GPTPS_CONFIG_HEADER_%s\n#define GPTPS_CONFIG_HEADER_%s\n\n"
               "#include \"gptps.h\"\n#include <string.h>\n\n", name, name);
    table(f, t, RESOURCES, name, "resources", keep_tui);
    table(f, t, DEFAULTS, name, "defaults", keep_tui);
    table(f, t, SETTINGS, name, "settings", keep_tui);
    fprintf(f, "/* What sizes the engine, for gptps_open_ex. It clears *c first: set what is yours\n"
               " * (mode, the worker hooks) after it. */\n"
               "static inline void %s_config(gptps_config *c)\n{\n"
               "    memset(c, 0, sizeof *c);\n"
               "    c->struct_size = sizeof *c;\n"
               "    c->limits.struct_size = sizeof c->limits;\n", name);
    for (i = 0; i < N_OPEN; ++i) {
        unsigned long long n = (v = text_of(t, OPEN_KEYS[i].key)) != NULL ? strtoull(v, NULL, 10) : 0;
        if (!n && !strcmp(OPEN_KEYS[i].key, "limits.max_memory_bytes") &&
            (v = text_of(t, "limits.max_memory_gb")) != NULL)
            n = (unsigned long long)(gptps_strtod_c(v, NULL) * 1073741824.0);     /* as the engine does */
        if (n) fprintf(f, "    c->%s = (%s)%lluu%s;\n", OPEN_KEYS[i].field, OPEN_KEYS[i].type, n,
                       n > 0xFFFFFFFFull ? "ll" : "");
    }
    fputs("}\n\n", f);
    for (p = APPLY; *p; ++p) if (*p == '@') fputs(name, f); else putc(*p, f);
    fputs("\n#endif\n", f);
}

int main(int argc, char **argv)
{
    const char *name = "gptps_tuned", *in = NULL, *out = NULL;
    const char *const *list;
    int keep_tui = 0, i, why = 0, bad = 0;
    size_t k, n, left_out = 0, ln;
    char err[512], key[KEY_MAX];
    gptps_toml *t;
    gptps_config c;
    gptps *e = NULL;
    FILE *f = stdout;

    for (i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "--keep-tui")) keep_tui = 1;
        else if (argv[i][0] == '-') return usage();
        else if (!in) in = argv[i];
        else if (!out) out = argv[i];
        else return usage();
    }
    if (!in) return usage();
    if (!is_identifier(name)) { fprintf(stderr, "--name %s: not a C identifier\n", name); return 2; }
    ln = out ? strlen(out) : 0;
    if (ln >= 5 && !strcmp(out + ln - 5, ".toml")) {
        fprintf(stderr, "%s: the output is a C header, not a config file\n", out);
        return usage();
    }

    t = gptps_toml_parse_file_ex(in, err, sizeof err, &why);
    if (!t) { fprintf(stderr, "%s\n", err); return 1; }
    if (gptps_toml_str_array(t, "", "addons", &list) > 0) {      /* before the engine would load them */
        fprintf(stderr, "%s: `addons` lists shared libraries to load; a device links its add-ons in. "
                        "Empty the list first.\n", in);
        gptps_toml_free(t);
        return 1;
    }
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c;
    c.limits.struct_size = sizeof c.limits;
    c.mode = GPTPS_RUN_MANUAL;
    c.config_path = in;
    if (gptps_open_ex(&c, &e) != GPTPS_OK) {                     /* it logged why, line by line */
        fprintf(stderr, "%s: gptps_open refuses this file; no header written\n", in);
        gptps_toml_free(t);
        return 1;
    }
    gptps_shutdown(e);

    n = gptps_toml_count(t);
    for (k = 0; k < n; ++k) {
        gptps_toml_dotted_at(t, k, key, sizeof key);
        if (!strcmp(key, "addons")) continue;
        if (!strncmp(key, "tui.", 4) && !keep_tui) { ++left_out; continue; }
        if (!gptps_toml_text_at(t, k)) {
            fprintf(stderr, "%s:%d: %s: a list cannot be a setting\n", in, gptps_toml_line_at(t, k), key);
            bad = 1;
        }
    }
    if (bad) { gptps_toml_free(t); return 1; }

    if (out && (f = fopen(out, "wb")) == NULL) {
        fprintf(stderr, "cannot write %s\n", out);
        gptps_toml_free(t);
        return 2;
    }
    write_header(f, t, name, keep_tui);
    gptps_toml_free(t);
    bad = ferror(f);
    if (out ? fclose(f) != 0 : fflush(f) != 0) bad = 1;
    if (bad) { fprintf(stderr, "cannot write %s\n", out ? out : "the header"); return 2; }
    if (left_out)
        fprintf(stderr, "note: %lu dashboard key(s) ([tui]) left out; --keep-tui keeps them\n", (unsigned long)left_out);
    return 0;
}
