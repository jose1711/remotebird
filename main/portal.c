// Captive portal login over plain HTTP: probe -> redirect -> portal page -> "click" -> probe.
#include "portal.h"
#include <ctype.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#ifdef ESP_PLATFORM
#include "esp_tls.h"
#endif

#define PROBE_DEFAULT "http://connectivitycheck.gstatic.com/generate_204"
enum { URL_MAX = 512, POST_MAX = 1024, RESP_MAX = 16384, MAX_STEPS = 10, MAX_ACTIONS = 8 };
enum { COOKIES = 8, COOKIE_LEN = 96 };

typedef struct {
    char url[URL_MAX];
    char post[POST_MAX];
    bool is_post;
} request_t;

enum { JS_FIELDS = 6, JS_BYTES = 128 };
typedef struct { // form fields that a script on the page sets (find_js_fields)
    struct {
        char form[32];  // name or id of the form, "#N" for document.forms[N], "*" for any form
        char field[32]; // name of the field, "#id" for getElementById('id')
        char value[64];
        char checked; // 0: .value was set; '1'/'0': .checked = true/false
    } f[JS_FIELDS];
    int n;
} js_fields_t;

typedef struct {
    char *buf; // response, 0-terminated
    int status;
    char location[URL_MAX];
    const char *body;
    char cookie[COOKIES][COOKIE_LEN]; // "name=value", sent back to every host of the portal
    request_t next;
    js_fields_t js;
} ctx_t;

const char *portal_result_name(portal_result_t r)
{
    switch (r) {
    case PORTAL_OPEN: return "open";
    case PORTAL_LOGGED_IN: return "logged in";
    case PORTAL_STUCK: return "stuck";
    default: return "no network";
    }
}

// ---- small string helpers ----

static const char *find_ci(const char *p, const char *end, const char *needle)
{
    size_t n = strlen(needle);
    for (; p + n <= end; ++p)
        if (!strncasecmp(p, needle, n)) return p;
    return NULL;
}

static void decode_entities(char *s)
{
    static const struct { const char *name; char c; } ent[] = {
        {"amp;", '&'}, {"lt;", '<'}, {"gt;", '>'}, {"quot;", '"'}, {"apos;", '\''}};
    char *o = s;
    for (const char *p = s; *p;) {
        if (*p == '&') {
            bool done = false;
            for (size_t i = 0; i < sizeof(ent) / sizeof(ent[0]) && !done; ++i) {
                size_t n = strlen(ent[i].name);
                if (!strncmp(p + 1, ent[i].name, n)) *o++ = ent[i].c, p += 1 + n, done = true;
            }
            if (!done && p[1] == '#') {
                char *e;
                long v = (p[2] == 'x' || p[2] == 'X') ? strtol(p + 3, &e, 16) : strtol(p + 2, &e, 10);
                if (*e == ';' && v > 0 && v < 256) *o++ = (char)v, p = e + 1, done = true;
            }
            if (done) continue;
        }
        *o++ = *p++;
    }
    *o = 0;
}

// '>' that closes the tag starting at p ('<'), honouring quoted attribute values.
static const char *tag_end(const char *p, const char *end)
{
    char q = 0;
    for (++p; p < end; ++p) {
        if (q) {
            if (*p == q) q = 0;
        } else if (*p == '"' || *p == '\'') {
            q = *p;
        } else if (*p == '>') {
            return p;
        }
    }
    return end;
}

// Next <name ...> tag in [p, end), skipping comments; NULL when none.
static const char *next_tag(const char *p, const char *end, const char *name)
{
    size_t n = strlen(name);
    while (p < end && (p = memchr(p, '<', end - p))) {
        if (!strncmp(p, "<!--", 4)) {
            const char *c = strstr(p + 4, "-->");
            if (!c || c >= end) return NULL;
            p = c + 3;
            continue;
        }
        if (p + 1 + n <= end && !strncasecmp(p + 1, name, n) &&
            (isspace((unsigned char)p[1 + n]) || p[1 + n] == '>' || p[1 + n] == '/'))
            return p;
        ++p;
    }
    return NULL;
}

// Attribute of the tag [tag, end); the value is entity-decoded. A bare attribute gives "".
static bool get_attr(const char *tag, const char *end, const char *name, char *out, size_t cap)
{
    const char *p = tag + 1;
    while (p < end && !isspace((unsigned char)*p) && *p != '/') ++p; // tag name
    size_t nl = strlen(name);
    while (p < end) {
        while (p < end && (isspace((unsigned char)*p) || *p == '/')) ++p;
        const char *an = p;
        while (p < end && !isspace((unsigned char)*p) && *p != '=' && *p != '/') ++p;
        size_t al = p - an;
        if (!al) {
            ++p;
            continue;
        }
        while (p < end && isspace((unsigned char)*p)) ++p;
        const char *v = p;
        size_t vl = 0;
        if (p < end && *p == '=') {
            ++p;
            while (p < end && isspace((unsigned char)*p)) ++p;
            if (p < end && (*p == '"' || *p == '\'')) {
                char q = *p++;
                v = p;
                while (p < end && *p != q) ++p;
                vl = p - v;
                if (p < end) ++p;
            } else {
                v = p;
                while (p < end && !isspace((unsigned char)*p)) ++p;
                vl = p - v;
            }
        }
        if (al == nl && !strncasecmp(an, name, nl)) {
            if (out) {
                size_t n = vl < cap - 1 ? vl : cap - 1;
                memcpy(out, v, n);
                out[n] = 0;
                decode_entities(out);
            }
            return true;
        }
    }
    return false;
}

// Absolute http(s) URL of `ref` seen on the page `base`. False for javascript: and the like.
static bool resolve(const char *base, const char *ref, char *out, size_t cap)
{
    while (isspace((unsigned char)*ref)) ++ref;
    if (!strncasecmp(ref, "http://", 7) || !strncasecmp(ref, "https://", 8))
        return (size_t)snprintf(out, cap, "%s", ref) < cap;
    if (strchr(ref, ':') && strcspn(ref, ":") < strcspn(ref, "/?#")) return false; // other scheme
    const char *host = strstr(base, "://");
    if (!host) return false;
    host += 3;
    size_t origin = (host - base) + strcspn(host, "/?#"); // "http://host:port"
    if (!strncmp(ref, "//", 2)) return (size_t)snprintf(out, cap, "%.*s%s", (int)(host - base - 2), base, ref) < cap;
    if (*ref == '/') return (size_t)snprintf(out, cap, "%.*s%s", (int)origin, base, ref) < cap;
    size_t path_end = origin + strcspn(base + origin, "?#");
    if (!*ref || *ref == '#') return (size_t)snprintf(out, cap, "%.*s", (int)path_end, base) < cap;
    if (*ref == '?') {
        if (path_end == origin) return (size_t)snprintf(out, cap, "%.*s/%s", (int)origin, base, ref) < cap;
        return (size_t)snprintf(out, cap, "%.*s%s", (int)path_end, base, ref) < cap;
    }
    size_t dir = path_end;
    while (dir > origin && base[dir - 1] != '/') --dir;
    if (dir == origin) return (size_t)snprintf(out, cap, "%.*s/%s", (int)origin, base, ref) < cap;
    return (size_t)snprintf(out, cap, "%.*s%s", (int)dir, base, ref) < cap;
}

// Appends name=value (form encoded) to out; false when it does not fit.
static bool form_add(char *out, size_t cap, const char *name, const char *value)
{
    size_t o = strlen(out);
    if (o && o + 1 < cap) out[o++] = '&';
    for (int part = 0; part < 2; ++part) {
        for (const unsigned char *s = (const unsigned char *)(part ? value : name); *s; ++s) {
            if (o + 4 >= cap) return false;
            if (isalnum(*s) || strchr("-._~", *s)) out[o++] = *s;
            else if (*s == ' ') out[o++] = '+';
            else o += sprintf(out + o, "%%%02X", *s);
        }
        if (!part) {
            if (o + 2 >= cap) return false;
            out[o++] = '=';
        }
    }
    out[o] = 0;
    return true;
}

// ---- MD5 (RFC 1321), for MikroTik CHAP logins ----

static void md5_hex(const uint8_t *msg, size_t len, char out[33])
{
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const uint8_t R[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
    uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    uint8_t blk[64];
    size_t total = (len + 8) / 64 + 1; // blocks including the padding
    for (size_t b = 0; b < total; ++b) {
        for (size_t i = 0; i < 64; ++i) {
            size_t pos = b * 64 + i;
            blk[i] = pos < len ? msg[pos] : pos == len ? 0x80 : 0;
        }
        if (b == total - 1)
            for (int i = 0; i < 8; ++i) blk[56 + i] = (uint8_t)(((uint64_t)len * 8) >> (8 * i));
        uint32_t w[16], a = h[0], bb = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 16; ++i)
            w[i] = blk[4 * i] | blk[4 * i + 1] << 8 | blk[4 * i + 2] << 16 | (uint32_t)blk[4 * i + 3] << 24;
        for (int i = 0; i < 64; ++i) {
            uint32_t f;
            int g, r = i / 16;
            if (r == 0) f = (bb & c) | (~bb & d), g = i;
            else if (r == 1) f = (d & bb) | (~d & c), g = (5 * i + 1) % 16;
            else if (r == 2) f = bb ^ c ^ d, g = (3 * i + 5) % 16;
            else f = c ^ (bb | ~d), g = (7 * i) % 16;
            uint32_t t = a + f + K[i] + w[g], s = R[r * 4 + i % 4];
            a = d, d = c, c = bb;
            bb += (t << s) | (t >> (32 - s));
        }
        h[0] += a, h[1] += bb, h[2] += c, h[3] += d;
    }
    for (int i = 0; i < 16; ++i) sprintf(out + 2 * i, "%02x", (unsigned)((h[i / 4] >> (8 * (i % 4))) & 0xff));
}

// ---- values that a script puts into a form before it submits it ----
// MikroTik hotspot with a built-in account ("free Wi-Fi" button):
//   document.sendin.password.value = hexMD5('\032' + "user" + '\000\352...');
// Only literal strings joined with +, optionally inside hexMD5(), are understood.

static bool is_ident(char ch) { return isalnum((unsigned char)ch) || ch == '_' || ch == '$'; }

// Identifier at *pp into out (empty when there is none).
static void js_ident(const char **pp, const char *end, char *out, size_t cap)
{
    size_t n = 0;
    for (; *pp < end && is_ident(**pp); ++*pp)
        if (n + 1 < cap) out[n++] = **pp;
    out[n] = 0;
}

static void js_space(const char **pp, const char *end)
{
    while (*pp < end && isspace((unsigned char)**pp)) ++*pp;
}

// One quoted JS string literal at *pp, appended as bytes (char codes mod 256) to out.
static bool js_string(const char **pp, const char *end, uint8_t *out, size_t *len, size_t cap)
{
    const char *p = *pp;
    if (p >= end || (*p != '"' && *p != '\'')) return false;
    char q = *p++;
    for (; p < end && *p != q; ++p) {
        unsigned v = (unsigned char)*p;
        if (*p == '\n') return false;
        if (*p == '\\') {
            if (++p >= end) return false;
            v = (unsigned char)*p;
            if (*p >= '0' && *p <= '7') { // legacy octal escape, up to 3 digits, at most \377
                v = 0;
                for (int i = 0; i < 3 && p < end && *p >= '0' && *p <= '7' && v * 8 + (*p - '0') <= 0377; ++i)
                    v = v * 8 + (*p++ - '0');
                --p;
            } else if (*p == 'x' || *p == 'u') {
                int digits = *p == 'x' ? 2 : 4;
                char hex[5] = "";
                if (end - p <= digits) return false;
                memcpy(hex, p + 1, digits);
                char *e;
                v = (unsigned)strtoul(hex, &e, 16) & 0xff;
                if (e != hex + digits) return false;
                p += digits;
            } else {
                const char *from = "nrtbfv", *to = "\n\r\t\b\f\v";
                const char *m = strchr(from, *p);
                if (m) v = (unsigned char)to[m - from];
            }
        }
        if (*len >= cap) return false;
        out[(*len)++] = (uint8_t)v;
    }
    if (p >= end) return false;
    *pp = p + 1;
    return true;
}

// 'a' + "b" + ... or hexMD5(that); the result is a C string in out.
static bool js_value(const char **pp, const char *end, char *out, size_t cap)
{
    const char *p = *pp;
    bool md5 = false;
    js_space(&p, end);
    if ((size_t)(end - p) > 7 && (!strncmp(p, "hexMD5", 6) || !strncmp(p, "hex_md5", 7))) {
        p += p[3] == '_' ? 7 : 6;
        js_space(&p, end);
        if (p >= end || *p++ != '(') return false;
        md5 = true;
    }
    uint8_t bytes[JS_BYTES];
    size_t len = 0;
    for (;;) {
        js_space(&p, end);
        if (p < end && (isdigit((unsigned char)*p) || *p == '-')) { // a number literal, e.g. buttonClicked = 4
            for (; p < end && (isdigit((unsigned char)*p) || *p == '-' || *p == '.'); ++p) {
                if (len >= sizeof(bytes)) return false;
                bytes[len++] = (uint8_t)*p;
            }
        } else if (!js_string(&p, end, bytes, &len, sizeof(bytes))) {
            return false;
        }
        js_space(&p, end);
        if (p < end && *p == '+') {
            ++p;
            continue;
        }
        break;
    }
    if (md5) {
        if (p >= end || *p++ != ')') return false;
        if (cap < 33) return false;
        md5_hex(bytes, len, out);
    } else {
        if (len >= cap || memchr(bytes, 0, len)) return false;
        memcpy(out, bytes, len);
        out[len] = 0;
    }
    *pp = p;
    return true;
}

// A quoted string (as text) or, with allow_number, a non-negative integer at *pp.
static bool js_key(const char **pp, const char *end, char *out, size_t cap, bool allow_number)
{
    js_space(pp, end);
    if (allow_number && *pp < end && isdigit((unsigned char)**pp)) {
        size_t n = 0;
        out[n++] = '#';
        for (; *pp < end && isdigit((unsigned char)**pp); ++*pp)
            if (n + 1 < cap) out[n++] = **pp;
        out[n] = 0;
    } else {
        uint8_t b[32];
        size_t len = 0;
        if (!js_string(pp, end, b, &len, sizeof(b) - 1) || !len || len >= cap || memchr(b, 0, len)) return false;
        memcpy(out, b, len);
        out[len] = 0;
    }
    js_space(pp, end);
    return true;
}

static bool js_char(const char **pp, const char *end, char ch)
{
    js_space(pp, end);
    if (*pp >= end || **pp != ch) return false;
    ++*pp;
    js_space(pp, end);
    return true;
}

// The element that follows "document.": FORM.FIELD, forms[N|'name'].FIELD, forms.name.FIELD,
// getElementById('id'). Leaves *pp after it.
static bool js_element(const char **pp, const char *end, char *form, char *field)
{
    char word[32];
    js_ident(pp, end, word, sizeof(word));
    if (!strcmp(word, "getElementById")) {
        char id[31];
        if (!js_char(pp, end, '(') || !js_key(pp, end, id, sizeof(id), false) || !js_char(pp, end, ')')) return false;
        strcpy(form, "*");
        snprintf(field, 32, "#%s", id);
        return true;
    }
    if (!strcmp(word, "forms") && *pp < end && **pp == '[') {
        ++*pp;
        if (!js_key(pp, end, form, 32, true) || !js_char(pp, end, ']')) return false;
    } else {
        if (!strcmp(word, "forms") && *pp < end && **pp == '.') ++*pp, js_ident(pp, end, word, sizeof(word));
        if (!word[0]) return false;
        strcpy(form, word);
    }
    if (!js_char(pp, end, '.')) return false;
    js_ident(pp, end, field, 32);
    if (!strcmp(field, "elements") && *pp < end && **pp == '[') { // form.elements['x']
        ++*pp;
        if (!js_key(pp, end, field, 32, false) || !js_char(pp, end, ']')) return false;
    }
    return field[0] != 0;
}

// Every document.<element>.value = <literal> and .checked = true|false in the page's inline scripts.
static void find_js_fields(const char *html, const char *end, js_fields_t *js)
{
    js->n = 0;
    for (const char *s = html; js->n < JS_FIELDS && (s = next_tag(s, end, "script"));) {
        const char *body = tag_end(s, end);
        if (body < end) ++body;
        const char *close = find_ci(body, end, "</script");
        if (!close) close = end;
        for (const char *p = body; js->n < JS_FIELDS && (p = find_ci(p, close, "document."));) {
            p += 9;
            char form[32], field[32], prop[8], value[64];
            if (!js_element(&p, close, form, field) || !js_char(&p, close, '.')) continue;
            js_ident(&p, close, prop, sizeof(prop));
            js_space(&p, close);
            if (p + 1 >= close || p[0] != '=' || p[1] == '=') continue;
            ++p;
            char checked = 0;
            if (!strcmp(prop, "checked")) {
                js_space(&p, close);
                if ((size_t)(close - p) >= 4 && !strncmp(p, "true", 4)) checked = '1';
                else if ((size_t)(close - p) >= 5 && !strncmp(p, "false", 5)) checked = '0';
                else continue;
                value[0] = 0;
            } else if (strcmp(prop, "value") || !js_value(&p, close, value, sizeof(value)) || !value[0]) {
                continue; // an empty value is a reset, not a way in
            }
            int i = 0;
            while (i < js->n && (strcmp(js->f[i].form, form) || strcmp(js->f[i].field, field) ||
                                 !js->f[i].checked != !checked)) ++i;
            if (i == js->n) ++js->n; // a later assignment to the same field wins
            snprintf(js->f[i].form, sizeof(js->f[i].form), "%s", form);
            snprintf(js->f[i].field, sizeof(js->f[i].field), "%s", field);
            snprintf(js->f[i].value, sizeof(js->f[i].value), "%s", value);
            js->f[i].checked = checked;
        }
        s = close;
    }
}

// Script assignment to a field; forms are the names a form goes by (name, id, "#index").
static int js_lookup(const js_fields_t *js, const char *const forms[3], const char *name, const char *id,
                     bool checked)
{
    for (int i = js ? js->n - 1 : -1; i >= 0; --i) {
        if (!js->f[i].checked != !checked) continue;
        const char *ff = js->f[i].form, *fd = js->f[i].field;
        bool form_ok = !strcmp(ff, "*");
        for (int k = 0; k < 3 && !form_ok; ++k) form_ok = forms[k][0] && !strcmp(ff, forms[k]);
        if (form_ok && (fd[0] == '#' ? id[0] && !strcmp(fd + 1, id) : !strcmp(fd, name))) return i;
    }
    return -1;
}

// ---- actions found on a portal page ----

// The form that a user would submit: every field with its default, checkboxes ticked, and the
// values that the page's script puts in. With scripted_only, just a form the script fills in.
static bool find_form(const char *base, const char *html, const char *end, bool allow_password,
                      const js_fields_t *js, bool scripted_only, request_t *rq)
{
    int index = -1;
    for (const char *f = html; (f = next_tag(f, end, "form"));) {
        const char *fe = tag_end(f, end);
        const char *close = find_ci(fe, end, "</form");
        if (!close) close = end;
        char action[URL_MAX] = "", method[8] = "get", buf[256], name[128], radios[256] = "", id[32];
        char fname[32] = "", fid[32] = "", fidx[16];
        const char *const forms[3] = {fname, fid, fidx};
        bool has_password = false, submitted = false, ok = true, scripted_form = false;
        get_attr(f, fe, "name", fname, sizeof(fname));
        get_attr(f, fe, "id", fid, sizeof(fid));
        snprintf(fidx, sizeof(fidx), "#%d", ++index);
        get_attr(f, fe, "action", action, sizeof(action));
        get_attr(f, fe, "method", method, sizeof(method));
        char *data = rq->post;
        data[0] = 0;
        for (const char *t = fe; ok && (t = memchr(t, '<', close - t)); ++t) {
            bool input = next_tag(t, t + 7, "input") == t, button = next_tag(t, t + 8, "button") == t;
            bool select = next_tag(t, t + 8, "select") == t, area = next_tag(t, t + 10, "textarea") == t;
            if (!input && !button && !select && !area) continue;
            const char *te = tag_end(t, close);
            char type[16] = "";
            get_attr(t, te, "type", type, sizeof(type));
            if (input && !strcasecmp(type, "password")) has_password = true;
            if (!get_attr(t, te, "name", name, sizeof(name)) || !name[0]) continue;
            if (!get_attr(t, te, "value", buf, sizeof(buf))) buf[0] = 0;
            if (!get_attr(t, te, "id", id, sizeof(id))) id[0] = 0;
            int sv = js_lookup(js, forms, name, id, false), sc = js_lookup(js, forms, name, id, true);
            if (sv >= 0 && !select) snprintf(buf, sizeof(buf), "%s", js->f[sv].value);
            if (sv >= 0 || sc >= 0) scripted_form = true;
            bool unchecked = sc >= 0 && js->f[sc].checked == '0';
            if (select) {
                buf[0] = 0;
                const char *se = find_ci(te, close, "</select");
                if (!se) se = close;
                bool chosen = false;
                for (const char *o = te; (o = next_tag(o, se, "option")); ++o) {
                    const char *oe = tag_end(o, se);
                    if (chosen && !get_attr(o, oe, "selected", NULL, 0)) continue;
                    if (!get_attr(o, oe, "value", buf, sizeof(buf))) {
                        size_t n = strcspn(oe + 1, "<");
                        snprintf(buf, sizeof(buf), "%.*s", (int)n, oe + 1);
                    }
                    if (chosen) break; // an explicitly selected option wins over the first one
                    chosen = true;
                }
                ok = form_add(data, POST_MAX, name, buf);
            } else if (area) {
                ok = form_add(data, POST_MAX, name, "");
            } else if (button || !strcasecmp(type, "submit") || !strcasecmp(type, "image")) {
                if (button && type[0] && strcasecmp(type, "submit")) continue;
                if (!submitted) ok = form_add(data, POST_MAX, name, buf);
                submitted = true;
            } else if (!strcasecmp(type, "checkbox")) {
                if (!unchecked) ok = form_add(data, POST_MAX, name, buf[0] ? buf : "on");
            } else if (!strcasecmp(type, "radio")) {
                char key[132];
                snprintf(key, sizeof(key), "|%s|", name);
                if (strstr(radios, key)) continue; // the first option of a group
                strlcat(radios, key, sizeof(radios));
                ok = form_add(data, POST_MAX, name, buf[0] ? buf : "on");
            } else if (strcasecmp(type, "reset") && strcasecmp(type, "file") && strcasecmp(type, "button")) {
                ok = form_add(data, POST_MAX, name, buf); // hidden, text, password, email, ...
            }
        }
        if (!ok || (has_password && !allow_password) || (scripted_only && !scripted_form)) {
            f = close;
            continue;
        }
        if (!resolve(base, action, rq->url, sizeof(rq->url))) {
            f = close;
            continue;
        }
        rq->is_post = !strcasecmp(method, "post");
        if (!rq->is_post) { // GET replaces the query of the action
            rq->url[strcspn(rq->url, "?#")] = 0;
            size_t n = strlen(rq->url);
            if (data[0] && (size_t)snprintf(rq->url + n, sizeof(rq->url) - n, "?%s", data) >= sizeof(rq->url) - n) {
                f = close;
                continue;
            }
            data[0] = 0;
        }
        return true;
    }
    return false;
}

// location.href = "...", location.replace('...'), window.location = "..." with a literal URL.
static bool find_js_redirect(const char *base, const char *html, const char *end, request_t *rq)
{
    for (const char *p = html; (p = find_ci(p, end, "location")); ) {
        p += 8;
        const char *s = p;
        if (!strncmp(s, ".href", 5)) s += 5;
        else if (!strncmp(s, ".replace", 8)) s += 8;
        else if (!strncmp(s, ".assign", 7)) s += 7;
        while (s < end && isspace((unsigned char)*s)) ++s;
        if (s >= end || (*s != '=' && *s != '(') || (s[0] == '=' && s[1] == '=')) continue;
        ++s;
        while (s < end && isspace((unsigned char)*s)) ++s;
        if (s >= end || (*s != '"' && *s != '\'')) continue;
        char q = *s++, url[URL_MAX];
        size_t n = 0;
        for (; s < end && *s != q && n + 1 < sizeof(url); ++s) {
            if (*s == '\\' && s + 1 < end) ++s; // "\/" -> "/"
            url[n++] = *s;
        }
        url[n] = 0;
        if (s >= end || *s != q) continue;
        ++s;
        while (s < end && isspace((unsigned char)*s)) ++s;
        if (*s == '+') continue; // built at run time
        if (resolve(base, url, rq->url, sizeof(rq->url))) {
            rq->is_post = false;
            rq->post[0] = 0;
            return true;
        }
    }
    return false;
}

static bool find_meta_refresh(const char *base, const char *html, const char *end, request_t *rq)
{
    char v[URL_MAX];
    for (const char *m = html; (m = next_tag(m, end, "meta")); ++m) {
        const char *me = tag_end(m, end);
        if (!get_attr(m, me, "http-equiv", v, sizeof(v)) || strcasecmp(v, "refresh")) continue;
        if (!get_attr(m, me, "content", v, sizeof(v))) continue;
        const char *u = find_ci(v, v + strlen(v), "url=");
        if (!u) continue;
        u += 4;
        if (*u == '\'' || *u == '"') ++u;
        char url[URL_MAX];
        snprintf(url, sizeof(url), "%s", u);
        url[strcspn(url, "'\"")] = 0;
        if (resolve(base, url, rq->url, sizeof(rq->url))) {
            rq->is_post = false;
            rq->post[0] = 0;
            return true;
        }
    }
    return false;
}

// Value of the query parameter `name` of url, percent-decoded; false when missing, empty or too long.
static bool query_param(const char *url, const char *name, char *out, size_t cap)
{
    size_t n = strlen(name);
    const char *p = strchr(url, '?');
    for (; p && *p; p = strchr(p, '&')) {
        ++p;
        if (strncmp(p, name, n) || p[n] != '=') continue;
        size_t o = 0;
        for (p += n + 1; *p && *p != '&' && *p != '#'; ++p) {
            if (o + 1 >= cap) return false;
            if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
                char h[3] = {p[1], p[2], 0};
                out[o++] = (char)strtol(h, NULL, 16);
                p += 2;
            } else {
                out[o++] = *p == '+' ? ' ' : *p;
            }
        }
        out[o] = 0;
        return o > 0;
    }
    return false;
}

// Cisco Meraki click-through: the splash page URL carries base_grant_url, and opening
// base_grant_url?continue_url=... grants the access, whatever the splash page itself shows.
static bool find_meraki_grant(const char *url, request_t *rq)
{
    char grant[URL_MAX], cont[URL_MAX];
    if (!query_param(url, "base_grant_url", grant, sizeof(grant))) return false;
    if (strncasecmp(grant, "http://", 7) && strncasecmp(grant, "https://", 8)) return false;
    if (!query_param(url, "user_continue_url", cont, sizeof(cont))) snprintf(cont, sizeof(cont), "%s", PROBE_DEFAULT);
    rq->post[0] = 0; // scratch for the encoded parameter
    bool ok = form_add(rq->post, POST_MAX, "continue_url", cont) &&
              (size_t)snprintf(rq->url, sizeof(rq->url), "%s%c%s", grant, strchr(grant, '?') ? '&' : '?', rq->post) <
                  sizeof(rq->url);
    rq->post[0] = 0;
    rq->is_post = false;
    return ok;
}

// A link that looks like the way in (MikroTik trial: login?...&username=T-<MAC>, Meraki: .../grant?continue_url=).
static bool find_login_link(const char *base, const char *html, const char *end, request_t *rq)
{
    static const char *const words[] = {"login", "accept", "agree", "connect", "continue", "grant"};
    char href[URL_MAX];
    for (const char *a = html; (a = next_tag(a, end, "a")); ++a) {
        const char *ae = tag_end(a, end);
        if (!get_attr(a, ae, "href", href, sizeof(href))) continue;
        for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
            if (!find_ci(href, href + strlen(href), words[i])) continue;
            if (resolve(base, href, rq->url, sizeof(rq->url))) {
                rq->is_post = false;
                rq->post[0] = 0;
                return true;
            }
        }
    }
    return false;
}

// ---- HTTP ----

static void cookie_store(ctx_t *c, const char *line, size_t len)
{
    size_t n = 0;
    while (n < len && line[n] != ';') ++n;
    while (n && isspace((unsigned char)line[n - 1])) --n;
    size_t eq = strcspn(line, "=");
    if (eq >= n || n >= COOKIE_LEN) return;
    int slot = -1;
    for (int i = 0; i < COOKIES; ++i) {
        if (!strncmp(c->cookie[i], line, eq + 1)) { slot = i; break; }
        if (slot < 0 && !c->cookie[i][0]) slot = i;
    }
    if (slot < 0) slot = COOKIES - 1;
    memcpy(c->cookie[slot], line, n);
    c->cookie[slot][n] = 0;
}

// A plain TCP socket or, for https://, an esp-tls session. The certificate is not verified: a
// captive portal is reached before the clock is set and with no way to know who to trust, and
// only the portal page is fetched over it.
typedef struct {
    int fd;
    void *tls; // esp_tls_t *
} conn_t;

static const char *conn_open(conn_t *k, bool https, const char *host, const char *port, int timeout_s)
{
    k->fd = -1;
    k->tls = NULL;
    if (https) {
#ifdef ESP_PLATFORM
        esp_tls_t *t = esp_tls_init();
        esp_tls_cfg_t cfg = {.timeout_ms = timeout_s * 1000};
        if (!t) return "No memory for TLS";
        if (esp_tls_conn_new_sync(host, strlen(host), atoi(port), &cfg, t) != 1) {
            esp_tls_conn_destroy(t);
            return "TLS connect failed";
        }
        k->tls = t;
        esp_tls_get_conn_sockfd(t, &k->fd);
#else
        return "HTTPS portal (unsupported)";
#endif
    } else {
        struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *ai = NULL;
        if (getaddrinfo(host, port, &hints, &ai) || !ai) return "DNS failed";
        k->fd = socket(ai->ai_family, ai->ai_socktype, 0);
        if (k->fd < 0) {
            freeaddrinfo(ai);
            return "No socket";
        }
        struct timeval tv = {.tv_sec = timeout_s};
        setsockopt(k->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(k->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int r = connect(k->fd, ai->ai_addr, ai->ai_addrlen);
        freeaddrinfo(ai);
        if (r) {
            close(k->fd);
            return "HTTP connect failed";
        }
        return NULL;
    }
    struct timeval tv = {.tv_sec = timeout_s};
    if (k->fd >= 0) {
        setsockopt(k->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(k->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    return NULL;
}

static int conn_send(conn_t *k, const char *b, int n)
{
#ifdef ESP_PLATFORM
    if (k->tls) return esp_tls_conn_write(k->tls, b, n);
#endif
    return send(k->fd, b, n, 0);
}

static int conn_recv(conn_t *k, char *b, int n)
{
#ifdef ESP_PLATFORM
    if (k->tls) return esp_tls_conn_read(k->tls, b, n);
#endif
    return recv(k->fd, b, n, 0);
}

static void conn_close(conn_t *k)
{
#ifdef ESP_PLATFORM
    if (k->tls) {
        esp_tls_conn_destroy(k->tls);
        return;
    }
#endif
    close(k->fd);
}

static const char *fetch(ctx_t *c, const request_t *rq, int timeout_s)
{
    c->status = 0;
    c->location[0] = 0;
    c->body = "";
    bool https = !strncasecmp(rq->url, "https://", 8);
    if (!https && strncasecmp(rq->url, "http://", 7)) return "Bad portal URL";
    const char *hp = rq->url + (https ? 8 : 7);
    size_t hl = strcspn(hp, "/?#");
    char host[128], port[8] = "80";
    if (https) strcpy(port, "443");
    if (!hl || hl >= sizeof(host)) return "Bad portal URL";
    memcpy(host, hp, hl);
    host[hl] = 0;
    char *colon = strrchr(host, ':');
    if (colon) {
        snprintf(port, sizeof(port), "%s", colon + 1);
        *colon = 0;
    }
    const char *path = hp + hl;
    size_t path_len = strcspn(path, "#");

    conn_t k;
    const char *oerr = conn_open(&k, https, host, port, timeout_s);
    if (oerr) return oerr;
    char *b = c->buf;
    int n = snprintf(b, RESP_MAX,
                     "%s %s%.*s HTTP/1.0\r\nHost: %.*s\r\n"
                     "User-Agent: Mozilla/5.0 (Linux; Android 14) CaptiveNetworkSupport\r\n"
                     "Accept: text/html,*/*\r\nConnection: close\r\n",
                     rq->is_post ? "POST" : "GET", (*path == '/') ? "" : "/", (int)path_len, path, (int)hl, hp);
    const char *sep = "Cookie: ";
    for (int i = 0; i < COOKIES; ++i) {
        if (!c->cookie[i][0]) continue;
        n += snprintf(b + n, RESP_MAX - n, "%s%s", sep, c->cookie[i]);
        sep = "; ";
    }
    if (*sep == ';') n += snprintf(b + n, RESP_MAX - n, "\r\n");
    if (rq->is_post)
        n += snprintf(b + n, RESP_MAX - n, "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: %u\r\n",
                      (unsigned)strlen(rq->post));
    n += snprintf(b + n, RESP_MAX - n, "\r\n%s", rq->is_post ? rq->post : "");
    bool sent = n < RESP_MAX;
    for (int off = 0; sent && off < n;) {
        int w = conn_send(&k, b + off, n - off);
        if (w <= 0) sent = false;
        else off += w;
    }
    if (!sent) {
        conn_close(&k);
        return "HTTP send failed";
    }
    size_t len = 0;
    for (;;) {
        int got = conn_recv(&k, b + len, RESP_MAX - 1 - len);
        if (got <= 0) break;
        len += got;
        if (len >= RESP_MAX - 1) break; // the beginning of a long page is enough
    }
    conn_close(&k);
    b[len] = 0;
    if (len < 12 || strncmp(b, "HTTP/1.", 7)) return len ? "Not HTTP" : "No HTTP response";
    c->status = atoi(b + 9);
    char *body = strstr(b, "\r\n\r\n");
    char *lf = strstr(b, "\n\n");
    if (!body || (lf && lf < body)) body = lf ? lf + 2 : b + len;
    else body += 4;
    for (char *line = strchr(b, '\n'); line && line < body; line = strchr(line, '\n')) {
        ++line;
        size_t ll = strcspn(line, "\r\n");
        if (!strncasecmp(line, "Location:", 9)) {
            const char *v = line + 9;
            while (*v == ' ' || *v == '\t') ++v;
            size_t vl = ll - (v - line);
            snprintf(c->location, sizeof(c->location), "%.*s", (int)vl, v);
        } else if (!strncasecmp(line, "Set-Cookie:", 11)) {
            const char *v = line + 11;
            while (*v == ' ' || *v == '\t') ++v;
            cookie_store(c, v, ll - (v - line));
        }
    }
    c->body = body;
    return NULL;
}

static uint32_t request_hash(const request_t *rq)
{
    uint32_t h = 2166136261u;
    for (const char *s = rq->url; *s; ++s) h = (h ^ (uint8_t)*s) * 16777619u;
    h = (h ^ '\n') * 16777619u;
    for (const char *s = rq->post; rq->is_post && *s; ++s) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

static bool find_action(ctx_t *c, const char *base)
{
    const char *html = c->body, *end = html + strlen(html);
    request_t *rq = &c->next;
    js_fields_t *js = &c->js;
    if (find_meraki_grant(base, rq)) return true;
    find_js_fields(html, end, js);
    // a form that the page fills in itself (and usually submits on load) comes first
    return (js->n && find_form(base, html, end, true, js, true, rq)) ||
           find_form(base, html, end, false, js, false, rq) || find_js_redirect(base, html, end, rq) ||
           find_meta_refresh(base, html, end, rq) || find_login_link(base, html, end, rq) ||
           find_form(base, html, end, true, js, false, rq);
}

static void set_probe(request_t *rq, const char *probe)
{
    snprintf(rq->url, sizeof(rq->url), "%s", probe);
    rq->post[0] = 0;
    rq->is_post = false;
}

// Probe; on a portal page "click" its form or redirect; after every click probe again, and
// only when the portal still intercepts go on with what the page reached by the click offered.
portal_result_t portal_check(const portal_io_t *io, char *detail, size_t detail_size)
{
    const char *probe = io->probe_url ? io->probe_url : PROBE_DEFAULT;
    snprintf(detail, detail_size, "%s", "");
    ctx_t *c = calloc(1, sizeof(*c));
    request_t *rq = c ? malloc(sizeof(*rq)) : NULL, *pending = rq ? malloc(sizeof(*pending)) : NULL;
    if (c) c->buf = malloc(RESP_MAX);
    if (!c || !rq || !pending || !c->buf) {
        if (c) free(c->buf);
        free(c);
        free(rq);
        free(pending);
        snprintf(detail, detail_size, "No memory");
        return PORTAL_STUCK;
    }
    portal_result_t result = PORTAL_STUCK;
    uint32_t done[MAX_ACTIONS];
    int actions = 0;
    bool portal = false, saved = false, clicked = false, has_pending = false;
    int failures = 0;
    char failure[96] = "";
    set_probe(rq, probe);
    for (int step = 0;; ++step) {
        if (step == MAX_STEPS) {
            snprintf(detail, detail_size, "%s", failure[0] ? failure : "Portal did not let us in");
            break;
        }
        bool at_probe = !rq->is_post && !strcmp(rq->url, probe);
        if (at_probe) clicked = false;
        if (io->progress) io->progress(io->ctx, at_probe ? (portal ? "Checking access" : "Checking internet") : "Portal", rq->url);
        // A portal may take long to answer a login (it authorizes the client first).
        const char *err = fetch(c, rq, at_probe ? 6 : 15);
        if (err && at_probe) {
            if (!portal) result = PORTAL_NO_NET;
            snprintf(detail, detail_size, "%s", failure[0] ? failure : err);
            break;
        }
        if (err) { // the login may have worked anyway: check the access, and try the request once more
            const char *host = strstr(rq->url, "://");
            host = host ? host + 3 : rq->url;
            snprintf(failure, sizeof(failure), "%s (%.*s)", err, (int)strcspn(host, "?#"), host);
            if (++failures > 2) {
                snprintf(detail, detail_size, "%s", failure);
                break;
            }
            if (failures == 1) {
                uint32_t h = request_hash(rq);
                for (int i = 0; i < actions; ++i)
                    if (done[i] == h) done[i--] = done[--actions];
            }
            set_probe(rq, probe);
            continue;
        }
        if (at_probe && (c->status == 204 || (c->status == 200 && !*c->body))) {
            result = portal ? PORTAL_LOGGED_IN : PORTAL_OPEN;
            break;
        }
        portal = true;
        if (at_probe && has_pending) { // still intercepted: continue where the last click led
            has_pending = false;
            *rq = *pending;
            clicked = true;
            continue;
        }
        if (c->status >= 300 && c->status < 400 && c->location[0]) {
            char url[URL_MAX];
            if (!resolve(rq->url, c->location, url, sizeof(url))) {
                snprintf(detail, detail_size, "Bad redirect");
                break;
            }
            if (!find_meraki_grant(url, rq)) { // a Meraki splash is skipped: its grant URL is in the redirect
                snprintf(rq->url, sizeof(rq->url), "%s", url);
                rq->is_post = false;
                rq->post[0] = 0;
            }
            continue;
        }
        if (!saved && io->save_page && *c->body) {
            io->save_page(io->ctx, c->body);
            saved = true;
        }
        bool found = find_action(c, rq->url);
        uint32_t h = found ? request_hash(&c->next) : 0;
        for (int i = 0; found && i < actions; ++i)
            if (done[i] == h) found = false;
        if (found && actions == MAX_ACTIONS) found = false;
        if (found) done[actions++] = h;
        if (found && !clicked) {
            *rq = c->next;
            clicked = true;
            continue;
        }
        if (found) { // a page reached by a click: check the access first
            *pending = c->next;
            has_pending = true;
        }
        if (!at_probe) {
            set_probe(rq, probe);
            continue;
        }
        if (failure[0]) snprintf(detail, detail_size, "%s", failure);
        else snprintf(detail, detail_size, actions ? "Portal did not let us in" : "No form or link (HTTP %d)", c->status);
        break;
    }
    free(c->buf);
    free(c);
    free(rq);
    free(pending);
    return result;
}
