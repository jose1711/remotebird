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

typedef struct {
    char *buf; // response, 0-terminated
    int status;
    char location[URL_MAX];
    const char *body;
    char cookie[COOKIES][COOKIE_LEN]; // "name=value", sent back to every host of the portal
    request_t next;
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

// ---- actions found on a portal page ----

// The form that a user would submit: every field with its default, checkboxes ticked.
static bool find_form(const char *base, const char *html, const char *end, bool allow_password, request_t *rq)
{
    for (const char *f = html; (f = next_tag(f, end, "form"));) {
        const char *fe = tag_end(f, end);
        const char *close = find_ci(fe, end, "</form");
        if (!close) close = end;
        char action[URL_MAX] = "", method[8] = "get", buf[256], name[128], radios[256] = "";
        bool has_password = false, submitted = false, ok = true;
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
                ok = form_add(data, POST_MAX, name, buf[0] ? buf : "on");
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
        if (!ok || (has_password && !allow_password)) {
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

// A link that looks like the way in (MikroTik trial: login?...&username=T-<MAC>).
static bool find_login_link(const char *base, const char *html, const char *end, request_t *rq)
{
    static const char *const words[] = {"login", "accept", "agree", "connect", "continue"};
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
    return find_form(base, html, end, false, rq) || find_js_redirect(base, html, end, rq) ||
           find_meta_refresh(base, html, end, rq) || find_login_link(base, html, end, rq) ||
           find_form(base, html, end, true, rq);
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
            snprintf(rq->url, sizeof(rq->url), "%s", url);
            rq->is_post = false;
            rq->post[0] = 0;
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
