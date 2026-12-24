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
 *     having started gives it back and takes one for now, not charged twice and not
 *     starting on a token from the past; an item that ends
 *     without starting gives its token back; one that started does not; one the
 *     capped refill already gave back (the bucket full since) is forfeited, not
 *     given back twice. One it gave a part of back gets the rest, once; and in
 *     random mixes of held-back and cancelled items the starts keep to the rule.
 *  4) KEYS and RULES: per task, the default for a task with no rule, an unlimited
 *     default takes no bucket; per tag; KEY_FN with an exemption.
 *  5) BOUNDED: max_keys 2 - a third key is deferred until the soonest bucket fills
 *     (fail closed), admitted under FAIL_OPEN, and once a bucket is full it is
 *     recycled and the new key gets it; max_charges 1 - a second token is taken but
 *     not held (untracked).
 *  6) BOOK: deferred items get one token each, at consecutive intervals; back early
 *     they are deferred the rest; a tail booking is given back, one under a later
 *     booking is forfeited.
 *  7) A rate change keeps what a bucket had used, in the new unit; a token given back
 *     after it returns what was paid for it.
 *  8) The rate syntax: what parses, what renders, what is refused.
 *  9) HELD BACK: a small engine model - slots, a priority order, a second constraint,
 *     starts later than their admission - checks every start against the rule, with
 *     and without BOOK: an outage of the second constraint, of 20 and of 300 items;
 *     booked slots that pass while the engine is busy; random mixes. Nothing over
 *     the limit; when the constraint lets go the rule's rate is used; high-priority
 *     items held back for good do not starve the others; the answers stay O(1) an
 *     item with BOOK. (Before, tokens piled up while items waited and were all spent
 *     at once: 11 starts in 100 ms at 10 a second.)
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

static void started_at(gptps_ratelimit *r, gptps_handle h, uint64_t now)
{
    gptps_event e;
    memset(&e, 0, sizeof e);
    e.struct_size = sizeof e; e.kind = GPTPS_EV_STARTED; e.handle = h; e.task_name = "t"; e.ts_ms = now;
    rl_obs(&e, r);
}

/* 9) the model. Every ms: the items that are due are asked, in item order (a lower
 * index is a higher priority), while a slot is free; an item all constraints admit
 * starts and runs for `dur`. The second constraint defers item i for `poll` ms until
 * open_at[i]. From busy_from to busy_to other work has every slot, so nothing is
 * asked. Returns when the last item started. */
#define SIM_MAX 300
typedef struct {
    int n, slots, dur, poll;
    uint64_t busy_from, busy_to;
    uint32_t count, period, burst;
    unsigned flags;
    uint64_t open_at[SIM_MAX], arrive[SIM_MAX];
    uint64_t start[SIM_MAX];                   /* out */
    uint64_t asks;                             /* out */
} sim;

static uint64_t sim_run(sim *m, uint64_t limit_ms)
{
    gptps_ratelimit *r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, m->flags, 4, 1024);
    uint64_t now, last = 0, tat = 0, due[SIM_MAX];
    int st[SIM_MAX], i, left = m->n, busy = 0;     /* 0 waiting, 1 running, 2 done */
    CHECK(gptps_ratelimit_set(r, NULL, m->count, m->period, m->burst) == GPTPS_OK);
    m->asks = 0;
    for (i = 0; i < m->n; ++i) { st[i] = 0; due[i] = m->arrive[i]; }
    for (now = 1; left && now < limit_ms; ++now) {
        for (i = 0; i < m->n; ++i)
            if (st[i] == 1 && now >= m->start[i] + (uint64_t)m->dur) { st[i] = 2; --busy; }
        if (now >= m->busy_from && now < m->busy_to) continue;
        for (i = 0; i < m->n && busy < m->slots; ++i) {
            uint32_t a = 0;
            uint64_t u = now * m->count;
            if (st[i] || due[i] > now) continue;
            m->asks += 1;
            if (adm(r, "t", 0, (gptps_handle)i + 1, now, &a) == GPTPS_ADMIT && now >= m->open_at[i]) {
                started_at(r, (gptps_handle)i + 1, now);
                /* the promise, replayed on the starts themselves */
                CHECK(tat <= u + (uint64_t)(m->burst - 1) * m->period);
                tat = (tat > u ? tat : u) + m->period;
                st[i] = 1; m->start[i] = last = now; --left; ++busy;
                continue;
            }
            if (now < m->open_at[i] && a < (uint32_t)m->poll) a = (uint32_t)m->poll;
            due[i] = now + (a ? a : 1);
        }
    }
    CHECK(left == 0);                          /* nobody starved */
    gptps_ratelimit_close(r);
    return last;
}

static sim g_sim;
static uint32_t g_rnd = 12345;
static uint32_t rnd(uint32_t n) { g_rnd = g_rnd * 1103515245u + 12345u; return (g_rnd >> 16) % n; }

/* 3) cancels among held items, both ways of waiting: replays the promise on the starts */
static void fuzz_cancels(void)
{
    enum { N = 30 };
    int k, i, n;
    for (k = 0; k < 600; ++k) {
        gptps_ratelimit *r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, k % 2 ? GPTPS_RATELIMIT_BOOK : 0, 4, 64);
        uint64_t now, due[N], hold[N], dead[N], tat = 0;
        uint32_t count = 1 + rnd(3), period = 100 + rnd(900), burst = 1 + rnd(5), poll = 1 + rnd(300);
        int done[N];
        CHECK(gptps_ratelimit_set(r, NULL, count, period, burst) == GPTPS_OK);
        n = 3 + (int)rnd(N - 2);
        for (i = 0; i < n; ++i) {
            due[i] = 1 + rnd(3000); hold[i] = rnd(2) ? rnd(4000) : 0;
            dead[i] = rnd(3) ? 1 + rnd(5000) : 0; done[i] = 0;
        }
        for (now = 1; now < 6000; ++now)
            for (i = 0; i < n; ++i) {
                uint32_t a = 0;
                if (done[i]) continue;
                if (dead[i] && now >= dead[i]) { ev(r, GPTPS_EV_FAILED, (gptps_handle)i + 1); done[i] = 1; continue; }
                if (due[i] > now) continue;
                if (adm(r, "t", 0, (gptps_handle)i + 1, now, &a) == GPTPS_ADMIT && now >= hold[i]) {
                    uint64_t u = now * count;
                    started_at(r, (gptps_handle)i + 1, now);
                    CHECK(tat <= u + (uint64_t)(burst - 1) * period);
                    tat = (tat > u ? tat : u) + period;
                    done[i] = 1;
                    continue;
                }
                if (now < hold[i] && a < poll) a = poll;
                due[i] = now + (a ? a : 1);
            }
        gptps_ratelimit_close(r);
    }
}

static void held_back(void)
{
    sim *m = &g_sim;
    uint64_t end;
    int i, b, k;
    for (b = 0; b < 2; ++b) {
        unsigned fl = b ? GPTPS_RATELIMIT_BOOK : 0;
        /* an outage of 1 s, 20 items, 10 a second: 1900 ms of starts after it, and the
         * items that stepped aside are back within an eighth of it */
        memset(m, 0, sizeof *m);
        m->flags = fl; m->n = 20; m->slots = 64; m->poll = 5; m->dur = 1;
        m->count = 10; m->period = 1000; m->burst = 1;
        for (i = 0; i < m->n; ++i) m->open_at[i] = 1000;
        end = sim_run(m, 60000);
        CHECK(end >= 2900 && end <= 3600);
        /* one of a minute, 300 items */
        m->n = 300;
        for (i = 0; i < m->n; ++i) m->open_at[i] = 60000;
        end = sim_run(m, 600000);
        CHECK(end >= 89900 && end <= 60000 + 30000 + 8000);
        /* every slot busy from 30 ms to 3 s, past the time of 30 of the 40 bookings:
         * from then on the rule's rate, and a few answers an item with BOOK */
        memset(m, 0, sizeof *m);
        m->flags = fl; m->n = 40; m->slots = 8; m->dur = 1; m->busy_from = 30; m->busy_to = 3000;
        m->count = 10; m->period = 1000; m->burst = 1;
        end = sim_run(m, 60000);
        CHECK(end <= 3000 + 4000 + 100);
        if (b) CHECK(m->asks <= 4u * (unsigned)m->n);
        /* 10 high-priority items another constraint holds back for 100 s, polling;
         * 90 others keep most of the rate meanwhile */
        memset(m, 0, sizeof *m);
        m->flags = fl; m->n = 100; m->slots = 8; m->poll = 5; m->dur = 1;
        m->count = 10; m->period = 1000; m->burst = 1;
        for (i = 0; i < 10; ++i) m->open_at[i] = 100000;
        (void)sim_run(m, 200000);
        for (end = 0, i = 10; i < m->n; ++i) if (m->start[i] > end) end = m->start[i];
        CHECK(end <= 30000);
        /* random mixes: the bound, and an end */
        for (k = 0; k < 150; ++k) {
            memset(m, 0, sizeof *m);
            m->busy_from = rnd(1000); m->busy_to = m->busy_from + rnd(3000);
            m->flags = fl; m->n = 5 + (int)rnd(40); m->slots = 1 + (int)rnd(6); m->poll = 1 + (int)rnd(200);
            m->dur = (int)rnd(150); m->count = 1 + rnd(12); m->period = 20 + rnd(1000); m->burst = 1 + rnd(4);
            for (i = 0; i < m->n; ++i) {
                m->arrive[i] = rnd(2000);
                m->open_at[i] = rnd(3) ? 0 : rnd(5000);
            }
            (void)sim_run(m, 2000000);
        }
    }
    /* starts after their admission (MANUAL mode runs one body after another): one
     * admitted at 0 and started at 1000 leaves no token for another at 1000 */
    {
        gptps_ratelimit *r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, 0, 4, 64);
        uint32_t after;
        CHECK(gptps_ratelimit_set(r, NULL, 10, 1000, 1) == GPTPS_OK);
        CHECK(adm(r, "t", 0, 1, 0, NULL) == GPTPS_ADMIT);
        started_at(r, 1, 1000);
        CHECK(adm(r, "t", 0, 2, 1000, &after) == GPTPS_DEFER && after == 100);
        gptps_ratelimit_close(r);
        /* burst 2: item 1, admitted at 0, starts at 50 while item 2 holds a token it
         * then gives back: starts at 50 and 100 leave none for 149 */
        r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, 0, 4, 64);
        CHECK(gptps_ratelimit_set(r, NULL, 10, 1000, 2) == GPTPS_OK);
        CHECK(adm(r, "t", 0, 1, 0, NULL) == GPTPS_ADMIT);
        CHECK(adm(r, "t", 0, 2, 0, NULL) == GPTPS_ADMIT);
        started_at(r, 1, 50);
        CHECK(adm(r, "t", 0, 3, 100, NULL) == GPTPS_ADMIT);
        ev(r, GPTPS_EV_FAILED, 2);             /* before 3 starts, as it is about to */
        CHECK(adm(r, "t", 0, 4, 149, NULL) == GPTPS_DEFER);
        started_at(r, 3, 100);
        CHECK(adm(r, "t", 0, 4, 200, NULL) == GPTPS_ADMIT);
        gptps_ratelimit_close(r);
    }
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
    CHECK(adm(r, "t", 0, 100, 5, NULL) == GPTPS_ADMIT);              /* back again: one token, for now */
    /* 100 may start at 5, so the next start is due at 60005 (59995 more would be two
     * starts within 59995 ms) */
    CHECK(adm(r, "t", 0, 101, 5, &after) == GPTPS_DEFER && after == 60000);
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

    /* a token the refill gave a part of back gets the rest back, not forfeited:
     * 1 an hour, burst 3 - A at 0, B at 1 ms, when all but 1 ms of A's token is still
     * out; A ends, and two more start at 2, not one. */
    r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, 0, 8, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 3600000, 3) == GPTPS_OK);
    CHECK(adm(r, "t", 0, 113, 0, NULL) == GPTPS_ADMIT);              /* A */
    CHECK(adm(r, "t", 0, 114, 1, NULL) == GPTPS_ADMIT);              /* B */
    ev(r, GPTPS_EV_FAILED, 113);
    CHECK(run(r, "t", 0, 115, 2, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, 116, 2, NULL) == GPTPS_ADMIT);              /* was deferred for an hour */
    CHECK(adm(r, "t", 0, 117, 2, &after) == GPTPS_DEFER && after == 3599999);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_ratelimit_get_stats(r, &s) == GPTPS_OK);
    CHECK(s.refunded == 1 && s.forfeited == 0);
    gptps_ratelimit_close(r);
    /* that rest is there once: 1/s, burst 3 - A and B at 0, C at 1500, when half a token
     * of theirs is out. The first to end gives the half back, the second nothing. */
    r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, 0, 8, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 3) == GPTPS_OK);
    CHECK(adm(r, "t", 0, 118, 0, NULL) == GPTPS_ADMIT);
    CHECK(adm(r, "t", 0, 119, 0, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, 120, 1500, NULL) == GPTPS_ADMIT);
    ev(r, GPTPS_EV_FAILED, 118);
    ev(r, GPTPS_EV_FAILED, 119);
    CHECK(run(r, "t", 0, 121, 1500, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, 122, 1500, NULL) == GPTPS_ADMIT);
    CHECK(adm(r, "t", 0, 123, 1500, &after) == GPTPS_DEFER && after == 1000);
    memset(&s, 0, sizeof s); s.struct_size = sizeof s;
    CHECK(gptps_ratelimit_get_stats(r, &s) == GPTPS_OK);
    CHECK(s.refunded == 1 && s.forfeited == 1);
    gptps_ratelimit_close(r);

    /* the order of tokens is kept when one is given back between them: burst 2, A and B
     * taken at 0, A given back at 1000, two starts at 1000 (the first under the cap, so
     * B's token has been paid back by then), B ends at 2000 - one more start, not two */
    r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, 0, 8, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 2) == GPTPS_OK);
    CHECK(adm(r, "t", 0, 120, 0, NULL) == GPTPS_ADMIT);              /* A */
    CHECK(adm(r, "t", 0, 121, 0, NULL) == GPTPS_ADMIT);              /* B */
    ev(r, GPTPS_EV_FAILED, 120);
    CHECK(run(r, "t", 0, 122, 1000, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, 123, 1000, NULL) == GPTPS_ADMIT);
    ev(r, GPTPS_EV_FAILED, 121);
    CHECK(run(r, "t", 0, 124, 2000, NULL) == GPTPS_ADMIT);
    CHECK(run(r, "t", 0, 125, 2000, &after) == GPTPS_DEFER && after == 1000);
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

    /* ... and a token given back after it returns what was paid for it, not the new
     * price: 2 taken at 0 at 1 a second, then 1 a minute; one back at 1 leaves one used */
    r = mk(GPTPS_RATELIMIT_KEY_GLOBAL, 0, 4, 64);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 1000, 2) == GPTPS_OK);
    CHECK(run(r, "t", 0, 401, 0, NULL) == GPTPS_ADMIT);
    CHECK(adm(r, "t", 0, 402, 0, NULL) == GPTPS_ADMIT);
    CHECK(gptps_ratelimit_set(r, NULL, 1, 60000, 1) == GPTPS_OK);
    ev(r, GPTPS_EV_FAILED, 402);
    CHECK(adm(r, "t", 0, 403, 1, &after) == GPTPS_DEFER && after == 999);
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

    held_back();
    fuzz_cancels();

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("ratelimit_unit: ok\n");
    return 0;
}
