/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * test_tui_fit (1.15.1) - every frame of every pane fits the terminal it is drawn for.
 *
 * The dashboard add-on is compiled in (its static helpers in reach), loaded with heavy
 * data - 34 task types with long, CJK, emoji and combining-mark names, hotkey labels in
 * the same, a long title with wide characters, 240 events with failures whose stderr
 * tails are long and wide, dead letters held in the dead-letter view, a long setting
 * value, a long status - and every pane is rendered on a grid of terminal sizes (1..260
 * columns, 1..80 rows), colour on and off, unicode on and off. Each frame is measured by
 * a reference of this file's own (its own UTF-8 decoder and wcwidth table, escapes
 * stripped), never by the add-on's code:
 *   - no line is wider than the terminal, and the frame takes no more rows than it has
 *     (its last newline is a row: it must not scroll the screen);
 *   - no escape sequence is split, the text is valid UTF-8;
 *   - above the minimum size the key legend ("keys:") is there; below it the frame says
 *     the terminal is too small;
 *   - RECENT keeps the problems in view (all of them on a tall terminal, at least half
 *     the room on a short one) - 1.15.0 showed the newest successes only;
 *   - the live loop's output (frame_diff) of such frames stays inside the screen too.
 * And the final fit pass itself (frame_fit) on hand-made lines and on random ones: the
 * cut keeps whole characters and escapes, resets a colour it cuts, marks the cut, never
 * grows a line, and keeps within the buffer it is given.
 */
#include "../addons/gptps_tui.c"   /* first: it sets the feature macros */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

/* ---- the reference: its own decoder and width table ------------------------------ */
/* Wide (2 columns): East Asian Wide / Fullwidth and the emoji blocks; zero: combining
 * marks, ZWJ and the other zero-width formats, variation selectors. A linear scan of its
 * own copy of the ranges (Markus Kuhn's wcwidth, as the add-on documents). */
static const unsigned long REF_WIDE[][2] = {
    {0x1100,0x115F},{0x231A,0x231B},{0x2329,0x232A},{0x23E9,0x23EC},{0x23F0,0x23F0},{0x23F3,0x23F3},
    {0x25FD,0x25FE},{0x2614,0x2615},{0x2648,0x2653},{0x267F,0x267F},{0x2693,0x2693},{0x26A1,0x26A1},
    {0x26AA,0x26AB},{0x26BD,0x26BE},{0x26C4,0x26C5},{0x26CE,0x26CE},{0x26D4,0x26D4},{0x26EA,0x26EA},
    {0x26F2,0x26F3},{0x26F5,0x26F5},{0x26FA,0x26FA},{0x26FD,0x26FD},{0x2705,0x2705},{0x270A,0x270B},
    {0x2728,0x2728},{0x274C,0x274C},{0x274E,0x274E},{0x2753,0x2755},{0x2757,0x2757},{0x2795,0x2797},
    {0x27B0,0x27B0},{0x27BF,0x27BF},{0x2B1B,0x2B1C},{0x2B50,0x2B50},{0x2B55,0x2B55},{0x2E80,0x303E},
    {0x3040,0xA4CF},{0xA960,0xA97F},{0xAC00,0xD7A3},{0xF900,0xFAFF},{0xFE10,0xFE19},{0xFE30,0xFE6F},
    {0xFF00,0xFF60},{0xFFE0,0xFFE6},{0x16FE0,0x16FE4},{0x17000,0x18CFF},{0x1B000,0x1B2FF},
    {0x1F004,0x1F004},{0x1F0CF,0x1F0CF},{0x1F18E,0x1F18E},{0x1F191,0x1F19A},{0x1F200,0x1F202},
    {0x1F210,0x1F23B},{0x1F240,0x1F248},{0x1F250,0x1F251},{0x1F260,0x1F265},{0x1F300,0x1F64F},
    {0x1F680,0x1F6FF},{0x1F7E0,0x1F7EB},{0x1F900,0x1F9FF},{0x1FA70,0x1FAFF},{0x20000,0x2FFFD},
    {0x30000,0x3FFFD}
};
static const unsigned long REF_ZERO[][2] = {   /* the blocks this file's data and the frames use */
    {0x0300,0x036F},{0x0483,0x0489},{0x0591,0x05BD},{0x0610,0x061A},{0x064B,0x065F},{0x1AB0,0x1AFF},
    {0x1DC0,0x1DFF},{0x200B,0x200F},{0x202A,0x202E},{0x2060,0x2064},{0x206A,0x206F},{0x20D0,0x20FF},
    {0x302A,0x302D},{0x3099,0x309A},{0xFE00,0xFE0F},{0xFE20,0xFE2F},{0xFEFF,0xFEFF},{0xE0100,0xE01EF}
};
static int ref_width(unsigned long cp)
{
    size_t k;
    for (k = 0; k < sizeof REF_ZERO / sizeof REF_ZERO[0]; ++k)
        if (cp >= REF_ZERO[k][0] && cp <= REF_ZERO[k][1]) return 0;
    for (k = 0; k < sizeof REF_WIDE / sizeof REF_WIDE[0]; ++k)
        if (cp >= REF_WIDE[k][0] && cp <= REF_WIDE[k][1]) return 2;
    return 1;
}

/* One line s[0..n): its columns; *bad_esc / *bad_u8 set on a split escape / invalid UTF-8.
 * An escape must be ESC '[' parameters (0x30..0x3F) and a final byte (0x40..0x7E), whole. */
static int ref_cols(const unsigned char *s, size_t n, int *bad_esc, int *bad_u8)
{
    size_t i = 0;
    int cols = 0;
    while (i < n) {
        unsigned c = s[i];
        if (c == 0x1b) {
            size_t j = i + 1;
            if (j >= n || s[j] != '[') { *bad_esc = 1; return cols; }
            ++j;
            while (j < n && s[j] >= 0x30 && s[j] <= 0x3f) ++j;
            if (j >= n || s[j] < 0x40 || s[j] > 0x7e) { *bad_esc = 1; return cols; }
            i = j + 1;
            continue;
        }
        if (c < 0x80) { cols += (c >= 0x20 && c != 0x7f); ++i; continue; }
        {
            int len = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 0, k;
            unsigned long cp = len == 4 ? c & 7u : len == 3 ? c & 15u : c & 31u;
            if (!len || i + (size_t)len > n) { *bad_u8 = 1; ++cols; ++i; continue; }
            for (k = 1; k < len; ++k) {
                if ((s[i + (size_t)k] & 0xc0u) != 0x80u) { *bad_u8 = 1; break; }
                cp = (cp << 6) | (s[i + (size_t)k] & 0x3fu);
            }
            if (k < len) { ++cols; ++i; continue; }
            cols += ref_width(cp);
            i += (size_t)len;
        }
    }
    return cols;
}

/* What a frame takes: its widest line, its rows (the cursor's row after it: one more than
 * its newlines), and whether a line starts "keys:" (after its escapes). */
typedef struct { int widest, rows, keys, bad_esc, bad_u8, lines; } fit_m;
static fit_m measure(const char *f)
{
    fit_m m;
    const unsigned char *s = (const unsigned char *)f;
    size_t i, ls = 0, n = strlen(f);
    memset(&m, 0, sizeof m);
    m.rows = 1;
    for (i = 0; i <= n; ++i)
        if (i == n || s[i] == '\n') {
            int c = ref_cols(s + ls, i - ls, &m.bad_esc, &m.bad_u8);
            size_t q = ls;
            if (c > m.widest) m.widest = c;
            while (q + 1 < i && s[q] == 0x1b) { q += 2; while (q < i && s[q] < 0x40) ++q; ++q; }
            if (i - q >= 5 && memcmp(s + q, "keys:", 5) == 0) m.keys = 1;
            if (i < n) { ++m.rows; ++m.lines; } else if (i > ls) ++m.lines;
            ls = i + 1;
        }
    return m;
}

/* ---- the data -------------------------------------------------------------------- */
static gptps_status ok_fn(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_OK; }
static gptps_status fail_fn(gptps_ctx *c, void *u) { (void)c; (void)u; return GPTPS_E_TASK; }

#define CJK  "\xe4\xbb\xbb\xe5\x8a\xa1\xe5\xa4\x84\xe7\x90\x86"            /* 4 wide: 8 columns */
#define EMO  "\xf0\x9f\x9a\x80\xf0\x9f\x94\xa5"                            /* 2 emoji: 4 columns */
#define COMB "cafe\xcc\x81"                                                /* e + combining acute */
#define FULL "\xef\xbc\xa1\xef\xbc\xa2\xef\xbc\xa3"                        /* fullwidth ABC */

static char names[34][96];
/* On a failed frame comparison, print what was there, escaped, so a platform that differs
 * says how (the Windows -O2 leg of CI saw these two differ once). */
static void show(const char *what, const char *got)
{
    const unsigned char *u = (const unsigned char *)got;
    printf("  %s: \"", what);
    for (; *u; ++u) {
        if (*u == '\n') printf("\\n");
        else if (*u == 0x1b) printf("\\e");
        else if (*u < 32 || *u >= 127) printf("\\x%02x", *u);
        else putchar(*u);
    }
    printf("\"\n");
}

static void make_names(void)
{
    int k;
    for (k = 0; k < 34; ++k) {
        switch (k % 6) {
            case 0: snprintf(names[k], sizeof names[k], "a_rather_long_task_type_name_number_%02d_xyz", k); break;
            case 1: snprintf(names[k], sizeof names[k], CJK CJK "_%02d", k); break;
            case 2: snprintf(names[k], sizeof names[k], EMO "deploy_%02d" EMO, k); break;
            case 3: snprintf(names[k], sizeof names[k], COMB COMB "_%02d", k); break;
            case 4: snprintf(names[k], sizeof names[k], FULL FULL FULL "%02d", k); break;
            default: snprintf(names[k], sizeof names[k], "t%02d", k); break;
        }
    }
}

static void deftask(gptps *e, const char *name, gptps_run_fn fn)
{
    gptps_task_def d;
    memset(&d, 0, sizeof d);
    d.struct_size = sizeof d; d.name = name; d.run = fn; d.exec = GPTPS_EXEC_INPROC;
    d.default_cost.struct_size = sizeof d.default_cost;
    d.default_policy.struct_size = sizeof d.default_policy;   /* no retries: dead-lettered */
    CHECK(gptps_register_task(e, &d) == GPTPS_OK);
}

static void emit(gptps_tui *t, int kind, const char *task, gptps_handle h, gptps_status st, uint64_t ts,
                 const char *tail)
{
    gptps_event ev;
    memset(&ev, 0, sizeof ev);
    ev.struct_size = sizeof ev; ev.kind = (gptps_event_kind)kind; ev.task_name = task; ev.handle = h;
    ev.status = st; ev.ts_ms = ts ? ts : gptps_now_ms(NULL);
    if (tail) { ev.stderr_tail = tail; ev.stderr_tail_len = strlen(tail); }
    tui_on_event(&ev, t);
}

static gptps *open_manual(void)
{
    gptps_config cfg; gptps *e = NULL;
    memset(&cfg, 0, sizeof cfg);
    cfg.struct_size = sizeof cfg; cfg.limits.struct_size = sizeof cfg.limits;
    cfg.limits.max_concurrent_tasks = 1; cfg.limits.max_memory_bytes = 1u << 20;
    cfg.mode = GPTPS_RUN_MANUAL;
    CHECK(gptps_open_ex(&cfg, &e) == GPTPS_OK);
    return e;
}

static const char LONG_TAIL[] =
    "chatter\nERROR: \xe8\xab\x8b\xe6\xb1\x82\xe3\x81\xab\xe5\xa4\xb1\xe6\x95\x97\xe3\x81\x97\xe3\x81\xbe\xe3\x81\x97\xe3\x81\x9f "
    "invoice 12345 could not be posted because the ledger was locked " EMO " by another session \xe2\x80\x94 retry later "
    FULL FULL CJK CJK "\n";

static char frame[1 << 20];

/* rmu held around a size change and a pane switch, as the live loop does */
static void set_view(gptps_tui *t, int cols, int rows, int pane, const char *detail)
{
    mu_lock(&t->rmu);
    t->cols = cols; t->rows = rows;
    t->pane = pane;
    if (detail) copy_name(t->detail_task, sizeof t->detail_task, detail);
    t->pc.stale = 1;
    mu_unlock(&t->rmu);
}

static int checked, too_small_seen;

/* One frame at cols x rows: it fits, whole; the legend above the minimum, the "too small"
 * frame below it. */
static void check_frame(gptps_tui *t, int cols, int rows, int pane, const char *what)
{
    fit_m m;
    size_t n = gptps_tui_render(t, frame, sizeof frame);
    int small = cols < TUI_MIN_W || rows < TUI_MIN_R;
    CHECK(n == strlen(frame));
    m = measure(frame);
    ++checked;
    if (m.widest > cols || m.rows > rows || m.bad_esc || m.bad_u8 || (!small && !m.keys) ||
        (small && m.keys)) {
        printf("  %s pane %d at %dx%d (color %d, unicode %d): widest %d, rows %d, esc %d, utf8 %d, keys %d\n%s\n",
               what, pane, cols, rows, t->cfg.color, t->cfg.unicode, m.widest, m.rows, m.bad_esc, m.bad_u8, m.keys,
               frame);
    }
    CHECK(m.widest <= cols);
    CHECK(m.rows <= rows);
    CHECK(!m.bad_esc && !m.bad_u8);
    if (small) {
        CHECK(!m.keys);
        if (cols >= 5 && !strstr(frame, "small")) printf("  no 'small' at %dx%d:\n%s\n", cols, rows, frame);
        if (cols >= 5) CHECK(strstr(frame, "small") != NULL);
        ++too_small_seen;
    } else {
        CHECK(m.keys);
        CHECK(strstr(frame, "small (needs") == NULL);
    }
}

static const int PANES[] = { TUI_PANE_DASH, TUI_PANE_TASKS, TUI_PANE_SETTINGS, TUI_PANE_HELP, TUI_PANE_DETAIL, TUI_PANE_DL };
#define NPANES ((int)(sizeof PANES / sizeof PANES[0]))

/* 1) every pane on the grid, colour and unicode on and off, with heavy data */
static void test_grid(void)
{
    static const int CW[] = { 1, 2, 5, 10, 19, 20, 23, 24, 25, 30, 40, 60, 79, 80, 81, 100, 132, 200, 201, 260 };
    static const int RH[] = { 1, 2, 3, 4, 5, 8, 10, 12, 16, 20, 24, 40, 80 };
    gptps *e = open_manual();
    gptps_tui *t;
    gptps_tui_config c;
    char title[256], val[256];
    int a, b, p, k, mode;
    if (!e) return;
    make_names();
    for (k = 0; k < 34; ++k) deftask(e, names[k], k % 5 == 1 ? fail_fn : ok_fn);
    snprintf(val, sizeof val, "%s %s %s %s %s a long value that does not fit a narrow terminal", CJK, EMO, FULL, CJK, COMB);
    CHECK(gptps_define_global(e, "app.a_long_setting_key_for_a_narrow_terminal", GPTPS_SETTING_STRING, val, NULL, 0)
          == GPTPS_OK);
    memset(&c, 0, sizeof c);
    snprintf(title, sizeof title, "A dashboard title " CJK " that is long " EMO " and wide " FULL " - it fits nowhere narrow");
    c.struct_size = sizeof c; c.kpi = GPTPS_TUI_KPI_FULL; c.color = 1; c.unicode = 1; c.title = title;
    c.recent_lines = 64; c.activity_lines = 64;
    t = gptps_tui_install(e, &c);
    CHECK(t != NULL);
    if (!t) { gptps_shutdown(e); return; }
    CHECK(gptps_tui_add_task(t, names[1], CJK " " CJK " label", 'w', NULL, 0) == GPTPS_OK);
    CHECK(gptps_tui_add_task(t, names[2], EMO " rocket label that is long", 'f', NULL, 0) == GPTPS_OK);
    CHECK(gptps_tui_add_task(t, names[3], COMB " " FULL, 'c', NULL, 0) == GPTPS_OK);
    for (k = 0; k < 240; ++k) {
        gptps_handle h = (gptps_handle)(k + 1);
        const char *nm = names[k % 34];
        emit(t, GPTPS_EV_QUEUED, nm, h, GPTPS_OK, 0, NULL);
        emit(t, GPTPS_EV_STARTED, nm, h, GPTPS_OK, 0, NULL);
        if (k % 3) emit(t, GPTPS_EV_FINISHED, nm, h, GPTPS_OK, 0, NULL);
        else emit(t, GPTPS_EV_FAILED, nm, h, GPTPS_E_TASK, 0, LONG_TAIL);
    }
    /* dead letters, held in the dead-letter view, with a long wide reason */
    for (k = 0; k < 6; ++k) CHECK(gptps_submit(e, names[1 + 5 * (k % 2)], "p", 1, NULL) == GPTPS_OK);
    { size_t n; while (gptps_step(e, &n) == GPTPS_OK && n) { } }
    t->pane = TUI_PANE_DL;
    CHECK(gptps_tui_press(t, 'g') == 4);
    CHECK(t->nheld == 6);
    for (k = 0; k < (int)t->nheld; ++k)
        copy_u8(t->held[k].why, sizeof t->held[k].why, CJK CJK EMO " the reason it failed, long and wide " FULL FULL);
    for (mode = 0; mode < 4; ++mode) {
        t->cfg.color = mode & 1; t->cfg.unicode = (mode >> 1) & 1;
        for (p = 0; p < NPANES; ++p)
            for (a = 0; a < (int)(sizeof CW / sizeof CW[0]); ++a)
                for (b = 0; b < (int)(sizeof RH / sizeof RH[0]); ++b) {
                    set_view(t, CW[a], RH[b], PANES[p], names[1]);
                    check_frame(t, CW[a], RH[b], PANES[p], "grid");
                }
    }
    /* every width at 24 rows, every height at 80 columns: each pane, colour + unicode on */
    t->cfg.color = 1; t->cfg.unicode = 1;
    for (p = 0; p < NPANES; ++p) {
        for (a = 1; a <= 260; ++a) { set_view(t, a, 24, PANES[p], names[1]); check_frame(t, a, 24, PANES[p], "cols sweep"); }
        for (b = 1; b <= 80; ++b) { set_view(t, 80, b, PANES[p], names[1]); check_frame(t, 80, b, PANES[p], "rows sweep"); }
    }
    /* a live status (toast) on every pane, and the task pane's delete prompt, narrow and short */
    snprintf(t->status, sizeof t->status, "a status " CJK CJK " that is long and wide " EMO EMO " - longer than a narrow line");
    for (p = 0; p < NPANES; ++p)
        for (a = 0; a < (int)(sizeof CW / sizeof CW[0]); ++a)
            for (b = 0; b < (int)(sizeof RH / sizeof RH[0]); ++b) {
                t->status_ms = TUI_NOW_MS();
                if (PANES[p] == TUI_PANE_TASKS) {
                    t->prompt_kind = TUI_PK_CONFIRM_DELETE;
                    copy_name(t->prompt_name, sizeof t->prompt_name, names[1]);
                }
                set_view(t, CW[a], RH[b], PANES[p], names[1]);
                check_frame(t, CW[a], RH[b], PANES[p], "status");
                t->prompt_kind = TUI_PK_NONE;
            }
    CHECK(too_small_seen > 0);
    gptps_shutdown(e);
    gptps_tui_close(t);
}

/* 2) RECENT keeps the problems in view: every record on a tall terminal, at least half of
 * a short one's room (1.15.0: the larger journal's size, here the 8 newest - all FINISHED) */
static int count_kind(const char *f, const char *kind) { int c = 0; const char *p = f; while ((p = strstr(p, kind)) != NULL) { ++c; p += strlen(kind); } return c; }
static int recent_lines(const char *f)
{
    const char *p = strstr(f, "RECENT");
    int n = 0;
    if (!p) return 0;
    p = strchr(p, '\n');
    while (p && p[1] && p[1] != '\n') {      /* to the blank line after RECENT */
        const char *q = strchr(p + 1, '\n');
        if (!q) break;
        if (q - p > 3) ++n;
        p = q;
    }
    return n;
}
static void test_recent_rule(void)
{
    gptps *e = open_manual();
    gptps_tui *t;
    gptps_tui_config c;
    int k, shown, failed;
    if (!e) return;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.kpi = GPTPS_TUI_KPI_NORMAL; c.color = 0; c.unicode = 0;
    c.recent_lines = 8; c.activity_lines = 8;
    t = gptps_tui_install(e, &c);
    CHECK(t != NULL);
    if (!t) { gptps_shutdown(e); return; }
    for (k = 0; k < 6; ++k) emit(t, GPTPS_EV_FAILED, "rr", (gptps_handle)(k + 1), GPTPS_E_TASK, gptps_now_ms(NULL) + 10 + (uint64_t)k, NULL);
    for (k = 0; k < 40; ++k) emit(t, GPTPS_EV_FINISHED, "rr", (gptps_handle)(100 + k), GPTPS_OK, gptps_now_ms(NULL) + 100 + (uint64_t)k, NULL);
    set_view(t, 120, 80, TUI_PANE_DASH, NULL);     /* tall: all 6 failures and the 8 successes held */
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(count_kind(frame, "FAILED") == 6 && count_kind(frame, "FINISHED ") == 8);
    set_view(t, 80, 17, TUI_PANE_DASH, NULL);      /* short: the room is short of them */
    gptps_tui_render(t, frame, sizeof frame);
    shown = recent_lines(frame);
    failed = count_kind(frame, "FAILED");
    if (!(shown >= 1 && shown < 14 && failed >= (shown + 1) / 2)) printf("short RECENT: %d shown, %d FAILED\n%s\n", shown, failed, frame);
    CHECK(shown >= 1 && shown < 14 && failed >= (shown + 1) / 2 && failed <= 6);
    CHECK(measure(frame).rows <= 17);
    set_view(t, 80, 9, TUI_PANE_DASH, NULL);       /* very short: one RECENT line - a failure */
    gptps_tui_render(t, frame, sizeof frame);
    if (recent_lines(frame) >= 1) CHECK(count_kind(frame, "FAILED") >= 1);
    CHECK(measure(frame).rows <= 9 && measure(frame).keys);
    gptps_shutdown(e);
    gptps_tui_close(t);
}

/* 3) the final fit itself, on hand-made lines */
static void test_frame_fit_unit(void)
{
    char b[512];
    size_t n;
    fit_m m;
    /* a colour cut: the kept part, a reset, the marker - all of it in 5 columns */
    strcpy(b, "abc\x1b[31mdefghij\x1b[0m\n");
    n = frame_fit(b, sizeof b, strlen(b), 5, 24, 1, 1);
    CHECK(strcmp(b, "abc\x1b[31md\x1b[0m\xe2\x80\xa6\n") == 0 && n == strlen(b));
    /* ASCII: the marker is '~' */
    strcpy(b, "abcdefghij\n");
    frame_fit(b, sizeof b, strlen(b), 5, 24, 0, 0);
    CHECK(strcmp(b, "abcd~\n") == 0);
    /* wide characters: never half of one; 3 columns hold one and the marker */
    strcpy(b, "\xe4\xb8\xad\xe4\xb8\xad\xe4\xb8\xad\n");
    frame_fit(b, sizeof b, strlen(b), 3, 24, 1, 0);
    CHECK(strcmp(b, "\xe4\xb8\xad\xe2\x80\xa6\n") == 0);
    /* an escape is never cut: the one after the kept text goes, whole */
    strcpy(b, "ab\x1b[38;5;123mcdef\n");
    frame_fit(b, sizeof b, strlen(b), 3, 24, 1, 1);
    CHECK(strcmp(b, "ab\xe2\x80\xa6\n") == 0);
    /* combining marks are zero-width: "cafe" + U+0301 is 4 columns, it fits 4 */
    strcpy(b, "cafe\xcc\x81\n");
    frame_fit(b, sizeof b, strlen(b), 4, 24, 1, 0);
    CHECK(strcmp(b, "cafe\xcc\x81\n") == 0);
    /* an attribute left on by an earlier line of a block (a wrapped legend) is reset too */
    strcpy(b, "\x1b[2mkeys: a\nlong continuation line\x1b[0m\n");
    frame_fit(b, sizeof b, strlen(b), 10, 24, 0, 1);
    CHECK(strcmp(b, "\x1b[2mkeys: a\nlong cont\x1b[0m~\n") == 0);
    m = measure(b);
    CHECK(m.widest <= 10 && !m.bad_esc);
    /* rows: the first line, the marker, the legend kept */
    strcpy(b, "title\n1\n2\n3\n4\n5\n6\n7\n8\n\x1b[2mkeys:\x1b[0m q quit\n");
    n = frame_fit(b, sizeof b, strlen(b), 80, 5, 1, 1);
    CHECK(n == strlen(b) && measure(b).rows <= 5);
    {
        static const char want[] = "title\n1\n\x1b[2m\xe2\x80\xa6 7 more lines (a taller terminal shows them)\x1b[0m\n";
        CHECK(strncmp(b, want, sizeof want - 1) == 0);
        if (strncmp(b, want, sizeof want - 1) != 0) { show("got", b); show("want", want); }
    }
    CHECK(strstr(b, "keys:") != NULL && strstr(b, "q quit\n") != NULL);
    /* no "keys:": the last line kept */
    strcpy(b, "a\nb\nc\nd\ne\nlast\n");
    frame_fit(b, sizeof b, strlen(b), 80, 4, 0, 0);
    CHECK(strcmp(b, "a\n... 4 more lines (a taller terminal shows them)\nlast\n") == 0);
    if (strcmp(b, "a\n... 4 more lines (a taller terminal shows them)\nlast\n") != 0) show("got", b);
    if (strcmp(b, "a\n... 4 more lines (a taller terminal shows them)\nlast\n") != 0) {
        /* which step differs: the widths, the fit, the marker's own text */
        char mk2[160], t2[96];
        int v;
        printf("  diag: u8_width('.')=%d u8_width(' ')=%d u8_fit(\"abc def\",80)=%lu u8_cols(\"abc\")=%d\n",
               u8_width('.'), u8_width(' '), (unsigned long)u8_fit("abc def", 80), u8_cols("abc"));
        snprintf(t2, sizeof t2, "%s %lu more lines", "...", 4ul);
        show("snprintf", t2);
        for (v = 0; v < 3; ++v) {
            size_t ml = rows_marker(mk2, sizeof mk2, 4ul, 80, 0, 0, v);
            printf("  diag: variant %d ml=%lu", v, (unsigned long)ml);
            show("", mk2);
        }
    }
    /* a buffer with no room for the marker's words: shorter words, then more lines go */
    strcpy(b, "a\nb\nc\nd\ne\nf\ng\nh\n\n\n\n\n\n\n\nkeys: x\n");
    n = strlen(b);
    n = frame_fit(b, n + 1, n, 80, 4, 0, 0);
    CHECK(n == strlen(b) && measure(b).rows <= 4 && strstr(b, "keys: x") != NULL);
}

/* 4) the final fit on random lines: widths, rows, escapes, UTF-8, the buffer */
static unsigned long rng = 12345;
static unsigned rnd(unsigned n) { rng = rng * 1103515245ul + 12345ul; return (unsigned)((rng >> 8) % n); }
static void test_frame_fit_random(void)
{
    static const char *const PIECES[] = { "a", "bc", " ", "\x1b[2m", "\x1b[0m", "\x1b[31m", "\x1b[7m\x1b[1m",
        "\xe4\xb8\xad", "\xf0\x9f\x9a\x80", "\xcc\x81", "\xc3\xa9", "\xef\xbc\xa1", "\xe2\x80\xa6", "\n", "\n", "keys:" };
    static char b[8192], keep[8192];
    int it;
    for (it = 0; it < 20000; ++it) {
        size_t n = 0, cap, out;
        int W = 1 + (int)rnd(90), R = 1 + (int)rnd(30), k, np = (int)rnd(300);
        fit_m m;
        for (k = 0; k < np && n + 8 < 4000; ++k) {
            const char *p = PIECES[rnd(sizeof PIECES / sizeof PIECES[0])];
            memcpy(b + n, p, strlen(p)); n += strlen(p);
        }
        b[n] = 0;
        memcpy(keep, b, n + 1);
        cap = rnd(2) ? sizeof b : n + 1 + rnd(8);    /* a roomy buffer, or one just big enough */
        out = frame_fit(b, cap, n, W, R, (int)rnd(2), (int)rnd(2));
        m = measure(b);
        if (m.widest > W || m.rows > R || m.bad_esc || m.bad_u8 || out >= cap || out != strlen(b)) {
            printf("random %d: W %d R %d cap %lu: widest %d rows %d esc %d u8 %d\n--- in\n%s\n--- out\n%s\n", it, W, R,
                   (unsigned long)cap, m.widest, m.rows, m.bad_esc, m.bad_u8, keep, b);
            CHECK(0);
            break;
        }
    }
}

/* 5) the live loop's output: frame_diff of fitted frames writes inside the screen */
static void test_diff_fits(void)
{
    gptps *e = open_manual();
    gptps_tui *t;
    gptps_tui_config c;
    static char old[1 << 18], nw[1 << 18], out[1 << 19];
    static const int SZ[][2] = { { 20, 5 }, { 40, 12 }, { 80, 24 }, { 33, 7 }, { 132, 40 } };
    int k, s, full;
    if (!e) return;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.kpi = GPTPS_TUI_KPI_FULL; c.color = 1; c.unicode = 1;
    t = gptps_tui_install(e, &c);
    CHECK(t != NULL);
    if (!t) { gptps_shutdown(e); return; }
    make_names();
    for (s = 0; s < (int)(sizeof SZ / sizeof SZ[0]); ++s)
        for (full = 0; full < 2; ++full) {
            set_view(t, SZ[s][0], SZ[s][1], TUI_PANE_DASH, NULL);
            gptps_tui_render(t, old, sizeof old);
            for (k = 0; k < 30; ++k) emit(t, GPTPS_EV_FAILED, names[k % 34], (gptps_handle)(1000 + s * 100 + k), GPTPS_E_TASK, 0, LONG_TAIL);
            gptps_tui_render(t, nw, sizeof nw);
            {
                size_t n = frame_diff(nw, old, full, out), i = 0, seg = 0;
                int row = 1;
                out[n] = 0;
                /* walk the output: a cursor move (ESC[r;1H, ESC[H) sets the row, ESC[K / ESC[J
                 * erase; the text between them, SGR escapes and all, is measured on its row */
                while (i <= n) {
                    size_t j = i;
                    int ctl = 0;
                    if (i < n && out[i] == '\x1b' && out[i + 1] == '[') {
                        j = i + 2;
                        while (j < n && ((out[j] >= '0' && out[j] <= '9') || out[j] == ';')) ++j;
                        ctl = j < n && (out[j] == 'H' || out[j] == 'K' || out[j] == 'J');
                    }
                    if (i == n || ctl || out[i] == '\n') {
                        int be = 0, bu = 0, w = ref_cols((const unsigned char *)out + seg, i - seg, &be, &bu);
                        CHECK(w <= SZ[s][0] && !be && !bu);
                        if (w) CHECK(row <= SZ[s][1]);
                        if (i == n) break;
                        if (ctl && out[j] == 'H') {
                            unsigned r = 0;
                            size_t q = i + 2;
                            while (out[q] >= '0' && out[q] <= '9') r = r * 10 + (unsigned)(out[q++] - '0');
                            row = r ? (int)r : 1;
                        }
                        if (!ctl) ++row;               /* a newline */
                        i = ctl ? j + 1 : i + 1;
                        seg = i;
                        continue;
                    }
                    ++i;
                }
            }
        }
    gptps_shutdown(e);
    gptps_tui_close(t);
}

/* 6) the panes lay out for the size, so the final fit rarely has to cut: wrapped text and
 * legends, titles cut before the pane's name, the help scrolling, the TASKS columns going
 * in their order, the gauge on two rows */
static void test_layout(void)
{
    gptps *e = open_manual();
    gptps_tui *t;
    gptps_tui_config c;
    int k;
    if (!e) return;
    memset(&c, 0, sizeof c);
    c.struct_size = sizeof c; c.kpi = GPTPS_TUI_KPI_FULL; c.color = 0; c.unicode = 0;
    c.title = "a title far too long for a narrow terminal, which every pane now cuts before its name";
    t = gptps_tui_install(e, &c);
    CHECK(t != NULL);
    if (!t) { gptps_shutdown(e); return; }
    CHECK(gptps_tui_add_task(t, "lay", "Layout", 'y', NULL, 0) == GPTPS_OK);
    for (k = 0; k < 5; ++k) emit(t, GPTPS_EV_QUEUED, "lay", (gptps_handle)(k + 1), GPTPS_OK, 0, NULL);
    /* the dead-letter view: its explanation and legend wrapped whole (1.15.0: 84 and 86 columns) */
    set_view(t, 40, 30, TUI_PANE_DL, NULL);
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(strstr(frame, "discard them.") != NULL && strstr(frame, "D discard all") != NULL &&
          strstr(frame, "q quit") != NULL && strstr(frame, "~\n") == NULL && strstr(frame, "more lines") == NULL);
    CHECK(strstr(frame, "~ \xc2\xb7 dead letter\n") != NULL);   /* the title cut, the pane named */
    /* every pane names itself at 40 columns, whatever the title */
    set_view(t, 40, 30, TUI_PANE_TASKS, NULL);
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(strstr(frame, " \xc2\xb7 tasks  (") != NULL);
    set_view(t, 40, 30, TUI_PANE_SETTINGS, NULL);
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(strstr(frame, " \xc2\xb7 settings  (") != NULL);
    /* the help: scrolled by k / j on a short terminal, all of it on a tall one */
    t->pane = TUI_PANE_DASH;
    CHECK(gptps_tui_press(t, '?') == 4 && t->pane == TUI_PANE_HELP);
    set_view(t, 80, 12, TUI_PANE_HELP, NULL);
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(strstr(frame, "(lines 1-") != NULL && strstr(frame, "Up/Dn scroll") != NULL && strstr(frame, "Dead letters") == NULL);
    CHECK(gptps_tui_press(t, 'j') == 2 && t->pane == TUI_PANE_HELP);
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(strstr(frame, "(lines 2-") != NULL);
    for (k = 0; k < 100; ++k) gptps_tui_press(t, 'j');         /* past the end: held at the last page */
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(strstr(frame, "Dead letters") != NULL && strstr(frame, "reason)") != NULL);
    CHECK(gptps_tui_press(t, 'k') == 2 && t->pane == TUI_PANE_HELP);
    set_view(t, 80, 60, TUI_PANE_HELP, NULL);
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(strstr(frame, "Dashboard") != NULL && strstr(frame, "Dead letters") != NULL &&
          strstr(frame, "any key returns") != NULL && strstr(frame, "(lines") == NULL);
    CHECK(gptps_tui_press(t, 'x') == 4 && t->pane == TUI_PANE_DASH);   /* any other key returns */
    /* the dashboard: the 77-column TASKS row at 80, columns gone in their order below */
    set_view(t, 80, 30, TUI_PANE_DASH, NULL);
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(strstr(frame, "  label              run    ok  fail  dead  drop   ok%   avg ms  peak MB  key\n") != NULL);
    set_view(t, 70, 30, TUI_PANE_DASH, NULL);              /* peak MB goes first */
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(strstr(frame, "  label              run    ok  fail  dead  drop   ok%   avg ms  key\n") != NULL);
    set_view(t, 40, 30, TUI_PANE_DASH, NULL);              /* then avg ms, the label to 12, ok%, drop, ok */
    gptps_tui_render(t, frame, sizeof frame);
    CHECK(strstr(frame, "  label          run  fail  dead  key\n") != NULL);
    CHECK(strstr(frame, "\nin-flight ") != NULL);              /* the gauge on two rows */
    CHECK(measure(frame).widest <= 39);                        /* and nothing for the final fit to cut */
    gptps_shutdown(e);
    gptps_tui_close(t);
}

int main(void)
{
    test_frame_fit_unit();
    test_frame_fit_random();
    test_recent_rule();
    test_diff_fits();
    test_layout();
    test_grid();
    printf("%d frames checked\n", checked);
    if (fails) { printf("%d tui fit check(s) FAILED\n", fails); return 1; }
    printf("all tui fit checks passed\n");
    return 0;
}
