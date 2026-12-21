/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_ratelimit_unit.c - addons/gptps_ratelimit's arithmetic, on a clock the test
 * owns. It includes the add-on's source and feeds its constraint and observer the
 * admissions and events an engine would, with now_ms set by hand, so every answer
 * is checked to the millisecond.
 *
 *  1) EXACT: 3 per second, burst 2 - a deferred start is told 334 ms (1000/3
 *     rounded up), 1 ms before it is still 1 ms short, the fraction carries, and over
 *     [0, 1000] burst + 3 starts conform; burst 1 never starts early; 7 per 1000 ms
 *     over a long run never drifts.
 *  2) BURST: 5 at once, the sixth waits one interval.
 *  3) CHARGES: a token is held until STARTED; an item back at admission without
 *     having started is admitted on it, not charged twice; an item that ends
 *     without starting gives its token back; one that started does not; one the
 *     capped refill already gave back (the bucket full since) is forfeited, not
 *     given back twice.
 *  4) KEYS and RULES: per task, the default for a task with no rule, an unlimited
 *     default takes no bucket; per tag; KEY_FN with an exemption.
 *  5) BOUNDED: max_keys 2 - a third key is deferred until the soonest bucket fills
 *     (fail closed), admitted under FAIL_OPEN, and once a bucket is full it is
 *     recycled and the new key gets it; max_charges 1 - a second token is taken but
 *     not held (untracked).
 *  6) BOOK: deferred items get one token each, at consecutive intervals; back early
 *     they are deferred the rest; a tail booking is given back, one under a later
 *     booking is forfeited.
 *  7) A rate change keeps what a bucket had used, in the new unit.
 *  8) The rate syntax: what parses, what renders, what is refused.
 */
#include "../addons/gptps_ratelimit.c"

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static gptps_ratelimit *mk(unsigned mode, unsigned flags, uint32_t keys, uint32_t charges)
{
    gptps_ratelimit *r = (gptps_ratelimit *)calloc(1, sizeof *r);
    uint32_t i;
    if (!r) exit(1);
    apx_mutex_init(&r->mu);
    r->mode = mode; r->flags = flags;
    r->maxrules = 8; r->rmask = 15;
    r->maxkeys = keys; r->bmask = pow2_at_least(keys * 2) - 1;
    r->maxch = charges; r->chmask = pow2_at_least(charges * 2) - 1;
    r->rules = (rl_rule *)calloc(r->maxrules, sizeof *r->rules);
    r->ridx = (int32_t *)malloc((r->rmask + 1) * sizeof *r->ridx);
    r->b = (rl_bucket *)calloc(keys, sizeof *r->b);
    r->bidx = (int32_t *)malloc((r->bmask + 1) * sizeof *r->bidx);
    r->ch = (rl_charge *)calloc(r->chmask + 1, sizeof *r->ch);
    r->names = (char (*)[RL_NAME])malloc((size_t)keys * RL_NAME);
    if (!r->rules || !r->ridx || !r->b || !r->bidx || !r->ch || !r->names) exit(1);
    memset(r->ridx, 0xFF, (r->rmask + 1) * sizeof *r->ridx);
    memset(r->bidx, 0xFF, (r->bmask + 1) * sizeof *r->bidx);
    for (i = 0; i < keys; ++i) r->b[i].next_free = i + 1 < keys ? i + 1 : RL_END;
    r->def.r = r; r->def.burst = 1;
    r->full_until = RL_NEVER;
    r->t0 = 0;                                 /* the test's clock starts at 0 */
    return r;
}

static gptps_admit_decision adm(gptps_ratelimit *r, const char *task, uint64_t tag, gptps_handle h,
                                uint64_t now, uint32_t *after)
{
    gptps_constraint_input in;
    uint32_t a = 0;
    gptps_admit_decision d;
    memset(&in, 0, sizeof in);
    in.struct_size = sizeof in; in.task_name = task; in.handle = h; in.now_ms = now; in.tag = tag;
    d = rl_fn(&in, &a, r);
    if (after) *after = d == GPTPS_DEFER ? a : 0;
    return d;
}

static void ev(gptps_ratelimit *r, gptps_event_kind k, gptps_handle h)
{
    gptps_event e;
    memset(&e, 0, sizeof e);
    e.struct_size = sizeof e; e.kind = k; e.handle = h; e.task_name = "t";
    rl_obs(&e, r);
}

/* admitted and started at once: what an engine does with no other constraint */
static gptps_admit_decision run(gptps_ratelimit *r, const char *task, uint64_t tag, gptps_handle h,
                                uint64_t now, uint32_t *after)
{
    gptps_admit_decision d = adm(r, task, tag, h, now, after);
    if (d == GPTPS_ADMIT) ev(r, GPTPS_EV_STARTED, h);
    return d;
}

static int pick_odd(const gptps_constraint_input *in, uint64_t *key, void *u)
{
    (void)u;
    if (in->payload_len == 0) return 0;       /* no payload: exempt */
    *key = in->tag % 2;
    return 1;
}

int main(void)
{
    gptps_ratelimit *r;
    gptps_handle h = 1;
    uint32_t after, c, p;
    uint64_t t;
    int i, n;
    char buf[64];
    gptps_ratelimit_stats s;

    /* 1) exact: 3 per second, burst 2 - starts at 0, 0, 334, 667, 1000 (burst + 3 in
     * [0, 1000]), each deferred item told exactly when its token is due */
    r = mk(GPTPS_RATELIMIT_KEY_TASK, 0, 8, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 3, 1000, 2) == GPTPS_OK);
    CHECK(run(r, "t", 0, h++, 0, &after) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, h++, 0, &after) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, h++, 0, &after) == GPTPS_DEFER && after == 334);  /* 1000/3, rounded up */
    CHECK(run(r, "t", 0, h++, 333, &after) == GPTPS_DEFER && after == 1);
    CHECK(run(r, "t", 0, h++, 334, &after) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, h++, 334, &after) == GPTPS_DEFER && after == 333);  /* the 2/3 ms carried */
    CHECK(run(r, "t", 0, h++, 667, &after) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, h++, 667, &after) == GPTPS_DEFER && after == 333);
    CHECK(run(r, "t", 0, h++, 1000, &after) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, h++, 1000, &after) == GPTPS_DEFER && after == 334);
    gptps_ratelimit_close(r);

    /* burst 1: a full bucket holds no fraction, so a start at whole ms after the
     * ideal 333.3 begins the next interval there - 0, 334, 668: never early */
    r = mk(GPTPS_RATELIMIT_KEY_TASK, 0, 8, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 3, 1000, 1) == GPTPS_OK);
    CHECK(run(r, "t", 0, h++, 0, &after) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, h++, 0, &after) == GPTPS_DEFER && after == 334);
    CHECK(run(r, "t", 0, h++, 334, &after) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, h++, 667, &after) == GPTPS_DEFER && after == 1);
    CHECK(run(r, "t", 0, h++, 668, &after) == GPTPS_ADMIT);
    gptps_ratelimit_close(r);

    /* a long run at 7 per 1000 ms, asking every ms: no drift - 2 + floor(99999 * 7 /
     * 1000) starts in [0, 99999] with a burst of 2, and 700 (143 ms apart) with 1 */
    for (i = 1; i <= 2; ++i) {
        r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, 0, 8, 64);
        CHECK(gptps_ratelimit_set(r, NULL, 7, 1000, (uint32_t)i) == GPTPS_OK);
        for (n = 0, t = 0; t < 100000; ++t) while (run(r, "x", 0, h++, t, NULL) == GPTPS_ADMIT) ++n;
        CHECK(n == (i == 2 ? 701 : 700));
        gptps_ratelimit_close(r);
    }

    /* 2) burst */
    r = mk(GPTPS_RATELIMIT_KEY_TASK, 0, 8, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 10, 1000, 5) == GPTPS_OK);
    for (n = 0, i = 0; i < 6; ++i) if (run(r, "t", 0, h++, 50, NULL) == GPTPS_ADMIT) ++n;
    CHECK(n == 5);
    CHECK(run(r, "t", 0, h++, 50, &after) == GPTPS_DEFER && after == 100);
    CHECK(run(r, "t", 0, h++, 150, &after) == GPTPS_ADMIT);
    gptps_ratelimit_close(r);

    /* 3) charges */
    r = mk(GPTPS_RATELIMIT_KEY_TASK, 0, 8, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 60000, 1) == GPTPS_OK);
    CHECK(adm(r, "t", 0, 100, 0, NULL) == GPTPS_ADMIT);              /* token taken, not started */
    CHECK(adm(r, "t", 0, 100, 5, NULL) == GPTPS_ADMIT);              /* back again: same token */
    CHECK(adm(r, "t", 0, 101, 5, &after) == GPTPS_DEFER && after == 59995);
    ev(r, GPTPS_EV_DEAD_LETTERED, 100);                              /* ended unstarted: refund */
    CHECK(adm(r, "t", 0, 101, 6, NULL) == GPTPS_ADMIT);
    ev(r, GPTPS_EV_STARTED, 101);
    ev(r, GPTPS_EV_FINISHED, 101);                                   /* started: nothing back */
    CHECK(adm(r, "t", 0, 102, 7, NULL) == GPTPS_DEFER);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_ratelimit_get_stats(r, &s) == GPTPS_OK);
    CHECK(s.admitted == 2 && s.refunded == 1 && s.charges == 0 && s.keys == 1);
    ev(r, GPTPS_EV_FAILED, 100);                                     /* nothing held: a no-op */
    CHECK(adm(r, "t", 0, 103, 8, NULL) == GPTPS_DEFER);
    gptps_ratelimit_close(r);

    /* a token the capped refill already gave back is not given back again: 1/s,
     * burst 1 - A takes one at 0 and is held back; B takes the next at 1000 and starts;
     * A ends at 1500 without starting. Refunding it would let C start at 1500, two
     * starts inside 500 ms. */
    r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, 0, 8, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 1) == GPTPS_OK);
    CHECK(adm(r, "t", 0, 110, 0, NULL) == GPTPS_ADMIT);              /* A: held, not started */
    CHECK(run(r, "t", 0, 111, 1000, NULL) == GPTPS_ADMIT);           /* B: the bucket refilled */
    ev(r, GPTPS_EV_FAILED, 110);                                     /* A cancelled while waiting */
    CHECK(adm(r, "t", 0, 112, 1500, &after) == GPTPS_DEFER && after == 500);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_ratelimit_get_stats(r, &s) == GPTPS_OK);
    CHECK(s.forfeited == 1 && s.refunded == 0);
    CHECK(run(r, "t", 0, 112, 2000, NULL) == GPTPS_ADMIT);           /* on time, not early */
    /* ... while a token whose bucket stayed short of full is still given back: burst 2,
     * two taken at 3000, one given back at 3100 - the next is admitted at once */
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 2) == GPTPS_OK);
    CHECK(run(r, "t", 0, 113, 3000, NULL) == GPTPS_ADMIT);
    CHECK(adm(r, "t", 0, 114, 3000, NULL) == GPTPS_ADMIT);
    CHECK(adm(r, "t", 0, 115, 3000, NULL) == GPTPS_DEFER);
    ev(r, GPTPS_EV_DROPPED, 114);
    CHECK(adm(r, "t", 0, 115, 3100, NULL) == GPTPS_ADMIT);
    gptps_ratelimit_close(r);

    /* 4) keys and rules */
    r = mk(GPTPS_RATELIMIT_KEY_TASK, 0, 8, 64);
    (void)gptps_ratelimit_set(r, "a", 1, 1000, 1);   /* no engine for its settings: the rule is what counts */
    CHECK(run(r, "a", 0, h++, 0, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "a", 0, h++, 0, NULL) == GPTPS_DEFER);
    CHECK(run(r, "b", 0, h++, 0, NULL) == GPTPS_ADMIT);              /* default: unlimited */
    CHECK(run(r, "b", 0, h++, 0, NULL) == GPTPS_ADMIT);
    CHECK(r->nkeys == 1);                                            /* "b" took no bucket */
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 2) == GPTPS_OK);
    CHECK(run(r, "b", 0, h++, 0, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "b", 0, h++, 0, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "b", 0, h++, 0, NULL) == GPTPS_DEFER);
    CHECK(run(r, "a", 0, h++, 0, NULL) == GPTPS_DEFER);              /* its own rule, its own bucket */
    CHECK(gptps_ratelimit_set_key(r, 1, 1, 1000, 1) == GPTPS_E_INVAL);   /* keys are names here */
    gptps_ratelimit_close(r);

    r = mk(GPTPS_RATELIMIT_KEY_TAG, 0, 8, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 1) == GPTPS_OK);
    CHECK(gptps_ratelimit_set_key(r, 9, 0, 0, 0) == GPTPS_OK);       /* tag 9: unlimited */
    CHECK(gptps_ratelimit_set(r, "t", 1, 1000, 1) == GPTPS_E_INVAL); /* names are not keys here */
    CHECK(run(r, "t", 1, h++, 0, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "t", 1, h++, 0, NULL) == GPTPS_DEFER);
    CHECK(run(r, "u", 2, h++, 0, NULL) == GPTPS_ADMIT);              /* another tenant */
    CHECK(run(r, "t", 9, h++, 0, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "t", 9, h++, 0, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, h++, 0, NULL) == GPTPS_ADMIT);              /* untagged: bucket 0 */
    CHECK(run(r, "t", 0, h++, 0, NULL) == GPTPS_DEFER);
    gptps_ratelimit_close(r);

    r = mk(GPTPS_RATELIMIT_KEY_FN, 0, 8, 64);
    r->key_fn = pick_odd;
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 1) == GPTPS_OK);
    {
        gptps_constraint_input in;
        uint32_t a;
        memset(&in, 0, sizeof in);
        in.struct_size = sizeof in; in.task_name = "t"; in.now_ms = 0; in.payload = "x"; in.payload_len = 1;
        in.handle = h++; in.tag = 3; CHECK(rl_fn(&in, &a, r) == GPTPS_ADMIT);
        in.handle = h++; in.tag = 5; CHECK(rl_fn(&in, &a, r) == GPTPS_DEFER);   /* 3 and 5: key 1 */
        in.handle = h++; in.tag = 4; CHECK(rl_fn(&in, &a, r) == GPTPS_ADMIT);   /* key 0 */
        in.handle = h++; in.payload_len = 0; CHECK(rl_fn(&in, &a, r) == GPTPS_ADMIT);   /* exempt */
        in.handle = h++; CHECK(rl_fn(&in, &a, r) == GPTPS_ADMIT);
    }
    gptps_ratelimit_close(r);

    /* 5) bounded: two buckets */
    r = mk(GPTPS_RATELIMIT_KEY_TAG, 0, 2, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 1) == GPTPS_OK);
    CHECK(run(r, "t", 1, h++, 0, NULL) == GPTPS_ADMIT);              /* full again at 1000 */
    CHECK(run(r, "t", 2, h++, 400, NULL) == GPTPS_ADMIT);            /* ... at 1400 */
    CHECK(run(r, "t", 3, h++, 500, &after) == GPTPS_DEFER && after == 500);   /* fail closed */
    CHECK(run(r, "t", 3, h++, 999, &after) == GPTPS_DEFER && after == 1);     /* no rescan before 1000 */
    CHECK(run(r, "t", 3, h++, 1000, NULL) == GPTPS_ADMIT);           /* tag 1's bucket, recycled */
    CHECK(run(r, "t", 1, h++, 1000, &after) == GPTPS_DEFER && after == 400);  /* until tag 2's fills */
    CHECK(run(r, "t", 1, h++, 1400, NULL) == GPTPS_ADMIT);           /* a fresh bucket: nothing was lost */
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    gptps_ratelimit_get_stats(r, &s);
    CHECK(s.overflowed == 3 && s.keys == 2);
    r->flags = GPTPS_RATELIMIT_FAIL_OPEN;
    CHECK(run(r, "t", 7, h++, 1400, NULL) == GPTPS_ADMIT);           /* fail open */
    CHECK(run(r, "t", 7, h++, 1400, NULL) == GPTPS_ADMIT);
    gptps_ratelimit_close(r);

    r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, 0, 2, 1);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 3) == GPTPS_OK);
    CHECK(adm(r, "t", 0, 200, 0, NULL) == GPTPS_ADMIT);
    CHECK(adm(r, "t", 0, 201, 0, NULL) == GPTPS_ADMIT);              /* taken, not held */
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    gptps_ratelimit_get_stats(r, &s);
    CHECK(s.untracked == 1 && s.charges == 1);
    ev(r, GPTPS_EV_DROPPED, 201);                                    /* not held: lost, the safe way */
    CHECK(adm(r, "t", 0, 202, 0, NULL) == GPTPS_ADMIT);              /* the third of the burst */
    CHECK(adm(r, "t", 0, 203, 0, NULL) == GPTPS_DEFER);
    gptps_ratelimit_close(r);

    /* 6) book */
    r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, GPTPS_RATELIMIT_BOOK, 4, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 100, 1) == GPTPS_OK);
    CHECK(run(r, "t", 0, 300, 0, NULL) == GPTPS_ADMIT);
    CHECK(adm(r, "t", 0, 301, 10, &after) == GPTPS_DEFER && after == 90);    /* books 100 */
    CHECK(adm(r, "t", 0, 302, 10, &after) == GPTPS_DEFER && after == 190);   /* books 200 */
    CHECK(adm(r, "t", 0, 303, 10, &after) == GPTPS_DEFER && after == 290);   /* books 300 */
    CHECK(adm(r, "t", 0, 302, 150, &after) == GPTPS_DEFER && after == 50);   /* back early */
    CHECK(run(r, "t", 0, 301, 100, NULL) == GPTPS_ADMIT);            /* its slot: on the token it holds */
    ev(r, GPTPS_EV_FAILED, 303);                                     /* the tail booking: given back */
    CHECK(adm(r, "t", 0, 304, 120, &after) == GPTPS_DEFER && after == 180);  /* takes the 300 slot */
    ev(r, GPTPS_EV_FAILED, 302);                                     /* under a later booking: forfeited */
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    gptps_ratelimit_get_stats(r, &s);
    CHECK(s.booked == 4 && s.refunded == 1 && s.forfeited == 1);
    CHECK(run(r, "t", 0, 304, 300, NULL) == GPTPS_ADMIT);
    CHECK(adm(r, "t", 0, 305, 300, &after) == GPTPS_DEFER && after == 100); /* 200 was not given back */
    gptps_ratelimit_close(r);

    /* 7) a rate change keeps what was used */
    r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, 0, 4, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 1) == GPTPS_OK);
    CHECK(run(r, "t", 0, h++, 0, NULL) == GPTPS_ADMIT);              /* next token at 1000 */
    CHECK(gptps_ratelimit_set(r, NULL, 3, 1000, 1) == GPTPS_OK);     /* the same instant, 3 units a ms */
    CHECK(run(r, "t", 0, h++, 500, &after) == GPTPS_DEFER && after == 500);   /* used: still until 1000 */
    CHECK(run(r, "t", 0, h++, 1000, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, h++, 1000, &after) == GPTPS_DEFER && after == 334);  /* the new rate from here */
    gptps_ratelimit_close(r);

    /* 8) the syntax */
    CHECK(rate_parse("10/s", &c, &p) && c == 10 && p == 1000);
    CHECK(rate_parse(" 5/250ms ", &c, &p) && c == 5 && p == 250);
    CHECK(rate_parse("100/2m", &c, &p) && c == 100 && p == 120000);
    CHECK(rate_parse("1/min", &c, &p) && c == 1 && p == 60000);
    CHECK(rate_parse("1/h", &c, &p) && c == 1 && p == 3600000);
    CHECK(rate_parse("3/d", &c, &p) && c == 3 && p == 86400000);
    CHECK(rate_parse("0", &c, &p) && c == 0);
    CHECK(rate_parse("off", &c, &p) && c == 0);
    CHECK(rate_parse("", &c, &p) && c == 0);
    CHECK(!rate_parse("10", &c, &p));
    CHECK(!rate_parse("10/", &c, &p));
    CHECK(!rate_parse("10/x", &c, &p));
    CHECK(!rate_parse("0/s", &c, &p));
    CHECK(!rate_parse("10/0s", &c, &p));
    CHECK(!rate_parse("10/2d", &c, &p));                             /* past a day */
    CHECK(!rate_parse("2000000/s", &c, &p));
    CHECK(!rate_parse("-1/s", &c, &p));
    CHECK(!rate_parse("10/s junk", &c, &p));
    rate_render(10, 1000, buf, sizeof buf); CHECK(strcmp(buf, "10/s") == 0);
    rate_render(5, 250, buf, sizeof buf);   CHECK(strcmp(buf, "5/250ms") == 0);
    rate_render(100, 120000, buf, sizeof buf); CHECK(strcmp(buf, "100/2m") == 0);
    rate_render(1, 86400000, buf, sizeof buf); CHECK(strcmp(buf, "1/d") == 0);
    rate_render(0, 1000, buf, sizeof buf);  CHECK(strcmp(buf, "0") == 0);

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("ratelimit_unit: ok\n");
    return 0;
}
