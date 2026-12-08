#include "ssh_crypto.h"
#include <string.h>

// ---- SHA-256 (FIPS 180-4) --------------------------------------------------

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static uint32_t ld32be(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t ld32le(const uint8_t *p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }
static void st32le(uint8_t *p, uint32_t v) { p[0] = v, p[1] = v >> 8, p[2] = v >> 16, p[3] = v >> 24; }

static void sha256_block(sha256_ctx_t *c, const uint8_t *p)
{
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; ++i) w[i] = ld32be(p + 4 * i);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(s, c->h, sizeof(s));
    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = s[7] + (ror(s[4], 6) ^ ror(s[4], 11) ^ ror(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + K256[i] + w[i];
        uint32_t t2 = (ror(s[0], 2) ^ ror(s[0], 13) ^ ror(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        memmove(s + 1, s, 7 * sizeof(uint32_t));
        s[4] += t1;
        s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; ++i) c->h[i] += s[i];
}

void sha256_init(sha256_ctx_t *c)
{
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(c->h, iv, sizeof(iv));
    c->len = 0;
    c->used = 0;
}

void sha256_update(sha256_ctx_t *c, const void *data, size_t n)
{
    const uint8_t *p = data;
    c->len += n;
    while (n) {
        size_t k = 64 - c->used < n ? 64 - c->used : n;
        memcpy(c->buf + c->used, p, k);
        c->used += k, p += k, n -= k;
        if (c->used == 64) {
            sha256_block(c, c->buf);
            c->used = 0;
        }
    }
}

void sha256_final(sha256_ctx_t *c, uint8_t out[32])
{
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80;
    sha256_update(c, &pad, 1);
    pad = 0;
    while (c->used != 56) sha256_update(c, &pad, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = bits >> (56 - 8 * i);
    sha256_update(c, len, 8);
    for (int i = 0; i < 8; ++i) {
        out[4 * i] = c->h[i] >> 24, out[4 * i + 1] = c->h[i] >> 16, out[4 * i + 2] = c->h[i] >> 8, out[4 * i + 3] = c->h[i];
    }
}

void sha256(const void *data, size_t n, uint8_t out[32])
{
    sha256_ctx_t c;
    sha256_init(&c);
    sha256_update(&c, data, n);
    sha256_final(&c, out);
}

// ---- ChaCha20 ----------------------------------------------------------------

#define QR(a, b, c, d) \
    a += b, d ^= a, d = d << 16 | d >> 16, c += d, b ^= c, b = b << 12 | b >> 20, \
    a += b, d ^= a, d = d << 8 | d >> 24, c += d, b ^= c, b = b << 7 | b >> 25

static void chacha_block(const uint32_t in[16], uint8_t out[64])
{
    uint32_t x[16];
    memcpy(x, in, sizeof(x));
    for (int i = 0; i < 10; ++i) {
        QR(x[0], x[4], x[8], x[12]); QR(x[1], x[5], x[9], x[13]);
        QR(x[2], x[6], x[10], x[14]); QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]); QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8], x[13]); QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; ++i) st32le(out + 4 * i, x[i] + in[i]);
}

void chacha20_xor(const uint8_t key[32], const uint8_t nonce[8], uint64_t counter, uint8_t *data, size_t n)
{
    uint32_t st[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    for (int i = 0; i < 8; ++i) st[4 + i] = ld32le(key + 4 * i);
    st[14] = ld32le(nonce), st[15] = ld32le(nonce + 4);
    uint8_t ks[64];
    while (n) {
        st[12] = (uint32_t)counter, st[13] = (uint32_t)(counter >> 32);
        chacha_block(st, ks);
        size_t k = n < 64 ? n : 64;
        for (size_t i = 0; i < k; ++i) data[i] ^= ks[i];
        data += k, n -= k, ++counter;
    }
}

// ---- Poly1305 (26-bit limbs, after poly1305-donna) -------------------------------

void poly1305_mac(const uint8_t key[32], const uint8_t *m, size_t n, uint8_t tag[16])
{
    uint32_t r0 = ld32le(key) & 0x3ffffff, r1 = (ld32le(key + 3) >> 2) & 0x3ffff03;
    uint32_t r2 = (ld32le(key + 6) >> 4) & 0x3ffc0ff, r3 = (ld32le(key + 9) >> 6) & 0x3f03fff;
    uint32_t r4 = (ld32le(key + 12) >> 8) & 0x00fffff;
    uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint32_t h0 = 0, h1 = 0, h2 = 0, h3 = 0, h4 = 0;
    while (n) {
        uint8_t b[17] = {0};
        size_t k = n < 16 ? n : 16;
        memcpy(b, m, k);
        b[k] = 1;
        uint32_t hibit = k == 16 ? (1u << 24) : 0;
        h0 += ld32le(b) & 0x3ffffff;
        h1 += (ld32le(b + 3) >> 2) & 0x3ffffff;
        h2 += (ld32le(b + 6) >> 4) & 0x3ffffff;
        h3 += (ld32le(b + 9) >> 6) & 0x3ffffff;
        h4 += (ld32le(b + 12) >> 8) | hibit;
        uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
        uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
        uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
        uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
        uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 + (uint64_t)h4 * r0;
        uint32_t c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffff;
        d1 += c; c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffff;
        d2 += c; c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffff;
        d3 += c; c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffff;
        d4 += c; c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffff;
        h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffff;
        h1 += c;
        m += k, n -= k;
    }
    uint32_t c = h1 >> 26; h1 &= 0x3ffffff;
    h2 += c; c = h2 >> 26; h2 &= 0x3ffffff;
    h3 += c; c = h3 >> 26; h3 &= 0x3ffffff;
    h4 += c; c = h4 >> 26; h4 &= 0x3ffffff;
    h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffff;
    h1 += c;
    uint32_t g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffff;
    uint32_t g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffff;
    uint32_t g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffff;
    uint32_t g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffff;
    uint32_t g4 = h4 + c - (1u << 26);
    uint32_t mask = (g4 >> 31) - 1; // all ones when h >= p
    g0 &= mask, g1 &= mask, g2 &= mask, g3 &= mask, g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0, h1 = (h1 & mask) | g1, h2 = (h2 & mask) | g2, h3 = (h3 & mask) | g3, h4 = (h4 & mask) | g4;
    h0 = h0 | (h1 << 26);
    h1 = (h1 >> 6) | (h2 << 20);
    h2 = (h2 >> 12) | (h3 << 14);
    h3 = (h3 >> 18) | (h4 << 8);
    uint64_t f = (uint64_t)h0 + ld32le(key + 16); h0 = (uint32_t)f;
    f = (uint64_t)h1 + ld32le(key + 20) + (f >> 32); h1 = (uint32_t)f;
    f = (uint64_t)h2 + ld32le(key + 24) + (f >> 32); h2 = (uint32_t)f;
    f = (uint64_t)h3 + ld32le(key + 28) + (f >> 32); h3 = (uint32_t)f;
    st32le(tag, h0), st32le(tag + 4, h1), st32le(tag + 8, h2), st32le(tag + 12, h3);
}

// ---- chacha20-poly1305@openssh.com -------------------------------------------------

static void seq_nonce(uint32_t seq, uint8_t nonce[8])
{
    memset(nonce, 0, 4);
    nonce[4] = seq >> 24, nonce[5] = seq >> 16, nonce[6] = seq >> 8, nonce[7] = seq;
}

static void poly_key(const uint8_t key[64], const uint8_t nonce[8], uint8_t pk[32])
{
    memset(pk, 0, 32);
    chacha20_xor(key, nonce, 0, pk, 32);
}

void sshcp_seal(const uint8_t key[64], uint32_t seq, uint8_t *buf, size_t n)
{
    uint8_t nonce[8], pk[32];
    seq_nonce(seq, nonce);
    chacha20_xor(key + 32, nonce, 0, buf, 4);
    chacha20_xor(key, nonce, 1, buf + 4, n - 4);
    poly_key(key, nonce, pk);
    poly1305_mac(pk, buf, n, buf + n);
}

uint32_t sshcp_length(const uint8_t key[64], uint32_t seq, const uint8_t enc_len[4])
{
    uint8_t nonce[8], l[4];
    seq_nonce(seq, nonce);
    memcpy(l, enc_len, 4);
    chacha20_xor(key + 32, nonce, 0, l, 4);
    return ld32be(l);
}

int sshcp_open(const uint8_t key[64], uint32_t seq, uint8_t *buf, size_t n, const uint8_t tag[16])
{
    uint8_t nonce[8], pk[32], t[16];
    seq_nonce(seq, nonce);
    poly_key(key, nonce, pk);
    poly1305_mac(pk, buf, n, t);
    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) diff |= t[i] ^ tag[i];
    if (diff) return -1;
    chacha20_xor(key, nonce, 1, buf + 4, n - 4);
    return 0;
}
