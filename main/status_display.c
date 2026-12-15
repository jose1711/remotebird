#include "status_display.h"
#include "term.h"
#include "fonts.h"

#include "ascii_font.h"
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"

static esp_lcd_panel_handle_t panel;
static esp_lcd_panel_io_handle_t io;
static const char *TAG = "status_lcd";
enum { WIDTH = 240, HEIGHT = 135, BAND = 4 }; // everything is drawn in 4-row strips (1.9 KB buffer)

static bool glyph_pixel(unsigned char ch, int x, int y)
{
    if (ch < 32 || ch > 126) ch = '?';
    return (glyphs[ch - 32][x] & (1u << y)) != 0;
}

static uint16_t band[BAND][WIDTH];

// Sends band rows 0..n-1 to LCD rows y..y+n-1 and waits, so that the buffer can be reused.
static bool flush_band(int y, int n)
{
    if (esp_lcd_panel_draw_bitmap(panel, 0, y, WIDTH, y + n, band) != ESP_OK) return false;
    return esp_lcd_panel_io_tx_param(io, 0, NULL, 0) == ESP_OK; // synchronous NOP drains the transfer
}

// One band row of large (2x) text: text line `line` row `gy` (0..15), white on black.
// cursor >= 0 draws that cell inverted (block cursor of an input field).
static void big_text_row(uint16_t *dst, const char *text, int gy, int cursor)
{
    if (cursor >= 0 && cursor < 19)
        for (int x = -1; x < 11; ++x) dst[6 + cursor * 12 + x] = 0xffff;
    for (int i = 0; text && text[i] && i < 19; ++i)
        for (int x = 0; x < 10; ++x)
            if (glyph_pixel(text[i], x / 2, gy / 2)) dst[6 + i * 12 + x] = i == cursor ? 0 : 0xffff;
}

static int field_cursor = -1; // cursor column of the detail line while an input field is shown

static void render4(const char *line0, const char *line1, const char *line2, const char *line3)
{
    if (!panel) return;
    const char *lines[] = {line0, line1, line2, line3};
    for (int top = 0; top < HEIGHT; top += BAND) {
        memset(band, 0, sizeof(band));
        int n = top + BAND < HEIGHT ? BAND : HEIGHT - top;
        for (int j = 0; j < n; ++j) { // text lines are 16 rows high, at y = 16, 48, 80, 112
            int y = top + j, line = (y - 16) / 32, gy = (y - 16) % 32;
            if (y >= 16 && gy < 16 && line < 4) big_text_row(band[j], lines[line], gy, line == 2 ? field_cursor : -1);
        }
        if (!flush_band(top, n)) return;
    }
}

static void render(const char *heading, const char *detail, const char *hint)
{
    render4("REMOTEBIRD", heading, detail, hint);
}

#define RGB565(r, g, b) ((uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))

// A line of text in the given font; the first label_len characters get label_fg.
static void colored_line(const font_t *font, int row, const char *text, int label_len, uint16_t label_fg, uint16_t fg,
                         uint16_t bg, int xoff, int yoff)
{
    term_cell_t cells[TERM_COLS];
    int cols = (WIDTH - 2 * xoff) / font->width < TERM_COLS ? (WIDTH - 2 * xoff) / font->width : TERM_COLS;
    bool end = false;
    for (int i = 0; i < cols; ++i) {
        char ch = end ? ' ' : text[i];
        if (!ch) end = true, ch = ' ';
        if (ch < 32 || ch > 126) ch = '?';
        cells[i] = (term_cell_t){(uint8_t)ch, 0, i < label_len ? label_fg : fg, bg};
    }
    display_term_row_at(row, cells, cols, -1, font, xoff, yoff);
}

// Home screen in the 7x13 font with a margin around it (32 columns, 9 rows): heading (green when NetBird
// is online, amber otherwise), Wi-Fi, LAN and NetBird lines, the keys, then the latest 4 log lines, oldest
// first. A log line starts with its level: 'E' red, 'W' yellow, anything else grey-green; "" = empty.
void display_home(bool online, const char *heading, const char *ssid, const char *lan, const char *nb,
                  const char *hint, const char *const *log, int nlog)
{
    enum { MX = 8, MY = 9, ROWS = 9 };
    const font_t *f = &font_7x13;
    const uint16_t white = 0xffff, label = RGB565(0, 200, 220);
    char line[48];
    display_term_clear_range(0, MY);
    colored_line(f, 0, heading, 0, 0, 0, online ? RGB565(0, 170, 80) : RGB565(230, 140, 0), MX, MY);
    snprintf(line, sizeof(line), "WIFI %s", ssid);
    colored_line(f, 1, line, 5, label, white, 0, MX, MY);
    snprintf(line, sizeof(line), "LAN  %s", lan);
    colored_line(f, 2, line, 5, label, white, 0, MX, MY);
    snprintf(line, sizeof(line), "NB   %s", nb);
    colored_line(f, 3, line, 5, label, white, 0, MX, MY);
    colored_line(f, 4, hint, 0, 0, white, RGB565(0, 60, 150), MX, MY);
    for (int i = 0; i < ROWS - 5; ++i) {
        const char *entry = i < nlog && log[i][0] ? log[i] : " ";
        uint16_t color = entry[0] == 'E' ? RGB565(255, 90, 90) : entry[0] == 'W' ? RGB565(255, 210, 60) : RGB565(150, 200, 150);
        colored_line(f, 5 + i, entry + 1, 0, 0, color, 0, MX, MY);
    }
    display_term_clear_range(MY + ROWS * f->height, HEIGHT);
}

// Full-screen warning in the 7x13 font (32 columns, 9 rows): a red title bar, the wrapped text, a hint bar.
void display_warning(const char *title, const char *text, const char *hint)
{
    enum { MX = 8, MY = 9, ROWS = 9, COLS = 32 };
    const font_t *f = &font_7x13;
    const uint16_t white = 0xffff;
    display_term_clear_range(0, MY);
    colored_line(f, 0, title, 0, 0, white, RGB565(200, 0, 0), MX, MY);
    const char *p = text ? text : "";
    for (int row = 1; row < ROWS - 1; ++row) {
        while (*p == ' ') ++p;
        size_t n = strlen(p);
        if (n > COLS) { // break at the last space that fits, else hard
            n = COLS;
            for (size_t i = COLS; i > 0; --i)
                if (p[i] == ' ') {
                    n = i;
                    break;
                }
        }
        char line[COLS + 1];
        memcpy(line, p, n);
        line[n] = 0;
        colored_line(f, row, line, 0, 0, white, 0, MX, MY);
        p += n;
    }
    colored_line(f, ROWS - 1, hint ? hint : "", 0, 0, white, RGB565(0, 60, 150), MX, MY);
    display_term_clear_range(MY + ROWS * f->height, HEIGHT);
}

void status_display(const char *heading, const char *detail)
{
    render(heading, detail, "");
}

void status_display3(const char *heading, const char *detail, const char *hint)
{
    render(heading, detail, hint);
}

// One row of text cells in the given font (terminal, menus).
void display_term_row(int row, const term_cell_t *cells, int ncols, int cursor_col, const font_t *font)
{
    display_term_row_at(row, cells, ncols, cursor_col, font, 0, 0);
}

// The same, moved by xoff pixels to the right and yoff pixels down (a margin around the text).
void display_term_row_at(int row, const term_cell_t *cells, int ncols, int cursor_col, const font_t *font, int xoff,
                         int yoff)
{
    int fw = font->width, fh = font->height;
    if (!panel || row < 0 || yoff + (row + 1) * fh > HEIGHT) return;
    if (xoff + ncols * fw > WIDTH) ncols = (WIDTH - xoff) / fw;
    for (int y0 = 0; y0 < fh; y0 += BAND) { // the glyph rows in strips of BAND
        int n = fh - y0 < BAND ? fh - y0 : BAND;
        for (int i = 0; i < ncols; ++i) {
            const term_cell_t *c = &cells[i];
            uint16_t fg = c->fg, bg = c->bg;
            if (!(c->attr & TERM_REVERSE) != !(i == cursor_col)) {
                uint16_t t = fg;
                fg = bg, bg = t;
            }
            fg = (uint16_t)(fg << 8 | fg >> 8), bg = (uint16_t)(bg << 8 | bg >> 8); // LCD byte order
            for (int j = 0; j < n; ++j) {
                int y = y0 + j;
                uint16_t bits = font_row(font, c->ch, y);
                if (y == fh - 1 && (c->attr & TERM_UNDERLINE)) bits = 0xffff;
                if (c->attr & TERM_BOLD) bits |= bits >> 1; // fake bold
                for (int x = 0; x < fw; ++x) band[j][xoff + i * fw + x] = (bits & (0x8000 >> x)) ? fg : bg;
            }
        }
        for (int j = 0; j < n; ++j) { // the margin and the unused space right of the last column
            for (int x = 0; x < xoff; ++x) band[j][x] = 0;
            for (int x = xoff + ncols * fw; x < WIDTH; ++x) band[j][x] = 0;
        }
        if (!flush_band(yoff + row * fh + y0, n)) return;
    }
}

// Full-screen message in the small font: title (inverse), text wrapped at word boundaries,
// hint on the last row.
void display_message(const char *title, const char *text, const char *hint)
{
    display_text_line(0, title, true);
    display_text_line(1, "", false);
    int row = 2;
    const char *p = text ? text : "";
    while (row < 14) {
        while (*p == ' ') ++p;
        size_t n = strlen(p);
        if (n > TERM_COLS) { // break at the last space that fits, else hard
            n = TERM_COLS;
            for (size_t i = TERM_COLS; i > 0; --i)
                if (p[i] == ' ') {
                    n = i;
                    break;
                }
        }
        char line[TERM_COLS + 1];
        memcpy(line, p, n);
        line[n] = 0;
        display_text_line(row++, line, false);
        p += n;
    }
    display_text_line(14, "", false);
    display_text_line(15, hint ? hint : "", false);
    display_term_clear_bottom(TERM_ROWS * 8);
}

// Clears the screen from y0 to the bottom (below the last text row).
void display_term_clear_bottom(int y0)
{
    display_term_clear_range(y0, HEIGHT);
}

// Clears the LCD rows y0 .. y1 - 1.
void display_term_clear_range(int y0, int y1)
{
    if (!panel || y0 >= HEIGHT) return;
    if (y1 > HEIGHT) y1 = HEIGHT;
    memset(band, 0, sizeof(band));
    for (int y = y0; y < y1; y += BAND) {
        int end = y + BAND < y1 ? y + BAND : y1;
        if (esp_lcd_panel_draw_bitmap(panel, 0, y, WIDTH, end, band) == ESP_OK)
            esp_lcd_panel_io_tx_param(io, 0, NULL, 0);
    }
}

// A row of plain text (menus, lists) in the given font; longer text is cut.
void display_text_line_font(const font_t *font, int row, const char *text, bool inverse)
{
    display_text_line_at(font, row, text, inverse, 0, 0);
}

// The same with a margin: moved xoff pixels right and yoff pixels down, cut at the right margin too.
void display_text_line_at(const font_t *font, int row, const char *text, bool inverse, int xoff, int yoff)
{
    term_cell_t cells[TERM_COLS];
    int cols = (WIDTH - 2 * xoff) / font->width < TERM_COLS ? (WIDTH - 2 * xoff) / font->width : TERM_COLS;
    bool end = false;
    for (int i = 0; i < cols; ++i) {
        char ch = end ? ' ' : text[i];
        if (!ch) end = true, ch = ' ';
        if (ch < 32 || ch > 126) ch = '?';
        cells[i] = (term_cell_t){(uint8_t)ch, inverse ? TERM_REVERSE : 0, 0xd69a, 0x0000};
    }
    display_term_row_at(row, cells, cols, -1, font, xoff, yoff);
}

void display_text_line(int row, const char *text, bool inverse)
{
    display_text_line_font(&font_5x8, row, text, inverse);
}

void display_error(const char *heading, const char *message)
{
    char first[20], second[20];
    size_t n = strnlen(message, 19);
    memcpy(first, message, n);
    first[n] = 0;
    strlcpy(second, message + n, sizeof(second));
    render(heading, first, second);
}

void display_field(const char *label, const char *value, size_t cursor, bool secret, const char *hint)
{
    enum { W = 19 }; // cells on a line
    size_t length = strlen(value);
    if (cursor > length) cursor = length;
    // The window moves only when the cursor leaves it, and stays filled when text is deleted.
    static size_t start;
    if (cursor < start) start = cursor;
    if (cursor >= start + W) start = cursor - W + 1;
    if (start && length + 1 - start < W) start = length + 1 > W ? length + 1 - W : 0;
    size_t count = length - start < W ? length - start : W;
    char visible[W + 1];
    if (secret) memset(visible, '*', count);
    else memcpy(visible, value + start, count);
    visible[count] = 0;
    field_cursor = (int)(cursor - start);
    render(label, visible, hint);
    field_cursor = -1;
}

esp_err_t status_display_init(void)
{
    const spi_bus_config_t bus = {
        .mosi_io_num = 35, .miso_io_num = -1, .sclk_io_num = 36,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 4096, // VNC blocks are up to 2 KB
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "SPI");
    const esp_lcd_panel_io_spi_config_t cfg = {
        .cs_gpio_num = 37, .dc_gpio_num = 34, .pclk_hz = 40000000,
        .trans_queue_depth = 1, .lcd_cmd_bits = 8, .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(SPI3_HOST, &cfg, &io), TAG, "SPI LCD");
    const esp_lcd_panel_dev_config_t dev = {.reset_gpio_num = 33, .bits_per_pixel = 16};
    esp_lcd_panel_handle_t p;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(io, &dev, &p), TAG, "ST7789");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(p), TAG, "reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(p), TAG, "init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(p, true), TAG, "orientation");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(p, true, false), TAG, "orientation");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(p, 40, 53), TAG, "offset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(p, true), TAG, "invert");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(p, true), TAG, "display on");
    ESP_RETURN_ON_ERROR(gpio_set_direction(GPIO_NUM_38, GPIO_MODE_OUTPUT), TAG, "backlight");
    ESP_RETURN_ON_ERROR(gpio_set_level(GPIO_NUM_38, 1), TAG, "backlight");
    panel = p;
    return ESP_OK;
}

// Short text in a black strip at the top of the screen (white, 2x font).
void display_label(const char *text)
{
    if (!panel) return;
    for (int top = 0; top < 16; top += BAND) {
        memset(band, 0, sizeof(band));
        for (int j = 0; j < BAND; ++j) big_text_row(band[j], text, top + j, -1);
        if (!flush_band(top, BAND)) return;
    }
}

void display_rect(unsigned x, unsigned y, unsigned w, unsigned h, const uint16_t *pixels)
{
    if (!panel || !w || !h || x + w > WIDTH || y + h > HEIGHT) return;
    // esp_lcd splits the transfer into DMA-sized chunks.
    if (esp_lcd_panel_draw_bitmap(panel, x, y, x + w, y + h, pixels) == ESP_OK)
        esp_lcd_panel_io_tx_param(io, 0, NULL, 0); // wait before the buffer changes
}
