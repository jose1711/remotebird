#include "ssh_app.h"
#include "keyboard.h"
#include "keycodes.h"
#include "keymenu.h"
#include "session_stats.h"
#include "sd_settings.h"
#include "ssh.h"
#include "status_display.h"
#include "term.h"
#include "wg_net.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_system.h"

typedef struct {
    int fd;
    bool (*online)(void);
    term_t *term;
    char hostport[64];
    bool resized; // the font changed: tell the server the new terminal size
    bool ready;     // the shell runs: from here on the session reads the keys itself
    bool cancelled; // the user stopped the connection while it was being set up
    int64_t label_until; // a message at the top of the screen is removed then (us)
    const char *host_error; // why the host key was rejected
} app_t;

// Fn+F cycles the font; the choice is kept until reboot.
static const font_t *const fonts[] = {&font_7x13, &font_9x15, &font_5x8};
static unsigned font_index;

static const font_t *font(void) { return fonts[font_index]; }
static int font_cols(void) { return 240 / font()->width < TERM_COLS ? 240 / font()->width : TERM_COLS; }
static int font_rows(void) { return 135 / font()->height < TERM_ROWS ? 135 / font()->height : TERM_ROWS; }

static void draw_row(void *ctx, int row, const term_cell_t *cells, int cursor_col)
{
    (void)ctx;
    display_term_row(row, cells, font_cols(), cursor_col, font());
}

static int io_recv(void *ctx, void *data, size_t size, int timeout_ms)
{
    app_t *a = ctx;
    int n = wg_recv(a->fd, data, size, timeout_ms, a->ready ? NULL : keyboard_cancel_pressed);
    if (n == WG_RECV_CANCELLED) {
        a->cancelled = true;
        return -1;
    }
    return n;
}

static bool io_send(void *ctx, const void *data, size_t size)
{
    return wg_send(((app_t *)ctx)->fd, data, size);
}

static void dump_line(void *ctx, const char *text)
{
    fputs(text, ctx);
    fputc('\n', ctx);
}

// Fn+O: the scrollback and the screen as a text file in /remotebird/SHOTS.
static void save_text(app_t *a)
{
    char name[16], message[24];
    sd_capture_t *c = sd_capture_open("SSH", "TXT", name);
    if (c) {
        FILE *f = sd_capture_file(c);
        term_dump(a->term, dump_line, f);
        bool ok = !ferror(f);
        sd_capture_close(c, ok);
        snprintf(message, sizeof(message), ok ? "Saved %s" : "Save failed", name);
    } else {
        snprintf(message, sizeof(message), "No SD card");
    }
    display_label(message);
    a->label_until = esp_timer_get_time() + 2000000;
}

static int io_key(void *ctx)
{
    app_t *a = ctx;
    if (a->label_until && esp_timer_get_time() >= a->label_until) { // the message covered the first row
        a->label_until = 0;
        term_redraw(a->term);
    }
    a->ready = true;
    session_stats_sample();
    if (!a->online()) return SSH_KEY_ABORT;
    term_flush(a->term); // shows what arrived since the last poll
    int key = keyboard_read_char();
    if ((key & KEY_FN) && (key & KEY_CODE_MASK) == 'q' && !(key & KEY_REPEAT)) return SSH_KEY_CLOSE;
    if ((key & KEY_CODE_MASK) == KEY_BACK) return SSH_KEY_CLOSE; // G0
    if ((key & KEY_FN) && (key & KEY_CODE_MASK) == 'k' && !(key & KEY_REPEAT)) {
        int pick = keymenu_pick();
        term_redraw(a->term);
        display_term_clear_bottom(font_rows() * font()->height);
        return pick;
    }
    if ((key & KEY_FN) && (key & KEY_CODE_MASK) == 'o' && !(key & KEY_REPEAT)) {
        save_text(a);
        return 0;
    }
    if ((key & KEY_FN) && (key & KEY_CODE_MASK) == 'f' && !(key & KEY_REPEAT)) {
        font_index = (font_index + 1) % (sizeof(fonts) / sizeof(fonts[0]));
        term_resize(a->term, font_cols(), font_rows());
        display_term_clear_bottom(font_rows() * font()->height);
        term_flush(a->term);
        a->resized = true;
        return 0;
    }
    return key;
}

static size_t io_keymap(void *ctx, int key, uint8_t out[16])
{
    return term_key(((app_t *)ctx)->term, key, out);
}

static void io_output(void *ctx, const uint8_t *data, size_t n)
{
    term_write(((app_t *)ctx)->term, data, n);
}

static size_t io_reply(void *ctx, uint8_t *out, size_t cap)
{
    return term_reply(((app_t *)ctx)->term, out, cap);
}

static bool io_check_host(void *ctx, const uint8_t key[32])
{
    app_t *a = ctx;
    int r = sd_known_host(a->hostport, key);
    if (r == 0) ESP_LOGI("ssh", "new host key stored for %s", a->hostport);
    if (r == -1) a->host_error = "HOST KEY CHANGED";
    if (r == -2) a->host_error = "KNOWN.TXT: SD error"; // never log in to an unverified server
    return r >= 0;
}

static bool io_resize(void *ctx, unsigned *cols, unsigned *rows)
{
    app_t *a = ctx;
    if (!a->resized) return false;
    a->resized = false;
    *cols = font_cols(), *rows = font_rows();
    return true;
}

static void io_random(void *ctx, uint8_t *out, size_t n)
{
    (void)ctx;
    esp_fill_random(out, n);
}

static void io_progress(void *ctx, const char *step)
{
    status_display3("SSH  G0: cancel", ((app_t *)ctx)->hostport, step);
}

const char *ssh_app_run(const char *target, const char *password, const uint8_t *ed25519_sk,
                        bool (*online)(void), bool *auth_failed)
{
    *auth_failed = false;
    char user[33];
    const char *at = strchr(target, '@');
    if (!at || at == target || (size_t)(at - target) >= sizeof(user)) return "Use user@host[:port]";
    memcpy(user, target, at - target);
    user[at - target] = 0;
    app_t a = {.fd = -1, .online = online};
    strlcpy(a.hostport, at + 1, sizeof(a.hostport));
    if (!strchr(a.hostport, ':')) strlcat(a.hostport, ":22", sizeof(a.hostport));
    status_display3("SSH  G0: cancel", a.hostport, "Connecting");
    session_stats_start(); // also counts a failed connection attempt
    const char *error = wg_tcp_connect(a.hostport, 22, &a.fd, NULL, keyboard_cancel_pressed);
    if (error) return strcmp(error, WG_CANCELLED) ? error : NULL;
    a.term = term_new(draw_row, &a);
    if (!a.term) {
        close(a.fd);
        return "No memory for SSH";
    }
    ssh_io_t io = {
        .recv = io_recv, .send = io_send, .key = io_key, .keymap = io_keymap, .output = io_output,
        .reply = io_reply, .check_host = io_check_host, .random = io_random, .progress = io_progress,
        .user = user, .password = password, .ed25519_sk = ed25519_sk,
        .cols = font_cols(), .rows = font_rows(), .resize = io_resize, .ctx = &a,
    };
    ESP_LOGI("ssh", "free heap %u", (unsigned)esp_get_free_heap_size());
    term_resize(a.term, font_cols(), font_rows());
    display_term_clear_bottom(font_rows() * font()->height);
    error = ssh_run(&io, auth_failed);
    if (a.cancelled) error = NULL; // stopped while connecting: the same as closing the shell
    if (a.host_error) error = a.host_error;
    term_free(a.term);
    close(a.fd);
    return error;
}
