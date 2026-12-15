#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { RFB_WIDTH = 240, RFB_HEIGHT = 135 };
enum { RFB_ENC_HEXTILE = 2, RFB_ENC_ZRLE = 4, RFB_ENC_ALL = 6 };
#define RFB_KEY_ABORT (-1)
enum { RFB_MODE_QUALITY, RFB_MODE_FAST, RFB_MODE_GRAY, RFB_MODE_COUNT };
// Subpixel layout of the LCD for the 2:1 view: off, stripes stacked vertically (V) or side by side
// (H), in RGB or BGR order. Chosen with the Fn+X calibration screen.
enum { RFB_SUBPIX_OFF, RFB_SUBPIX_V_RGB, RFB_SUBPIX_V_BGR, RFB_SUBPIX_H_RGB, RFB_SUBPIX_H_BGR, RFB_SUBPIX_COUNT };

typedef struct {
    // >0 bytes received, 0 timeout, <0 connection closed or failed.
    int (*recv)(void *ctx, void *data, size_t size, int timeout_ms);
    bool (*send)(void *ctx, const void *data, size_t size);
    // Draw a w*h block of big-endian RGB565 pixels at LCD position (x, y).
    void (*draw)(void *ctx, unsigned x, unsigned y, unsigned w, unsigned h, const uint16_t *pixels);
    // 0 = no key, RFB_KEY_ABORT = stop (network lost), else keycodes.h code.
    int (*key)(void *ctx);
    void (*encrypt)(const char *password, uint8_t challenge[16]);
    void *ctx;
    unsigned encodings; // RFB_ENC_* mask; Raw is always enabled.
    // Shows a short status text over the picture (e.g. the colour mode name).
    void (*label)(void *ctx, const char *text);
    unsigned *mode; // RFB_MODE_*; kept by the caller across reconnects
    int64_t (*now_ms)(void *ctx); // optional clock; without it the 2:1 frame never hides
    unsigned *subpixel; // RFB_SUBPIX_*; may be NULL (off). Changed by the Fn+X calibration.
    void (*subpixel_chosen)(void *ctx, unsigned value); // optional: store the choice
    void (*mouse_mode)(void *ctx, bool on); // optional indicator (LED) for the Fn+M mouse mode
    bool insecure; // the connection is not encrypted: labels get a "! " prefix, one says UNENCRYPTED
    // Screenshot of the whole desktop (optional; Fn+O). The picture is fetched in horizontal stripes of
    // rfb_shot_rows(width) rows, top to bottom, so that the file can be written sequentially. shot_begin opens the
    // file (NULL: cannot) and fills in its name; shot_pixels gets decoded blocks inside the current stripe
    // (big-endian RGB565, stride in pixels), false = write failed; a block with w == h == 0 means the stripe
    // that starts at y is complete and can be written out; shot_end closes the file, ok = the picture
    // is complete.
    void *(*shot_begin)(void *ctx, unsigned w, unsigned h, char name[16]);
    bool (*shot_pixels)(void *ctx, void *shot, unsigned x, unsigned y, unsigned w, unsigned h, const uint16_t *pixels,
                        unsigned stride);
    void (*shot_end)(void *ctx, void *shot, bool ok);
} rfb_io_t;

// Rows of one screenshot stripe for a desktop this wide (0: too wide); the stripe buffer is RFB_SHOT_BUFFER bytes.
enum { RFB_SHOT_BUFFER = 16384 };
unsigned rfb_shot_rows(unsigned width);

// Returns a displayable error, or NULL when the user closed the viewer.
const char *rfb_view(const rfb_io_t *io, const char *password);

// Persistent zlib stream used by ZRLE (platform specific implementation).
typedef struct rfb_inflater rfb_inflater_t;
rfb_inflater_t *rfb_inflater_new(void);
void rfb_inflater_free(rfb_inflater_t *z);
// Consumes up to *in_size bytes and produces up to *out_size bytes; both are updated.
bool rfb_inflate(rfb_inflater_t *z, const uint8_t *in, size_t *in_size, uint8_t *out, size_t *out_size);
