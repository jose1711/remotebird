// Minimal RFB 3.8 viewer: Raw, Hextile and ZRLE drawn tile by tile straight to
// the 240x135 LCD (no frame buffer) with 1:1 or 2:1 (downscaled) view.
#include "rfb.h"
#include "keycodes.h"
#include "fonts.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

enum { W = RFB_WIDTH, H = RFB_HEIGHT, PAN_X = W / 4, PAN_Y = H / 4 };
// In 2:1 mode a frame marks the part that Fn+Z shows at 1:1 (in LCD pixels).
enum { SEL_W = W / 2, SEL_H = (H + 1) / 2, SEL_STEP_X = SEL_W / 4, SEL_STEP_Y = SEL_H / 4 };
#define SEL_COLOR 0xe0ff /* yellow, big-endian RGB565 */
enum { MAX_SCALE = 4 }; // 1:1, 2:1 and 4:1 (Alt+Tab overview)
enum { IN_CAP = 2048, TILE_PIXELS = 64 * 64, OUT_PIXELS = 64 * 16 }; // out: LCD block, drawn in strips
_Static_assert(MAX_SCALE * 240 * MAX_SCALE <= TILE_PIXELS, "Raw rows share the tile buffer");
enum { FRAME_SHOW_MS = 2500 }; // the 2:1 frame hides after this; Fn shows it again
enum { MAP_W = 64, MAP_H = 36, MAP_SHOW_MS = 1500 }; // minimap in the bottom right corner
enum { FOLLOW_MS = 1500, FOLLOW_MARGIN = 16 };       // follow typing after a key press
#define MOD_KEYS (KEY_CTRL | KEY_ALT | KEY_OPT) // held on the server

typedef struct {
    const rfb_io_t *io;
    bool err, zmode;
    size_t in_pos, in_len;
    unsigned remote_w, remote_h, ox, oy, scale;
    int mods; // Ctrl/Alt state already sent to the server
    bool refresh;
    rfb_inflater_t *z;
    uint32_t z_left;
    size_t zin_pos, zin_len, zout_pos, zout_len;
    // The large buffers are separate allocations (at most 8 KB each): the heap is fragmented
    // while NetBird, TLS and Wi-Fi run, and one big block may not be available.
    uint8_t *in;     // IN_CAP bytes from the socket
    uint8_t zin[1024], zout[1024];
    uint16_t *tile;  // 64 x 64 decoded tile
    uint16_t *rows;  // raw rows of one LCD row (Raw rects): the tile buffer, which Raw does not use
    uint16_t *out;   // OUT_PIXELS: LCD block being drawn (big-endian RGB565)
    int sx, sy; // selection frame origin on the LCD (2:1 mode)
    bool mouse;                // Fn+M: keys move the remote pointer
    unsigned px, py, buttons, accel;
    bool switching;            // Alt+Tab overview active; saved view below
    unsigned saved_scale, saved_ox, saved_oy;
    int saved_sx, saved_sy;
    uint16_t under_t[SEL_W], under_b[SEL_W], under_l[SEL_H], under_r[SEL_H]; // pixels below it
    unsigned mode, bpp;        // colour mode and bytes per pixel on the wire
    bool frame_shown, fn_held, fn_tap; // fn_tap: Fn is down and nothing else was pressed yet
    int64_t label_until; // a status label at the top is repainted from the server then
    int64_t fn_down;     // when Fn was pressed (holding it alone opens the minimap jump)
    bool map_select;     // choosing a jump target on the minimap
    unsigned sel_ox, sel_oy;   // the target view origin while choosing
    bool cross;          // Fn+P: local crosshair at the pointer (servers that do not draw it)
    bool pointer_known;  // px/py were set by mouse mode before
    bool map_shown;
    int64_t map_until;
    int map_x, map_y, map_w, map_h, map_scale;
    uint16_t *map_under;           // MAP_W * MAP_H: picture below the minimap
    int map_vx0, map_vy0, map_vx1, map_vy1; // the view on the minimap
    uint8_t detail[MAP_W * MAP_H]; // edge density per minimap pixel, 255 = not seen yet
    int64_t map_fetched;           // last full-desktop request for the minimap
    int64_t follow_until;      // after typing: watch the whole desktop for the caret
    bool follow_box;
    unsigned fb_x0, fb_y0, fb_x1, fb_y1; // changes outside the view in this update
    int64_t frame_until;
    bool warned;               // the UNENCRYPTED label was shown
    void *shot;                // screenshot in progress (io->shot_begin handle): nothing is drawn meanwhile
    char shot_name[16];
    int64_t shot_start;        // when the current stripe was requested
    unsigned shot_y, shot_rows, shot_got; // the stripe being fetched: first row, height, pixels received
    unsigned shot_pct;
    uint8_t *shot_seen;        // one bit per pixel of the stripe: which have arrived (duplicates are not counted)
    bool mode_pending;         // Fn+C requested a format switch...
    bool mode_answered;        // ...the update answering the forced request arrived...
    bool mode_quiet;           // ...and the line has gone quiet: no update is on its way
    bool held_request;         // a request suppressed while switching (sent afterwards)
    unsigned quiet_polls;
    uint16_t lut[256];         // 8-bit pixel -> big-endian RGB565
} rfb_t;

static unsigned be16(const uint8_t *p) { return ((unsigned)p[0] << 8) | p[1]; }
static uint32_t be32(const uint8_t *p) { return ((uint32_t)be16(p) << 16) | be16(p + 2); }
static uint16_t swap16(uint16_t v) { return (uint16_t)((v << 8) | (v >> 8)); }
static unsigned min_u(unsigned a, unsigned b) { return a < b ? a : b; }

// ---- input ---------------------------------------------------------------

static bool sock_read(rfb_t *r, void *p, size_t n)
{
    uint8_t *d = p;
    while (n && !r->err) {
        if (r->in_pos == r->in_len) {
            r->in_pos = r->in_len = 0;
            int got = r->io->recv(r->io->ctx, r->in, IN_CAP, 10000);
            if (got <= 0) r->err = true;
            else r->in_len = got;
            continue;
        }
        size_t c = r->in_len - r->in_pos < n ? r->in_len - r->in_pos : n;
        memcpy(d, r->in + r->in_pos, c);
        r->in_pos += c;
        d += c;
        n -= c;
    }
    return !r->err;
}

// Produces more decompressed output; false at the end of the rectangle's data.
static bool z_step(rfb_t *r)
{
    for (;;) {
        size_t isz = r->zin_len - r->zin_pos, osz = sizeof(r->zout);
        if (!rfb_inflate(r->z, r->zin + r->zin_pos, &isz, r->zout, &osz)) return false;
        r->zin_pos += isz;
        r->zout_pos = 0;
        r->zout_len = osz;
        if (osz) return true;
        if (r->zin_pos == r->zin_len) {
            if (!r->z_left) return false;
            size_t c = r->z_left < sizeof(r->zin) ? r->z_left : sizeof(r->zin);
            if (!sock_read(r, r->zin, c)) return false;
            r->z_left -= c;
            r->zin_pos = 0;
            r->zin_len = c;
        } else if (!isz) {
            return false;
        }
    }
}

static bool z_read(rfb_t *r, uint8_t *d, size_t n)
{
    while (n && !r->err) {
        if (r->zout_pos == r->zout_len) {
            if (!z_step(r)) r->err = true;
            continue;
        }
        size_t c = r->zout_len - r->zout_pos < n ? r->zout_len - r->zout_pos : n;
        memcpy(d, r->zout + r->zout_pos, c);
        r->zout_pos += c;
        d += c;
        n -= c;
    }
    return !r->err;
}

static bool get(rfb_t *r, void *p, size_t n)
{
    return r->zmode ? z_read(r, p, n) : sock_read(r, p, n);
}

static unsigned rd8(rfb_t *r) { uint8_t b = 0; get(r, &b, 1); return b; }
static unsigned rd16(rfb_t *r) { uint8_t b[2] = {0}; get(r, b, 2); return be16(b); }
static uint32_t rd32(rfb_t *r) { uint8_t b[4] = {0}; get(r, b, 4); return be32(b); }
// Reads n pixels in the wire format and stores them as big-endian RGB565.
static void get_pixels(rfb_t *r, uint16_t *dst, size_t n)
{
    if (r->bpp == 2) {
        get(r, dst, 2 * n);
        return;
    }
    uint8_t *raw = (uint8_t *)dst;
    get(r, raw, n);
    for (size_t i = n; i-- > 0;) dst[i] = r->lut[raw[i]]; // expand in place, back to front
}

static uint16_t rdpix(rfb_t *r)
{
    uint16_t v = 0;
    get_pixels(r, &v, 1);
    return v;
}

static bool skip(rfb_t *r, uint32_t n)
{
    uint8_t buf[64];
    while (n && !r->err) {
        size_t c = n < sizeof(buf) ? n : sizeof(buf);
        get(r, buf, c);
        n -= c;
    }
    return !r->err;
}

static bool send_msg(rfb_t *r, const void *p, size_t n)
{
    if (!r->err && !r->io->send(r->io->ctx, p, n)) r->err = true;
    return !r->err;
}

// ---- frame buffer --------------------------------------------------------

// Pixel of the LCD that lies below the selection frame, or NULL.
static uint16_t *under(rfb_t *r, int x, int y)
{
    int x0 = r->sx, y0 = r->sy, x1 = x0 + SEL_W - 1, y1 = y0 + SEL_H - 1;
    if (x < x0 || x > x1 || y < y0 || y > y1) return NULL;
    if (y == y0) return &r->under_t[x - x0];
    if (y == y1) return &r->under_b[x - x0];
    if (x == x0) return &r->under_l[y - y0];
    if (x == x1) return &r->under_r[y - y0];
    return NULL;
}

// Crosshair at the pointer (LCD coordinates), or false when it is not shown.
enum { CROSS_R = 4 };
static bool cross_pos(const rfb_t *r, int *cx, int *cy)
{
    if (!r->cross || !r->mouse || r->px < r->ox || r->py < r->oy) return false;
    *cx = (int)(r->px - r->ox) / (int)r->scale, *cy = (int)(r->py - r->oy) / (int)r->scale;
    return *cx < W && *cy < H;
}

static bool cross_pixel(const rfb_t *r, int x, int y)
{
    int cx, cy;
    if (!cross_pos(r, &cx, &cy)) return false;
    int dx = x - cx, dy = y - cy;
    return (dx == 0 && dy >= -CROSS_R && dy <= CROSS_R && dy) || (dy == 0 && dx >= -CROSS_R && dx <= CROSS_R && dx);
}

// Minimap pixel (big-endian): flat areas dark, detail (text, icons) bright, unknown dark blue,
// the view as a yellow outline, a jump target (held Fn) in cyan.
static uint16_t map_pixel(const rfb_t *r, int x, int y)
{
    int mw = r->map_w, mh = r->map_h;
    uint16_t c;
    bool in_view = x >= r->map_vx0 && x <= r->map_vx1 && y >= r->map_vy0 && y <= r->map_vy1;
    if (r->map_select) {
        int s = r->map_scale, x0 = r->sel_ox / s, y0 = r->sel_oy / s;
        int x1 = (int)(r->sel_ox + W * r->scale) / s - 1, y1 = (int)(r->sel_oy + H * r->scale) / s - 1;
        if (x >= x0 && x <= x1 && y >= y0 && y <= y1 && (x == x0 || x == x1 || y == y0 || y == y1))
            return swap16(0x07ff);
    }
    if (in_view && (x == r->map_vx0 || x == r->map_vx1 || y == r->map_vy0 || y == r->map_vy1)) {
        c = 0xffe0;
    } else if (x == 0 || y == 0 || x == mw - 1 || y == mh - 1) {
        c = 0x4208;
    } else {
        unsigned d = r->detail[y * mw + x];
        if (d == 255) {
            c = 0x0005;
        } else {
            unsigned g = d * 4 > 254 ? 254 : d * 4; // 25 % edge pixels = full brightness
            g = 24 + g * 231 / 254;
            c = (uint16_t)(((g >> 3) << 11) | ((g >> 2) << 5) | (g >> 3));
        }
    }
    return swap16(c);
}

static void draw(rfb_t *r, unsigned x, unsigned y, unsigned w, unsigned h)
{
    bool frame = r->scale == 2;
    bool map = (int)x < r->map_x + r->map_w && (int)(x + w) > r->map_x && (int)y < r->map_y + r->map_h &&
               (int)(y + h) > r->map_y;
    int ccx, ccy;
    if (cross_pos(r, &ccx, &ccy) && ccx + CROSS_R >= (int)x && ccx - CROSS_R < (int)(x + w) && ccy + CROSS_R >= (int)y &&
        ccy - CROSS_R < (int)(y + h)) {
        for (unsigned j = 0; j < h; ++j)
            for (unsigned i = 0; i < w; ++i)
                if (cross_pixel(r, x + i, y + j)) r->out[j * w + i] = swap16(0xf81f); // magenta
    }
    if (frame || map) { // overlays stay on top; remember what they cover (also while hidden)
        for (unsigned j = 0; j < h; ++j) {
            for (unsigned i = 0; i < w; ++i) {
                uint16_t *px = &r->out[j * w + i], orig = *px;
                uint16_t *u = frame ? under(r, x + i, y + j) : NULL;
                if (u) {
                    *u = orig;
                    if (r->frame_shown) *px = SEL_COLOR;
                }
                int mx = (int)(x + i) - r->map_x, my = (int)(y + j) - r->map_y;
                if (map && mx >= 0 && mx < r->map_w && my >= 0 && my < r->map_h) {
                    r->map_under[my * r->map_w + mx] = orig;
                    if (r->map_shown) *px = map_pixel(r, mx, my);
                }
            }
        }
    }
    r->io->draw(r->io->ctx, x, y, w, h, r->out);
}

static void paint_map(rfb_t *r, const uint16_t *pixels)
{
    if (r->map_w > 0) r->io->draw(r->io->ctx, r->map_x, r->map_y, r->map_w, r->map_h, pixels);
}

// Paints the minimap itself, in strips through the output buffer.
static void paint_map_image(rfb_t *r)
{
    int mw = r->map_w, rows = OUT_PIXELS / (mw ? mw : 1);
    for (int y0 = 0; mw && y0 < r->map_h; y0 += rows) {
        int n = r->map_h - y0 < rows ? r->map_h - y0 : rows;
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < mw; ++x) r->out[y * mw + x] = map_pixel(r, x, y0 + y);
        r->io->draw(r->io->ctx, r->map_x, r->map_y + y0, mw, n, r->out);
    }
}

// Paints the frame (show) or the remembered pixels below it, bypassing draw().
static void paint_frame(rfb_t *r, bool show)
{
    const struct { int x, y, w, h; const uint16_t *src; } side[] = {
        {r->sx, r->sy, SEL_W, 1, r->under_t},
        {r->sx, r->sy + SEL_H - 1, SEL_W, 1, r->under_b},
        {r->sx, r->sy + 1, 1, SEL_H - 2, r->under_l + 1},
        {r->sx + SEL_W - 1, r->sy + 1, 1, SEL_H - 2, r->under_r + 1},
    };
    for (unsigned i = 0; i < 4; ++i) {
        unsigned n = side[i].w * side[i].h;
        for (unsigned k = 0; k < n; ++k) r->out[k] = show ? SEL_COLOR : side[i].src[k];
        r->io->draw(r->io->ctx, side[i].x, side[i].y, side[i].w, side[i].h, r->out);
    }
    if (r->map_shown) paint_map_image(r); // the minimap stays on top
}

static void clear_screen(rfb_t *r)
{
    unsigned rows = OUT_PIXELS / W;
    for (unsigned y = 0; y < H; y += rows) {
        memset(r->out, 0, OUT_PIXELS * 2); // draw() may have put overlays into it
        draw(r, 0, y, W, min_u(rows, H - y));
    }
}

static unsigned view_w(const rfb_t *r) { return W * r->scale; }
static unsigned view_h(const rfb_t *r) { return H * r->scale; }

// Clips a remote rectangle to the viewport; false when nothing is visible.
static bool clip(const rfb_t *r, unsigned *x, unsigned *y, unsigned *w, unsigned *h)
{
    unsigned x0 = *x > r->ox ? *x : r->ox, y0 = *y > r->oy ? *y : r->oy;
    unsigned x1 = min_u(*x + *w, r->ox + view_w(r)), y1 = min_u(*y + *h, r->oy + view_h(r));
    if (x0 >= x1 || y0 >= y1) return false;
    *x = x0, *y = y0, *w = x1 - x0, *h = y1 - y0;
    return true;
}

// 2:1 with subpixel positioning: each colour stripe of an LCD pixel samples the source at its
// own position along the stripe direction (centres at 1/3, 1, 5/3 source pixels, one source pixel
// wide), across it both source pixels are averaged. Sharper text, slight colour fringes.
static void subpixel_cells(rfb_t *r, unsigned sp, const uint16_t *pix, unsigned stride, unsigned fx, unsigned fy,
                           unsigned cw, unsigned ch, unsigned c0, unsigned c1, unsigned r0, unsigned r1)
{
    static const uint8_t weight[3][4] = {{1, 5, 0, 0}, {0, 3, 3, 0}, {0, 0, 5, 1}}; // taps -1..2, sum 6
    bool vertical = sp == RFB_SUBPIX_V_RGB || sp == RFB_SUBPIX_V_BGR;
    bool bgr = sp == RFB_SUBPIX_V_BGR || sp == RFB_SUBPIX_H_BGR;
    unsigned ow = c1 - c0 + 1;
    for (unsigned row = r0; row <= r1; ++row) {
        for (unsigned col = c0; col <= c1; ++col) {
            unsigned value[3]; // R, G, B
            for (int k = 0; k < 3; ++k) {
                int channel = bgr ? 2 - k : k;
                unsigned sum = 0;
                for (int t = 0; t < 4; ++t) {
                    if (!weight[k][t]) continue;
                    for (int u = 0; u < 2; ++u) {
                        int along = (int)(vertical ? row : col) * 2 + t - 1, across = (int)(vertical ? col : row) * 2 + u;
                        int xx = vertical ? across : along, yy = vertical ? along : across;
                        xx = xx < (int)fx ? (int)fx : xx > (int)(fx + cw - 1) ? (int)(fx + cw - 1) : xx; // stay in the block
                        yy = yy < (int)fy ? (int)fy : yy > (int)(fy + ch - 1) ? (int)(fy + ch - 1) : yy;
                        uint16_t v = swap16(pix[(yy - fy) * stride + (xx - fx)]);
                        unsigned c = channel == 0 ? v >> 11 : channel == 1 ? (v >> 5) & 63 : v & 31;
                        sum += weight[k][t] * c;
                    }
                }
                value[channel] = sum / 12;
            }
            r->out[(row - r0) * ow + col - c0] = swap16((uint16_t)((value[0] << 11) | (value[1] << 5) | value[2]));
        }
    }
}

// Draws remote pixels (row stride in pixels) on the LCD. When downscaled every LCD
// pixel is the average of the covered part of its scale x scale cell.
static void blit(rfb_t *r, unsigned x, unsigned y, unsigned w, unsigned h, const uint16_t *pix, unsigned stride)
{
    unsigned cx = x, cy = y, cw = w, ch = h;
    if (!clip(r, &cx, &cy, &cw, &ch)) return;
    pix += (cy - y) * stride + (cx - x);
    unsigned fx = cx - r->ox, fy = cy - r->oy;
    if (r->scale == 1) {
        unsigned rows = OUT_PIXELS / cw; // in strips through the output buffer
        for (unsigned j0 = 0; j0 < ch; j0 += rows) {
            unsigned n = min_u(rows, ch - j0);
            for (unsigned j = 0; j < n; ++j) memcpy(&r->out[j * cw], pix + (j0 + j) * stride, cw * 2);
            draw(r, fx, fy + j0, cw, n);
        }
        return;
    }
    unsigned sc = r->scale;
    unsigned c0 = fx / sc, c1 = (fx + cw - 1) / sc, r0 = fy / sc, r1 = (fy + ch - 1) / sc;
    unsigned ow = c1 - c0 + 1;
    unsigned sp = r->io->subpixel ? *r->io->subpixel : RFB_SUBPIX_OFF;
    unsigned strip = OUT_PIXELS / ow; // LCD rows per pass through the output buffer
    if (r1 - r0 + 1 > strip) {
        unsigned last = r1;
        for (unsigned s0 = r0; s0 <= last; s0 += strip) {
            unsigned s1 = min_u(s0 + strip - 1, last);
            // the source rows of LCD rows s0..s1 (clipped to the block)
            unsigned ya = s0 * sc > fy ? s0 * sc : fy, yb = min_u((s1 + 1) * sc, fy + ch);
            blit(r, cx, r->oy + ya, cw, yb - ya, pix + (ya - fy) * stride, stride);
        }
        return;
    }
    if (sc == 2 && sp != RFB_SUBPIX_OFF && sp < RFB_SUBPIX_COUNT) {
        subpixel_cells(r, sp, pix, stride, fx, fy, cw, ch, c0, c1, r0, r1);
        draw(r, c0, r0, ow, r1 - r0 + 1);
        return;
    }
    for (unsigned row = r0; row <= r1; ++row) {
        unsigned ya = row * sc > fy ? row * sc : fy, yb = min_u(row * sc + sc, fy + ch);
        for (unsigned col = c0; col <= c1; ++col) {
            unsigned xa = col * sc > fx ? col * sc : fx, xb = min_u(col * sc + sc, fx + cw);
            unsigned sr = 0, sg = 0, sb = 0, n = 0;
            for (unsigned yy = ya; yy < yb; ++yy) {
                for (unsigned xx = xa; xx < xb; ++xx, ++n) {
                    uint16_t v = swap16(pix[(yy - fy) * stride + (xx - fx)]);
                    sr += v >> 11, sg += (v >> 5) & 63, sb += v & 31;
                }
            }
            r->out[(row - r0) * ow + col - c0] = swap16((uint16_t)(((sr / n) << 11) | ((sg / n) << 5) | (sb / n)));
        }
    }
    draw(r, c0, r0, ow, r1 - r0 + 1);
}

static void tile_fill(uint16_t *tile, unsigned tw, unsigned th, unsigned x, unsigned y, unsigned w, unsigned h, uint16_t px)
{
    unsigned x1 = min_u(x + w, tw), y1 = min_u(y + h, th);
    for (unsigned j = y; j < y1; ++j)
        for (unsigned i = x; i < x1; ++i) tile[j * tw + i] = px;
}

static void show_label(rfb_t *r, const char *text);
static int64_t now_ms(rfb_t *r);
static bool request(rfb_t *r, bool incremental, unsigned x, unsigned y, unsigned w, unsigned h);

unsigned rfb_shot_rows(unsigned width)
{
    unsigned stride = (width * 2 + 3) & ~3u, rows = stride ? RFB_SHOT_BUFFER / stride : 0;
    return rows > 16 ? 16 : rows;
}

// Ends the screenshot; a finished picture shows its name, a failed one is deleted by shot_end.
static void shot_finish(rfb_t *r, bool ok)
{
    if (!r->shot) return;
    r->io->shot_end(r->io->ctx, r->shot, ok);
    r->shot = NULL;
    free(r->shot_seen);
    r->shot_seen = NULL;
    r->refresh = true; // the LCD was not updated meanwhile
    char text[24];
    snprintf(text, sizeof(text), "Saved %s", r->shot_name);
    show_label(r, ok ? text : "Screenshot failed");
}

// Notes the pixels of a block of the stripe as received; shot_got counts each pixel once, even when the
// server sends it more than once (overlapping updates).
static void shot_mark(rfb_t *r, unsigned x, unsigned y, unsigned w, unsigned h)
{
    for (unsigned j = 0; j < h; ++j) {
        size_t bit = (size_t)(y + j - r->shot_y) * r->remote_w + x;
        for (unsigned i = 0; i < w; ++i, ++bit) {
            if (r->shot_seen[bit >> 3] & (1u << (bit & 7))) continue;
            r->shot_seen[bit >> 3] |= (uint8_t)(1u << (bit & 7));
            ++r->shot_got;
        }
    }
}

// A decoded block: into the screenshot file while one is made, else onto the LCD (if visible).
static void emit_tile(rfb_t *r, unsigned x, unsigned y, unsigned w, unsigned h, const uint16_t *pix, unsigned stride)
{
    if (r->shot) {
        // only what lies in the stripe that was asked for (other updates may arrive meanwhile)
        unsigned y1 = r->shot_y + min_u(r->shot_rows, r->remote_h - r->shot_y);
        unsigned cy = y > r->shot_y ? y : r->shot_y, ce = min_u(y + h, y1);
        if (cy >= ce || x >= r->remote_w) return;
        unsigned cw = min_u(w, r->remote_w - x);
        if (!r->io->shot_pixels(r->io->ctx, r->shot, x, cy, cw, ce - cy, pix + (size_t)(cy - y) * stride, stride))
            shot_finish(r, false);
        else
            shot_mark(r, x, cy, cw, ce - cy);
    } else {
        unsigned cx = x, cy = y, cw = w, ch = h;
        if (clip(r, &cx, &cy, &cw, &ch)) blit(r, x, y, w, h, pix, stride);
    }
}

// Raw rectangle for a screenshot: rows in chunks that fit the row buffer.
static void raw_shot(rfb_t *r, unsigned x, unsigned y, unsigned w, unsigned h)
{
    unsigned chunk = W * MAX_SCALE;
    for (unsigned j = 0; j < h && !r->err; ++j) {
        for (unsigned off = 0; off < w && !r->err; off += chunk) {
            unsigned n = min_u(chunk, w - off);
            get_pixels(r, r->rows, n);
            if (!r->err) emit_tile(r, x + off, y + j, n, 1, r->rows, n);
        }
    }
}

// After an update: when the stripe is complete the next one is requested; the last one ends the screenshot.
static void shot_advance(rfb_t *r)
{
    unsigned rows = min_u(r->shot_rows, r->remote_h - r->shot_y);
    if (r->shot_got < r->remote_w * rows) return; // the rest of the stripe is still on its way
    // an empty block tells the writer that the stripe is complete
    if (!r->io->shot_pixels(r->io->ctx, r->shot, 0, r->shot_y, 0, 0, NULL, 0)) {
        shot_finish(r, false);
        return;
    }
    r->shot_y += rows;
    r->shot_got = 0;
    memset(r->shot_seen, 0, RFB_SHOT_BUFFER / 16);
    r->shot_start = now_ms(r);
    if (r->shot_y >= r->remote_h) {
        shot_finish(r, true);
        return;
    }
    unsigned pct = r->shot_y * 100 / r->remote_h;
    if (pct / 10 != r->shot_pct / 10) {
        char text[24];
        snprintf(text, sizeof(text), "Saving %u%%", pct);
        show_label(r, text);
    }
    r->shot_pct = pct;
    if (!request(r, false, 0, r->shot_y, r->remote_w, min_u(r->shot_rows, r->remote_h - r->shot_y))) r->err = true;
}

static void raw_rect(rfb_t *r, unsigned x, unsigned y, unsigned w, unsigned h)
{
    if (r->shot) {
        raw_shot(r, x, y, w, h);
        return;
    }
    // Only the visible columns are kept; `scale` rows form one LCD row.
    unsigned cx = x > r->ox ? x : r->ox, cend = min_u(x + w, r->ox + view_w(r));
    bool cols = cx < cend;
    unsigned cw = cols ? cend - cx : 0;
    unsigned pending = 0, first = 0;
    for (unsigned j = 0; j < h && !r->err; ++j) {
        unsigned yy = y + j;
        bool visible = cols && yy >= r->oy && yy < r->oy + view_h(r);
        if (!visible) {
            skip(r, r->bpp * w);
            continue;
        }
        if (!pending) first = yy;
        skip(r, r->bpp * (cx - x));
        get_pixels(r, r->rows + pending * (W * MAX_SCALE), cw);
        skip(r, r->bpp * (x + w - cx - cw));
        ++pending;
        bool cell_done = (yy - r->oy) % r->scale == r->scale - 1 || j + 1 == h;
        if (cell_done) {
            blit(r, cx, first, cw, pending, r->rows, W * MAX_SCALE);
            pending = 0;
        }
    }
}

static void copy_rect(rfb_t *r)
{
    // Not advertised (no frame buffer to copy from); fetch real pixels instead.
    rd16(r), rd16(r);
    r->refresh = true;
}

// Updates the minimap's detail map from a decoded tile (also outside the view): the share of
// pixels with a strong brightness step to the right or below. Text and icons score high,
// large flat areas score zero.
static void analyze_tile(rfb_t *r, const uint16_t *tile, unsigned x, unsigned y, unsigned w, unsigned h)
{
    int s = r->map_scale;
    if (!r->map_w || s < 1) return;
    for (unsigned cy = y / s; cy <= (y + h - 1) / s && (int)cy < r->map_h; ++cy) {
        for (unsigned cx = x / s; cx <= (x + w - 1) / s && (int)cx < r->map_w; ++cx) {
            unsigned xa = cx * s > x ? cx * s - x : 0, xb = min_u((cx + 1) * s - x, w);
            unsigned ya = cy * s > y ? cy * s - y : 0, yb = min_u((cy + 1) * s - y, h);
            unsigned edges = 0, total = 0;
            for (unsigned j = ya; j < yb; ++j) {
                for (unsigned i = xa; i < xb; ++i, ++total) {
                    uint16_t v = swap16(tile[j * w + i]);
                    int l = ((v >> 11) << 1) + ((v >> 5) & 63) + (v & 31);
                    if (i + 1 < w) {
                        uint16_t n = swap16(tile[j * w + i + 1]);
                        int d = l - (((n >> 11) << 1) + ((n >> 5) & 63) + (n & 31));
                        if (d > 12 || d < -12) { ++edges; continue; }
                    }
                    if (j + 1 < h) {
                        uint16_t n = swap16(tile[(j + 1) * w + i]);
                        int d = l - (((n >> 11) << 1) + ((n >> 5) & 63) + (n & 31));
                        if (d > 12 || d < -12) ++edges;
                    }
                }
            }
            if (!total) continue;
            unsigned density = min_u(edges * 254 / total, 254);
            uint8_t *cell = &r->detail[cy * r->map_w + cx];
            // a mostly covered cell takes the new value, a small piece can only add detail
            if (total * 2 >= (unsigned)(s * s) || *cell == 255) *cell = density;
            else if (density > *cell) *cell = density;
        }
    }
}

static void hextile_rect(rfb_t *r, unsigned x, unsigned y, unsigned w, unsigned h)
{
    uint16_t bg = 0, fg = 0;
    for (unsigned ty = y; ty < y + h && !r->err; ty += 16) {
        for (unsigned tx = x; tx < x + w && !r->err; tx += 16) {
            unsigned tw = min_u(16, x + w - tx), th = min_u(16, y + h - ty);
            unsigned sub = rd8(r);
            if (sub & 1) {
                get_pixels(r, r->tile, tw * th);
            } else {
                if (sub & 2) bg = rdpix(r);
                tile_fill(r->tile, tw, th, 0, 0, tw, th, bg);
                if (sub & 4) fg = rdpix(r);
                if (sub & 8) {
                    for (unsigned n = rd8(r); n && !r->err; --n) {
                        uint16_t px = sub & 16 ? rdpix(r) : fg;
                        unsigned xy = rd8(r), wh = rd8(r);
                        tile_fill(r->tile, tw, th, xy >> 4, xy & 15, (wh >> 4) + 1, (wh & 15) + 1, px);
                    }
                }
            }
            if (!r->err) analyze_tile(r, r->tile, tx, ty, tw, th);
            if (!r->err) emit_tile(r, tx, ty, tw, th, r->tile, tw);
        }
    }
}

static unsigned run_length(rfb_t *r)
{
    unsigned len = 1, b;
    do {
        b = rd8(r);
        len += b;
    } while (b == 255 && !r->err && len < 0x10000);
    return len;
}

static void zrle_tile(rfb_t *r, unsigned tw, unsigned th)
{
    uint16_t palette[128];
    uint16_t *tile = r->tile;
    unsigned total = tw * th, pos = 0, sub = rd8(r);
    if (sub == 0) {
        get_pixels(r, tile, total);
    } else if (sub == 1) {
        tile_fill(tile, tw, th, 0, 0, tw, th, rdpix(r));
    } else if (sub <= 16) {
        get_pixels(r, palette, sub);
        unsigned bits = sub == 2 ? 1 : sub <= 4 ? 2 : 4, mask = (1u << bits) - 1;
        for (unsigned j = 0; j < th && !r->err; ++j) {
            uint8_t packed[32];
            get(r, packed, (tw * bits + 7) / 8);
            for (unsigned i = 0; i < tw; ++i) {
                unsigned bit = i * bits;
                unsigned idx = (packed[bit / 8] >> (8 - bits - bit % 8)) & mask;
                tile[j * tw + i] = palette[idx < sub ? idx : 0];
            }
        }
    } else if (sub == 128 || sub >= 130) {
        unsigned n = sub - 128;
        if (n) get_pixels(r, palette, n);
        while (pos < total && !r->err) {
            uint16_t px;
            unsigned len = 1;
            if (!n) {
                px = rdpix(r);
                len = run_length(r);
            } else {
                unsigned b = rd8(r);
                if ((b & 127) >= n) break;
                px = palette[b & 127];
                if (b & 128) len = run_length(r);
            }
            if (len > total - pos) break;
            while (len--) tile[pos++] = px;
        }
        if (pos != total) r->err = true;
    } else {
        r->err = true;
    }
}

static void zrle_drain(rfb_t *r)
{
    if (r->zout_pos != r->zout_len) r->err = true;
    while (!r->err) {
        size_t isz = r->zin_len - r->zin_pos, osz = sizeof(r->zout);
        if (!rfb_inflate(r->z, r->zin + r->zin_pos, &isz, r->zout, &osz) || osz) {
            r->err = true;
            break;
        }
        r->zin_pos += isz;
        if (r->zin_pos == r->zin_len) {
            if (!r->z_left) break;
            size_t c = r->z_left < sizeof(r->zin) ? r->z_left : sizeof(r->zin);
            if (!sock_read(r, r->zin, c)) break;
            r->z_left -= c;
            r->zin_pos = 0;
            r->zin_len = c;
        } else if (!isz) {
            r->err = true;
        }
    }
    r->zout_pos = r->zout_len = 0;
}

static void zrle_rect(rfb_t *r, unsigned x, unsigned y, unsigned w, unsigned h)
{
    r->z_left = rd32(r);
    if (r->err) return;
    r->zin_pos = r->zin_len = 0;
    r->zmode = true;
    for (unsigned ty = y; ty < y + h && !r->err; ty += 64) {
        for (unsigned tx = x; tx < x + w && !r->err; tx += 64) {
            unsigned tw = min_u(64, x + w - tx), th = min_u(64, y + h - ty);
            zrle_tile(r, tw, th);
            if (!r->err) analyze_tile(r, r->tile, tx, ty, tw, th);
            if (!r->err) emit_tile(r, tx, ty, tw, th, r->tile, tw);
        }
    }
    r->zmode = false;
    zrle_drain(r);
}

// ---- client messages -----------------------------------------------------

static bool set_encodings(rfb_t *r)
{
    int32_t list[6];
    unsigned n = 0;
    if (r->z) list[n++] = 16;                                         // ZRLE
    if (r->io->encodings & RFB_ENC_HEXTILE) list[n++] = 5;            // Hextile
    list[n++] = 0;                                                    // Raw
    list[n++] = -223;                                                 // DesktopSize
    uint8_t msg[4 + 4 * 6] = {2, 0, 0, (uint8_t)n};
    for (unsigned i = 0; i < n; ++i) {
        uint32_t v = (uint32_t)list[i];
        msg[4 + 4 * i] = v >> 24, msg[5 + 4 * i] = v >> 16, msg[6 + 4 * i] = v >> 8, msg[7 + 4 * i] = v;
    }
    return send_msg(r, msg, 4 + 4 * n);
}

static bool request(rfb_t *r, bool incremental, unsigned x, unsigned y, unsigned w, unsigned h)
{
    if (x >= r->remote_w || y >= r->remote_h || !w || !h) return true;
    if (r->mode_pending) { // no new update may start in the old pixel format: ask later
        r->held_request = true;
        return true;
    }
    w = min_u(w, r->remote_w - x);
    h = min_u(h, r->remote_h - y);
    uint8_t msg[10] = {3, incremental, x >> 8, x, y >> 8, y, w >> 8, w, h >> 8, h};
    return send_msg(r, msg, sizeof(msg));
}

static bool request_view(rfb_t *r, bool incremental)
{
    return request(r, incremental, r->ox, r->oy, W * r->scale, H * r->scale);
}

static unsigned max_origin(unsigned remote, unsigned view, unsigned scale)
{
    unsigned m = remote > view ? remote - view : 0;
    return m & ~(scale - 1);
}

static void show_map(rfb_t *r);

static bool pan(rfb_t *r, int dx, int dy)
{
    r->follow_until = 0, r->follow_box = false; // a manual move wins over following the caret
    unsigned s = r->scale;
    int nx = (int)r->ox + dx * (int)s, ny = (int)r->oy + dy * (int)s;
    int mx = max_origin(r->remote_w, W * s, s), my = max_origin(r->remote_h, H * s, s);
    nx = nx < 0 ? 0 : nx > mx ? mx : nx;
    ny = ny < 0 ? 0 : ny > my ? my : ny;
    if ((unsigned)nx == r->ox && (unsigned)ny == r->oy) return true;
    r->ox = nx, r->oy = ny;
    show_map(r);
    return request_view(r, false);
}

static int clamp_i(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// Keeps the frame inside the LCD and inside the remote desktop.
static void clamp_sel(rfb_t *r)
{
    int max_x = ((int)r->remote_w - (int)r->ox) / 2 - SEL_W, max_y = ((int)r->remote_h - (int)r->oy) / 2 - SEL_H;
    r->sx = clamp_i(r->sx, 0, clamp_i(max_x, 0, W - SEL_W));
    r->sy = clamp_i(r->sy, 0, clamp_i(max_y, 0, H - SEL_H));
}

static bool request_sel(rfb_t *r)
{
    return request(r, false, r->ox + 2 * r->sx, r->oy + 2 * r->sy, 2 * SEL_W, 2 * SEL_H);
}

static int64_t now_ms(rfb_t *r)
{
    return r->io->now_ms ? r->io->now_ms(r->io->ctx) : 0;
}

// Shows the 2:1 frame (again) and restarts its hide timer.
static void show_frame(rfb_t *r)
{
    r->frame_until = now_ms(r) + FRAME_SHOW_MS;
    if (r->scale == 2 && !r->frame_shown) {
        r->frame_shown = true;
        paint_frame(r, true);
    }
}

static void hide_frame_when_due(rfb_t *r)
{
    if (r->scale != 2 || !r->frame_shown || r->fn_held || !r->io->now_ms) return;
    if (now_ms(r) < r->frame_until) return;
    paint_frame(r, false);
    r->frame_shown = false;
}

// Minimap size for the desktop: at most MAP_W x MAP_H, bottom right corner.
static void map_layout(rfb_t *r)
{
    unsigned sx = (r->remote_w + MAP_W - 1) / MAP_W, sy = (r->remote_h + MAP_H - 1) / MAP_H;
    r->map_scale = sx > sy ? sx : sy;
    if (r->map_scale < 1) r->map_scale = 1;
    r->map_w = r->remote_w / r->map_scale, r->map_h = r->remote_h / r->map_scale;
    if (r->map_w < 4 || r->map_h < 4) r->map_w = r->map_h = 0;
    r->map_x = W - r->map_w - 2, r->map_y = H - r->map_h - 2;
    r->map_shown = false;
    memset(r->detail, 255, sizeof(r->detail));
}

// Shows where the view is on the whole desktop for a moment (needs the clock).
static void show_map(rfb_t *r)
{
    if (!r->io->now_ms || !r->map_w) return;
    int s = r->map_scale;
    r->map_vx0 = r->ox / s, r->map_vy0 = r->oy / s;
    r->map_vx1 = (int)(r->ox + view_w(r)) / s - 1, r->map_vy1 = (int)(r->oy + view_h(r)) / s - 1;
    if (r->map_vx1 >= r->map_w) r->map_vx1 = r->map_w - 1;
    if (r->map_vy1 >= r->map_h) r->map_vy1 = r->map_h - 1;
    r->map_shown = true;
    r->map_until = now_ms(r) + MAP_SHOW_MS;
    paint_map_image(r);
}

// Status text through the io label callback; "! " marks an unencrypted connection.
static void put_label(rfb_t *r, const char *text)
{
    if (!r->io->label) return;
    char buf[24];
    snprintf(buf, sizeof(buf), "%s%s", r->io->insecure ? "! " : "", text);
    r->io->label(r->io->ctx, buf);
}

// Short status text at the top; the strip is fetched again from the server afterwards.
static void show_label(rfb_t *r, const char *text)
{
    if (!r->io->label) return;
    put_label(r, text);
    if (r->io->now_ms) r->label_until = now_ms(r) + 1500;
}

static bool hide_label_when_due(rfb_t *r)
{
    if (!r->label_until || now_ms(r) < r->label_until) return true;
    r->label_until = 0;
    return request(r, false, r->ox, r->oy, view_w(r), 16 * r->scale);
}

static void hide_map_when_due(rfb_t *r)
{
    if (!r->map_shown || now_ms(r) < r->map_until) return;
    r->map_shown = false;
    paint_map(r, r->map_under);
    if (r->scale == 2 && r->frame_shown) paint_frame(r, true);
}

// Moves the frame by LCD pixels; at the edge the 2:1 view scrolls instead.
static bool move_sel(rfb_t *r, int dx, int dy)
{
    r->follow_until = 0, r->follow_box = false;
    int nx = r->sx + dx, ny = r->sy + dy;
    int ax = nx < 0 ? nx : nx + SEL_W > W ? nx + SEL_W - W : 0;
    int ay = ny < 0 ? ny : ny + SEL_H > H ? ny + SEL_H - H : 0;
    if (ax || ay) {
        unsigned ox = r->ox, oy = r->oy;
        if (!pan(r, ax, ay)) return false;
        nx -= ((int)r->ox - (int)ox) / 2;
        ny -= ((int)r->oy - (int)oy) / 2;
    }
    if (r->frame_shown) paint_frame(r, false); // what was below the old frame
    bool ok = request_sel(r);           // repaint it with real pixels...
    r->sx = nx, r->sy = ny;
    clamp_sel(r);
    r->frame_shown = false;
    show_frame(r);
    show_map(r);
    return ok && request_sel(r);        // ...and learn the pixels below the new one
}

// Switches to a view; the origin is clamped and aligned to the scale.
static bool set_view(rfb_t *r, unsigned scale, unsigned ox, unsigned oy)
{
    r->scale = scale;
    r->frame_shown = scale == 2; // drawn with the refreshed picture
    r->frame_until = now_ms(r) + FRAME_SHOW_MS;
    r->ox = min_u(ox, max_origin(r->remote_w, W * scale, scale)) & ~(scale - 1);
    r->oy = min_u(oy, max_origin(r->remote_h, H * scale, scale)) & ~(scale - 1);
    if (scale == 2) clamp_sel(r);
    clear_screen(r);
    return request_view(r, false);
}

// Alt+Tab: show the middle of the desktop at 4:1 until Alt is released.
static bool switcher(rfb_t *r, bool on)
{
    if (on == r->switching) return true;
    r->switching = on;
    if (on) {
        r->saved_scale = r->scale, r->saved_ox = r->ox, r->saved_oy = r->oy;
        r->saved_sx = r->sx, r->saved_sy = r->sy;
        unsigned vw = W * MAX_SCALE, vh = H * MAX_SCALE;
        return set_view(r, MAX_SCALE, r->remote_w > vw ? (r->remote_w - vw) / 2 : 0,
                        r->remote_h > vh ? (r->remote_h - vh) / 2 : 0);
    }
    r->sx = r->saved_sx, r->sy = r->saved_sy;
    return set_view(r, r->saved_scale, r->saved_ox, r->saved_oy);
}

static bool set_zoom(rfb_t *r, unsigned scale)
{
    r->follow_until = 0, r->follow_box = false;
    if (scale == 2) { // zoom out around the current view, framed by the selection
        unsigned cx = r->ox + W / 2, cy = r->oy + H / 2;
        unsigned mx = max_origin(r->remote_w, 2 * W, 2), my = max_origin(r->remote_h, 2 * H, 2);
        unsigned vx = r->ox, vy = r->oy;
        r->ox = min_u(cx > W ? cx - W : 0, mx) & ~1u;
        r->oy = min_u(cy > H ? cy - H : 0, my) & ~1u;
        r->sx = ((int)vx - (int)r->ox) / 2;
        r->sy = ((int)vy - (int)r->oy) / 2;
        r->scale = 2;
        clamp_sel(r);
    } else { // zoom into the selection
        r->ox = min_u(r->ox + 2 * r->sx, max_origin(r->remote_w, W, 1));
        r->oy = min_u(r->oy + 2 * r->sy, max_origin(r->remote_h, H, 1));
        r->scale = 1;
    }
    r->frame_shown = scale == 2;
    r->frame_until = now_ms(r) + FRAME_SHOW_MS;
    clear_screen(r);
    show_map(r);
    return set_encodings(r) && request_view(r, false);
}

static bool sync_mods(rfb_t *r, int want);

static bool pointer_event(rfb_t *r, unsigned buttons)
{
    uint8_t msg[6] = {5, (uint8_t)buttons, r->px >> 8, r->px, r->py >> 8, r->py};
    return send_msg(r, msg, sizeof(msg));
}

static bool click(rfb_t *r, unsigned button)
{
    return pointer_event(r, r->buttons | button) && pointer_event(r, r->buttons);
}

// Moves the pointer; the view scrolls when it would leave the screen.
// Asks the server again for the pixels around the crosshair (removes the old one).
static bool refresh_cross(rfb_t *r)
{
    int cx, cy;
    if (!cross_pos(r, &cx, &cy)) return true;
    int s = r->scale, x = (int)r->ox + (cx - CROSS_R) * s, y = (int)r->oy + (cy - CROSS_R) * s;
    return request(r, false, x < 0 ? 0 : x, y < 0 ? 0 : y, (2 * CROSS_R + 1) * s, (2 * CROSS_R + 1) * s);
}

static void paint_cross(rfb_t *r)
{
    int cx, cy;
    if (!cross_pos(r, &cx, &cy)) return;
    uint16_t c = swap16(0xf81f);
    for (int i = 0; i < 2 * CROSS_R + 1; ++i) r->out[i] = c;
    int x0 = clamp_i(cx - CROSS_R, 0, W - 1), x1 = clamp_i(cx + CROSS_R, 0, W - 1);
    int y0 = clamp_i(cy - CROSS_R, 0, H - 1), y1 = clamp_i(cy + CROSS_R, 0, H - 1);
    r->io->draw(r->io->ctx, x0, cy, x1 - x0 + 1, 1, r->out);
    r->io->draw(r->io->ctx, cx, y0, 1, y1 - y0 + 1, r->out);
}

static bool move_pointer(rfb_t *r, int dx, int dy)
{
    if (!refresh_cross(r)) return false; // the old crosshair goes away with this update
    r->px = clamp_i((int)r->px + dx, 0, (int)r->remote_w - 1);
    r->py = clamp_i((int)r->py + dy, 0, (int)r->remote_h - 1);
    int vx = r->px < r->ox ? -PAN_X : r->px >= r->ox + view_w(r) ? PAN_X : 0;
    int vy = r->py < r->oy ? -PAN_Y : r->py >= r->oy + view_h(r) ? PAN_Y : 0;
    while (vx || vy) {
        unsigned ox = r->ox, oy = r->oy;
        if (!pan(r, vx, vy)) return false;
        if (r->ox == ox && r->oy == oy) break;
        vx = r->px < r->ox ? -PAN_X : r->px >= r->ox + view_w(r) ? PAN_X : 0;
        vy = r->py < r->oy ? -PAN_Y : r->py >= r->oy + view_h(r) ? PAN_Y : 0;
    }
    paint_cross(r);
    return pointer_event(r, r->buttons);
}

// Mouse mode keys; false when the key is not a mouse key (it is typed instead).
static bool mouse_key(rfb_t *r, int key, bool *ok)
{
    int code = key & KEY_CODE_MASK, dx = 0, dy = 0;
    bool fine = false;
    switch (code) {
    case ':': fine = true; /* fall through */
    case ';': dy = -1; break;
    case '>': fine = true; /* fall through */
    case '.': dy = 1; break;
    case '<': fine = true; /* fall through */
    case ',': dx = -1; break;
    case '?': fine = true; /* fall through */
    case '/': dx = 1; break;
    case '\n':
        if (!(key & KEY_REPEAT)) *ok = click(r, 1); // one click per press, also when held
        return true;
    case '\'':
        if (!(key & KEY_REPEAT)) *ok = click(r, 4);
        return true;
    case '[': *ok = click(r, 8); return true;  // wheel up (repeats while held)
    case ']': *ok = click(r, 16); return true; // wheel down
    case '\\': // drag (Space types)
        if (key & KEY_REPEAT) return true;
        r->buttons ^= 1;
        show_label(r, r->buttons & 1 ? "Drag on" : "Drag off");
        *ok = pointer_event(r, r->buttons);
        return true;
    default: return false;
    }
    r->accel = key & KEY_REPEAT ? min_u(r->accel + 1, 12) : 0;
    // fine: one remote pixel; normal: 4..64 LCD pixels, scaled to the view
    int step = fine ? 1 : (int)(4u << (r->accel / 3)) * (int)r->scale;
    *ok = sync_mods(r, key & MOD_KEYS) && move_pointer(r, dx * step, dy * step);
    return true;
}

static bool arrow(rfb_t *r, int dx, int dy)
{
    if (r->scale == 2) return move_sel(r, dx * SEL_STEP_X, dy * SEL_STEP_Y);
    return pan(r, dx * PAN_X, dy * PAN_Y);
}

static bool key_event(rfb_t *r, bool down, uint32_t sym)
{
    uint8_t ev[8] = {4, down, 0, 0, sym >> 24, sym >> 16, sym >> 8, sym};
    return send_msg(r, ev, sizeof(ev));
}

// Ctrl/Alt/Win are forwarded as held keys so that e.g. Alt+Tab+Tab cycles windows.
static bool sync_mods(rfb_t *r, int want)
{
    static const struct { int bit; uint32_t sym; } map[] = {
        {KEY_CTRL, 0xffe3}, {KEY_ALT, 0xffe9}, {KEY_OPT, 0xffeb}, // Opt = Super_L (Win)
    };
    for (unsigned i = 0; i < 3; ++i) {
        if (((want ^ r->mods) & map[i].bit) && !key_event(r, want & map[i].bit, map[i].sym)) return false;
    }
    r->mods = want;
    return true;
}

static bool send_key(rfb_t *r, int key)
{
    static const uint32_t special[] = {0xff52, 0xff54, 0xff51, 0xff53, 0xffff};
    static const uint32_t extra[] = {0xff50, 0xff57, 0xff55, 0xff56, 0xff63, 0xff61,  // Home End PgUp PgDn Ins Print
                                     0xff13, 0xffe5, 0xff7f, 0xff14, 0xff67};        // Pause Caps Num Scroll Menu
    int code = key & KEY_CODE_MASK;
    if (!sync_mods(r, key & MOD_KEYS)) return false;
    uint32_t sym;
    if (code == KEY_MODS) return true;
    if (code >= KEY_UP && code <= KEY_DELETE) sym = special[code - KEY_UP];
    else if (code >= KEY_HOME && code <= KEY_MENU) sym = extra[code - KEY_HOME];
    else if (code >= KEY_F1 && code <= KEY_F12) sym = 0xffbe + (code - KEY_F1);
    else if (code == '\n' || code == '\r') sym = 0xff0d;
    else if (code == '\b') sym = 0xff08;
    else if (code == '\t') sym = 0xff09;
    else if (code == KEY_ESC) sym = 0xff1b;
    else if (code >= 32 && code < 127) sym = code;
    else return true;
    bool shift = key & KEY_SHIFT; // only around this key: Shift is not a held modifier here
    return (!shift || key_event(r, true, 0xffe1)) && key_event(r, true, sym) && key_event(r, false, sym) &&
           (!shift || key_event(r, false, 0xffe1));
}

static bool calibrate(rfb_t *r);

// Returns false when the viewer should close.
static bool handle_key(rfb_t *r, int key)
{
    bool ok = true;
    int code = key & KEY_CODE_MASK;
    if (code == KEY_BACK) return false; // G0: leave the viewer
    if (code == KEY_MODS) {
        bool fn = key & KEY_FN;
        if (!fn && r->map_select) { // Fn released before Enter: no jump
            r->map_select = false;
            r->fn_tap = false;
            r->map_until = now_ms(r);
            paint_map_image(r);
        }
        if (fn && !r->fn_held) {
            r->fn_tap = true;
            r->fn_down = now_ms(r);
        } else if (!fn && r->fn_held && r->fn_tap) { // Fn alone, released: show the input mode
            r->fn_tap = false;
            show_label(r, r->mouse ? "Mouse mode" : "Keyboard mode");
        } else {
            r->fn_tap = false; // another modifier changed while Fn was held
        }
        r->fn_held = fn;
        if (r->fn_held) {
            show_frame(r);
            show_map(r);
            if (r->io->now_ms && now_ms(r) - r->map_fetched > 2000) { // changes elsewhere, for the map
                r->map_fetched = now_ms(r);
                if (!request(r, true, 0, 0, r->remote_w, r->remote_h)) return false;
            }
        }
        if (!(key & KEY_ALT) && r->switching) return send_key(r, key) && switcher(r, false);
        return send_key(r, key);
    }
    r->fn_tap = false; // a key other than a modifier: not a bare Fn press
    if (r->map_select && (key & KEY_FN)) { // held Fn: choose a jump target on the minimap
        int step_x = (int)view_w(r) / 4, step_y = (int)view_h(r) / 4;
        int mx = max_origin(r->remote_w, view_w(r), r->scale), my = max_origin(r->remote_h, view_h(r), r->scale);
        switch (code) {
        case KEY_UP: r->sel_oy = clamp_i((int)r->sel_oy - step_y, 0, my); break;
        case KEY_DOWN: r->sel_oy = clamp_i((int)r->sel_oy + step_y, 0, my); break;
        case KEY_LEFT: r->sel_ox = clamp_i((int)r->sel_ox - step_x, 0, mx); break;
        case KEY_RIGHT: r->sel_ox = clamp_i((int)r->sel_ox + step_x, 0, mx); break;
        case '\n':
            r->map_select = false;
            r->follow_until = 0, r->follow_box = false;
            r->ox = r->sel_ox & ~(r->scale - 1), r->oy = r->sel_oy & ~(r->scale - 1);
            if (r->scale == 2) clamp_sel(r);
            show_map(r);
            return request_view(r, false);
        default: r->map_select = false; break; // any other Fn command ends the choice
        }
        if (r->map_select) {
            r->map_until = now_ms(r) + 60000;
            paint_map_image(r);
            return true;
        }
        r->map_until = now_ms(r);
    }
    if (code == '\t' && (key & KEY_ALT) && !(key & KEY_REPEAT) && !r->switching)
        return send_key(r, key) && switcher(r, true);
    if (!(key & KEY_FN)) {
        if (r->mouse && mouse_key(r, key, &ok)) return ok;
        if (!send_key(r, key)) return false;
        if (r->io->now_ms && !r->switching) { // follow the caret for a moment
            bool active = now_ms(r) < r->follow_until;
            r->follow_until = now_ms(r) + FOLLOW_MS;
            if (!active) return request(r, true, 0, 0, r->remote_w, r->remote_h);
        }
        return true;
    }
    // Fn + letter: viewer commands. E A S D sit like arrows on the Cardputer.
    bool move = code == 'e' || code == 'a' || code == 's' || code == 'd';
    if ((key & KEY_REPEAT) && !move) return true; // no repeated zoom/close/toggle
    switch (code) {
    case 'q': return false;
    case 'z':
        if (r->switching) return switcher(r, false);
        return set_zoom(r, r->scale == 1 ? 2 : 1);
    case 'r': clear_screen(r); return request_view(r, false);
    case 'x': return calibrate(r);
    case 'p': // local crosshair at the pointer
        if (r->cross && !refresh_cross(r)) return false;
        r->cross = !r->cross;
        show_label(r, r->cross ? "Crosshair on" : "Crosshair off");
        paint_cross(r);
        return true;
    case 'c': // the format may only change while no update is on its way
        if (!r->mode_pending) {
            // A non-incremental request for the last pixel is answered at once; servers merge it
            // with every request still outstanding. Its answer is recognised by that pixel.
            if (!request(r, false, r->remote_w - 1, r->remote_h - 1, 1, 1)) return false;
            r->mode_pending = true;
            r->mode_answered = r->mode_quiet = false;
        }
        return true;
    case 'o': // screenshot of the whole desktop: no drawing until the full picture has arrived
        if (!r->io->shot_begin || r->shot) return true;
        r->shot_rows = rfb_shot_rows(r->remote_w);
        if (!r->shot_rows) {
            show_label(r, "Desktop too wide");
            return true;
        }
        r->shot_seen = calloc(1, RFB_SHOT_BUFFER / 16); // w * rows <= RFB_SHOT_BUFFER / 2 pixels
        r->shot = r->shot_seen ? r->io->shot_begin(r->io->ctx, r->remote_w, r->remote_h, r->shot_name) : NULL;
        if (!r->shot) {
            free(r->shot_seen);
            r->shot_seen = NULL;
            show_label(r, "No SD card or RAM");
            return true;
        }
        r->shot_start = now_ms(r);
        r->shot_y = r->shot_got = r->shot_pct = 0;
        show_label(r, "Saving screenshot");
        return request(r, false, 0, 0, r->remote_w, min_u(r->shot_rows, r->remote_h));
    case 'm':
        r->mouse = !r->mouse;
        show_label(r, r->mouse ? "Mouse mode" : "Keyboard mode");
        if (r->io->mouse_mode) r->io->mouse_mode(r->io->ctx, r->mouse);
        if (r->mouse) { // keep the last position if it is visible, else the middle of the view
            bool visible = r->pointer_known && r->px >= r->ox && r->px < r->ox + view_w(r) && r->py >= r->oy &&
                           r->py < r->oy + view_h(r);
            if (!visible) {
                r->px = min_u(r->ox + view_w(r) / 2, r->remote_w - 1);
                r->py = min_u(r->oy + view_h(r) / 2, r->remote_h - 1);
            }
            r->pointer_known = true;
            paint_cross(r);
            if (!pointer_event(r, r->buttons)) return false;
        } else {
            r->mouse = true; // the crosshair position still counts for the refresh
            bool ok_cross = refresh_cross(r);
            r->mouse = false;
            if (!ok_cross) return false;
        }
        if (r->buttons) {
            r->buttons = 0;
            return pointer_event(r, 0);
        }
        return true;
    case 'e': return arrow(r, 0, -1);
    case 's': return arrow(r, 0, 1);
    case 'a': return arrow(r, -1, 0);
    case 'd': return arrow(r, 1, 0);
    default: return true;
    }
}

// ---- colour modes --------------------------------------------------------

static const char *const mode_names[RFB_MODE_COUNT] = {"Quality 16-bit", "Fast 256 colours", "Gray"};

// Sends SetPixelFormat for the mode: RGB565 big-endian, or BGR233 (8 bit).
static bool set_format(rfb_t *r, unsigned mode)
{
    static const uint8_t rgb565[] = {0, 0, 0, 0, 16, 16, 1, 1, 0, 31, 0, 63, 0, 31, 11, 5, 0, 0, 0, 0};
    static const uint8_t bgr233[] = {0, 0, 0, 0, 8, 8, 0, 1, 0, 7, 0, 7, 0, 3, 0, 3, 6, 0, 0, 0};
    r->mode = mode < RFB_MODE_COUNT ? mode : RFB_MODE_QUALITY;
    r->bpp = r->mode == RFB_MODE_QUALITY ? 2 : 1;
    for (unsigned v = 0; v < 256; ++v) {
        unsigned R = (v & 7) * 255 / 7, G = ((v >> 3) & 7) * 255 / 7, B = (v >> 6) * 255 / 3;
        if (r->mode == RFB_MODE_GRAY) R = G = B = (77 * R + 150 * G + 29 * B) >> 8;
        r->lut[v] = swap16((uint16_t)(((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3)));
    }
    if (r->io->mode) *r->io->mode = r->mode;
    return r->bpp == 2 ? send_msg(r, rgb565, sizeof(rgb565)) : send_msg(r, bgr233, sizeof(bgr233));
}

// ---- subpixel calibration (Fn+X) -------------------------------------------

// Plain text straight to the LCD (font 5x8 in 6x8 cells), not part of the picture.
static void draw_text(rfb_t *r, unsigned x, unsigned y, const char *text, uint16_t fg, uint16_t bg)
{
    unsigned n = strlen(text);
    if (n * 6 > W - x) n = (W - x) / 6;
    fg = swap16(fg), bg = swap16(bg);
    for (unsigned j0 = 0; n && j0 < 8; j0 += 4) { // 4 rows of at most 240 pixels fit the buffer
        for (unsigned j = 0; j < 4; ++j)
            for (unsigned i = 0; i < n * 6; ++i)
                r->out[j * n * 6 + i] = (font_row(&font_5x8, (uint8_t)text[i / 6], j0 + j) & (0x8000 >> (i % 6))) ? fg : bg;
        r->io->draw(r->io->ctx, x, y + j0, n * 6, 4, r->out);
    }
}

// Waits about 30 ms for a key; network data that arrives meanwhile stays buffered.
static int wait_key(rfb_t *r)
{
    int key = r->io->key(r->io->ctx);
    if (key) return key;
    if (r->in_pos == r->in_len) r->in_pos = r->in_len = 0;
    if (r->in_len < IN_CAP) {
        int got = r->io->recv(r->io->ctx, r->in + r->in_len, IN_CAP - r->in_len, 30);
        if (got < 0) return RFB_KEY_ABORT;
        r->in_len += got;
    }
    return 0;
}

// Shows one sample text downscaled 2:1 with every subpixel layout; the sharpest one wins.
static bool calibrate(rfb_t *r)
{
    static const char *const names[RFB_SUBPIX_COUNT] = {"off (grey)", "vertical RGB", "vertical BGR",
                                                        "horizontal RGB", "horizontal BGR"};
    static const char sample[] = "Settings  Wy 12:45 Illi1|  quick brown fox";
    unsigned saved_scale = r->scale, saved_ox = r->ox, saved_oy = r->oy, mode = 0;
    unsigned *sp = r->io->subpixel;
    if (!sp) return true;
    unsigned old = *sp;
    r->map_shown = false;
    r->scale = 2, r->ox = 0, r->oy = 0;
    r->frame_shown = false;
    memset(r->out, 0, OUT_PIXELS * 2);
    for (unsigned y = 0; y < H; y += OUT_PIXELS / W) r->io->draw(r->io->ctx, 0, y, W, min_u(OUT_PIXELS / W, H - y), r->out);
    draw_text(r, 0, 0, "Pick the sharpest: 1-5, Esc", 0xffe0, 0x0000);
    for (unsigned m = 0; m < RFB_SUBPIX_COUNT; ++m) {
        unsigned top = 11 + m * 25;
        char label[24];
        snprintf(label, sizeof(label), "%u %s%s", m + 1, names[m], m == old ? " *" : "");
        draw_text(r, 0, top, label, 0xd69a, 0x0000);
        *sp = m;
        const font_t *f = &font_9x15;
        unsigned len = sizeof(sample) - 1, width = len * f->width; // source pixels (2x the LCD)
        for (unsigned x0 = 0; x0 < width + 8; x0 += 64) {          // 64 columns per tile, white page
            for (unsigned y = 0; y < 16; ++y) {
                for (unsigned x = 0; x < 64; ++x) {
                    int px = (int)(x0 + x) - 4; // small left margin
                    bool ink = false;
                    if (px >= 0 && y < f->height && (unsigned)px / f->width < len)
                        ink = font_row(f, (uint8_t)sample[px / f->width], y) & (0x8000 >> (px % f->width));
                    r->tile[y * 64 + x] = ink ? swap16(0x0841) : 0xffff;
                }
            }
            blit(r, x0, (top + 9) * 2, 64, 16, r->tile, 64);
        }
    }
    *sp = old;
    for (;;) {
        int key = wait_key(r);
        if (key == RFB_KEY_ABORT) return false;
        int code = key & KEY_CODE_MASK;
        if (code >= '1' && code < '1' + RFB_SUBPIX_COUNT) {
            mode = code - '1';
            *sp = mode;
            if (r->io->subpixel_chosen) r->io->subpixel_chosen(r->io->ctx, mode);
            break;
        }
        if (code == KEY_ESC || code == KEY_BACK || code == '`' || ((key & KEY_FN) && (code == 'x' || code == 'q'))) break;
    }
    r->scale = saved_scale; // set_view() redraws the picture
    return set_view(r, saved_scale, saved_ox, saved_oy) && (put_label(r, names[*sp]), true);
}

// ---- protocol ------------------------------------------------------------

static const char *authenticate(rfb_t *r, const char *password)
{
    uint8_t banner[12], types[255], challenge[16];
    static const char version[] = "RFB 003.008\n";
    if (!sock_read(r, banner, sizeof(banner))) return "Server unavailable";
    unsigned major = banner[6] - '0', minor = (banner[8] - '0') * 100 + (banner[9] - '0') * 10 + banner[10] - '0';
    if (memcmp(banner, "RFB 00", 6) || major > 9 || (major == 3 && minor < 8) || major < 3) return "Requires RFB 3.8";
    if (!send_msg(r, version, 12)) return "Connection lost";
    unsigned count = rd8(r);
    if (r->err) return "Connection lost";
    if (!count) return "Server refused";
    if (!sock_read(r, types, count)) return "Connection lost";
    uint8_t method = password[0] ? 2 : 1;
    if (!memchr(types, method, count)) return password[0] ? "VNC auth unavailable" : "Auth required";
    if (!send_msg(r, &method, 1)) return "Connection lost";
    if (method == 2) {
        if (!sock_read(r, challenge, 16)) return "Connection lost";
        r->io->encrypt(password, challenge);
        if (!send_msg(r, challenge, 16)) return "Connection lost";
    }
    uint32_t result = rd32(r);
    if (r->err) return "Connection lost";
    return result ? "Login rejected" : NULL;
}

static const char *session(rfb_t *r, const char *password)
{
    const char *error = authenticate(r, password);
    if (error) return error;
    uint8_t shared = 1, init[24];
    if (!send_msg(r, &shared, 1) || !sock_read(r, init, sizeof(init))) return "Connection lost";
    r->remote_w = be16(init), r->remote_h = be16(init + 2);
    uint32_t name_len = be32(init + 20);
    if (!r->remote_w || !r->remote_h || name_len > 65536) return "Bad server init";
    map_layout(r);
    r->px = min_u(W / 2, r->remote_w - 1), r->py = min_u(H / 2, r->remote_h - 1);
    if (!skip(r, name_len)) return "Connection lost";
    // RGB565 big-endian matches the ST7789 wire format.
    if (!set_format(r, r->io->mode ? *r->io->mode : RFB_MODE_QUALITY) || !set_encodings(r))
        return "Connection lost";
    // A previous session may have dropped while Alt/Ctrl/Win were held: release them.
    if (!key_event(r, false, 0xffe9) || !key_event(r, false, 0xffe3) || !key_event(r, false, 0xffeb))
        return "Connection lost";
    clear_screen(r);
    // With the minimap in use, the first picture covers the whole desktop (its detail map).
    bool whole = r->io->now_ms && r->map_w;
    if (!(whole ? request(r, false, 0, 0, r->remote_w, r->remote_h) : request_view(r, false)))
        return "Connection lost";
    if (whole) r->map_fetched = now_ms(r);
    for (;;) {
        if (r->shot && r->io->now_ms && now_ms(r) - r->shot_start > 30000) shot_finish(r, false); // a stripe takes longer than 30 s
        hide_frame_when_due(r);
        if (r->fn_held && r->fn_tap && !r->map_select && r->map_w && r->io->now_ms &&
            now_ms(r) - r->fn_down >= 600) { // Fn held alone: jump target on the minimap
            r->map_select = true;
            r->fn_tap = false;
            r->sel_ox = r->ox, r->sel_oy = r->oy;
            show_map(r);
            r->map_until = now_ms(r) + 60000;
            paint_map_image(r);
        }
        hide_map_when_due(r);
        if (!hide_label_when_due(r)) return "Connection lost";
        int key = r->io->key(r->io->ctx);
        while (key) {
            if (key == RFB_KEY_ABORT) return "Network lost";
            if (!handle_key(r, key)) return NULL;
            if (r->err) return "Connection lost";
            key = r->io->key(r->io->ctx);
        }
        if (r->in_pos == r->in_len) {
            r->in_pos = r->in_len = 0;
            int got = r->io->recv(r->io->ctx, r->in, IN_CAP, 30);
            if (got < 0) return "Connection ended";
            r->in_len = got;
            if (got) {
                r->quiet_polls = 0;
            } else if (r->mode_quiet && ++r->quiet_polls >= 20) {
                // ~0.6 s without data after the last update: nothing is in flight, so
                // every later update uses the new pixel format.
                r->mode_pending = r->mode_quiet = r->mode_answered = false;
                r->held_request = false; // the full refresh below covers whatever was held
                if (!set_format(r, (r->mode + 1) % RFB_MODE_COUNT)) return "Connection lost";
                put_label(r, mode_names[r->mode]);
                if (!request_view(r, false)) return "Connection lost";
            }
            continue;
        }
        unsigned type = rd8(r);
        if (type == 2) continue; // Bell
        if (type == 3) {         // ServerCutText
            uint8_t header[7];
            get(r, header, 7);
            if (!skip(r, be32(header + 3))) return "Connection lost";
            continue;
        }
        if (type == 1) { // SetColourMapEntries (unused in true colour)
            rd8(r);
            rd16(r);
            if (!skip(r, rd16(r) * 6u)) return "Connection lost";
            continue;
        }
        if (type != 0) return "Unexpected message";
        rd8(r);
        unsigned count = rd16(r);
        for (unsigned i = 0; i < count && !r->err; ++i) {
            unsigned x = rd16(r), y = rd16(r), w = rd16(r), h = rd16(r);
            int32_t enc = (int32_t)rd32(r);
            if (r->err) break;
            if (r->mode_pending && enc != -223 && x + w >= r->remote_w && y + h >= r->remote_h && w && h)
                r->mode_answered = true; // the forced request's update
            if (enc != -223 && now_ms(r) < r->follow_until) { // changes outside the view
                unsigned cx = x, cy = y, cw = w, ch = h;
                if (w && h && !clip(r, &cx, &cy, &cw, &ch)) {
                    if (!r->follow_box) r->fb_x0 = x, r->fb_y0 = y, r->fb_x1 = x + w, r->fb_y1 = y + h;
                    r->fb_x0 = min_u(r->fb_x0, x), r->fb_y0 = min_u(r->fb_y0, y);
                    if (x + w > r->fb_x1) r->fb_x1 = x + w;
                    if (y + h > r->fb_y1) r->fb_y1 = y + h;
                    r->follow_box = true;
                }
            }
            switch (enc) {
            case 0: raw_rect(r, x, y, w, h); break;
            case 1: copy_rect(r); break;
            case 5: hextile_rect(r, x, y, w, h); break;
            case 16:
                if (!r->z) return "Unexpected ZRLE";
                zrle_rect(r, x, y, w, h);
                break;
            case -223:
                shot_finish(r, false); // the size changed under it
                r->remote_w = w, r->remote_h = h;
                map_layout(r);
                r->ox = min_u(r->ox, max_origin(w, W * r->scale, r->scale));
                r->oy = min_u(r->oy, max_origin(h, H * r->scale, r->scale));
                clamp_sel(r);
                clear_screen(r);
                r->refresh = true;
                break;
            default: return "Unknown encoding";
            }
        }
        if (r->shot) shot_advance(r);
        if (!r->err && r->io->insecure && !r->warned) { // after the first picture, which would cover it
            r->warned = true;
            show_label(r, "UNENCRYPTED");
        }
        if (r->err) return "Connection lost";
        // Servers merge outstanding requests into one update (libvncserver does), so
        // always ask again after every update; extra requests are harmless.
        if (r->mode_pending) { // no new requests; switch when the line has gone quiet
            r->mode_quiet = r->mode_answered;
            r->quiet_polls = 0;
            continue;
        }
        if (r->follow_box) { // a small change outside the view while typing: go there
            r->follow_box = false;
            unsigned bw = r->fb_x1 - r->fb_x0, bh = r->fb_y1 - r->fb_y0, vw = view_w(r), vh = view_h(r);
            if (bw <= vw / 2 && bh <= vh / 2) {
                int nx = r->ox, ny = r->oy;
                if (r->fb_x0 < r->ox) nx = (int)r->fb_x0 - FOLLOW_MARGIN;
                else if (r->fb_x1 > r->ox + vw) nx = (int)(r->fb_x1 + FOLLOW_MARGIN) - (int)vw;
                if (r->fb_y0 < r->oy) ny = (int)r->fb_y0 - FOLLOW_MARGIN;
                else if (r->fb_y1 > r->oy + vh) ny = (int)(r->fb_y1 + FOLLOW_MARGIN) - (int)vh;
                unsigned mx = max_origin(r->remote_w, vw, r->scale), my = max_origin(r->remote_h, vh, r->scale);
                r->ox = min_u(nx < 0 ? 0 : nx, mx) & ~(r->scale - 1);
                r->oy = min_u(ny < 0 ? 0 : ny, my) & ~(r->scale - 1);
                show_map(r);
                r->refresh = true;
            }
        }
        bool full = r->refresh;
        r->refresh = false;
        bool following = !full && now_ms(r) < r->follow_until;
        if (!(following ? request(r, true, 0, 0, r->remote_w, r->remote_h) : request_view(r, !full)))
            return "Connection lost";
    }
}

static void free_buffers(rfb_t *r)
{
    free(r->in), free(r->tile), free(r->out), free(r->map_under), free(r->shot_seen); // rows == tile
}

static rfb_t *alloc_view(bool zrle)
{
    // ZRLE first: its 32 KB dictionary is the largest piece and is optional (Hextile otherwise).
    rfb_inflater_t *z = zrle ? rfb_inflater_new() : NULL;
    rfb_t *r = calloc(1, sizeof(*r));
    if (r) {
        r->in = malloc(IN_CAP);
        r->tile = malloc(TILE_PIXELS * 2);
        r->out = malloc(OUT_PIXELS * 2);
        r->map_under = calloc(MAP_W * MAP_H, 2);
        r->rows = r->tile;
    }
    if (!r || !r->in || !r->tile || !r->out || !r->map_under) {
        if (r) free_buffers(r);
        free(r);
        rfb_inflater_free(z);
        return NULL;
    }
    r->z = z;
    return r;
}

const char *rfb_view(const rfb_io_t *io, const char *password)
{
    bool zrle = io->encodings & RFB_ENC_ZRLE;
    rfb_t *r = alloc_view(zrle);
    if (!r && zrle) r = alloc_view(false); // without ZRLE (~43 KB less): Hextile or Raw
    if (!r) return "No memory for view";
    r->io = io;
    r->scale = 1;
    const char *error = session(r, password);
    if (!r->err) sync_mods(r, 0); // never leave Ctrl/Alt held on the server
    if (r->mouse && r->io->mouse_mode) r->io->mouse_mode(r->io->ctx, false);
    if (r->shot) r->io->shot_end(r->io->ctx, r->shot, false); // the viewer closed in the middle of it
    rfb_inflater_free(r->z);
    free_buffers(r);
    free(r);
    return error;
}
