/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * addon_settings.h - what the tests of an add-on's settings share. Include it after the
 * test's CHECK macro.
 *
 *   as_open      an engine, with a config file made of `toml` (NULL: none)
 *   as_is        the setting reads exactly `want`
 *   as_set       a live set is taken, and reads back exactly
 *   as_refused   a live set is refused, says why, and changes nothing
 *   as_listed    the setting is in the registry's enumeration - what the dashboard's
 *                settings pane lists - with this type and default, applying at once
 *   as_absent    no such setting
 */
#ifndef ADDON_SETTINGS_H
#define ADDON_SETTINGS_H

#include "gptps.h"
#include <stdio.h>
#include <string.h>

/* the WARNs logged since as_open, and the last one (single-threaded parts only) */
static int  as_warns;
static char as_last_warn[512];
static void as_sink(gptps_log_level lvl, const char *msg, void *ud)
{
    (void)ud;
    if (lvl != GPTPS_LOG_WARN) return;
    as_warns += 1;
    strncpy(as_last_warn, msg, sizeof as_last_warn - 1);
}

static gptps *as_open(const char *path, const char *toml, gptps_run_mode mode, unsigned conc)
{
    gptps_config cfg;
    gptps *e = NULL;
    if (toml) {
        FILE *f = fopen(path, "wb");
        CHECK(f != NULL);
        if (!f) return NULL;
        fputs(toml, f);
        fclose(f);
    }
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = conc;
    cfg.mode = mode;
    cfg.config_path = path;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    as_warns = 0; as_last_warn[0] = 0;
    return e;
}

static int as_is(gptps *e, const char *key, const char *want)
{
    char b[GPTPS_SETTINGS_VALUE_MAX];
    gptps_status st = gptps_settings_get(e, key, b, sizeof b);
    if (st == GPTPS_OK && strcmp(b, want) == 0) return 1;
    printf("%s is \"%s\" (%s), not \"%s\"\n", key, st == GPTPS_OK ? b : "", gptps_strerror(st), want);
    return 0;
}

static int as_set(gptps *e, const char *key, const char *v)
{
    char why[256];
    gptps_status st = gptps_settings_set_ex(e, key, v, why, sizeof why);
    if (st == GPTPS_OK) return as_is(e, key, v);
    printf("%s = %s refused: %s\n", key, v, why);
    return 0;
}

static int as_refused(gptps *e, const char *key, const char *v)
{
    char was[GPTPS_SETTINGS_VALUE_MAX], why[256];
    gptps_status st;
    if (gptps_settings_get(e, key, was, sizeof was) != GPTPS_OK) { printf("%s: no such setting\n", key); return 0; }
    why[0] = 0;
    st = gptps_settings_set_ex(e, key, v, why, sizeof why);
    if (st != GPTPS_E_CONFIG || !why[0]) { printf("%s = %s: %s, \"%s\"\n", key, v, gptps_strerror(st), why); return 0; }
    return as_is(e, key, was);
}

static int as_listed(gptps *e, const char *key, gptps_setting_type type, const char *defval)
{
    size_t i, n = gptps_settings_count(e);
    gptps_setting_info in;
    for (i = 0; i < n; ++i) {
        memset(&in, 0, sizeof in); in.struct_size = sizeof in;
        if (gptps_settings_get_info(e, i, &in) != GPTPS_OK || strcmp(in.key_copy, key) != 0) continue;
        if (in.type == type && in.hot && in.desc_copy[0] && strcmp(in.defval, defval) == 0) return 1;
        printf("%s: type %d, hot %d, default \"%s\"\n", key, (int)in.type, in.hot, in.defval);
        return 0;
    }
    printf("%s is not listed\n", key);
    return 0;
}

static int as_absent(gptps *e, const char *key)
{
    char b[GPTPS_SETTINGS_VALUE_MAX];
    return gptps_settings_get(e, key, b, sizeof b) == GPTPS_E_NOTFOUND;
}

#endif /* ADDON_SETTINGS_H */
