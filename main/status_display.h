#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t status_display_init(void);
void status_display(const char *heading, const char *detail);
// Input field with a block cursor at `cursor` (0..strlen(value)).
void display_field(const char *label, const char *value, size_t cursor, bool secret, const char *hint);
void display_error(const char *heading, const char *message);

void status_display3(const char *heading, const char *detail, const char *hint);
// Home screen: status lines, the keys and up to 4 log lines (see status_display.c).
void display_home(bool online, const char *heading, const char *ssid, const char *lan, const char *nb,
                  const char *hint, const char *const *log, int nlog);
void display_label(const char *text);
#include "term.h"
#include "fonts.h"
void display_term_row(int row, const term_cell_t *cells, int ncols, int cursor_col, const font_t *font);
void display_term_row_at(int row, const term_cell_t *cells, int ncols, int cursor_col, const font_t *font, int xoff,
                         int yoff);
void display_term_clear_bottom(int y0);
void display_term_clear_range(int y0, int y1);
void display_text_line(int row, const char *text, bool inverse);
void display_text_line_font(const font_t *font, int row, const char *text, bool inverse);
void display_text_line_at(const font_t *font, int row, const char *text, bool inverse, int xoff, int yoff);
void display_message(const char *title, const char *text, const char *hint);
void display_warning(const char *title, const char *text, const char *hint);
void display_rect(unsigned x, unsigned y, unsigned w, unsigned h, const uint16_t *pixels);
