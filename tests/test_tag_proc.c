/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_tag_proc.c - ABI 2.12: gptps_ctx_handle / gptps_ctx_tag where the body is not
 * in the host's own call stack (POSIX).
 *
 *  1) a GPTPS_EXEC_OOP body, in the forked child: the handle its submit returned and
 *     the tag it gave, on the first attempt and on a retry; untagged, 0;
 *  2) a binary plug-in's body through the host table's ctx_handle / ctx_tag
 *     (tests/addon_tag.c).
 *
 * MANUAL mode: the attempts run inline on gptps_step.
 */
#include "gptps.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define RES_MAX 8
static gptps_handle g_ev_h[RES_MAX];
static uint64_t     g_res_h[RES_MAX], g_res_t[RES_MAX];
static int          g_nres, g_nfailed;

static void on_ev(const gptps_event *ev, void *ud)
{
    (void)ud;
    if (ev->kind == GPTPS_EV_FAILED) ++g_nfailed;
    if (ev->kind != GPTPS_EV_FINISHED || g_nres >= RES_MAX) return;
    g_ev_h[g_nres] = ev->handle;
    if (ev->result && ev->result_len == 16) {
        memcpy(&g_res_h[g_nres], ev->result, 8);
        memcpy(&g_res_t[g_nres], (const unsigned char *)ev->result + 8, 8);
    }
    ++g_nres;
}

/* The child's view, as the result: its handle and tag. */
static gptps_status who(gptps_ctx *ctx, void *ud)
{
    unsigned char out[16];
    gptps_handle h = gptps_ctx_handle(ctx);
    uint64_t t = gptps_ctx_tag(ctx);
    (void)ud;
    memcpy(out, &h, 8);
    memcpy(out + 8, &t, 8);
    return gptps_result_set(ctx, out, sizeof out);
}

/* Fails while the parent's flag is down: each attempt is a fresh fork, which sees the
 * flag as the parent had it then (the child cannot keep a count of its own). */
static int g_flaky_runs;
static gptps_status flaky(gptps_ctx *ctx, void *ud)
{
    int *runs = (int *)ud;
    if (*runs == 0) return GPTPS_E_TASK;
    return who(ctx, NULL);
}

static void drain(gptps *e) { size_t n; while (gptps_step(e, &n) == GPTPS_OK && n) { } }

static gptps *open_manual(void)
{
    gptps_config cfg; gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1; cfg.limits.max_memory_bytes = 1u << 28;
    cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    if (e) CHECK(gptps_set_event_cb(e, on_ev, NULL) == GPTPS_OK);
    return e;
}

static gptps_submit_ext tagged(uint64_t tag)
{
    gptps_submit_ext x;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x; x.base.flags = GPTPS_SUBMIT_TAG; x.tag = tag;
    return x;
}

int main(void)
{
    gptps *e;
    gptps_task_def d;
    gptps_submit_ext x;
    gptps_handle h1 = 0, h2 = 0, h3 = 0;

    /* 1) OOP */
    e = open_manual();
    if (!e) return 1;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "oop_who"; d.run = who; d.exec = GPTPS_EXEC_OOP;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "oop_flaky"; d.run = flaky; d.user_data = &g_flaky_runs;
    d.exec = GPTPS_EXEC_OOP;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    d.default_policy.max_retries = 1;
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);

    x = tagged(0x0123456789ABCDEFull);
    CHECK(gptps_submit_ex(e, "oop_who", NULL, 0, &x.base, &h1) == GPTPS_OK);
    CHECK(gptps_submit(e, "oop_who", NULL, 0, &h2) == GPTPS_OK);
    drain(e);
    CHECK(g_nres == 2);
    CHECK(g_ev_h[0] == h1 && g_res_h[0] == h1 && g_res_t[0] == 0x0123456789ABCDEFull);
    CHECK(g_ev_h[1] == h2 && g_res_h[1] == h2 && g_res_t[1] == 0);

    /* a retry forks again: the new child is the same item */
    g_nres = 0; g_nfailed = 0;
    x = tagged(31337);
    CHECK(gptps_submit_ex(e, "oop_flaky", NULL, 0, &x.base, &h3) == GPTPS_OK);
    {
        size_t n;
        while (g_nfailed == 0 && gptps_step(e, &n) == GPTPS_OK && n) { }
    }
    CHECK(g_nfailed == 1);
    g_flaky_runs = 1;                  /* the next fork sees it */
    drain(e);
    CHECK(g_nres == 1 && g_ev_h[0] == h3 && g_res_h[0] == h3 && g_res_t[0] == 31337);
    CHECK(gptps_shutdown(e) == GPTPS_OK);

#if defined(ADDON_TAG_PATH)
    /* 2) a binary plug-in, through the host table */
    g_nres = 0;
    e = open_manual();
    if (!e) return 1;
    CHECK(gptps_load_addon(e, ADDON_TAG_PATH) == GPTPS_OK);
    x = tagged(0xDEADBEEFull);
    CHECK(gptps_submit_ex(e, "plug_tag", NULL, 0, &x.base, &h1) == GPTPS_OK);
    drain(e);
    CHECK(g_nres == 1 && g_ev_h[0] == h1 && g_res_h[0] == h1 && g_res_t[0] == 0xDEADBEEFull);
    CHECK(gptps_shutdown(e) == GPTPS_OK);
#endif

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("all tag_proc checks passed\n");
    return 0;
}
