#include "term.h"
#include "keycodes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAXC = TERM_COLS, MAXR = TERM_ROWS, MAXP = 16 };
#define C (t->cols) // active size; arrays keep the maximum
#define R (t->rows)
enum { S_NORMAL, S_ESC, S_CSI, S_STRING, S_STRING_ESC, S_CHARSET };

struct term {
    term_cell_t cell[MAXR][MAXC];
    term_cell_t (*alt_save)[MAXC]; // main screen while the alternate one is shown (allocated then)
    char history[TERM_HISTORY][MAXC]; // lines that scrolled off the top (characters only), a ring
    int history_next, history_count;
    bool dirty[MAXR];
    int cols, rows;
    int cx, cy, top, bot;
    bool wrap_next, cursor_on, app_cursor, autowrap, graphics, alt_active;
    uint16_t fg, bg;
    uint8_t attr;
    struct { int cx, cy; uint16_t fg, bg; uint8_t attr; bool graphics; } saved, alt_cursor;
    int state, np, param[MAXP];
    char priv, inter;
    bool param_started, after_sep;
    uint32_t cp;
    int utf8_need;
    int drawn_cx, drawn_cy; // cursor position on screen
    uint8_t reply[64];
    size_t reply_len;
    term_draw_row_fn draw;
    void *ctx;
};

#define RGB(r, g, b) (uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3))
static const uint16_t ansi16[16] = {
    RGB(0, 0, 0), RGB(205, 0, 0), RGB(0, 205, 0), RGB(205, 205, 0),
    RGB(59, 120, 255), RGB(205, 0, 205), RGB(0, 205, 205), RGB(229, 229, 229),
    RGB(127, 127, 127), RGB(255, 0, 0), RGB(0, 255, 0), RGB(255, 255, 0),
    RGB(92, 160, 255), RGB(255, 0, 255), RGB(0, 255, 255), RGB(255, 255, 255),
};
#define DEFAULT_FG RGB(210, 210, 210)
#define DEFAULT_BG RGB(0, 0, 0)

static uint16_t color256(int n)
{
    if (n < 16) return ansi16[n];
    if (n < 232) {
        static const uint8_t lvl[6] = {0, 95, 135, 175, 215, 255};
        n -= 16;
        return RGB(lvl[n / 36], lvl[n / 6 % 6], lvl[n % 6]);
    }
    int g = 8 + 10 * (n - 232);
    return RGB(g, g, g);
}

static void blank(term_t *t, term_cell_t *c, int n)
{
    for (int i = 0; i < n; ++i) c[i] = (term_cell_t){' ', 0, t->fg, t->bg};
}

static void reset(term_t *t)
{
    t->fg = DEFAULT_FG, t->bg = DEFAULT_BG, t->attr = 0;
    for (int y = 0; y < R; ++y) {
        blank(t, t->cell[y], C);
        t->dirty[y] = true;
    }
    t->cx = t->cy = 0, t->top = 0, t->bot = R - 1;
    t->wrap_next = false, t->cursor_on = true, t->app_cursor = false, t->autowrap = true;
    t->graphics = false, t->alt_active = false;
    free(t->alt_save); // ESC c: back to the main screen
    t->alt_save = NULL;
    t->state = S_NORMAL;
}

term_t *term_new(term_draw_row_fn draw, void *ctx)
{
    term_t *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->draw = draw, t->ctx = ctx;
    t->cols = MAXC, t->rows = MAXR;
    reset(t);
    t->saved.fg = t->fg, t->saved.bg = t->bg;
    t->drawn_cx = t->drawn_cy = -1;
    return t;
}

void term_free(term_t *t)
{
    if (t) free(t->alt_save);
    free(t);
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void scroll_up(term_t *t, int top, int bot, int n)
{
    if (n > bot - top + 1) n = bot - top + 1;
    if (top == 0 && !t->alt_active) { // lines leaving the screen at the top are kept
        for (int y = 0; y < n; ++y) {
            for (int x = 0; x < MAXC; ++x) t->history[t->history_next][x] = (char)t->cell[y][x].ch;
            t->history_next = (t->history_next + 1) % TERM_HISTORY;
            if (t->history_count < TERM_HISTORY) ++t->history_count;
        }
    }
    memmove(t->cell[top], t->cell[top + n], sizeof(t->cell[0]) * (bot - top + 1 - n));
    for (int y = bot - n + 1; y <= bot; ++y) blank(t, t->cell[y], C);
    for (int y = top; y <= bot; ++y) t->dirty[y] = true;
}

static void scroll_down(term_t *t, int top, int bot, int n)
{
    if (n > bot - top + 1) n = bot - top + 1;
    memmove(t->cell[top + n], t->cell[top], sizeof(t->cell[0]) * (bot - top + 1 - n));
    for (int y = top; y < top + n; ++y) blank(t, t->cell[y], C);
    for (int y = top; y <= bot; ++y) t->dirty[y] = true;
}

static void line_feed(term_t *t)
{
    if (t->cy == t->bot) scroll_up(t, t->top, t->bot, 1);
    else if (t->cy < R - 1) ++t->cy;
}

static void put_char(term_t *t, uint8_t ch)
{
    if (t->wrap_next && t->autowrap) {
        t->cx = 0;
        line_feed(t);
    }
    t->wrap_next = false;
    if (t->graphics && ch >= '`' && ch <= 'x') { // DEC special graphics: lines and corners
        static const char map[] = "##.......+++++----_++++|"; // ` a ... x
        ch = (uint8_t)map[ch - '`'];
    }
    term_cell_t *c = &t->cell[t->cy][t->cx];
    *c = (term_cell_t){ch, t->attr, t->fg, t->bg};
    t->dirty[t->cy] = true;
    if (t->cx == C - 1) t->wrap_next = true;
    else ++t->cx;
}

// Code points of ISO 8859-2 bytes 0xA0..0xFF (the font has glyphs for them).
static const uint16_t latin2[96] = {0x00a0, 0x0104, 0x02d8, 0x0141, 0x00a4, 0x013d, 0x015a, 0x00a7, 0x00a8, 0x0160, 0x015e, 0x0164, 0x0179, 0x00ad, 0x017d, 0x017b, 0x00b0, 0x0105, 0x02db, 0x0142, 0x00b4, 0x013e, 0x015b, 0x02c7, 0x00b8, 0x0161, 0x015f, 0x0165, 0x017a, 0x02dd, 0x017e, 0x017c, 0x0154, 0x00c1, 0x00c2, 0x0102, 0x00c4, 0x0139, 0x0106, 0x00c7, 0x010c, 0x00c9, 0x0118, 0x00cb, 0x011a, 0x00cd, 0x00ce, 0x010e, 0x0110, 0x0143, 0x0147, 0x00d3, 0x00d4, 0x0150, 0x00d6, 0x00d7, 0x0158, 0x016e, 0x00da, 0x0170, 0x00dc, 0x00dd, 0x0162, 0x00df, 0x0155, 0x00e1, 0x00e2, 0x0103, 0x00e4, 0x013a, 0x0107, 0x00e7, 0x010d, 0x00e9, 0x0119, 0x00eb, 0x011b, 0x00ed, 0x00ee, 0x010f, 0x0111, 0x0144, 0x0148, 0x00f3, 0x00f4, 0x0151, 0x00f6, 0x00f7, 0x0159, 0x016f, 0x00fa, 0x0171, 0x00fc, 0x00fd, 0x0163, 0x02d9};

// Unicode code point -> one cell: ISO 8859-2 when the font has it, else an ASCII stand-in.
static void put_codepoint(term_t *t, uint32_t cp)
{
    for (int i = 0; i < 96; ++i) {
        if (latin2[i] == cp) {
            put_char(t, (uint8_t)(0xa0 + i));
            return;
        }
    }
    static const char latin[] = // U+00C0..U+017F -> base letters (generated from unicodedata)
        "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuytyAaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGg"
        "GgGgHhHhIiIiIiIiIiIiJjKkkLlLlLlLlLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";
    char ch = '?';
    if ((cp >= 0x300 && cp <= 0x36f) || (cp >= 0x200b && cp <= 0x200f) || cp == 0xfe0f || cp == 0xfe0e) return;
    if (cp == 0xa0) ch = ' ';
    else if (cp >= 0xc0 && cp <= 0x17f) ch = latin[cp - 0xc0];
    else if (cp >= 0x2500 && cp <= 0x257f) {
        static const uint16_t horiz[] = {0x2500, 0x2501, 0x2504, 0x2505, 0x2508, 0x2509, 0x254c, 0x254d, 0x2550, 0x2574, 0x2576, 0x2578, 0x257a};
        static const uint16_t vert[] = {0x2502, 0x2503, 0x2506, 0x2507, 0x250a, 0x250b, 0x254e, 0x254f, 0x2551, 0x2575, 0x2577, 0x2579, 0x257b};
        ch = '+';
        for (size_t i = 0; i < sizeof(horiz) / sizeof(horiz[0]); ++i) if (cp == horiz[i]) ch = '-';
        for (size_t i = 0; i < sizeof(vert) / sizeof(vert[0]); ++i) if (cp == vert[i]) ch = '|';
    } else if (cp >= 0x2580 && cp <= 0x259f) ch = '#';
    else if (cp == 0x2026 || cp == 0xb7 || cp == 0x2022 || cp == 0x22ef) ch = '.';
    else if (cp == 0x276f || cp == 0x203a || cp == 0x2192 || cp == 0x25b6 || cp == 0x279c) ch = '>';
    else if (cp == 0x2039 || cp == 0x2190 || cp == 0x25c0) ch = '<';
    else if (cp == 0x2018 || cp == 0x2019) ch = '\'';
    else if (cp == 0x201c || cp == 0x201d) ch = '"';
    else if (cp == 0x2013 || cp == 0x2014) ch = '-';
    else if (cp == 0x2713 || cp == 0x2714) ch = 'v';
    else if (cp == 0x2717 || cp == 0x2718) ch = 'x';
    else if (cp >= 0xe000 && cp <= 0xf8ff) ch = ' '; // Nerd Font icons
    bool wide = (cp >= 0x1100 && cp <= 0x115f) || (cp >= 0x2e80 && cp <= 0xa4cf) || (cp >= 0xac00 && cp <= 0xd7a3) ||
                (cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0xfe30 && cp <= 0xfe4f) || (cp >= 0xff00 && cp <= 0xff60) ||
                (cp >= 0xffe0 && cp <= 0xffe6) || (cp >= 0x1f300 && cp <= 0x1faff) || (cp >= 0x20000 && cp <= 0x3fffd);
    put_char(t, (uint8_t)ch);
    if (wide) put_char(t, ' ');
}

static int p(term_t *t, int i, int def)
{
    return i < t->np && t->param[i] > 0 ? t->param[i] : def;
}

static void add_reply(term_t *t, const char *s)
{
    size_t n = strlen(s);
    if (t->reply_len + n <= sizeof(t->reply)) {
        memcpy(t->reply + t->reply_len, s, n);
        t->reply_len += n;
    }
}

static void erase(term_t *t, int y, int x0, int x1)
{
    blank(t, &t->cell[y][x0], x1 - x0);
    t->dirty[y] = true;
}

static void sgr(term_t *t)
{
    if (!t->np) t->np = 1, t->param[0] = 0;
    for (int i = 0; i < t->np; ++i) {
        int v = t->param[i] < 0 ? 0 : t->param[i];
        if (v == 0) t->fg = DEFAULT_FG, t->bg = DEFAULT_BG, t->attr = 0;
        else if (v == 1) t->attr |= TERM_BOLD;
        else if (v == 4) t->attr |= TERM_UNDERLINE;
        else if (v == 7) t->attr |= TERM_REVERSE;
        else if (v == 22) t->attr &= ~TERM_BOLD;
        else if (v == 24) t->attr &= ~TERM_UNDERLINE;
        else if (v == 27) t->attr &= ~TERM_REVERSE;
        else if (v >= 30 && v <= 37) t->fg = ansi16[v - 30 + (t->attr & TERM_BOLD ? 8 : 0)];
        else if (v == 39) t->fg = DEFAULT_FG;
        else if (v >= 40 && v <= 47) t->bg = ansi16[v - 40];
        else if (v == 49) t->bg = DEFAULT_BG;
        else if (v >= 90 && v <= 97) t->fg = ansi16[v - 90 + 8];
        else if (v >= 100 && v <= 107) t->bg = ansi16[v - 100 + 8];
        else if (v == 38 || v == 48) {
            uint16_t col;
            if (i + 2 < t->np && t->param[i + 1] == 5) {
                col = color256(clampi(t->param[i + 2], 0, 255));
                i += 2;
            } else if (i + 4 < t->np && t->param[i + 1] == 2) {
                col = RGB(clampi(t->param[i + 2], 0, 255), clampi(t->param[i + 3], 0, 255), clampi(t->param[i + 4], 0, 255));
                i += 4;
            } else {
                break;
            }
            if (v == 38) t->fg = col;
            else t->bg = col;
        }
    }
}

static void set_mode(term_t *t, bool on)
{
    for (int i = 0; i < t->np; ++i) {
        int m = t->param[i];
        if (t->priv != '?') continue;
        if (m == 1) t->app_cursor = on;
        else if (m == 7) t->autowrap = on;
        else if (m == 25) {
            t->cursor_on = on;
            if (t->cy >= 0) t->dirty[t->cy] = true;
        } else if (m == 47 || m == 1047 || m == 1049) {
            if (on == t->alt_active) continue;
            if (on) {
                t->alt_save = malloc(sizeof(t->cell));
                if (!t->alt_save) continue; // no memory: the program draws over the main screen
                if (m == 1049) t->alt_cursor.cx = t->cx, t->alt_cursor.cy = t->cy;
                memcpy(t->alt_save, t->cell, sizeof(t->cell));
                for (int y = 0; y < R; ++y) erase(t, y, 0, C);
            } else {
                memcpy(t->cell, t->alt_save, sizeof(t->cell));
                free(t->alt_save);
                t->alt_save = NULL;
                for (int y = 0; y < R; ++y) t->dirty[y] = true;
                if (m == 1049) t->cx = t->alt_cursor.cx, t->cy = t->alt_cursor.cy;
            }
            t->alt_active = on;
        }
    }
}

static void csi(term_t *t, char f)
{
    char buf[32];
    int y;
    if (t->inter) return; // e.g. CSI ... SP q (cursor style)
    switch (f) {
    case 'A': t->cy = clampi(t->cy - p(t, 0, 1), t->cy >= t->top ? t->top : 0, R - 1); break;
    case 'B': case 'e': t->cy = clampi(t->cy + p(t, 0, 1), 0, t->cy <= t->bot ? t->bot : R - 1); break;
    case 'C': case 'a': t->cx = clampi(t->cx + p(t, 0, 1), 0, C - 1); break;
    case 'D': t->cx = clampi(t->cx - p(t, 0, 1), 0, C - 1); break;
    case 'E': t->cy = clampi(t->cy + p(t, 0, 1), 0, R - 1), t->cx = 0; break;
    case 'F': t->cy = clampi(t->cy - p(t, 0, 1), 0, R - 1), t->cx = 0; break;
    case 'G': case '`': t->cx = clampi(p(t, 0, 1) - 1, 0, C - 1); break;
    case 'd': t->cy = clampi(p(t, 0, 1) - 1, 0, R - 1); break;
    case 'H': case 'f':
        t->cy = clampi(p(t, 0, 1) - 1, 0, R - 1);
        t->cx = clampi(p(t, 1, 1) - 1, 0, C - 1);
        break;
    case 'J':
        y = t->np ? t->param[0] : 0;
        if (y == 0) {
            erase(t, t->cy, t->cx, C);
            for (int i = t->cy + 1; i < R; ++i) erase(t, i, 0, C);
        } else if (y == 1) {
            erase(t, t->cy, 0, t->cx + 1);
            for (int i = 0; i < t->cy; ++i) erase(t, i, 0, C);
        } else {
            for (int i = 0; i < R; ++i) erase(t, i, 0, C);
        }
        break;
    case 'K':
        y = t->np ? t->param[0] : 0;
        if (y == 0) erase(t, t->cy, t->cx, C);
        else if (y == 1) erase(t, t->cy, 0, t->cx + 1);
        else erase(t, t->cy, 0, C);
        break;
    case 'X': erase(t, t->cy, t->cx, clampi(t->cx + p(t, 0, 1), 0, C)); break;
    case 'P': {
        int n = clampi(p(t, 0, 1), 0, C - t->cx);
        memmove(&t->cell[t->cy][t->cx], &t->cell[t->cy][t->cx + n], sizeof(term_cell_t) * (C - t->cx - n));
        erase(t, t->cy, C - n, C);
        break;
    }
    case '@': {
        int n = clampi(p(t, 0, 1), 0, C - t->cx);
        memmove(&t->cell[t->cy][t->cx + n], &t->cell[t->cy][t->cx], sizeof(term_cell_t) * (C - t->cx - n));
        erase(t, t->cy, t->cx, t->cx + n);
        break;
    }
    case 'L': if (t->cy >= t->top && t->cy <= t->bot) scroll_down(t, t->cy, t->bot, p(t, 0, 1)); break;
    case 'M': if (t->cy >= t->top && t->cy <= t->bot) scroll_up(t, t->cy, t->bot, p(t, 0, 1)); break;
    case 'S': scroll_up(t, t->top, t->bot, p(t, 0, 1)); break;
    case 'T': scroll_down(t, t->top, t->bot, p(t, 0, 1)); break;
    case 'm': sgr(t); break;
    case 'r':
        t->top = clampi(p(t, 0, 1) - 1, 0, R - 1);
        t->bot = clampi(p(t, 1, R) - 1, 0, R - 1);
        if (t->top >= t->bot) t->top = 0, t->bot = R - 1;
        t->cx = 0, t->cy = 0;
        break;
    case 's': t->saved.cx = t->cx, t->saved.cy = t->cy; break;
    case 'u': t->cx = t->saved.cx, t->cy = t->saved.cy; break;
    case 'h': set_mode(t, true); break;
    case 'l': set_mode(t, false); break;
    case 'n':
        if (t->priv) break;
        if (p(t, 0, 0) == 5) add_reply(t, "\033[0n");
        if (p(t, 0, 0) == 6) {
            snprintf(buf, sizeof(buf), "\033[%d;%dR", t->cy + 1, t->cx + 1);
            add_reply(t, buf);
        }
        break;
    case 'c':
        if (t->priv == '>') add_reply(t, "\033[>0;276;0c");
        else if (!t->priv) add_reply(t, "\033[?1;2c");
        break;
    default: break; // unsupported sequences are ignored
    }
    t->wrap_next = false;
}

static void esc(term_t *t, char ch)
{
    t->state = S_NORMAL;
    switch (ch) {
    case '[': t->state = S_CSI, t->np = 0, t->priv = 0, t->inter = 0, t->param_started = t->after_sep = false; break;
    case ']': case 'P': case '_': case '^': case 'X': t->state = S_STRING; break;
    case '(': case ')': case '*': case '+': t->state = S_CHARSET, t->inter = ch; break;
    case '7':
        t->saved.cx = t->cx, t->saved.cy = t->cy, t->saved.fg = t->fg, t->saved.bg = t->bg;
        t->saved.attr = t->attr, t->saved.graphics = t->graphics;
        break;
    case '8':
        t->cx = t->saved.cx, t->cy = t->saved.cy, t->fg = t->saved.fg, t->bg = t->saved.bg;
        t->attr = t->saved.attr, t->graphics = t->saved.graphics, t->wrap_next = false;
        break;
    case 'D': line_feed(t); break;
    case 'E': t->cx = 0, line_feed(t); break;
    case 'M':
        if (t->cy == t->top) scroll_down(t, t->top, t->bot, 1);
        else if (t->cy > 0) --t->cy;
        break;
    case 'c': reset(t); break;
    default: break; // ESC = / ESC > (keypad modes) and others
    }
}

static void control(term_t *t, uint8_t ch)
{
    switch (ch) {
    case '\b': if (t->cx > 0) --t->cx; t->wrap_next = false; break;
    case '\t': t->cx = clampi((t->cx / 8 + 1) * 8, 0, C - 1); break;
    case '\n': case '\v': case '\f': line_feed(t); t->wrap_next = false; break;
    case '\r': t->cx = 0, t->wrap_next = false; break;
    case 0x0e: case 0x0f: break; // SO/SI: G1 is not used
    case 0x1b: t->state = S_ESC; break;
    default: break;
    }
}

void term_write(term_t *t, const uint8_t *data, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        uint8_t ch = data[i];
        switch (t->state) {
        case S_ESC:
            esc(t, ch);
            continue;
        case S_CHARSET:
            if (t->inter == '(') t->graphics = ch == '0';
            t->state = S_NORMAL;
            continue;
        case S_STRING: // OSC/DCS/APC: skipped until BEL or ESC backslash
            if (ch == 7) t->state = S_NORMAL;
            else if (ch == 0x1b) t->state = S_STRING_ESC;
            continue;
        case S_STRING_ESC:
            t->state = ch == '\\' ? S_NORMAL : S_STRING;
            continue;
        case S_CSI:
            if (ch >= '0' && ch <= '9') {
                if (!t->param_started) {
                    if (t->np < MAXP) t->param[t->np++] = 0;
                    t->param_started = true;
                }
                if (t->np && t->param[t->np - 1] < 100000) t->param[t->np - 1] = t->param[t->np - 1] * 10 + (ch - '0');
            } else if (ch == ';' || ch == ':') {
                if (!t->param_started && t->np < MAXP) t->param[t->np++] = -1; // empty = default
                t->param_started = false;
                t->after_sep = true;
            } else if (ch >= '<' && ch <= '?') {
                t->priv = ch;
            } else if (ch >= ' ' && ch <= '/') {
                t->inter = ch;
            } else if (ch >= '@' && ch <= '~') {
                if (t->after_sep && !t->param_started && t->np < MAXP) t->param[t->np++] = -1;
                t->state = S_NORMAL;
                csi(t, ch);
            } else if (ch < ' ') {
                control(t, ch);
            }
            continue;
        default:
            break;
        }
        if (t->utf8_need) {
            if ((ch & 0xc0) == 0x80) {
                t->cp = t->cp << 6 | (ch & 0x3f);
                if (--t->utf8_need == 0) put_codepoint(t, t->cp);
                continue;
            }
            t->utf8_need = 0;
            put_char(t, '?');
        }
        if (ch < 0x20 || ch == 0x7f) control(t, ch);
        else if (ch < 0x80) put_char(t, ch);
        else if ((ch & 0xe0) == 0xc0) t->cp = ch & 0x1f, t->utf8_need = 1;
        else if ((ch & 0xf0) == 0xe0) t->cp = ch & 0x0f, t->utf8_need = 2;
        else if ((ch & 0xf8) == 0xf0) t->cp = ch & 0x07, t->utf8_need = 3;
        else put_char(t, '?');
    }
}

void term_flush(term_t *t)
{
    int cy = t->cursor_on ? t->cy : -1;
    if (t->drawn_cy != cy || t->drawn_cx != t->cx) {
        if (t->drawn_cy >= 0) t->dirty[t->drawn_cy] = true;
        if (cy >= 0) t->dirty[cy] = true;
    }
    for (int y = 0; y < R; ++y) {
        if (!t->dirty[y]) continue;
        t->dirty[y] = false;
        if (t->draw) t->draw(t->ctx, y, t->cell[y], y == cy ? t->cx : -1);
    }
    t->drawn_cy = cy, t->drawn_cx = t->cx;
}

void term_redraw(term_t *t)
{
    for (int y = 0; y < R; ++y) t->dirty[y] = true;
    term_flush(t);
}

size_t term_reply(term_t *t, uint8_t *out, size_t cap)
{
    size_t n = t->reply_len < cap ? t->reply_len : cap;
    memcpy(out, t->reply, n);
    memmove(t->reply, t->reply + n, t->reply_len - n);
    t->reply_len -= n;
    return n;
}

size_t term_key(term_t *t, int key, uint8_t out[16])
{
    int code = key & KEY_CODE_MASK;
    size_t n = 0;
    if (code == KEY_MODS || (key & (KEY_FN | KEY_OPT))) return 0; // Win combos mean nothing in a terminal
    // xterm modifier parameter: 1 + Shift + 2*Alt + 4*Ctrl
    int mod = 1 + (key & KEY_SHIFT ? 1 : 0) + (key & KEY_ALT ? 2 : 0) + (key & KEY_CTRL ? 4 : 0);
    static const char cursor[] = "ABDCHF"; // up down left right home end (KEY_UP.. order fixed below)
    char seq[16] = "";
    int c = -1;
    switch (code) {
    case KEY_UP: c = 0; break;
    case KEY_DOWN: c = 1; break;
    case KEY_RIGHT: c = 3; break;
    case KEY_LEFT: c = 2; break;
    case KEY_HOME: c = 4; break;
    case KEY_END: c = 5; break;
    default: break;
    }
    if (c >= 0) {
        if (mod > 1) snprintf(seq, sizeof(seq), "\033[1;%d%c", mod, cursor[c]);
        else snprintf(seq, sizeof(seq), t->app_cursor ? "\033O%c" : "\033[%c", cursor[c]);
    } else if (code == KEY_DELETE || code == KEY_INSERT || code == KEY_PGUP || code == KEY_PGDN) {
        int num = code == KEY_INSERT ? 2 : code == KEY_DELETE ? 3 : code == KEY_PGUP ? 5 : 6;
        if (mod > 1) snprintf(seq, sizeof(seq), "\033[%d;%d~", num, mod);
        else snprintf(seq, sizeof(seq), "\033[%d~", num);
    } else if (code >= KEY_F1 && code <= KEY_F12) {
        static const uint8_t fnum[12] = {0, 0, 0, 0, 15, 17, 18, 19, 20, 21, 23, 24};
        int i = code - KEY_F1;
        if (i < 4) {
            if (mod > 1) snprintf(seq, sizeof(seq), "\033[1;%d%c", mod, "PQRS"[i]);
            else snprintf(seq, sizeof(seq), "\033O%c", "PQRS"[i]);
        } else if (mod > 1) {
            snprintf(seq, sizeof(seq), "\033[%d;%d~", fnum[i], mod);
        } else {
            snprintf(seq, sizeof(seq), "\033[%d~", fnum[i]);
        }
    } else if (code == '\t' && (key & KEY_SHIFT)) {
        strcpy(seq, "\033[Z");
    }
    if (seq[0]) {
        size_t k = strlen(seq);
        memcpy(out, seq, k);
        return k;
    }
    if (key & KEY_ALT) out[n++] = 0x1b;
    uint8_t ch;
    if (code == '\n' || code == '\r') ch = '\r';
    else if (code == '\b') ch = 0x7f;
    else if (code == '\t' || code == KEY_ESC) ch = (uint8_t)code;
    else if (code >= 32 && code < 127) ch = (uint8_t)code;
    else return 0; // Print, Pause, locks, Menu: no terminal sequence
    if (key & KEY_CTRL) {
        if (ch >= 'a' && ch <= 'z') ch -= 'a' - 1;
        else if (ch >= '@' && ch <= '_') ch -= '@';
        else if (ch == ' ') ch = 0;
        else if (ch == '/') ch = 0x1f;
    }
    out[n++] = ch;
    return n;
}

void term_row_text(const term_t *t, int row, char *out)
{
    for (int x = 0; x < C; ++x) out[x] = (char)t->cell[row][x].ch;
    out[C] = 0;
}

void term_resize(term_t *t, int cols, int rows)
{
    cols = clampi(cols, 2, MAXC), rows = clampi(rows, 2, MAXR);
    if (t->cy >= rows) { // keep the cursor line visible: drop lines from the top
        int shift = t->cy - rows + 1;
        memmove(t->cell[0], t->cell[shift], sizeof(t->cell[0]) * (MAXR - shift));
        for (int y = MAXR - shift; y < MAXR; ++y) blank(t, t->cell[y], MAXC);
        t->cy -= shift;
    }
    for (int y = 0; y < MAXR; ++y) {
        if (y >= t->rows) blank(t, t->cell[y], MAXC);           // rows that appear are empty
        else if (cols > t->cols) blank(t, &t->cell[y][t->cols], cols - t->cols);
    }
    t->cols = cols, t->rows = rows;
    t->cx = clampi(t->cx, 0, cols - 1);
    t->top = 0, t->bot = rows - 1;
    t->wrap_next = false;
    for (int y = 0; y < MAXR; ++y) t->dirty[y] = true;
    t->drawn_cy = -1;
}

// ISO 8859-2 characters of a row as UTF-8 without trailing spaces.
static void line_utf8(const char *chars, int n, void (*line)(void *ctx, const char *text), void *ctx)
{
    while (n > 0 && (chars[n - 1] == ' ' || (uint8_t)chars[n - 1] == 0xa0)) --n;
    char out[MAXC * 3 + 1];
    size_t o = 0;
    for (int i = 0; i < n; ++i) {
        uint8_t ch = (uint8_t)chars[i];
        uint32_t cp = ch >= 0xa0 ? latin2[ch - 0xa0] : ch >= 32 && ch < 127 ? ch : '?';
        if (cp < 0x80) out[o++] = (char)cp;
        else if (cp < 0x800) out[o++] = (char)(0xc0 | cp >> 6), out[o++] = (char)(0x80 | (cp & 0x3f));
        else out[o++] = (char)(0xe0 | cp >> 12), out[o++] = (char)(0x80 | (cp >> 6 & 0x3f)), out[o++] = (char)(0x80 | (cp & 0x3f));
    }
    out[o] = 0;
    line(ctx, out);
}

void term_dump(const term_t *t, void (*line)(void *ctx, const char *text), void *ctx)
{
    for (int i = 0; i < t->history_count; ++i) {
        int index = (t->history_next - t->history_count + i + TERM_HISTORY) % TERM_HISTORY;
        line_utf8(t->history[index], MAXC, line, ctx);
    }
    int last = -1; // the last row that is not empty
    char row[MAXC];
    for (int y = 0; y < R; ++y) {
        for (int x = 0; x < C; ++x) row[x] = (char)t->cell[y][x].ch;
        for (int x = 0; x < C; ++x)
            if (row[x] != ' ' && (uint8_t)row[x] != 0xa0) last = y;
    }
    for (int y = 0; y <= last; ++y) {
        for (int x = 0; x < C; ++x) row[x] = (char)t->cell[y][x].ch;
        line_utf8(row, C, line, ctx);
    }
}

void term_size(const term_t *t, int *cols, int *rows)
{
    *cols = t->cols, *rows = t->rows;
}
