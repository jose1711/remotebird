#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Minimal SSH-2 client: curve25519-sha256 (+ strict KEX), ssh-ed25519 host keys,
// chacha20-poly1305@openssh.com, publickey (ed25519) and password authentication,
// one interactive session channel with a pty.

#define SSH_KEY_ABORT (-1) // network lost
#define SSH_KEY_CLOSE (-2) // the user closes the session

typedef struct {
    // >0 bytes received, 0 timeout, <0 connection closed or failed.
    int (*recv)(void *ctx, void *data, size_t size, int timeout_ms);
    bool (*send)(void *ctx, const void *data, size_t size);
    // 0 = no key, SSH_KEY_ABORT/SSH_KEY_CLOSE, else a key code (keycodes.h).
    int (*key)(void *ctx);
    // Translates a key code into bytes for the remote side (terminal dependent).
    size_t (*keymap)(void *ctx, int key, uint8_t out[16]);
    // Terminal output from the server, and replies the terminal wants to send back.
    void (*output)(void *ctx, const uint8_t *data, size_t n);
    size_t (*reply)(void *ctx, uint8_t *out, size_t cap);
    // Host key check (trust on first use); false rejects the server.
    bool (*check_host)(void *ctx, const uint8_t key[32]);
    void (*random)(void *ctx, uint8_t *out, size_t n);
    void (*progress)(void *ctx, const char *step); // optional
    const char *user;
    const char *password;     // NULL or "" = no password authentication
    const uint8_t *ed25519_sk; // 64 bytes (seed || public key) or NULL
    unsigned cols, rows;
    // Optional: returns true (once) with the new size after the terminal was resized.
    bool (*resize)(void *ctx, unsigned *cols, unsigned *rows);
    void *ctx;
} ssh_io_t;

// Returns NULL when the session ended normally (shell exited or the user closed it),
// otherwise a displayable error. *auth_failed is set when the login was rejected.
const char *ssh_run(const ssh_io_t *io, bool *auth_failed);

// Parses an unencrypted OpenSSH ed25519 private key file ("openssh-key-v1").
// Returns false when the file is not such a key (or is passphrase protected).
bool ssh_parse_private_key(const char *text, size_t len, uint8_t sk[64]);
