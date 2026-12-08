#pragma once
#include <stdbool.h>
#include <stddef.h>

// Captive portal ("free Wi-Fi, accept the terms"): checks plain HTTP connectivity and, when a
// portal intercepts it, submits its form or follows its JavaScript/meta redirect like a click.
typedef enum {
    PORTAL_OPEN,      // internet works, no portal
    PORTAL_LOGGED_IN, // a portal was there and accepted us
    PORTAL_STUCK,     // a portal we could not pass (detail says why)
    PORTAL_NO_NET,    // the probe server could not be reached at all
} portal_result_t;

typedef struct {
    const char *probe_url; // NULL = http://connectivitycheck.gstatic.com/generate_204
    void (*progress)(void *ctx, const char *step, const char *url);    // optional
    void (*save_page)(void *ctx, const char *html);                    // optional: first portal page
    void *ctx;
} portal_io_t;

portal_result_t portal_check(const portal_io_t *io, char *detail, size_t detail_size);
const char *portal_result_name(portal_result_t r);
