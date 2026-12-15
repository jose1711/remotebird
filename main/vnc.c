#include "vnc.h"
#include "rfb.h"
#include "keyboard.h"
#include "status_display.h"
#include "wg_net.h"
#include "keymenu.h"
#include "keycodes.h"
#include "sd_settings.h"
#include "led.h"
#include "session_stats.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

typedef uint8_t u8;
typedef uint32_t u32;
#include "des_i.h"

typedef struct {
    int fd;
    bool (*online)(void);
    bool ready;     // the viewer runs: from here on it reads the keys itself
    bool cancelled; // the user stopped the connection while it was being set up
} session_t;

static void vnc_encrypt(const char *password, uint8_t challenge[16])
{
    uint8_t key[8] = {0};
    uint32_t enc[32], dec[32];
    for (unsigned i = 0; i < 8 && password[i]; ++i) {
        uint8_t value = password[i];
        for (int bit = 0; bit < 8; ++bit) {
            key[i] = (key[i] << 1) | (value & 1);
            value >>= 1;
        }
    }
    des_key_setup(key, enc, dec);
    for (int i = 0; i < 16; i += 8) des_block_encrypt(challenge + i, enc, challenge + i);
    explicit_bzero(key, sizeof(key));
    explicit_bzero(enc, sizeof(enc));
    explicit_bzero(dec, sizeof(dec));
}

static int io_recv(void *ctx, void *data, size_t size, int timeout_ms)
{
    session_t *s = ctx;
    int n = wg_recv(s->fd, data, size, timeout_ms, s->ready ? NULL : keyboard_cancel_pressed);
    if (n == WG_RECV_CANCELLED) {
        s->cancelled = true;
        return -1;
    }
    return n;
}

static bool io_send(void *ctx, const void *data, size_t size)
{
    return wg_send(((session_t *)ctx)->fd, data, size);
}

static void io_draw(void *ctx, unsigned x, unsigned y, unsigned w, unsigned h, const uint16_t *pixels)
{
    (void)ctx;
    display_rect(x, y, w, h, pixels);
}

static void io_label(void *ctx, const char *text)
{
    (void)ctx;
    display_label(text);
}

static unsigned colour_mode; // RFB_MODE_*, kept until reboot
static unsigned subpixel;    // RFB_SUBPIX_*, from SUBPIX.TXT
static const char *const subpixel_names[RFB_SUBPIX_COUNT] = {"off", "v-rgb", "v-bgr", "h-rgb", "h-bgr"};

void vnc_set_subpixel(const char *name)
{
    subpixel = RFB_SUBPIX_OFF;
    for (unsigned i = 0; name && i < RFB_SUBPIX_COUNT; ++i)
        if (!strcmp(name, subpixel_names[i])) subpixel = i;
}

static void io_mouse_mode(void *ctx, bool on)
{
    (void)ctx;
    if (on) led_set(0, 0, 24); // dim blue while the keys move the pointer
    else led_set(0, 0, 0);
}

static void io_subpixel_chosen(void *ctx, unsigned value)
{
    (void)ctx;
    if (value < RFB_SUBPIX_COUNT) sd_write_setting("SUBPIX.TXT", subpixel_names[value]);
}

// ---- screenshot: a 16-bit BMP (RGB565, top-down), written stripe by stripe ----
// The viewer asks the server for rfb_shot_rows() rows at a time. The blocks of a stripe are collected in RAM and
// written to the card in one sequential piece: a seek and a partial-sector write for every tile row took minutes.

typedef struct {
    sd_capture_t *file;
    uint8_t *buf;        // one stripe: rows x stride bytes
    unsigned w, h, stride; // stride: row length in bytes, padded to 4
    unsigned rows;       // rows of a full stripe
    unsigned next_y;     // first row of the stripe being collected
    long size;           // the size the header promises
    int64_t t0;          // start time, for the log
} shot_t;

enum { BMP_HEADER = 14 + 40 + 12 };

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v, p[1] = v >> 8, p[2] = v >> 16, p[3] = v >> 24;
}

static void *io_shot_begin(void *ctx, unsigned w, unsigned h, char name[16])
{
    (void)ctx;
    shot_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->w = w, s->h = h;
    s->stride = (w * 2 + 3) & ~3u;
    s->rows = rfb_shot_rows(w);
    s->buf = s->rows ? calloc(s->rows, s->stride) : NULL; // zeroed: the padding of odd-width rows is written too
    if (!s->buf) {
        sd_capture_note("SHOT: no RAM for the stripe buffer");
        free(s);
        return NULL;
    }
    s->file = sd_capture_open("SHOT", "BMP", name);
    if (!s->file) {
        free(s->buf);
        free(s);
        return NULL;
    }
    s->size = BMP_HEADER + (long)s->stride * h;
    uint8_t head[BMP_HEADER] = {'B', 'M'};
    put32(head + 2, BMP_HEADER + s->stride * h);
    put32(head + 10, BMP_HEADER);
    put32(head + 14, 40);               // BITMAPINFOHEADER
    put32(head + 18, w);
    put32(head + 22, (uint32_t)-(int32_t)h); // negative: the top row comes first
    head[26] = 1;                       // planes
    head[28] = 16;                      // bits per pixel
    put32(head + 30, 3);                // BI_BITFIELDS: the masks follow
    put32(head + 34, s->stride * h);
    put32(head + 38, 2835), put32(head + 42, 2835);
    put32(head + 54, 0xf800), put32(head + 58, 0x07e0), put32(head + 62, 0x001f);
    if (fwrite(head, 1, sizeof(head), sd_capture_file(s->file)) != sizeof(head)) {
        sd_capture_close(s->file, false);
        free(s->buf);
        free(s);
        return NULL;
    }
    s->t0 = esp_timer_get_time();
    return s;
}

// Blocks lie inside the current stripe (the viewer clips them); the viewer says when it is complete.
static bool io_shot_pixels(void *ctx, void *shot, unsigned x, unsigned y, unsigned w, unsigned h,
                           const uint16_t *pixels, unsigned stride)
{
    (void)ctx;
    shot_t *s = shot;
    unsigned rows = s->h - s->next_y < s->rows ? s->h - s->next_y : s->rows;
    if (!w && !h) { // the stripe is complete: write it in one piece
        if (y != s->next_y) return false;
        size_t n = (size_t)rows * s->stride;
        if (fwrite(s->buf, 1, n, sd_capture_file(s->file)) != n) return false;
        s->next_y += rows;
        return true;
    }
    if (y < s->next_y || y + h > s->next_y + rows || x + w > s->w) return false;
    for (unsigned j = 0; j < h; ++j) {
        uint16_t *dst = (uint16_t *)(s->buf + (size_t)(y + j - s->next_y) * s->stride) + x;
        for (unsigned i = 0; i < w; ++i) { // the pixels come big-endian, a BMP wants little-endian
            uint16_t v = pixels[j * stride + i];
            dst[i] = (uint16_t)(v << 8 | v >> 8);
        }
    }
    return true;
}

static void io_shot_end(void *ctx, void *shot, bool ok)
{
    (void)ctx;
    shot_t *s = shot;
    if (ok && s->next_y < s->h) ok = false; // not every stripe arrived
    sd_capture_note("%ux%u %lld ms", s->w, s->h, (long long)((esp_timer_get_time() - s->t0) / 1000));
    sd_capture_close(s->file, ok);
    free(s->buf);
    free(s);
}

static int64_t io_now_ms(void *ctx)
{
    (void)ctx;
    return esp_timer_get_time() / 1000;
}

// Keys produced by the Fn+K menu, handed to the viewer one by one.
static int queued[3], queued_n, queued_i;

static int io_key(void *ctx)
{
    session_t *s = ctx;
    s->ready = true;
    session_stats_sample();
    if (!s->online()) return RFB_KEY_ABORT;
    if (queued_i < queued_n) return queued[queued_i++];
    int key = keyboard_read_char();
    if ((key & KEY_FN) && (key & KEY_CODE_MASK) == 'k' && !(key & KEY_REPEAT)) {
        int pick = keymenu_pick();
        queued_n = queued_i = 0;
        if (pick) {
            queued[queued_n++] = pick;
            // releases Ctrl/Alt of a combination such as Ctrl+Alt+Del on the server
            queued[queued_n++] = KEY_MODS | (keyboard_mods() & (KEY_CTRL | KEY_ALT | KEY_OPT));
        }
        queued[queued_n++] = KEY_FN | 'r'; // repaint the picture under the menu
        return queued[queued_i++];
    }
    return key;
}

const char *vnc_connect(const char *endpoint, const char *password, bool (*online)(void))
{
    session_t s = {.fd = -1, .online = online};
    session_stats_start(); // also counts a failed connection attempt
    net_path_t path = NET_PATH_TUNNEL;
    const char *error = wg_tcp_connect(endpoint, 5900, &s.fd, &path, keyboard_cancel_pressed);
    if (error) return strcmp(error, WG_CANCELLED) ? error : NULL;
    rfb_io_t io = {io_recv, io_send, io_draw, io_key, vnc_encrypt, &s, RFB_ENC_ALL, io_label, &colour_mode, io_now_ms, &subpixel, io_subpixel_chosen, io_mouse_mode, false, io_shot_begin, io_shot_pixels, io_shot_end};
    io.insecure = path == NET_PATH_DIRECT; // RFB itself is not encrypted: only the tunnel protects it
    ESP_LOGI("vnc", "free heap %u, largest block %u", (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    error = rfb_view(&io, password);
    if (s.cancelled) error = NULL; // stopped while connecting: the same as closing the viewer
    if (error && !strcmp(error, "No memory for view")) {
        static char message[40];
        snprintf(message, sizeof(message), "No RAM: %uK free %uK blk",
                 (unsigned)(esp_get_free_heap_size() / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024));
        error = message;
    }
    close(s.fd);
    return error;
}

bool vnc_error_is_permanent(const char *error)
{
    static const char *const permanent[] = {
        "Login rejected", "Auth required", "VNC auth unavailable", "Requires RFB 3.8",
        "Invalid host:port", "Unknown host", "Server refused",
    };
    if (!strncmp(error, "No RAM", 6)) return true;
    for (size_t i = 0; i < sizeof(permanent) / sizeof(permanent[0]); ++i)
        if (!strcmp(error, permanent[i])) return true;
    return false;
}
