#include "ssh.h"
#include "ssh_crypto.h"
#include "tweetnacl.h"
#include <stdlib.h>
#include <string.h>

enum {
    MSG_DISCONNECT = 1, MSG_IGNORE = 2, MSG_UNIMPLEMENTED = 3, MSG_DEBUG = 4,
    MSG_SERVICE_REQUEST = 5, MSG_SERVICE_ACCEPT = 6, MSG_EXT_INFO = 7,
    MSG_KEXINIT = 20, MSG_NEWKEYS = 21, MSG_KEX_ECDH_INIT = 30, MSG_KEX_ECDH_REPLY = 31,
    MSG_USERAUTH_REQUEST = 50, MSG_USERAUTH_FAILURE = 51, MSG_USERAUTH_SUCCESS = 52,
    MSG_USERAUTH_BANNER = 53, MSG_USERAUTH_PASSWD_CHANGEREQ = 60,
    MSG_GLOBAL_REQUEST = 80, MSG_REQUEST_FAILURE = 82,
    MSG_CHANNEL_OPEN = 90, MSG_CHANNEL_OPEN_CONFIRMATION = 91, MSG_CHANNEL_OPEN_FAILURE = 92,
    MSG_CHANNEL_WINDOW_ADJUST = 93, MSG_CHANNEL_DATA = 94, MSG_CHANNEL_EXTENDED_DATA = 95,
    MSG_CHANNEL_EOF = 96, MSG_CHANNEL_CLOSE = 97, MSG_CHANNEL_REQUEST = 98,
    MSG_CHANNEL_SUCCESS = 99, MSG_CHANNEL_FAILURE = 100,
};

enum { IN_CAP = 2048, PKT_CAP = 12288, OUT_CAP = 2048, WINDOW = 16384, MAX_PACKET = 4096 };
static const char VERSION[] = "SSH-2.0-CardputerSSH_0.1";

typedef struct {
    const ssh_io_t *io;
    bool err, enc_in, enc_out, strict;
    const char *fail; // error text for the caller
    size_t in_pos, in_len;
    uint32_t seq_in, seq_out;
    uint8_t key_in[64], key_out[64], session_id[32];
    uint32_t remote_id, remote_window, local_window;
    char server_version[256];
    uint8_t *i_s; // server KEXINIT payload
    size_t i_s_len;
    uint8_t *payload; // current packet payload (inside pkt)
    size_t payload_len;
    uint8_t in[IN_CAP];
    uint8_t pkt[PKT_CAP];
    uint8_t out[OUT_CAP];
    size_t out_len; // payload bytes built at out + 5
} ssh_t;

// ---- byte I/O ----------------------------------------------------------------

static bool fail(ssh_t *s, const char *why)
{
    if (!s->err) s->fail = why;
    s->err = true;
    return false;
}

static bool read_raw(ssh_t *s, void *p, size_t n, int timeout_ms)
{
    uint8_t *d = p;
    while (n && !s->err) {
        if (s->in_pos == s->in_len) {
            s->in_pos = s->in_len = 0;
            int got = s->io->recv(s->io->ctx, s->in, sizeof(s->in), timeout_ms);
            if (got <= 0) return fail(s, got < 0 ? "Connection lost" : "Server timeout");
            s->in_len = got;
        }
        size_t c = s->in_len - s->in_pos < n ? s->in_len - s->in_pos : n;
        memcpy(d, s->in + s->in_pos, c);
        s->in_pos += c, d += c, n -= c;
    }
    return !s->err;
}

static bool send_raw(ssh_t *s, const void *p, size_t n)
{
    if (!s->err && !s->io->send(s->io->ctx, p, n)) fail(s, "Connection lost");
    return !s->err;
}

// ---- packet building -------------------------------------------------------------

static void begin(ssh_t *s, uint8_t type)
{
    s->out_len = 0;
    s->out[5] = type;
    s->out_len = 1;
}

static void put(ssh_t *s, const void *p, size_t n)
{
    if (s->out_len + n > OUT_CAP - 5 - 32 - 16) {
        fail(s, "Packet too large");
        return;
    }
    memcpy(s->out + 5 + s->out_len, p, n);
    s->out_len += n;
}

static void put_u8(ssh_t *s, uint8_t v) { put(s, &v, 1); }
static void put_u32(ssh_t *s, uint32_t v)
{
    uint8_t b[4] = {v >> 24, v >> 16, v >> 8, v};
    put(s, b, 4);
}
static void put_str(ssh_t *s, const void *p, size_t n)
{
    put_u32(s, n);
    put(s, p, n);
}
static void put_cstr(ssh_t *s, const char *str) { put_str(s, str, strlen(str)); }

static bool send_packet(ssh_t *s)
{
    if (s->err) return false;
    size_t len = s->out_len;
    size_t pad = 8 - ((s->enc_out ? 1 : 5) + len) % 8;
    if (pad < 4) pad += 8;
    if (5 + len + pad + 16 > OUT_CAP) return fail(s, "Packet too large");
    uint8_t *b = s->out;
    uint32_t plen = 1 + len + pad;
    b[0] = plen >> 24, b[1] = plen >> 16, b[2] = plen >> 8, b[3] = plen;
    b[4] = pad;
    s->io->random(s->io->ctx, b + 5 + len, pad);
    size_t total = 4 + plen;
    if (s->enc_out) {
        sshcp_seal(s->key_out, s->seq_out, b, total);
        total += 16;
    }
    s->seq_out++;
    return send_raw(s, b, total);
}

// ---- packet reading --------------------------------------------------------------

static bool read_packet(ssh_t *s, int timeout_ms)
{
    uint8_t *b = s->pkt;
    if (!read_raw(s, b, 4, timeout_ms)) return false;
    uint32_t len = s->enc_in ? sshcp_length(s->key_in, s->seq_in, b) : (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
    if (len < 5 || len > PKT_CAP - 4 - 16) return fail(s, "Bad packet length"); // no 32-bit overflow
    if (!read_raw(s, b + 4, len + (s->enc_in ? 16 : 0), 10000)) return false;
    if (s->enc_in && sshcp_open(s->key_in, s->seq_in, b, 4 + len, b + 4 + len)) return fail(s, "Packet MAC error");
    s->seq_in++;
    uint8_t pad = b[4];
    if (pad + 1u >= len) return fail(s, "Bad padding");
    s->payload = b + 5;
    s->payload_len = len - pad - 1;
    return true;
}

typedef struct {
    const uint8_t *p;
    size_t n;
    bool bad;
} rd_t;

static uint8_t get_u8(rd_t *r)
{
    if (r->n < 1) { r->bad = true; return 0; }
    r->n--;
    return *r->p++;
}

static uint32_t get_u32(rd_t *r)
{
    if (r->n < 4) { r->bad = true; return 0; }
    uint32_t v = (uint32_t)r->p[0] << 24 | r->p[1] << 16 | r->p[2] << 8 | r->p[3];
    r->p += 4, r->n -= 4;
    return v;
}

static const uint8_t *get_str(rd_t *r, size_t *len)
{
    size_t n = get_u32(r);
    if (r->bad || n > r->n) { r->bad = true; *len = 0; return NULL; }
    const uint8_t *p = r->p;
    r->p += n, r->n -= n;
    *len = n;
    return p;
}

static bool str_eq(const uint8_t *p, size_t n, const char *s)
{
    return p && n == strlen(s) && !memcmp(p, s, n);
}

// Comma separated name-list contains the name.
static bool list_has(const uint8_t *list, size_t n, const char *name)
{
    size_t k = strlen(name);
    for (size_t i = 0; i < n;) {
        size_t j = i;
        while (j < n && list[j] != ',') ++j;
        if (j - i == k && !memcmp(list + i, name, k)) return true;
        i = j + 1;
    }
    return false;
}

// Reads the next packet, skipping IGNORE/DEBUG outside a strict key exchange.
static uint8_t next(ssh_t *s, int timeout_ms, bool in_kex)
{
    for (;;) {
        if (!read_packet(s, timeout_ms)) return 0;
        uint8_t type = s->payload[0];
        if (type == MSG_DISCONNECT) {
            rd_t r = {s->payload + 1, s->payload_len - 1, false};
            get_u32(&r);
            size_t n;
            const uint8_t *msg = get_str(&r, &n);
            static char reason[64];
            size_t k = r.bad ? 0 : n < sizeof(reason) - 1 ? n : sizeof(reason) - 1;
            if (k) memcpy(reason, msg, k);
            reason[k] = 0;
            fail(s, k ? reason : "Server disconnected");
            return 0;
        }
        if ((type == MSG_IGNORE || type == MSG_DEBUG || type == MSG_UNIMPLEMENTED) && !(in_kex && s->strict)) continue;
        return type;
    }
}

// ---- key exchange ----------------------------------------------------------------

static const char KEX_ALGS[] = "curve25519-sha256,curve25519-sha256@libssh.org,kex-strict-c-v00@openssh.com";
static const char CIPHER[] = "chacha20-poly1305@openssh.com";

static void hash_str(sha256_ctx_t *h, const void *p, size_t n)
{
    uint8_t l[4] = {n >> 24, n >> 16, n >> 8, n};
    sha256_update(h, l, 4);
    sha256_update(h, p, n);
}

static void hash_mpint(sha256_ctx_t *h, const uint8_t k[32])
{
    size_t i = 0;
    while (i < 32 && !k[i]) ++i;
    uint8_t zero = 0;
    bool lead = i < 32 && (k[i] & 0x80);
    size_t n = 32 - i + lead;
    uint8_t l[4] = {n >> 24, n >> 16, n >> 8, n};
    sha256_update(h, l, 4);
    if (lead) sha256_update(h, &zero, 1);
    sha256_update(h, k + i, 32 - i);
}

static void derive(const uint8_t k[32], const uint8_t h[32], char letter, const uint8_t sid[32], uint8_t out[64])
{
    sha256_ctx_t c;
    sha256_init(&c);
    hash_mpint(&c, k);
    sha256_update(&c, h, 32);
    sha256_update(&c, &letter, 1);
    sha256_update(&c, sid, 32);
    sha256_final(&c, out);
    sha256_init(&c);
    hash_mpint(&c, k);
    sha256_update(&c, h, 32);
    sha256_update(&c, out, 32);
    sha256_final(&c, out + 32);
}

static bool key_exchange(ssh_t *s)
{
    // Version strings.
    char line[256];
    char hello[sizeof(VERSION) + 2];
    memcpy(hello, VERSION, sizeof(VERSION) - 1);
    memcpy(hello + sizeof(VERSION) - 1, "\r\n", 2);
    if (!send_raw(s, hello, sizeof(VERSION) + 1)) return false;
    for (int lines = 0;; ++lines) {
        size_t n = 0;
        for (;;) {
            char ch;
            if (!read_raw(s, &ch, 1, 10000)) return false;
            if (ch == '\n') break;
            if (n < sizeof(line) - 1) line[n++] = ch;
        }
        if (n && line[n - 1] == '\r') --n;
        line[n] = 0;
        if (!strncmp(line, "SSH-", 4)) break;
        if (lines > 20) return fail(s, "No SSH server");
    }
    if (strncmp(line, "SSH-2.0-", 8) && strncmp(line, "SSH-1.99-", 9)) return fail(s, "Needs SSH 2");
    strcpy(s->server_version, line);

    // Our KEXINIT (I_C), kept for the exchange hash.
    uint8_t cookie[16];
    s->io->random(s->io->ctx, cookie, 16);
    begin(s, MSG_KEXINIT);
    put(s, cookie, 16);
    put_cstr(s, KEX_ALGS);
    put_cstr(s, "ssh-ed25519");
    put_cstr(s, CIPHER);
    put_cstr(s, CIPHER);
    put_cstr(s, "hmac-sha2-256"); // not used with an AEAD cipher
    put_cstr(s, "hmac-sha2-256");
    put_cstr(s, "none");
    put_cstr(s, "none");
    put_cstr(s, "");
    put_cstr(s, "");
    put_u8(s, 0);
    put_u32(s, 0);
    size_t i_c_len = s->out_len;
    uint8_t *i_c = malloc(i_c_len);
    if (!i_c) return fail(s, "No memory");
    memcpy(i_c, s->out + 5, i_c_len);
    if (!send_packet(s)) goto out;

    // Server KEXINIT (I_S). The first packet may not be IGNORE in strict mode, which is
    // only known after it arrives, so accept a non-strict first packet here.
    uint8_t type = next(s, 10000, false);
    if (s->err) goto out;
    if (type != MSG_KEXINIT) { fail(s, "Expected KEXINIT"); goto out; }
    s->i_s = malloc(s->payload_len);
    if (!s->i_s) { fail(s, "No memory"); goto out; }
    memcpy(s->i_s, s->payload, s->payload_len);
    s->i_s_len = s->payload_len;
    if (s->i_s_len < 17 + 10 * 4 + 5) { fail(s, "Bad KEXINIT"); goto out; } // cookie, 10 lists, flags
    {
        rd_t r = {s->i_s + 17, s->i_s_len - 17, false};
        size_t n[10];
        const uint8_t *l[10];
        for (int i = 0; i < 10; ++i) l[i] = get_str(&r, &n[i]);
        if (r.bad) { fail(s, "Bad KEXINIT"); goto out; }
        s->strict = list_has(l[0], n[0], "kex-strict-s-v00@openssh.com");
        if (!list_has(l[0], n[0], "curve25519-sha256") && !list_has(l[0], n[0], "curve25519-sha256@libssh.org")) {
            fail(s, "No curve25519 KEX"); goto out;
        }
        if (!list_has(l[1], n[1], "ssh-ed25519")) { fail(s, "No ed25519 host key"); goto out; }
        if (!list_has(l[2], n[2], CIPHER) || !list_has(l[3], n[3], CIPHER)) { fail(s, "No chacha20 cipher"); goto out; }
        if (!list_has(l[6], n[6], "none") || !list_has(l[7], n[7], "none")) { fail(s, "Compression only"); goto out; }
    }

    // ECDH.
    uint8_t priv[32], q_c[32], shared[32];
    s->io->random(s->io->ctx, priv, 32);
    crypto_scalarmult_base(q_c, priv);
    begin(s, MSG_KEX_ECDH_INIT);
    put_str(s, q_c, 32);
    if (!send_packet(s)) goto out;
    type = next(s, 20000, true);
    if (s->err) goto out;
    if (type != MSG_KEX_ECDH_REPLY) { fail(s, "Expected ECDH reply"); goto out; }
    {
        rd_t r = {s->payload + 1, s->payload_len - 1, false};
        size_t ks_len, qs_len, sig_len, n1, n2;
        const uint8_t *ks = get_str(&r, &ks_len), *q_s = get_str(&r, &qs_len), *sig = get_str(&r, &sig_len);
        rd_t kr = {ks, ks_len, false}, sr = {sig, sig_len, false};
        const uint8_t *kname = get_str(&kr, &n1), *pk = get_str(&kr, &n2);
        size_t n3, n4;
        const uint8_t *sname = get_str(&sr, &n3), *sigv = get_str(&sr, &n4);
        if (r.bad || kr.bad || sr.bad || qs_len != 32 || !str_eq(kname, n1, "ssh-ed25519") || n2 != 32 ||
            !str_eq(sname, n3, "ssh-ed25519") || n4 != 64) {
            fail(s, "Bad host key reply"); goto out;
        }
        crypto_scalarmult(shared, priv, q_s);
        uint8_t acc = 0;
        for (int i = 0; i < 32; ++i) acc |= shared[i];
        if (!acc) { fail(s, "Bad server key"); goto out; }
        uint8_t h[32];
        sha256_ctx_t c;
        sha256_init(&c);
        hash_str(&c, VERSION, sizeof(VERSION) - 1);
        hash_str(&c, s->server_version, strlen(s->server_version));
        hash_str(&c, i_c, i_c_len);
        hash_str(&c, s->i_s, s->i_s_len);
        hash_str(&c, ks, ks_len);
        hash_str(&c, q_c, 32);
        hash_str(&c, q_s, 32);
        hash_mpint(&c, shared);
        sha256_final(&c, h);
        uint8_t sm[96], m[96];
        unsigned long long mlen;
        memcpy(sm, sigv, 64);
        memcpy(sm + 64, h, 32);
        if (crypto_sign_open(m, &mlen, sm, 96, pk) != 0) { fail(s, "Host signature bad"); goto out; }
        if (!s->io->check_host(s->io->ctx, pk)) { fail(s, "HOST KEY CHANGED"); goto out; }
        memcpy(s->session_id, h, 32);
        begin(s, MSG_NEWKEYS);
        if (!send_packet(s)) goto out;
        derive(shared, h, 'C', s->session_id, s->key_out);
        derive(shared, h, 'D', s->session_id, s->key_in);
        s->enc_out = true;
        if (s->strict) s->seq_out = 0;
        type = next(s, 20000, true);
        if (s->err) goto out;
        if (type != MSG_NEWKEYS) { fail(s, "Expected NEWKEYS"); goto out; }
        s->enc_in = true;
        if (s->strict) s->seq_in = 0;
        memset(shared, 0, sizeof(shared));
        memset(priv, 0, sizeof(priv));
    }
out:
    free(i_c);
    free(s->i_s);
    s->i_s = NULL;
    return !s->err;
}

// ---- authentication ---------------------------------------------------------------

static void put_pubkey_blob(ssh_t *s, const uint8_t pk[32])
{
    put_u32(s, 4 + 11 + 4 + 32);
    put_cstr(s, "ssh-ed25519");
    put_str(s, pk, 32);
}

static bool auth_publickey(ssh_t *s, const char *user)
{
    const uint8_t *sk = s->io->ed25519_sk;
    // Data to sign: session id followed by the request itself.
    begin(s, MSG_USERAUTH_REQUEST);
    put_cstr(s, user);
    put_cstr(s, "ssh-connection");
    put_cstr(s, "publickey");
    put_u8(s, 1);
    put_cstr(s, "ssh-ed25519");
    put_pubkey_blob(s, sk + 32);
    if (s->err) return false;
    size_t req = s->out_len;
    size_t mlen = 4 + 32 + req;
    uint8_t *msg = malloc(2 * mlen + 64);
    if (!msg) return fail(s, "No memory");
    uint8_t *sm = msg + mlen;
    msg[0] = 0, msg[1] = 0, msg[2] = 0, msg[3] = 32;
    memcpy(msg + 4, s->session_id, 32);
    memcpy(msg + 36, s->out + 5, req);
    unsigned long long smlen;
    crypto_sign(sm, &smlen, msg, mlen, sk);
    put_u32(s, 4 + 11 + 4 + 64);
    put_cstr(s, "ssh-ed25519");
    put_str(s, sm, 64);
    free(msg);
    return send_packet(s);
}

static bool auth_password(ssh_t *s, const char *user)
{
    begin(s, MSG_USERAUTH_REQUEST);
    put_cstr(s, user);
    put_cstr(s, "ssh-connection");
    put_cstr(s, "password");
    put_u8(s, 0);
    put_cstr(s, s->io->password);
    bool ok = send_packet(s);
    memset(s->out, 0, sizeof(s->out)); // the password must not linger
    return ok;
}

// Shows a banner line by line in the terminal.
static void banner(ssh_t *s)
{
    rd_t r = {s->payload + 1, s->payload_len - 1, false};
    size_t n;
    const uint8_t *text = get_str(&r, &n);
    if (r.bad) return;
    for (size_t i = 0; i < n; ++i) {
        if (text[i] == '\n') s->io->output(s->io->ctx, (const uint8_t *)"\r", 1);
        s->io->output(s->io->ctx, text + i, 1);
    }
}

static bool authenticate(ssh_t *s, bool *auth_failed)
{
    begin(s, MSG_SERVICE_REQUEST);
    put_cstr(s, "ssh-userauth");
    if (!send_packet(s)) return false;
    uint8_t type;
    while ((type = next(s, 20000, false)) == MSG_EXT_INFO) {}
    if (s->err) return false;
    if (type != MSG_SERVICE_ACCEPT) return fail(s, "No userauth service");
    const char *user = s->io->user;
    bool have_pw = s->io->password && s->io->password[0];
    bool tried_key = false, tried_pw = false;
    if (s->io->progress) s->io->progress(s->io->ctx, "Login");
    if (s->io->ed25519_sk) {
        tried_key = true;
        if (!auth_publickey(s, user)) return false;
    } else if (have_pw) {
        tried_pw = true;
        if (!auth_password(s, user)) return false;
    } else {
        *auth_failed = true;
        return fail(s, "No password or key");
    }
    for (;;) {
        type = next(s, 30000, false);
        if (s->err) return false;
        if (type == MSG_USERAUTH_SUCCESS) return true;
        if (type == MSG_USERAUTH_BANNER) {
            banner(s);
            continue;
        }
        if (type == MSG_USERAUTH_PASSWD_CHANGEREQ) return fail(s, "Password expired");
        if (type != MSG_USERAUTH_FAILURE) return fail(s, "Unexpected auth reply");
        rd_t r = {s->payload + 1, s->payload_len - 1, false};
        size_t n;
        const uint8_t *methods = get_str(&r, &n);
        if (tried_key && !tried_pw && have_pw && list_has(methods, n, "password")) {
            tried_pw = true;
            if (!auth_password(s, user)) return false;
            continue;
        }
        *auth_failed = true;
        return fail(s, tried_pw ? "Login rejected" : "Key rejected");
    }
}

// ---- session ---------------------------------------------------------------------

static bool handle_packet(ssh_t *s, uint8_t type, bool *closed);

static bool channel_request(ssh_t *s, const char *what)
{
    if (!send_packet(s)) return false;
    for (;;) {
        uint8_t type = next(s, 20000, false);
        if (s->err) return false;
        if (type == MSG_CHANNEL_SUCCESS) return true;
        if (type == MSG_CHANNEL_FAILURE) return fail(s, what);
        if (type == MSG_CHANNEL_WINDOW_ADJUST) {
            rd_t r = {s->payload + 1, s->payload_len - 1, false};
            get_u32(&r);
            s->remote_window += get_u32(&r);
            continue;
        }
        bool closed = false;
        if (!handle_packet(s, type, &closed)) return false;
        if (closed) return fail(s, "Channel closed");
    }
}

static bool send_data(ssh_t *s, const uint8_t *p, size_t n)
{
    if (!n) return true;
    begin(s, MSG_CHANNEL_DATA);
    put_u32(s, s->remote_id);
    put_str(s, p, n);
    s->remote_window = s->remote_window > n ? s->remote_window - n : 0;
    return send_packet(s);
}

static bool open_shell(ssh_t *s)
{
    if (s->io->progress) s->io->progress(s->io->ctx, "Opening shell");
    begin(s, MSG_CHANNEL_OPEN);
    put_cstr(s, "session");
    put_u32(s, 0);
    put_u32(s, WINDOW);
    put_u32(s, MAX_PACKET);
    if (!send_packet(s)) return false;
    for (;;) {
        uint8_t type = next(s, 20000, false);
        if (s->err) return false;
        if (type == MSG_CHANNEL_OPEN_FAILURE) return fail(s, "Session refused");
        if (type == MSG_GLOBAL_REQUEST) {
            rd_t r = {s->payload + 1, s->payload_len - 1, false};
            size_t n;
            get_str(&r, &n);
            if (get_u8(&r)) {
                begin(s, MSG_REQUEST_FAILURE);
                if (!send_packet(s)) return false;
            }
            continue;
        }
        if (type != MSG_CHANNEL_OPEN_CONFIRMATION) continue;
        rd_t r = {s->payload + 1, s->payload_len - 1, false};
        get_u32(&r);
        s->remote_id = get_u32(&r);
        s->remote_window = get_u32(&r);
        get_u32(&r);
        if (r.bad) return fail(s, "Bad channel reply");
        break;
    }
    s->local_window = WINDOW;
    begin(s, MSG_CHANNEL_REQUEST);
    put_u32(s, s->remote_id);
    put_cstr(s, "pty-req");
    put_u8(s, 1);
    put_cstr(s, "xterm");
    put_u32(s, s->io->cols);
    put_u32(s, s->io->rows);
    put_u32(s, s->io->cols * 6);
    put_u32(s, s->io->rows * 8);
    put_str(s, "", 1); // terminal modes: TTY_OP_END
    if (!channel_request(s, "No pty")) return false;
    begin(s, MSG_CHANNEL_REQUEST);
    put_u32(s, s->remote_id);
    put_cstr(s, "shell");
    put_u8(s, 1);
    return channel_request(s, "No shell");
}

static bool handle_packet(ssh_t *s, uint8_t type, bool *closed)
{
    rd_t r = {s->payload + 1, s->payload_len - 1, false};
    size_t n;
    const uint8_t *p;
    switch (type) {
    case MSG_CHANNEL_DATA:
    case MSG_CHANNEL_EXTENDED_DATA:
        get_u32(&r);
        if (type == MSG_CHANNEL_EXTENDED_DATA) get_u32(&r);
        p = get_str(&r, &n);
        if (r.bad) return fail(s, "Bad data packet");
        s->io->output(s->io->ctx, p, n);
        s->local_window = s->local_window > n ? s->local_window - n : 0;
        if (s->local_window < WINDOW / 2) {
            begin(s, MSG_CHANNEL_WINDOW_ADJUST);
            put_u32(s, s->remote_id);
            put_u32(s, WINDOW - s->local_window);
            s->local_window = WINDOW;
            return send_packet(s);
        }
        return true;
    case MSG_CHANNEL_WINDOW_ADJUST:
        get_u32(&r);
        s->remote_window += get_u32(&r);
        return true;
    case MSG_CHANNEL_EOF:
        return true;
    case MSG_CHANNEL_CLOSE:
        *closed = true;
        begin(s, MSG_CHANNEL_CLOSE);
        put_u32(s, s->remote_id);
        send_packet(s);
        return true;
    case MSG_CHANNEL_REQUEST: // exit-status, keepalive@openssh.com, ...
        get_u32(&r);
        get_str(&r, &n);
        if (get_u8(&r) && !r.bad) {
            begin(s, MSG_CHANNEL_FAILURE);
            put_u32(s, s->remote_id);
            return send_packet(s);
        }
        return true;
    case MSG_GLOBAL_REQUEST:
        get_str(&r, &n);
        if (get_u8(&r) && !r.bad) {
            begin(s, MSG_REQUEST_FAILURE);
            return send_packet(s);
        }
        return true;
    case MSG_KEXINIT:
        return fail(s, "Rekey unsupported");
    default:
        return true; // unknown messages are ignored
    }
}

static const char *session(ssh_t *s, bool *auth_failed)
{
    if (s->io->progress) s->io->progress(s->io->ctx, "Key exchange");
    if (!key_exchange(s) || !authenticate(s, auth_failed) || !open_shell(s)) return s->fail;
    for (;;) {
        int key;
        while ((key = s->io->key(s->io->ctx)) != 0) {
            if (key == SSH_KEY_ABORT) return "Network lost";
            if (key == SSH_KEY_CLOSE) {
                begin(s, MSG_CHANNEL_CLOSE);
                put_u32(s, s->remote_id);
                send_packet(s);
                return NULL;
            }
            uint8_t bytes[16];
            if (!send_data(s, bytes, s->io->keymap(s->io->ctx, key, bytes))) return s->fail;
        }
        unsigned cols, rows;
        if (s->io->resize && s->io->resize(s->io->ctx, &cols, &rows)) {
            begin(s, MSG_CHANNEL_REQUEST);
            put_u32(s, s->remote_id);
            put_cstr(s, "window-change");
            put_u8(s, 0);
            put_u32(s, cols);
            put_u32(s, rows);
            put_u32(s, 0);
            put_u32(s, 0);
            if (!send_packet(s)) return s->fail;
        }
        if (s->io->reply) {
            uint8_t rep[64];
            size_t n = s->io->reply(s->io->ctx, rep, sizeof(rep));
            if (!send_data(s, rep, n)) return s->fail;
        }
        if (s->in_pos == s->in_len) {
            s->in_pos = s->in_len = 0;
            int got = s->io->recv(s->io->ctx, s->in, sizeof(s->in), 30);
            if (got < 0) return "Connection lost";
            s->in_len = got;
            continue;
        }
        uint8_t type = next(s, 10000, false);
        if (s->err) return s->fail;
        bool closed = false;
        if (!handle_packet(s, type, &closed)) return s->fail;
        if (closed) return NULL;
    }
}

const char *ssh_run(const ssh_io_t *io, bool *auth_failed)
{
    *auth_failed = false;
    ssh_t *s = calloc(1, sizeof(*s));
    if (!s) return "No memory for SSH";
    s->io = io;
    const char *error = session(s, auth_failed);
    memset(s, 0, sizeof(*s)); // keys
    free(s);
    return error;
}

// ---- OpenSSH private key file ------------------------------------------------------

static int b64val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool ssh_parse_private_key(const char *text, size_t len, uint8_t sk[64])
{
    static const char begin_tag[] = "-----BEGIN OPENSSH PRIVATE KEY-----";
    static const char end_tag[] = "-----END OPENSSH PRIVATE KEY-----";
    const char *b = NULL, *e = NULL;
    for (size_t i = 0; i + sizeof(begin_tag) - 1 <= len && !b; ++i)
        if (!memcmp(text + i, begin_tag, sizeof(begin_tag) - 1)) b = text + i + sizeof(begin_tag) - 1;
    for (const char *p = b; p && p + sizeof(end_tag) - 1 <= text + len && !e; ++p)
        if (!memcmp(p, end_tag, sizeof(end_tag) - 1)) e = p;
    if (!b || !e) return false;
    uint8_t *bin = malloc((size_t)(e - b));
    if (!bin) return false;
    size_t n = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (const char *p = b; p < e; ++p) {
        int v = b64val(*p);
        if (v < 0) continue; // newlines, padding
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bin[n++] = acc >> bits;
        }
    }
    bool ok = false;
    static const char magic[] = "openssh-key-v1";
    if (n > sizeof(magic) && !memcmp(bin, magic, sizeof(magic))) {
        rd_t r = {bin + sizeof(magic), n - sizeof(magic), false};
        size_t l1, l2, l3, l4, l5, l6, l7, l8;
        const uint8_t *cipher = get_str(&r, &l1), *kdf = get_str(&r, &l2);
        get_str(&r, &l3);
        uint32_t keys = get_u32(&r);
        get_str(&r, &l4); // public key blob
        const uint8_t *priv = get_str(&r, &l5);
        if (!r.bad && keys == 1 && str_eq(cipher, l1, "none") && str_eq(kdf, l2, "none")) {
            rd_t pr = {priv, l5, false};
            uint32_t c1 = get_u32(&pr), c2 = get_u32(&pr);
            const uint8_t *type = get_str(&pr, &l6), *pub = get_str(&pr, &l7), *secret = get_str(&pr, &l8);
            if (!pr.bad && c1 == c2 && str_eq(type, l6, "ssh-ed25519") && l7 == 32 && l8 == 64 &&
                !memcmp(secret + 32, pub, 32)) {
                memcpy(sk, secret, 64);
                ok = true;
            }
        }
    }
    memset(bin, 0, n);
    free(bin);
    return ok;
}
