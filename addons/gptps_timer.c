/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_timer.c - interval and cron schedules (see gptps_timer.h).
 *
 * Structure: a fixed table of schedule slots, a binary min-heap of the live ones keyed
 * by when each next needs a DECISION (submit ahead, decide an overlap at its release,
 * submit a held occurrence), one leaf lock, one observer, and optionally one thread.
 *
 * Why a heap and not a scan: a tick that scans every schedule costs O(S) each time it
 * runs, and with S schedules it runs about S times per period - O(S^2) per period for
 * work that is O(S). The heap makes an idle tick O(1) (look at the top) and a due one
 * O(log S) per schedule handled. S is bounded by max_schedules, so the heap, the
 * scratch list a tick pops into and the free-slot stack are all sized once at create.
 *
 * Why the lock is never held across an engine call: gptps_submit_ex emits QUEUED on the
 * calling thread, and gptps_cancel emits the cancelled item's FAILED on it - both reach
 * this add-on's observer, which takes the lock. Holding it across either would
 * self-deadlock. So a tick plans under the lock, marks the slot busy, unlocks to
 * submit, and relocks to record. The busy mark is what lets gptps_timer_remove return
 * without waiting: a remove of a busy slot only flags it, and the tick finishes the
 * job. The occurrence's tag is armed BEFORE the submit, because in THREADED mode the
 * occurrence can run and end before gptps_submit_ex returns its handle.
 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "gptps_timer.h"
#include "addon_compat.h"   /* portable mutex + condvar */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  include <process.h>
#endif

#define TM_DEFAULT_SCHEDULES 64u
#define TM_MAX_SCHEDULES     65535u
#define TM_DEFAULT_PAYLOAD   4096u
#define TM_DEFAULT_LEAD      1000u
#define TM_DEFAULT_GRACE     1000u
#define TM_LIMIT_MS          ((uint64_t)1 << 53)
#define TM_NONE              UINT64_MAX
#define TM_NPOS              ((size_t)-1)
/* A wall clock that moved against the monotonic one by more than this, at once or bit
 * by bit, re-maps every cron schedule's next release. Less would re-map on ordinary NTP
 * slewing jitter. */
#define TM_WALL_STEP_MS      1000
/* How far behind a release that has run the wall clock may be set and that release still
 * not be repeated (see cron_rebase). Three hours, as Vixie cron has it: past that it is a
 * clock being corrected, not adjusted. */
#define TM_WALL_BACK_MS      ((int64_t)3 * 3600000)
/* A cron misfire counts the releases it missed by stepping through them, at most this
 * many per episode: past it the count saturates and the schedule jumps straight to
 * the latest one (by bisection) and on to the first match after now. Counting a
 * laptop's week asleep on "* * * * *" one minute at a time would be 10080 steps for a
 * number nobody needs exactly. */
#define TM_CRON_COUNT_CAP    1024u
/* Day steps a cron search may take. A spec that passed the parse's "some date
 * matches" check matches within 8 years (Feb 29 across a skipped leap year), which is
 * a few hundred steps with whole months skipped; this only stops a defect looping. */
#define TM_CRON_ITER_CAP     20000

/* ---- cron spec ---------------------------------------------------------- */

typedef struct {
    uint64_t      min;       /* bits 0..59 */
    uint32_t      hour;      /* bits 0..23 */
    uint32_t      dom;       /* bits 1..31 */
    uint32_t      mon;       /* bits 1..12 */
    uint32_t      dow;       /* bits 0..6, Sunday = 0 */
    unsigned char dom_star;  /* the field started with '*' (Vixie's OR rule) */
    unsigned char dow_star;
} cron_spec;

static int64_t floor_div(int64_t a, int64_t b)
{
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) q -= 1;
    return q;
}

/* Days since 1970-01-01 of a proleptic Gregorian date, and back (H. Hinnant's
 * algorithms). Own arithmetic rather than gmtime/timegm: those are not thread-safe or
 * not standard, and a fixed offset needs no time-zone database. */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    int64_t  era;
    unsigned yoe, doy, doe;
    y  -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153u * (m > 2 ? m - 3 : m + 9) + 2u) / 5u + d - 1u;
    doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, unsigned *m, unsigned *d)
{
    int64_t  era;
    unsigned doe, yoe, doy, mp;
    z  += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);
    yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    mp  = (5u * doy + 2u) / 153u;
    *d  = doy - (153u * mp + 2u) / 5u + 1u;
    *m  = mp < 10u ? mp + 3u : mp - 9u;
    *y  = (int64_t)yoe + era * 400 + (*m <= 2u);
}

static int day_ok(const cron_spec *c, unsigned dom, unsigned wd)
{
    int a = (int)((c->dom >> dom) & 1u), b = (int)((c->dow >> wd) & 1u);
    if (c->dom_star || c->dow_star) return a && b;   /* a '*' field matches every day */
    return a || b;
}

/* The first minute strictly after `after` (wall ms) that matches, as wall ms. 0 on
 * success, -1 if the search cap is reached (never, for a spec cron_parse accepted). */
static int cron_next_ms(const cron_spec *c, int off_min, int64_t after, int64_t *out)
{
    int64_t  local = after + (int64_t)off_min * 60000;
    int64_t  mins  = floor_div(local, 60000) + 1;
    int64_t  days  = floor_div(mins, 1440);
    int      mod   = (int)(mins - days * 1440);
    int      iter;
    for (iter = 0; iter < TM_CRON_ITER_CAP; ++iter) {
        int64_t  y;
        unsigned m, d, h, mi;
        civil_from_days(days, &y, &m, &d);
        if (!((c->mon >> m) & 1u)) {
            /* a whole month out: jump to the 1st of the next one */
            days = m == 12u ? days_from_civil(y + 1, 1u, 1u) : days_from_civil(y, m + 1u, 1u);
            mod  = 0;
            continue;
        }
        /* 1970-01-01 was a Thursday (4) */
        if (!day_ok(c, d, (unsigned)((days + 4) - floor_div(days + 4, 7) * 7))) {
            days += 1; mod = 0;
            continue;
        }
        for (h = (unsigned)mod / 60u, mi = (unsigned)mod % 60u; h < 24u; ++h, mi = 0) {
            uint64_t rest;
            unsigned b;
            if (!((c->hour >> h) & 1u)) continue;
            rest = c->min >> mi;
            if (!rest) continue;
            for (b = 0; !((rest >> b) & 1u); ++b) {}
            *out = ((days * 1440 + (int64_t)(h * 60u + mi + b)) - (int64_t)off_min) * 60000;
            return 0;
        }
        days += 1; mod = 0;
    }
    return -1;
}

static const char *const k_mon[] = { "JAN","FEB","MAR","APR","MAY","JUN",
                                     "JUL","AUG","SEP","OCT","NOV","DEC" };
static const char *const k_dow[] = { "SUN","MON","TUE","WED","THU","FRI","SAT" };

static int up(int ch) { return (ch >= 'a' && ch <= 'z') ? ch - 'a' + 'A' : ch; }

/* A value: at most 3 digits (so it cannot overflow, and no field needs more), or a
 * 3-letter name from `names` (first = `base`). Advances *pp. -1 on anything else. */
static int parse_val(const char **pp, const char *const *names, int nnames, int base)
{
    const char *p = *pp;
    int v = 0, n = 0, i;
    while (*p >= '0' && *p <= '9') {
        if (++n > 3) return -1;
        v = v * 10 + (*p - '0');
        ++p;
    }
    if (n) { *pp = p; return v; }
    if (!names) return -1;
    for (i = 0; i < nnames; ++i) {
        if (p[0] && p[1] && p[2] && up(p[0]) == names[i][0] && up(p[1]) == names[i][1] &&
            up(p[2]) == names[i][2]) {
            *pp = p + 3;
            return base + i;
        }
    }
    return -1;
}

/* One field, NUL-terminated, into a bit mask of lo..hi. 0, or -1 if malformed. */
static int parse_field(const char *f, int lo, int hi, const char *const *names, int nnames,
                       int nbase, uint64_t *mask, unsigned char *star)
{
    const char *p = f;
    *mask = 0;
    *star = (unsigned char)(*f == '*');
    for (;;) {
        int a, b, s = 1, v;
        if (*p == '*') {
            a = lo; b = hi; ++p;
        } else {
            a = parse_val(&p, names, nnames, nbase);
            if (a < 0) return -1;
            b = a;
            if (*p == '-') {
                ++p;
                b = parse_val(&p, names, nnames, nbase);
                if (b < 0) return -1;
            } else if (*p == '/') {
                b = hi;                          /* A/S: from A to the end */
            }
        }
        if (*p == '/') {
            ++p;
            s = parse_val(&p, NULL, 0, 0);
            if (s < 1 || s > hi - lo + 1) return -1;
        }
        if (a < lo || b > hi || a > b) return -1;   /* no wrapping ranges */
        for (v = a; v <= b; v += s) *mask |= (uint64_t)1 << v;
        if (*p == ',') { ++p; continue; }
        return *p == '\0' ? 0 : -1;
    }
}

static int is_blank(int ch) { return ch == ' ' || ch == '\t'; }

static int cron_parse(const char *spec, cron_spec *c)
{
    static const unsigned char mdays[13] = { 0, 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    char        buf[GPTPS_TIMER_CRON_MAX + 1];
    char       *fld[5];
    const char *s;
    size_t      len;
    int         nf = 0;
    uint64_t    m;
    unsigned    mo, d;
    int         ok;
    if (!spec) return -1;
    /* Bounded BEFORE anything is read past it: a spec with no NUL in its first
     * GPTPS_TIMER_CRON_MAX + 1 bytes is refused without reading further. */
    for (len = 0; len <= GPTPS_TIMER_CRON_MAX && spec[len]; ++len) {}
    if (len > GPTPS_TIMER_CRON_MAX) return -1;
    while (is_blank(*spec)) { ++spec; --len; }
    while (len && is_blank(spec[len - 1])) --len;
    if (len && spec[0] == '@') {
        static const char *const mac[][2] = {
            { "@yearly", "0 0 1 1 *" }, { "@annually", "0 0 1 1 *" },
            { "@monthly", "0 0 1 * *" }, { "@weekly", "0 0 * * 0" },
            { "@daily", "0 0 * * *" }, { "@midnight", "0 0 * * *" },
            { "@hourly", "0 * * * *" } };
        size_t i;
        for (i = 0; i < sizeof mac / sizeof mac[0]; ++i)
            if (strlen(mac[i][0]) == len && memcmp(mac[i][0], spec, len) == 0)
                return cron_parse(mac[i][1], c);
        return -1;
    }
    memcpy(buf, spec, len);
    buf[len] = '\0';
    for (s = buf; *s; ) {
        if (is_blank(*s)) { ++s; continue; }
        if (nf == 5) return -1;
        fld[nf++] = buf + (s - buf);
        while (*s && !is_blank(*s)) ++s;
        if (*s) { buf[s - buf] = '\0'; ++s; }
    }
    if (nf != 5) return -1;
    memset(c, 0, sizeof *c);
    {
        unsigned char st;
        if (parse_field(fld[0], 0, 59, NULL, 0, 0, &m, &st)) return -1;
        c->min = m;
        if (parse_field(fld[1], 0, 23, NULL, 0, 0, &m, &st)) return -1;
        c->hour = (uint32_t)m;
        if (parse_field(fld[2], 1, 31, NULL, 0, 0, &m, &c->dom_star)) return -1;
        c->dom = (uint32_t)m;
        if (parse_field(fld[3], 1, 12, k_mon, 12, 1, &m, &st)) return -1;
        c->mon = (uint32_t)m;
        if (parse_field(fld[4], 0, 7, k_dow, 7, 0, &m, &c->dow_star)) return -1;
        if (m & 0x80u) m = (m | 1u) & 0x7Fu;     /* 7 is Sunday too */
        c->dow = (uint32_t)m;
    }
    /* "Some date matches": only day-of-month alone can rule out every day (30 Feb).
     * With day-of-week restricted - alone, or OR'ed with day-of-month - every month
     * has every weekday. Refusing here is what bounds cron_next_ms's search. */
    if (c->dom_star || !c->dow_star) return 0;
    ok = 0;
    for (mo = 1; mo <= 12u && !ok; ++mo) {
        if (!((c->mon >> mo) & 1u)) continue;
        for (d = 1; d <= mdays[mo]; ++d)
            if ((c->dom >> d) & 1u) { ok = 1; break; }
    }
    return ok ? 0 : -1;
}

gptps_status gptps_timer_cron_next(const char *spec, int utc_offset_min,
                                   int64_t after_ms, int64_t *out_ms)
{
    cron_spec c;
    if (!out_ms || utc_offset_min < -1440 || utc_offset_min > 1440) return GPTPS_E_INVAL;
    if (after_ms > (int64_t)TM_LIMIT_MS || after_ms < -(int64_t)TM_LIMIT_MS) return GPTPS_E_INVAL;
    if (cron_parse(spec, &c)) return GPTPS_E_INVAL;
    return cron_next_ms(&c, utc_offset_min, after_ms, out_ms) ? GPTPS_E_INVAL : GPTPS_OK;
}

/* ---- the timer ---------------------------------------------------------- */

typedef struct {
    gptps_timer_id       id;          /* 0 = free slot */
    uint16_t             gen;         /* bumped on free, so a stale id stays stale */
    unsigned char        is_cron, overlap, misfire, has_opts;
    unsigned char        busy;        /* a tick is submitting for it, unlocked */
    unsigned char        dying;       /* removed while busy: the tick frees it */
    unsigned char        out_live;    /* occurrence out_seq has not ended */
    unsigned char        held;        /* QUEUE_ONE: a release is owed */
    unsigned char        never;       /* cron search failed: nothing more to do */
    unsigned char        grace_dflt;  /* the job named no grace: the timer's is in force */
    char                 name[GPTPS_TASK_NAME_MAX + 1];
    void                *payload;
    size_t               len;
    gptps_submit_options opts;
    uint64_t             grace;
    uint64_t             period, next_mono;   /* interval */
    cron_spec            cron;                /* cron */
    int                  off_min;
    int64_t              next_wall;
    int64_t              ran_wall;    /* latest release an occurrence stood for, if has_ran */
    int64_t              ran_at;      /* and when it was submitted, if that was before it */
    unsigned char        has_ran;
    uint64_t             ahead_r;     /* release of the last occurrence submitted ahead */
    gptps_handle         ahead_h;
    uint32_t             seq, out_seq;
    uint64_t             key;         /* next decision time, TM_NONE = none */
    size_t               hpos;        /* index in the heap, TM_NPOS if not in it */
    uint64_t             fired, missed, misfires, skipped, errors;
    gptps_status         last_status;
    gptps_handle         last_h;
} sched;

typedef struct { uint32_t slot; gptps_timer_id id; } popped;

#if defined(_WIN32)
typedef HANDLE tm_thread;
#else
typedef pthread_t tm_thread;
#endif

struct gptps_timer {
    gptps     *e;
    apx_mutex  mu;
    apx_cond   cv;
    sched     *s;
    uint32_t  *heap;
    size_t     hn;
    uint32_t  *freel;          /* stack of free slot indices */
    size_t     nfree;
    popped    *scratch;        /* a tick's due schedules */
    gptps_handle *hbuf;        /* gptps_timer_stop's cancel list */
    size_t     cap, max_payload;
    uint64_t   lead, grace;    /* settable while running: under mu */
    uint64_t (*mono_fn)(void *);
    int64_t  (*wall_fn)(void *);
    void      *clock_user;
    size_t     ncron;
    int64_t    off_lo, off_hi; /* wall - mono: the range the cron keys were mapped with */
    uint64_t   looked;         /* when wall_check last compared the clocks (mono) */
    int        in_tick, kick, stop_req, stopped, thread_on, nwait;
    tm_thread  th;
};

static uint64_t tm_mono(gptps_timer *tm)
{
    return tm->mono_fn ? tm->mono_fn(tm->clock_user) : gptps_now_ms(NULL);
}

static int64_t sys_wall_ms(void)
{
#if defined(_WIN32)
    FILETIME ft;
    uint64_t u;
    GetSystemTimeAsFileTime(&ft);
    u = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    return (int64_t)(u / 10000u) - (int64_t)11644473600000LL;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return (int64_t)time(NULL) * 1000;
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000L);
#endif
}

static int64_t tm_wall(gptps_timer *tm)
{
    int64_t w = tm->wall_fn ? tm->wall_fn(tm->clock_user) : sys_wall_ms();
    /* clamp into the range cron arithmetic is checked for */
    if (w >  (int64_t)TM_LIMIT_MS) w =  (int64_t)TM_LIMIT_MS;
    if (w < -(int64_t)TM_LIMIT_MS) w = -(int64_t)TM_LIMIT_MS;
    return w;
}

static uint64_t sat_add(uint64_t a, uint64_t b) { return a > TM_NONE - b ? TM_NONE : a + b; }
static uint64_t sat_sub(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

/* A schedule's next release on the monotonic clock. A cron release is mapped through
 * the CURRENT wall/mono pair each time, so a wall-clock step moves it. */
static uint64_t release_of(const sched *s, uint64_t now, int64_t wall)
{
    int64_t d;
    if (!s->is_cron) return s->next_mono;
    if (s->never) return TM_NONE;
    d = s->next_wall - wall;
    if (d >= 0) return sat_add(now, (uint64_t)d);
    return sat_sub(now, (uint64_t)(-d));
}

/* When this schedule next needs a decision - the heap key. */
static uint64_t key_of(gptps_timer *tm, const sched *s, uint64_t now, int64_t wall)
{
    uint64_t r, kn, kq = TM_NONE;
    if (!s->id || s->dying) return TM_NONE;
    if (s->is_cron) {                   /* what wall_check measures a step from */
        int64_t off = wall - (int64_t)now;
        if (off < tm->off_lo) tm->off_lo = off;
        if (off > tm->off_hi) tm->off_hi = off;
    }
    if (s->held) kq = s->out_live ? TM_NONE : 0;  /* the observer clears out_live */
    r = release_of(s, now, wall);
    if (r == TM_NONE) return kq;
    if (s->overlap != GPTPS_TIMER_OVERLAP_ALLOW && s->out_live)
        kn = r;                         /* nothing ahead: decide at the release */
    else {
        kn = sat_sub(r, tm->lead);
        if (s->ahead_r > kn) kn = s->ahead_r;   /* one occurrence ahead at a time */
    }
    return kn < kq ? kn : kq;
}

/* ---- heap (min on sched.key) ---- */

static void h_set(gptps_timer *tm, size_t i, uint32_t slot)
{
    tm->heap[i] = slot;
    tm->s[slot].hpos = i;
}

static void h_up(gptps_timer *tm, size_t i)
{
    uint32_t x = tm->heap[i];
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (tm->s[tm->heap[p]].key <= tm->s[x].key) break;
        h_set(tm, i, tm->heap[p]);
        i = p;
    }
    h_set(tm, i, x);
}

static void h_down(gptps_timer *tm, size_t i)
{
    uint32_t x = tm->heap[i];
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        uint64_t mk = tm->s[x].key;
        if (l < tm->hn && tm->s[tm->heap[l]].key < mk) { m = l; mk = tm->s[tm->heap[l]].key; }
        if (r < tm->hn && tm->s[tm->heap[r]].key < mk) m = r;
        if (m == i) break;
        h_set(tm, i, tm->heap[m]);
        i = m;
    }
    h_set(tm, i, x);
}

static void h_push(gptps_timer *tm, uint32_t slot)
{
    tm->hn += 1;
    h_set(tm, tm->hn - 1, slot);
    h_up(tm, tm->hn - 1);
}

static void h_remove(gptps_timer *tm, uint32_t slot)
{
    size_t i = tm->s[slot].hpos;
    if (i == TM_NPOS) return;
    tm->s[slot].hpos = TM_NPOS;
    tm->hn -= 1;
    if (i == tm->hn) return;
    h_set(tm, i, tm->heap[tm->hn]);
    h_up(tm, i);
    h_down(tm, tm->s[tm->heap[i]].hpos);
}

/* The wall clock went back: a cron schedule's next release is again the first match after
 * the wall clock, not one computed from a time that has not come yet. A match that has run
 * already is passed over if the clock is behind it (or behind its submit, for one
 * submitted ahead: a long lead is not a step) by no more than the schedule's own
 * period (the gap to the match after it) and TM_WALL_BACK_MS. The period is what bounds
 * the silence: a flat limit would silence an every-minute schedule for all of it. `slack`
 * is how long ago the clock may have gone back: a match since then is late, not lost. */
static void cron_rebase(sched *s, int64_t wall, int64_t slack)
{
    int64_t nx, after = wall - slack;
    if (!s->never && s->next_wall <= wall) return;      /* due before and after the step */
    if (s->has_ran && s->ran_wall > after && s->ran_wall <= wall) {
        after = s->ran_wall;
    } else if (s->has_ran && s->ran_wall > wall) {
        int64_t behind = s->ran_at - wall;
        if (behind <= TM_WALL_BACK_MS &&
            !cron_next_ms(&s->cron, s->off_min, s->ran_wall, &nx) && behind <= nx - s->ran_wall)
            after = s->ran_wall;
        else
            s->has_ran = 0;             /* to be repeated: a later small step must not undo that */
    }
    s->never = (unsigned char)(cron_next_ms(&s->cron, s->off_min, after, &nx) != 0);
    if (!s->never) s->next_wall = nx;
}

/* A wall-clock step re-keys every cron schedule, and one back recomputes their next
 * releases first. Rare (a step of more than TM_WALL_STEP_MS), and O(S log S) when it
 * happens. The step is measured from every offset a key was mapped with, not from the
 * last look, so small steps add up to one. */
static void wall_check(gptps_timer *tm, uint64_t now, int64_t wall)
{
    int64_t off = wall - (int64_t)now;
    size_t  i;
    int     back = tm->off_hi - off > TM_WALL_STEP_MS;
    uint64_t slack = sat_sub(now, tm->looked);
    tm->looked = now;
    if (tm->ncron && !back && off - tm->off_lo <= TM_WALL_STEP_MS) return;
    tm->off_lo = tm->off_hi = off;
    if (!tm->ncron) return;
    /* Every live slot, not the heap: a schedule a tick has popped is in no heap, and
     * that tick keys it from next_wall when it puts it back. */
    for (i = 0; back && i < tm->cap; ++i)
        if (tm->s[i].id && tm->s[i].is_cron)
            cron_rebase(&tm->s[i], wall, slack > GPTPS_TIMER_MAX_SLEEP_MS
                                         ? (int64_t)GPTPS_TIMER_MAX_SLEEP_MS : (int64_t)slack);
    for (i = 0; i < tm->hn; ++i) {
        sched *s = &tm->s[tm->heap[i]];
        if (s->is_cron) s->key = key_of(tm, s, now, wall);
    }
    for (i = tm->hn / 2; i-- > 0; ) h_down(tm, i);
}

/* The lead changed: every key that counts it. A schedule a tick has popped is in no
 * heap; that tick keys it, by the new lead, when it puts it back. */
static void set_lead(gptps_timer *tm, uint64_t lead)
{
    uint64_t now = tm_mono(tm);
    int64_t  wall = tm_wall(tm);
    size_t   i;
    /* A wall-clock step no look has seen is settled first: the keys below are mapped by
     * the clocks as they are now, and would hide it. */
    wall_check(tm, now, wall);
    tm->lead = lead;
    for (i = 0; i < tm->hn; ++i) tm->s[tm->heap[i]].key = key_of(tm, &tm->s[tm->heap[i]], now, wall);
    for (i = tm->hn / 2; i-- > 0; ) h_down(tm, i);
}

static void slot_free(gptps_timer *tm, uint32_t slot)
{
    sched *s = &tm->s[slot];
    if (s->is_cron) tm->ncron -= 1;
    s->id = 0;
    s->gen = (uint16_t)(s->gen + 1);
    s->busy = s->dying = 0;
    s->payload = NULL;
    tm->freel[tm->nfree++] = slot;
}

static void kick(gptps_timer *tm)
{
    tm->kick = 1;
    if (tm->nwait) apx_cond_signal(&tm->cv);
}

/* Cancel an occurrence only while it still waits for its release: once released it
 * is ordinary due work, and the documented promise is that it runs on. */
static void cancel_waiting(gptps *e, gptps_handle h)
{
    gptps_item_phase  ph;
    gptps_wait_reason why;
    if (!h) return;
    if (gptps_item_state(e, h, &ph, &why) == GPTPS_OK && ph == GPTPS_ITEM_DELAYED &&
        why == GPTPS_WAIT_NOT_BEFORE)
        (void)gptps_cancel(e, h);
}

/* ---- the observer ---- */

static int is_terminal(const gptps_event *ev)
{
    if (ev->kind == GPTPS_EV_FINISHED || ev->kind == GPTPS_EV_DROPPED ||
        ev->kind == GPTPS_EV_DEAD_LETTERED) return 1;
    return ev->kind == GPTPS_EV_FAILED && ev->status == GPTPS_E_CANCELLED;
}

static void tm_obs(const gptps_event *ev, void *ud)
{
    gptps_timer   *tm = (gptps_timer *)ud;
    gptps_timer_id id;
    uint32_t       slot;
    sched         *s;
    /* An event from an emitter built before 2.12 has no tag to read. */
    if (ev->struct_size < offsetof(gptps_event, tag) + sizeof(uint64_t)) return;
    if (!is_terminal(ev)) return;
    id = GPTPS_TIMER_TAG_ID(ev->tag);
    if (!id) return;
    slot = (id & 0xFFFFu) - 1u;
    if (slot >= tm->cap) return;                 /* cap is fixed at create */
    apx_mutex_lock(&tm->mu);
    s = &tm->s[slot];
    /* The tag alone could be a host's own: the name and the occurrence number must
     * agree too, so a stray tag cannot end a live occurrence of ours. */
    if (s->id == id && s->out_live && s->out_seq == GPTPS_TIMER_TAG_SEQ(ev->tag) &&
        ev->task_name && strcmp(ev->task_name, s->name) == 0) {
        s->out_live = 0;
        if (s->ahead_h == ev->handle) s->ahead_h = 0;
        /* Only SKIP / QUEUE_ONE wait on this; ALLOW never looks at out_live. A schedule
         * a tick has popped is re-keyed by that tick. Re-keyed exactly, not to 0, so a
         * MANUAL host's gptps_timer_next_ms is not told to tick for nothing. */
        if ((s->overlap != GPTPS_TIMER_OVERLAP_ALLOW || s->held) && s->hpos != TM_NPOS) {
            uint64_t k = key_of(tm, s, tm_mono(tm), tm_wall(tm));
            if (k < s->key) {            /* it can only come earlier: decrease-key */
                s->key = k;
                h_up(tm, s->hpos);
                kick(tm);
            }
        }
    }
    apx_mutex_unlock(&tm->mu);
}

/* ---- create / add / remove ---- */

/* ---- settings ---- */

/* Milliseconds up to TM_LIMIT_MS; the registry has checked the type and the range. */
static size_t rd_lead(void *p, char *b, size_t c)
{
    gptps_timer *tm = (gptps_timer *)p;
    uint64_t v;
    apx_mutex_lock(&tm->mu); v = tm->lead; apx_mutex_unlock(&tm->mu);
    return (size_t)snprintf(b, c, "%llu", (unsigned long long)v);
}
static gptps_status wr_lead(void *p, const char *v)
{
    gptps_timer *tm = (gptps_timer *)p;
    uint64_t n = strtoull(v, NULL, 10);
    if (n > TM_LIMIT_MS) return GPTPS_E_CONFIG;
    apx_mutex_lock(&tm->mu);
    set_lead(tm, n);
    kick(tm);                        /* a longer lead can make a schedule due now */
    apx_mutex_unlock(&tm->mu);
    return GPTPS_OK;
}
static size_t rd_grace(void *p, char *b, size_t c)
{
    gptps_timer *tm = (gptps_timer *)p;
    uint64_t v;
    apx_mutex_lock(&tm->mu); v = tm->grace; apx_mutex_unlock(&tm->mu);
    return (size_t)snprintf(b, c, "%llu", (unsigned long long)v);
}
static gptps_status wr_grace(void *p, const char *v)
{
    gptps_timer *tm = (gptps_timer *)p;
    uint64_t n = strtoull(v, NULL, 10);
    if (n > TM_LIMIT_MS) return GPTPS_E_CONFIG;
    apx_mutex_lock(&tm->mu); tm->grace = n; apx_mutex_unlock(&tm->mu);   /* read when a release is due */
    return GPTPS_OK;
}

static void warn_setting(const char *key, gptps_status st, const char *rest)
{
    char msg[256];
    snprintf(msg, sizeof msg, "gptps_timer: setting %s was not registered (%s)%s", key,
             st == GPTPS_E_DUP ? "there is one already" : gptps_strerror(st), rest);
    gptps_log(NULL, GPTPS_LOG_WARN, msg);
}

static void register_settings(gptps_timer *tm)
{
    gptps_setting_def d;
    gptps_status hs, st;
    memset(&d, 0, sizeof d); d.struct_size = sizeof d; d.target = tm; d.hot = 1;
    d.type = GPTPS_SETTING_UINT; d.has_range = 1; d.min = 0; d.max = (double)TM_LIMIT_MS;
    hs = gptps_settings_hold(tm->e, 1);
    d.key = "timer.lead_ms";
    d.desc = "how long before its start time gptps_timer submits a scheduled run, in ms: it then waits in the "
             "engine, holding no slot; a run submitted already keeps its start. 0 = at the start time itself";
    d.read = rd_lead; d.write = wr_lead;
    st = gptps_register_setting(tm->e, &d);
    if (st == GPTPS_E_DUP) {               /* another gptps_timer has them both */
        warn_setting(d.key, st, "; this gptps_timer runs on its config, and has no settings");
    } else {
        if (st != GPTPS_OK) warn_setting(d.key, st, "; the timer runs on its config");
        d.key = "timer.misfire_grace_ms";
        d.desc = "how late gptps_timer may get to a scheduled start before it counts as missed, in ms, for a "
                 "schedule added with no grace of its own; 0 = none: any lateness counts";
        d.read = rd_grace; d.write = wr_grace;
        st = gptps_register_setting(tm->e, &d);
        if (st != GPTPS_OK) warn_setting(d.key, st, "; the timer runs on the default, 1000");
    }
    if (hs == GPTPS_OK) (void)gptps_settings_hold(tm->e, 0);   /* a config file's values apply */
}

gptps_timer *gptps_timer_create(gptps *e, const gptps_timer_config *cfg)
{
    gptps_timer *tm;
    size_t cap = TM_DEFAULT_SCHEDULES, maxp = TM_DEFAULT_PAYLOAD, i;
    uint64_t lead = TM_DEFAULT_LEAD;
    if (!e) return NULL;
    if (cfg) {
        if (cfg->struct_size < sizeof *cfg) return NULL;
        if (cfg->max_schedules) cap = cfg->max_schedules;
        if (cfg->max_payload) maxp = cfg->max_payload;
        if (cfg->lead_ms) lead = cfg->lead_ms == GPTPS_TIMER_ZERO ? 0 : cfg->lead_ms;
        if (cap > TM_MAX_SCHEDULES || lead > TM_LIMIT_MS) return NULL;
    }
    tm = (gptps_timer *)calloc(1, sizeof *tm);
    if (!tm) return NULL;
    tm->s       = (sched *)calloc(cap, sizeof *tm->s);
    tm->heap    = (uint32_t *)calloc(cap, sizeof *tm->heap);
    tm->freel   = (uint32_t *)calloc(cap, sizeof *tm->freel);
    tm->scratch = (popped *)calloc(cap, sizeof *tm->scratch);
    tm->hbuf    = (gptps_handle *)calloc(cap, sizeof *tm->hbuf);
    if (!tm->s || !tm->heap || !tm->freel || !tm->scratch || !tm->hbuf) goto fail;
    tm->e = e;
    tm->cap = cap;
    tm->max_payload = maxp;
    tm->lead = lead;
    tm->grace = TM_DEFAULT_GRACE;
    if (cfg) {
        tm->mono_fn = cfg->mono_ms;
        tm->wall_fn = cfg->wall_ms;
        tm->clock_user = cfg->clock_user;
    }
    /* free stack popped from the top: slot 0 first, so ids are predictable in tests */
    for (i = 0; i < cap; ++i) {
        tm->freel[i] = (uint32_t)(cap - 1 - i);
        tm->s[i].hpos = TM_NPOS;
    }
    tm->nfree = cap;
    tm->looked = tm_mono(tm);
    tm->off_lo = tm->off_hi = tm_wall(tm) - (int64_t)tm->looked;
    apx_mutex_init(&tm->mu);
    apx_cond_init(&tm->cv);
    if (gptps_register_observer(e, tm_obs, tm) != GPTPS_OK) {
        apx_cond_destroy(&tm->cv);
        apx_mutex_destroy(&tm->mu);
        goto fail;
    }
    register_settings(tm);   /* last: a setting cannot be taken back, so nothing may fail after it */
    return tm;
fail:
    free(tm->s); free(tm->heap); free(tm->freel); free(tm->scratch); free(tm->hbuf);
    free(tm);
    return NULL;
}

static gptps_status add_common(gptps_timer *tm, const gptps_timer_job *job, int is_cron,
                               uint64_t period, uint64_t first_in, const cron_spec *cs,
                               int off_min, gptps_timer_id *out_id)
{
    size_t   nl;
    void    *pl = NULL;
    uint32_t slot;
    sched   *s;
    uint64_t now;
    int64_t  wall;
    if (!tm || !job || !out_id || job->struct_size < sizeof *job || !job->task_name)
        return GPTPS_E_INVAL;
    nl = strlen(job->task_name);
    if (nl == 0 || nl > GPTPS_TASK_NAME_MAX) return GPTPS_E_INVAL;
    if (job->len > tm->max_payload || (job->len && !job->payload)) return GPTPS_E_INVAL;
    if ((unsigned)job->overlap > GPTPS_TIMER_OVERLAP_QUEUE_ONE ||
        (unsigned)job->misfire > GPTPS_TIMER_MISFIRE_SKIP) return GPTPS_E_INVAL;
    if (job->opts && job->opts->struct_size < offsetof(gptps_submit_options, priority) + sizeof(int32_t))
        return GPTPS_E_INVAL;
    if (job->len) {
        pl = malloc(job->len);
        if (!pl) return GPTPS_E_NOMEM;
        memcpy(pl, job->payload, job->len);
    }
    apx_mutex_lock(&tm->mu);
    if (tm->stopped) { apx_mutex_unlock(&tm->mu); free(pl); return GPTPS_E_SHUTDOWN; }
    if (!tm->nfree)  { apx_mutex_unlock(&tm->mu); free(pl); return GPTPS_E_FULL; }
    slot = tm->freel[--tm->nfree];
    s = &tm->s[slot];
    {
        uint16_t gen = s->gen;
        memset(s, 0, sizeof *s);
        s->gen = gen;
    }
    s->hpos = TM_NPOS;
    s->id = ((gptps_timer_id)s->gen << 16) | (slot + 1u);
    memcpy(s->name, job->task_name, nl + 1);
    s->payload = pl;
    s->len = job->len;
    s->overlap = (unsigned char)job->overlap;
    s->misfire = (unsigned char)job->misfire;
    s->grace_dflt = job->misfire_grace_ms == 0;
    s->grace = job->misfire_grace_ms == GPTPS_TIMER_ZERO ? 0 : job->misfire_grace_ms;
    if (job->opts) {
        size_t n = job->opts->struct_size < sizeof s->opts ? job->opts->struct_size : sizeof s->opts;
        memcpy(&s->opts, job->opts, n);
        /* A deadline the caller's struct could not hold is not a deadline of 0. */
        if (n < offsetof(gptps_submit_options, deadline_in_ms) + sizeof(uint64_t))
            s->opts.flags &= ~GPTPS_SUBMIT_DEADLINE;
        s->opts.flags &= ~(GPTPS_SUBMIT_NOT_BEFORE | GPTPS_SUBMIT_TAG);
        s->has_opts = 1;
    }
    s->last_status = GPTPS_OK;
    now = tm_mono(tm);
    wall = tm_wall(tm);
    /* A step no look has seen yet is settled for the others first: seen later, it would
     * be taken for one since this add, and a release from before the add for a late one. */
    if (is_cron) wall_check(tm, now, wall);
    s->is_cron = (unsigned char)is_cron;
    if (is_cron) {
        s->cron = *cs;
        s->off_min = off_min;
        if (cron_next_ms(cs, off_min, wall, &s->next_wall)) s->never = 1;
        tm->ncron += 1;
    } else {
        s->period = period;
        s->next_mono = sat_add(now, first_in);
    }
    s->key = key_of(tm, s, now, wall);
    h_push(tm, slot);
    *out_id = s->id;
    kick(tm);
    apx_mutex_unlock(&tm->mu);
    return GPTPS_OK;
}

gptps_status gptps_timer_add_interval(gptps_timer *tm, const gptps_timer_job *job,
                                      uint64_t period_ms, uint64_t first_in_ms,
                                      gptps_timer_id *out_id)
{
    if (period_ms == 0 || period_ms > TM_LIMIT_MS || first_in_ms > TM_LIMIT_MS)
        return GPTPS_E_INVAL;
    return add_common(tm, job, 0, period_ms, first_in_ms, NULL, 0, out_id);
}

gptps_status gptps_timer_add_cron(gptps_timer *tm, const gptps_timer_job *job,
                                  const char *spec, int utc_offset_min,
                                  gptps_timer_id *out_id)
{
    cron_spec c;
    if (utc_offset_min < -1440 || utc_offset_min > 1440 || cron_parse(spec, &c))
        return GPTPS_E_INVAL;
    return add_common(tm, job, 1, 0, 0, &c, utc_offset_min, out_id);
}

static sched *find(gptps_timer *tm, gptps_timer_id id)
{
    uint32_t slot = (id & 0xFFFFu) - 1u;
    if (!id || slot >= tm->cap) return NULL;
    if (tm->s[slot].id != id || tm->s[slot].dying) return NULL;
    return &tm->s[slot];
}

gptps_status gptps_timer_remove(gptps_timer *tm, gptps_timer_id id)
{
    sched       *s;
    gptps_handle h = 0;
    void        *pl;
    if (!tm) return GPTPS_E_INVAL;
    apx_mutex_lock(&tm->mu);
    s = find(tm, id);
    if (!s) { apx_mutex_unlock(&tm->mu); return GPTPS_E_NOTFOUND; }
    if (s->busy) {
        s->dying = 1;                        /* the submitting tick finishes it */
        apx_mutex_unlock(&tm->mu);
        return GPTPS_OK;
    }
    h_remove(tm, (uint32_t)(s - tm->s));
    if (s->ahead_h && s->ahead_r > tm_mono(tm)) h = s->ahead_h;
    pl = s->payload;
    slot_free(tm, (uint32_t)(s - tm->s));
    kick(tm);
    apx_mutex_unlock(&tm->mu);
    cancel_waiting(tm->e, h);                /* unlocked: it emits into tm_obs */
    free(pl);
    return GPTPS_OK;
}

/* ---- deciding ---- */

/* What schedule `s` does now. 1 = submit an occurrence to start in *nb ms (0 = now),
 * whose release is *rel; 0 = nothing. Advances the schedule past what it decides. */
static int plan(gptps_timer *tm, sched *s, uint64_t now, int64_t wall, uint64_t *nb, uint64_t *rel)
{
    uint64_t r, count, late_first, late_last;
    uint64_t grace = s->grace_dflt ? tm->grace : s->grace;
    int64_t  last = 0;                       /* cron: the latest release that is past */
    int      blocked = s->overlap != GPTPS_TIMER_OVERLAP_ALLOW && s->out_live;
    if (s->held && !s->out_live) {           /* QUEUE_ONE: the owed run, at once */
        s->held = 0;
        *nb = 0; *rel = now;
        return 1;
    }
    r = release_of(s, now, wall);
    if (r == TM_NONE) return 0;
    if (r > now) {                           /* ahead of its release */
        if (sat_sub(r, tm->lead) > now || s->ahead_r > now || blocked) return 0;
        if (s->is_cron) {
            s->ran_wall = s->next_wall;
            s->ran_at = wall;
            s->has_ran = 1;
            if (cron_next_ms(&s->cron, s->off_min, s->next_wall, &s->next_wall)) s->never = 1;
        } else {
            s->next_mono = sat_add(s->next_mono, s->period);
        }
        *nb = r - now; *rel = r;
        return 1;
    }
    /* Due or past. Every past release is settled in this one call - counted, and
     * the schedule moved to its first future release - so a late tick submits one
     * occurrence, never one per release it missed. */
    late_first = now - r;
    if (s->is_cron) {
        int64_t w = s->next_wall;
        last = w;
        count = 0;
        while (w <= wall && count < TM_CRON_COUNT_CAP) {
            last = w;
            count += 1;
            if (cron_next_ms(&s->cron, s->off_min, w, &w)) { s->never = 1; break; }
        }
        if (!s->never && w <= wall) {        /* the cap: the latest one, uncounted */
            int64_t hi = wall, mid, m;       /* none is past hi and not after wall */
            last = w;
            while (hi - last >= 60000) {
                mid = last + (hi - last) / 2;
                if (!cron_next_ms(&s->cron, s->off_min, mid, &m) && m <= wall) last = m;
                else hi = mid;
            }
            if (cron_next_ms(&s->cron, s->off_min, wall, &w)) s->never = 1;
        }
        s->next_wall = w;
        late_last = (uint64_t)(wall - last);
    } else {
        count = (now - r) / s->period + 1;
        late_last = (now - r) % s->period;
        s->next_mono = sat_add(now - late_last, s->period);
    }
    if (count > 1 || late_first > grace) {
        s->misfires += 1;
        if (s->misfire == GPTPS_TIMER_MISFIRE_SKIP && late_last > grace) {
            s->missed += count;
            return 0;
        }
        s->missed += count - 1;              /* coalesced into the one run below */
    }
    if (blocked && (s->overlap == GPTPS_TIMER_OVERLAP_SKIP || s->held)) {
        s->skipped += 1;
        return 0;
    }
    if (s->is_cron) { s->ran_wall = s->ran_at = last; s->has_ran = 1; }
    if (blocked) { s->held = 1; return 0; }
    *nb = 0; *rel = now;
    return 1;
}

/* Submit one occurrence of slot `slot`, entered and left with tm->mu held. */
static void fire(gptps_timer *tm, uint32_t slot, uint64_t nb, uint64_t rel)
{
    sched           *s = &tm->s[slot];
    gptps_submit_ext x;
    gptps_handle     h = 0;
    gptps_status     st;
    uint32_t         seq;
    memset(&x, 0, sizeof x);
    if (s->has_opts) x.base = s->opts;
    x.base.struct_size = sizeof x;
    if (nb) {
        x.base.flags |= GPTPS_SUBMIT_NOT_BEFORE;
        x.not_before_in_ms = nb;
    }
    if (x.base.flags & GPTPS_SUBMIT_DEADLINE)   /* counted from the release */
        x.base.deadline_in_ms = sat_add(x.base.deadline_in_ms, nb);
    s->seq += 1;
    if (s->seq == 0) s->seq = 1;
    seq = s->seq;
    x.base.flags |= GPTPS_SUBMIT_TAG;
    x.tag = ((uint64_t)s->id << 32) | seq;
    /* Armed before the submit: the occurrence may end before the handle comes back. */
    s->out_seq = seq;
    s->out_live = 1;
    s->busy = 1;
    apx_mutex_unlock(&tm->mu);
    st = gptps_submit_ex(tm->e, s->name, s->payload, s->len, &x.base, &h);
    apx_mutex_lock(&tm->mu);
    s->busy = 0;
    s->last_status = st;
    if (st == GPTPS_OK) {
        s->fired += 1;
        s->last_h = h;
        if (nb) { s->ahead_r = rel; s->ahead_h = h; }
    } else {
        /* A refused occurrence is lost, not retried: retrying a full engine at every
         * tick is the storm this add-on exists to prevent. */
        s->errors += 1;
        if (s->out_seq == seq) s->out_live = 0;
    }
    if (s->dying) {
        void *pl = s->payload;
        int   cancel = st == GPTPS_OK && nb;
        slot_free(tm, slot);
        apx_mutex_unlock(&tm->mu);
        if (cancel) cancel_waiting(tm->e, h);
        free(pl);
        apx_mutex_lock(&tm->mu);
    }
}

static gptps_status tick(gptps_timer *tm, int from_thread, uint64_t *out_next)
{
    uint64_t now;
    int64_t  wall;
    size_t   n = 0, i;
    apx_mutex_lock(&tm->mu);
    if (tm->stopped && !from_thread)               { apx_mutex_unlock(&tm->mu); return GPTPS_E_SHUTDOWN; }
    if ((tm->thread_on && !from_thread) || tm->in_tick) { apx_mutex_unlock(&tm->mu); return GPTPS_E_BUSY; }
    tm->in_tick = 1;
    tm->kick = 0;
    now = tm_mono(tm);
    wall = tm_wall(tm);
    wall_check(tm, now, wall);
    /* Pop everything due first, then decide: a schedule re-keyed into the past by its
     * own decision is not looked at twice in one tick. */
    while (tm->hn && tm->s[tm->heap[0]].key <= now) {
        uint32_t slot = tm->heap[0];
        h_remove(tm, slot);
        tm->scratch[n].slot = slot;
        tm->scratch[n].id = tm->s[slot].id;
        n += 1;
    }
    for (i = 0; i < n; ++i) {
        uint32_t slot = tm->scratch[i].slot;
        sched   *s = &tm->s[slot];
        uint64_t nb, rel, t;
        int64_t  w;
        if (s->id != tm->scratch[i].id || s->dying) continue;  /* removed meanwhile */
        t = tm_mono(tm);
        w = tm_wall(tm);
        if (plan(tm, s, t, w, &nb, &rel)) {
            fire(tm, slot, nb, rel);
            if (s->id != tm->scratch[i].id) continue;        /* freed by fire */
            t = tm_mono(tm);
            w = tm_wall(tm);
        }
        s->key = key_of(tm, s, t, w);
        h_push(tm, slot);
    }
    tm->in_tick = 0;
    if (out_next) {
        now = tm_mono(tm);
        *out_next = !tm->hn || tm->s[tm->heap[0]].key == TM_NONE ? GPTPS_WAKE_NONE
                  : sat_sub(tm->s[tm->heap[0]].key, now);
    }
    apx_mutex_unlock(&tm->mu);
    return GPTPS_OK;
}

gptps_status gptps_timer_tick(gptps_timer *tm, uint64_t *out_next_ms)
{
    if (!tm) return GPTPS_E_INVAL;
    return tick(tm, 0, out_next_ms);
}

gptps_status gptps_timer_next_ms(gptps_timer *tm, uint64_t *out)
{
    uint64_t now;
    if (!tm || !out) return GPTPS_E_INVAL;
    apx_mutex_lock(&tm->mu);
    now = tm_mono(tm);
    wall_check(tm, now, tm_wall(tm));
    *out = !tm->hn || tm->s[tm->heap[0]].key == TM_NONE ? GPTPS_WAKE_NONE
         : sat_sub(tm->s[tm->heap[0]].key, now);
    apx_mutex_unlock(&tm->mu);
    return GPTPS_OK;
}

/* ---- the thread ---- */

static void timer_main(gptps_timer *tm)
{
    uint64_t next = 0;
    apx_mutex_lock(&tm->mu);
    while (!tm->stop_req) {
        apx_mutex_unlock(&tm->mu);
        /* BUSY only if a host tick began before start(): look again shortly */
        if (tick(tm, 1, &next) != GPTPS_OK) next = 1;
        apx_mutex_lock(&tm->mu);
        if (tm->stop_req) break;
        if (!tm->kick && next) {
            /* Capped: the wait itself is on a clock nothing sets (addon_compat.h), but
             * a cron schedule must notice a wall-clock step, and this bounds how late. */
            unsigned w = next > GPTPS_TIMER_MAX_SLEEP_MS ? GPTPS_TIMER_MAX_SLEEP_MS : (unsigned)next;
            tm->nwait += 1;
            (void)apx_cond_wait_ms(&tm->cv, &tm->mu, w);
            tm->nwait -= 1;
        }
    }
    apx_mutex_unlock(&tm->mu);
}

#if defined(_WIN32)
static unsigned __stdcall timer_thread(void *a) { timer_main((gptps_timer *)a); return 0; }
#else
static void *timer_thread(void *a) { timer_main((gptps_timer *)a); return NULL; }
#endif

gptps_status gptps_timer_start(gptps_timer *tm)
{
    int ok;
    if (!tm) return GPTPS_E_INVAL;
    apx_mutex_lock(&tm->mu);
    if (tm->stopped)   { apx_mutex_unlock(&tm->mu); return GPTPS_E_SHUTDOWN; }
    if (tm->thread_on) { apx_mutex_unlock(&tm->mu); return GPTPS_E_BUSY; }
    tm->thread_on = 1;
    apx_mutex_unlock(&tm->mu);
#if defined(_WIN32)
    tm->th = (HANDLE)_beginthreadex(NULL, 0, timer_thread, tm, 0, NULL);
    ok = tm->th != 0;
#else
    ok = pthread_create(&tm->th, NULL, timer_thread, tm) == 0;
#endif
    if (!ok) {
        apx_mutex_lock(&tm->mu);
        tm->thread_on = 0;
        apx_mutex_unlock(&tm->mu);
        return GPTPS_E_NOMEM;
    }
    return GPTPS_OK;
}

gptps_status gptps_timer_stop(gptps_timer *tm, unsigned flags)
{
    int    join;
    size_t i, n = 0;
    if (!tm) return GPTPS_E_INVAL;
    apx_mutex_lock(&tm->mu);
    tm->stopped = 1;
    tm->stop_req = 1;
    join = tm->thread_on;
    apx_cond_broadcast(&tm->cv);
    apx_mutex_unlock(&tm->mu);
    if (join) {
#if defined(_WIN32)
        WaitForSingleObject(tm->th, INFINITE);
        CloseHandle(tm->th);
#else
        pthread_join(tm->th, NULL);
#endif
        apx_mutex_lock(&tm->mu);
        tm->thread_on = 0;
        apx_mutex_unlock(&tm->mu);
    }
    if (flags & GPTPS_TIMER_STOP_CANCEL) {
        uint64_t now;
        apx_mutex_lock(&tm->mu);
        now = tm_mono(tm);
        for (i = 0; i < tm->cap; ++i)
            if (tm->s[i].id && tm->s[i].ahead_h && tm->s[i].ahead_r > now)
                tm->hbuf[n++] = tm->s[i].ahead_h;
        apx_mutex_unlock(&tm->mu);
        for (i = 0; i < n; ++i) cancel_waiting(tm->e, tm->hbuf[i]);
    }
    return GPTPS_OK;
}

void gptps_timer_close(gptps_timer *tm)
{
    size_t i;
    if (!tm) return;
    (void)gptps_timer_stop(tm, 0);
    for (i = 0; i < tm->cap; ++i) if (tm->s[i].id) free(tm->s[i].payload);
    apx_cond_destroy(&tm->cv);
    apx_mutex_destroy(&tm->mu);
    free(tm->s); free(tm->heap); free(tm->freel); free(tm->scratch); free(tm->hbuf);
    free(tm);
}

gptps_status gptps_timer_get_info(gptps_timer *tm, gptps_timer_id id, gptps_timer_info *out)
{
    sched *s;
    if (!tm || !out || out->struct_size < sizeof *out) return GPTPS_E_INVAL;
    apx_mutex_lock(&tm->mu);
    s = find(tm, id);
    if (!s) { apx_mutex_unlock(&tm->mu); return GPTPS_E_NOTFOUND; }
    out->is_cron         = s->is_cron;
    out->next_mono_ms    = release_of(s, tm_mono(tm), tm_wall(tm));
    out->next_wall_ms    = s->is_cron ? s->next_wall : 0;
    out->fired           = s->fired;
    out->missed          = s->missed;
    out->misfires        = s->misfires;
    out->skipped_overlap = s->skipped;
    out->submit_errors   = s->errors;
    out->last_status     = s->last_status;
    out->last_handle     = s->last_h;
    out->outstanding     = s->out_live;
    out->held            = s->held;
    apx_mutex_unlock(&tm->mu);
    return GPTPS_OK;
}
