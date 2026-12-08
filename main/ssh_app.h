#pragma once
#include <stdbool.h>
#include <stdint.h>

// Runs an interactive SSH session on the LCD. target = "user@a.b.c.d[:port]".
// Returns NULL when the session ended normally, else a displayable error.
const char *ssh_app_run(const char *target, const char *password, const uint8_t *ed25519_sk,
                        bool (*online)(void), bool *auth_failed);
