#pragma once
#include <stdbool.h>

// Returns a displayable error, or NULL when the user closed the viewer.
const char *vnc_connect(const char *endpoint, const char *password, bool (*online)(void));
// Errors that a reconnect with the same settings cannot fix.
bool vnc_error_is_permanent(const char *error);
// Subpixel layout name from SUBPIX.TXT ("off", "v-rgb", ...); NULL or unknown = off.
void vnc_set_subpixel(const char *name);
