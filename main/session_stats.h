#pragma once
#include <stdint.h>

// Lowest free heap and duration of the current VNC or SSH session (for LOG.TXT).
void session_stats_start(void);
void session_stats_sample(void);                      // call often during the session
void session_stats_text(char *out, unsigned size);    // "after 123 s, min heap 45678"
