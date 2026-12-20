/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_settings_index.c - an invariant oracle for the settings registry's indexes.
 *
 * The registry keeps its settings on a list, in registration order, and three
 * indexes beside it: by key, by owner, by position (src/settings.c). Each answer the
 * indexes give must be the answer the list gives. A seeded random run of adds,
 * publishes, removals by owner and by prefix, and add-on forgets is checked against a
 * plain model after every step: which keys exist, in which order
 * gptps_settings_info_at lists them, what each remove takes. The same run repeats
 * with an allocator that refuses the indexes' memory from time to time - an index
 * that cannot grow is dropped and the list walked instead, so not one answer may
 * change, and no setting may be refused for it.
 */
#include "gptps.h"
#include "gptps_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

#define MAXM   1000           /* model entries: more than the keys make_key can make */
#define OWNERS 8

typedef struct {
    char key[48];
    int  owner;               /* 0: unowned (a host's), else 1..OWNERS */
    int  tag;                 /* 0, or the add-on load that made it */
    int  live;
} model_entry;

static model_entry M[MAXM];
static int nm;
static char owners[OWNERS + 1];
static char tags[3];

static uint32_t rng = 1;
static unsigned rnd(unsigned n) { rng = rng * 1103515245u + 12345u; return (unsigned)((rng >> 8) % n); }

/* An allocator that refuses every `every`-th request of the sizes the indexes ask
 * for (powers of two times a pointer), when armed. */
static int armed, every = 3;
static unsigned long count;
static void *fa_malloc(size_t n, void *ud)
{
    (void)ud;
    if (armed && n >= 64 * sizeof(void *) && (n & (n - 1)) == 0 && ++count % (unsigned long)every == 0) return NULL;
    return malloc(n);
}
static void *fa_realloc(void *p, size_t n, void *ud)
{
    (void)ud;
    if (armed && n >= 64 * sizeof(void *) && (n & (n - 1)) == 0 && ++count % (unsigned long)every == 0) return NULL;
    return realloc(p, n);
}
static void fa_free(void *p, void *ud) { (void)ud; free(p); }

static int g_val;
static size_t rd(void *t, char *buf, size_t cap) { return (size_t)snprintf(buf, cap, "%d", *(int *)t); }
static gptps_status wr(void *t, const char *v) { *(int *)t = atoi(v); return GPTPS_OK; }

static int model_find(const char *key)
{
    int i;
    for (i = 0; i < nm; ++i) if (M[i].live && !strcmp(M[i].key, key)) return i;
    return -1;
}

static void model_compact(void)
{
    int i, w = 0;
    for (i = 0; i < nm; ++i) if (M[i].live) M[w++] = M[i];
    nm = w;
}

/* every live key there, in order, and nothing else */
static void verify(gptps_settings *r)
{
    gptps_setting_info info;
    char buf[64];
    int i;
    model_compact();
    CHECK(gptps_settings_size(r) == (size_t)nm);
    for (i = 0; i < nm; ++i) {
        memset(&info, 0, sizeof info); info.struct_size = sizeof info;
        CHECK(gptps_settings_info_at(r, (size_t)i, &info) == GPTPS_OK);
        CHECK(info.key && !strcmp(info.key, M[i].key));
        CHECK(gptps_settings_has(r, M[i].key));
        CHECK(gptps_settings_get_by(r, M[i].key, buf, sizeof buf) == GPTPS_OK);
    }
    memset(&info, 0, sizeof info); info.struct_size = sizeof info;
    CHECK(gptps_settings_info_at(r, (size_t)nm, &info) == GPTPS_E_NOTFOUND);
    CHECK(!gptps_settings_has(r, "tasks.nope.k"));
}

static void make_key(char *key, size_t cap, int owner)
{
    /* the types t0..t7, a sibling "tN.s" under the same prefix, and keys elsewhere */
    unsigned shape = rnd(4), type = owner ? (unsigned)owner - 1 : rnd(OWNERS);
    if (shape == 0)      snprintf(key, cap, "tasks.t%u.s.k%u", type, rnd(40));
    else if (shape == 1) snprintf(key, cap, "global.k%u", rnd(60));
    else                 snprintf(key, cap, "tasks.t%u.k%u", type, rnd(40));
}

static void run(unsigned long seed)
{
    gptps_settings *r = gptps_settings_create();
    gptps_setting_def d;
    int step, i;
    char key[48];
    rng = (uint32_t)seed;
    nm = 0;
    if (!r) { ++fails; return; }
    memset(&d, 0, sizeof d); d.struct_size = sizeof d;
    d.type = GPTPS_SETTING_INT; d.desc = "d"; d.hot = 1; d.target = &g_val; d.read = rd; d.write = wr;
    for (step = 0; step < 3000 && !fails; ++step) {
        unsigned op = rnd(20);
        if (op < 12) {                                         /* add, or prepare + publish */
            int owner = (int)rnd(OWNERS + 1), had, tag = 0;
            gptps_status st;
            make_key(key, sizeof key, owner);
            had = model_find(key) >= 0;
            d.key = key;
            if (op < 6) {
                st = gptps_settings_add_owned(r, &d, owner ? &owners[owner] : NULL);
                CHECK(st == (had ? GPTPS_E_DUP : GPTPS_OK));
                if (st == GPTPS_OK && rnd(4) == 0) {           /* made inside an add-on's setup */
                    tag = 1 + (int)rnd(2);
                    gptps_settings_set_tag(r, key, &tags[tag]);
                }
            } else {
                gptps_setting_prep *p = NULL;
                CHECK(gptps_settings_prepare(&d, owner ? &owners[owner] : NULL, NULL, &p) == GPTPS_OK);
                if (!p) continue;
                gptps_settings_lock(r);
                st = gptps_settings_publish_locked(r, p) ? GPTPS_OK : GPTPS_E_DUP;
                gptps_settings_unlock(r);
                if (st != GPTPS_OK) gptps_settings_prep_free(p);
                CHECK(st == (had ? GPTPS_E_DUP : GPTPS_OK));
            }
            if (!had && nm < MAXM) {
                snprintf(M[nm].key, sizeof M[nm].key, "%s", key);
                M[nm].owner = owner; M[nm].tag = tag; M[nm].live = 1; ++nm;
            }
        } else if (op < 17) {                                  /* unregister a type */
            int owner = 1 + (int)rnd(OWNERS), keepsib = (int)rnd(2);
            char prefix[32], sib[32];
            const char *keep[1];
            size_t want = 0;
            snprintf(prefix, sizeof prefix, "tasks.t%d.", owner - 1);
            snprintf(sib, sizeof sib, "tasks.t%d.s.", owner - 1);   /* a live type "tN.s" */
            keep[0] = sib;
            for (i = 0; i < nm; ++i) {
                int drop;
                if (!M[i].live) continue;
                drop = M[i].owner == owner;
                if (!drop && !M[i].owner && !strncmp(M[i].key, prefix, strlen(prefix)))
                    drop = !(keepsib && !strncmp(M[i].key, sib, strlen(sib)));
                if (drop) { M[i].live = 0; ++want; }
            }
            CHECK(gptps_settings_remove_task(r, &owners[owner], prefix, keepsib ? keep : NULL,
                                             keepsib ? 1 : 0) == want);
        } else if (op < 18) {                                  /* by owner alone */
            int owner = 1 + (int)rnd(OWNERS);
            size_t want = 0;
            for (i = 0; i < nm; ++i) if (M[i].live && M[i].owner == owner) { M[i].live = 0; ++want; }
            CHECK(gptps_settings_remove_task(r, &owners[owner], NULL, NULL, 0) == want);
        } else if (op < 19) {                                  /* an add-on's setup failed */
            int tag = 1 + (int)rnd(2);
            for (i = 0; i < nm; ++i) if (M[i].live && M[i].tag == tag) M[i].live = 0;
            gptps_settings_forget_tag(r, &tags[tag]);
            for (i = 0; i < nm; ++i) if (M[i].tag == tag) M[i].tag = 0;
        } else {
            verify(r);
        }
        if (step % 97 == 0) verify(r);
    }
    verify(r);
    gptps_settings_destroy(r);
}

int main(void)
{
    gptps_allocator a;
    unsigned long seed;
    for (seed = 1; seed <= 20 && !fails; ++seed) run(seed);
    memset(&a, 0, sizeof a); a.struct_size = sizeof a;
    a.malloc_fn = fa_malloc; a.realloc_fn = fa_realloc; a.free_fn = fa_free;
    CHECK(gptps_set_allocator(&a) == GPTPS_OK);
    armed = 1;
    for (every = 2; every <= 5 && !fails; ++every)
        for (seed = 1; seed <= 5 && !fails; ++seed) run(seed * 7919UL);
    armed = 0;
    CHECK(count > 0);                      /* the refusals did happen */
    gptps_set_allocator(NULL);
    printf("test_settings_index: %s\n", fails ? "FAILED" : "OK");
    return fails ? 1 : 0;
}
