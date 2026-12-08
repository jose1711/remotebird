#pragma once
#include <stddef.h>
#include <stdint.h>

// Small self-contained primitives for the SSH client (no hardware acceleration needed
// at the data rates of the NetBird relay).

typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    size_t used;
} sha256_ctx_t;

void sha256_init(sha256_ctx_t *c);
void sha256_update(sha256_ctx_t *c, const void *data, size_t n);
void sha256_final(sha256_ctx_t *c, uint8_t out[32]);
void sha256(const void *data, size_t n, uint8_t out[32]);

// Original ChaCha20 (64-bit nonce, 64-bit block counter) as used by OpenSSH.
void chacha20_xor(const uint8_t key[32], const uint8_t nonce[8], uint64_t counter, uint8_t *data, size_t n);

void poly1305_mac(const uint8_t key[32], const uint8_t *msg, size_t n, uint8_t tag[16]);

// chacha20-poly1305@openssh.com: key[0..31] = payload key, key[32..63] = length key.
// seal: buf = 4-byte length || payload (n bytes total), appends a 16-byte tag at buf[n].
void sshcp_seal(const uint8_t key[64], uint32_t seq, uint8_t *buf, size_t n);
// Decrypts the 4-byte length only (needed to know how much to read).
uint32_t sshcp_length(const uint8_t key[64], uint32_t seq, const uint8_t enc_len[4]);
// Verifies the tag over buf[0..n) and decrypts buf[4..n) in place; 0 on success.
int sshcp_open(const uint8_t key[64], uint32_t seq, uint8_t *buf, size_t n, const uint8_t tag[16]);
