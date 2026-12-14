#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Small xterm-compatible terminal emulator for the SSH client. Cells hold ISO 8859-2
// characters; the active size can change (at most TERM_COLS x TERM_ROWS).
enum { TERM_COLS = 40, TERM_ROWS = 16 };
enum { TERM_BOLD = 1, TERM_UNDERLINE = 2, TERM_REVERSE = 4 };

typedef struct {
    uint8_t ch;      // ISO 8859-2: 32..126 and 160..255
    uint8_t attr;    // TERM_*
    uint16_t fg, bg; // RGB565 (native byte order)
} term_cell_t;

typedef struct term term_t;
// Draws one row; cursor_col is the cursor column in this row or -1.
typedef void (*term_draw_row_fn)(void *ctx, int row, const term_cell_t *cells, int cursor_col);

term_t *term_new(term_draw_row_fn draw, void *ctx);
void term_free(term_t *t);
void term_write(term_t *t, const uint8_t *data, size_t n);
void term_flush(term_t *t);                       // redraws changed rows
void term_redraw(term_t *t);                      // redraws everything
size_t term_reply(term_t *t, uint8_t *out, size_t cap); // answers to terminal queries
size_t term_key(term_t *t, int key, uint8_t out[16]);   // keycodes.h -> bytes for the host
// Plain text of a row (for tests); out needs TERM_COLS + 1 bytes.
void term_row_text(const term_t *t, int row, char *out);
// Changes the active size; the caller tells the remote side (SSH window-change).
void term_resize(term_t *t, int cols, int rows);
void term_size(const term_t *t, int *cols, int *rows);
// Calls line(ctx, text) with UTF-8 text for every line that scrolled off the screen (oldest first, at most
// TERM_HISTORY) and then for the rows of the screen. Trailing spaces and trailing empty rows are cut.
enum { TERM_HISTORY = 200 };
void term_dump(const term_t *t, void (*line)(void *ctx, const char *text), void *ctx);
