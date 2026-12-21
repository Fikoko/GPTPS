/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * addon_tag.c - a binary plug-in whose task body asks the host table which item it is
 * running as: ctx_handle and ctx_tag, appended in ABI 2.12. The body's result is the
 * two values, 8 bytes each in host order, for tests/test_tag_proc.c to compare against
 * the handle its submit returned and the tag it gave. On an older core's table - one
 * whose struct_size does not cover them - setup declines, as a plug-in must.
 */
#include "gptps.h"
#include <stddef.h>
#include <string.h>

static const gptps_api_routines *g_api;

static gptps_status tag_body(gptps_ctx *ctx, void *ud)
{
    unsigned char out[16];
    gptps_handle h = g_api->ctx_handle(ctx);
    uint64_t t = g_api->ctx_tag(ctx);
    (void)ud;
    memcpy(out, &h, 8);
    memcpy(out + 8, &t, 8);
    return g_api->result_set(ctx, out, sizeof out);
}

static gptps_status setup(gptps *e, const gptps_api_routines *api, char **err)
{
    gptps_task_def d;
    (void)err;
    if (api->struct_size < offsetof(gptps_api_routines, ctx_tag) + sizeof api->ctx_tag)
        return GPTPS_E_ABI;                          /* a core before 2.12 */
    g_api = api;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = "plug_tag"; d.run = tag_body;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;
    return api->register_task(e, &d);
}

GPTPS_ADDON_INIT("tagplug", GPTPS_SEAM_TASK, setup, 0)
