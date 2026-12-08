/*
 * src/helpers.c - request and response helpers: query strings and forms,
 * cookies, a JSON writer, redirects, content negotiation.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 *
 * Everything here reads untrusted input or writes into a response, so it is
 * bounded, never allocates per byte, and has a fuzz target (fuzz_helpers).
 */
/* ======================================================================== */
/* Query strings and forms (application/x-www-form-urlencoded)             */
/* ======================================================================== */

int http_url_decode(http_str s, char* buf, size_t cap) { return url_decode(s, buf, cap, true); }

/* The next key=value pair of an urlencoded string, from *pos (raw: still encoded). */
static bool urlenc_next(http_str s, size_t* pos, http_str* key, http_str* value) {
    while (*pos < s.len) {
        const char* p = s.ptr + *pos;
        const char* end = s.ptr + s.len;
        const char* amp = memchr(p, '&', (size_t)(end - p));
        const char* stop = amp ? amp : end;
        *pos = (size_t)(stop - s.ptr) + (amp ? 1 : 0);
        if (stop == p) continue;                    /* "a=1&&b=2": empty pair */
        const char* eq = memchr(p, '=', (size_t)(stop - p));
        *key = (http_str){p, (size_t)((eq ? eq : stop) - p)};
        *value = eq ? (http_str){eq + 1, (size_t)(stop - eq - 1)} : (http_str){"", 0};
        return true;
    }
    return false;
}

/* Does the encoded key decode to `key`? (Without a buffer: byte by byte.) */
static bool urlenc_key_is(http_str enc, const char* key, size_t klen) {
    size_t j = 0;
    for (size_t i = 0; i < enc.len; ++i, ++j) {
        char ch = enc.ptr[i];
        if (ch == '%' && i + 2 < enc.len && hexval(enc.ptr[i + 1]) >= 0 && hexval(enc.ptr[i + 2]) >= 0) {
            ch = (char)(hexval(enc.ptr[i + 1]) * 16 + hexval(enc.ptr[i + 2]));
            i += 2;
        } else if (ch == '+') {
            ch = ' ';
        }
        if (j >= klen || key[j] != ch) return false;
    }
    return j == klen;
}

/* The first value of `key`, decoded into buf. */
static bool urlenc_get(http_str s, const char* key, char* buf, size_t cap) {
    size_t pos = 0, klen = strlen(key);
    http_str k, v;
    while (urlenc_next(s, &pos, &k, &v))
        if (urlenc_key_is(k, key, klen)) return url_decode(v, buf, cap, true) >= 0;
    return false;
}

/* A whole decimal integer, nothing else: [-]digits, within long long. */
static bool parse_ll(const char* s, long long* out) {
    bool neg = *s == '-';
    if (neg) ++s;
    if (!*s) return false;
    unsigned long long v = 0, lim = neg ? (unsigned long long)LLONG_MAX + 1 : (unsigned long long)LLONG_MAX;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return false;
        unsigned d = (unsigned)(*s - '0');
        if (v > (lim - d) / 10) return false;
        v = v * 10 + d;
    }
    *out = neg ? (long long)(0 - v) : (long long)v;
    return true;
}

bool http_query(const http_ctx* x, const char* key, char* buf, size_t cap) {
    return urlenc_get(x->query, key, buf, cap);
}
bool http_query_int(const http_ctx* x, const char* key, long long* out) {
    char buf[32];
    return urlenc_get(x->query, key, buf, sizeof buf) && parse_ll(buf, out);
}
bool http_query_next(const http_ctx* x, size_t* it, http_str* key, http_str* value) {
    return urlenc_next(x->query, it, key, value);
}

/* The buffered body, if it is a form. */
static http_str form_body(const http_ctx* x) {
    http_str ct = http_header_get(x, "content-type");
    static const char form[] = "application/x-www-form-urlencoded";
    if (ct.len < sizeof form - 1 || strncasecmp(ct.ptr, form, sizeof form - 1) != 0
        || (ct.len > sizeof form - 1 && ct.ptr[sizeof form - 1] != ';' && ct.ptr[sizeof form - 1] != ' '))
        return (http_str){"", 0};
    return http_body(x);
}
bool http_form(const http_ctx* x, const char* key, char* buf, size_t cap) {
    return urlenc_get(form_body(x), key, buf, cap);
}
bool http_form_int(const http_ctx* x, const char* key, long long* out) {
    char buf[32];
    return urlenc_get(form_body(x), key, buf, sizeof buf) && parse_ll(buf, out);
}
bool http_form_next(const http_ctx* x, size_t* it, http_str* key, http_str* value) {
    return urlenc_next(form_body(x), it, key, value);
}

/* ======================================================================== */
/* Cookies                                                                  */
/* ======================================================================== */

/* "a=1; b=2" (RFC 6265 5.4): the value of `name` in one Cookie header. */
static bool cookie_find(http_str h, const char* name, size_t nlen, http_str* out) {
    const char* p = h.ptr;
    const char* end = h.ptr + h.len;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == ';')) ++p;
        const char* semi = memchr(p, ';', (size_t)(end - p));
        const char* stop = semi ? semi : end;
        const char* eq = memchr(p, '=', (size_t)(stop - p));
        if (eq) {
            const char* ke = eq;
            while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) --ke;
            if ((size_t)(ke - p) == nlen && memcmp(p, name, nlen) == 0) {
                const char* v = eq + 1;
                const char* ve = stop;
                while (v < ve && (*v == ' ' || *v == '\t')) ++v;
                while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) --ve;
                if (ve - v >= 2 && *v == '"' && ve[-1] == '"') { ++v; --ve; }   /* quoted */
                *out = (http_str){v, (size_t)(ve - v)};
                return true;
            }
        }
        p = stop;
    }
    return false;
}

http_str http_cookie(const http_ctx* x, const char* name) {
    size_t nlen = strlen(name);
    http_str v;
    for (int i = 0; i < x->nheaders; ++i) {
        const http_header* h = &x->headers[i];
        if (h->name.len == 6 && strncasecmp(h->name.ptr, "cookie", 6) == 0 && cookie_find(h->value, name, nlen, &v))
            return v;
    }
    return (http_str){NULL, 0};
}

/* cookie-octet (RFC 6265 4.1.1): visible ASCII except " , ; \ */
static bool cookie_value_ok(const char* s) {
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x21 || c > 0x7E || c == '"' || c == ',' || c == ';' || c == '\\') return false;
    }
    return true;
}
/* Path and Domain attribute values: no ';' and no control characters. */
static bool cookie_attr_ok(const char* s) {
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7F || c == ';') return false;
    }
    return true;
}

bool http_set_cookie(http_ctx* x, const char* name, const char* value, const http_cookie_opts* o) {
    static const http_cookie_opts defaults = {0};
    if (!o) o = &defaults;
    if (!value) value = "";
    size_t nl = strlen(name);
    if (!hdr_name_ok(name, nl) || !cookie_value_ok(value) || (o->path && !cookie_attr_ok(o->path))
        || (o->domain && !cookie_attr_ok(o->domain)))
        return false;
    bool secure = o->secure == HTTP_COOKIE_SECURE_ALWAYS || o->same_site == HTTP_SAMESITE_NONE
                  || (o->secure == HTTP_COOKIE_SECURE_AUTO && strcmp(http_scheme(x), "https") == 0);
    char buf[1024];
    int n = snprintf(buf, sizeof buf, "%s=%s; Path=%s", name, value, o->path ? o->path : "/");
    if (n < 0 || (size_t)n >= sizeof buf) return false;
    size_t len = (size_t)n;
#define CK_ADD(...) do { int k_ = snprintf(buf + len, sizeof buf - len, __VA_ARGS__); \
                         if (k_ < 0 || (size_t)k_ >= sizeof buf - len) { return false; } \
                         len += (size_t)k_; } while (0)
    if (o->domain) CK_ADD("; Domain=%s", o->domain);
    if (o->max_age > 0) CK_ADD("; Max-Age=%lld", (long long)o->max_age);
    else if (o->max_age < 0) CK_ADD("; Max-Age=0");             /* HTTP_COOKIE_EXPIRE: remove it */
    if (!o->script_access) CK_ADD("; HttpOnly");
    if (secure) CK_ADD("; Secure");
    CK_ADD("; SameSite=%s", o->same_site == HTTP_SAMESITE_STRICT ? "Strict"
                            : o->same_site == HTTP_SAMESITE_NONE ? "None" : "Lax");
#undef CK_ADD
    if (x->head_sent) return false;
    size_t before = (size_t)x->xhdr_len;
    set_header_n(x, "Set-Cookie", 10, buf, len);
    return (size_t)x->xhdr_len != before;
}

/* ======================================================================== */
/* JSON writer                                                              */
/* ======================================================================== */

#define JSON_DEPTH_MAX 64

static void json_put(http_json* j, const char* s, size_t n) {
    if (j->err) return;
    if (j->len + n > j->cap) {
        size_t cap = j->cap ? j->cap : 256;
        while (cap < j->len + n) cap *= 2;
        char* b = realloc(j->buf, cap);
        if (!b) { j->err = true; return; }
        j->buf = b;
        j->cap = cap;
    }
    memcpy(j->buf + j->len, s, n);
    j->len += n;
}
#define json_lit(j, s) json_put(j, s, sizeof s - 1)

/* Before a value: a comma in an array, a key before it in an object, one
   value at the top. */
static void json_value_start(http_json* j) {
    if (j->depth == 0) {
        if (j->len) j->err = true;                  /* a second top-level value */
        return;
    }
    uint64_t bit = 1ull << (j->depth - 1);
    if (j->in_array & bit) {
        if (j->has_items & bit) json_lit(j, ",");
        j->has_items |= bit;
    } else if (!j->after_key) {
        j->err = true;                              /* a value in an object without a key */
    }
    j->after_key = false;
}

void http_json_init(http_json* j) { memset(j, 0, sizeof *j); }
void http_json_free(http_json* j) { free(j->buf); memset(j, 0, sizeof *j); }

static void json_open(http_json* j, bool array) {
    json_value_start(j);
    if (j->depth == JSON_DEPTH_MAX) { j->err = true; return; }
    uint64_t bit = 1ull << j->depth;
    j->in_array = array ? j->in_array | bit : j->in_array & ~bit;
    j->has_items &= ~bit;
    ++j->depth;
    if (array) json_lit(j, "["); else json_lit(j, "{");
}
void http_json_object(http_json* j) { json_open(j, false); }
void http_json_array(http_json* j) { json_open(j, true); }
void http_json_end(http_json* j) {
    if (j->depth == 0 || j->after_key) { j->err = true; return; }
    --j->depth;
    if (j->in_array & (1ull << j->depth)) json_lit(j, "]"); else json_lit(j, "}");
}

/* A string's content, escaped: quotes, backslashes and control characters;
   also <, > and & (so it can sit in an HTML <script>), U+2028/2029 (line
   ends in JavaScript); invalid UTF-8 becomes U+FFFD. */
static void json_escaped(http_json* j, const char* s, size_t n) {
    static const char hex[] = "0123456789abcdef";
    const unsigned char* p = (const unsigned char*)s;
    json_lit(j, "\"");
    for (size_t i = 0; i < n; ) {
        size_t run = i;
        while (run < n && p[run] >= 0x20 && p[run] < 0x7F && p[run] != '"' && p[run] != '\\'
               && p[run] != '<' && p[run] != '>' && p[run] != '&')
            ++run;
        if (run > i) { json_put(j, s + i, run - i); i = run; continue; }
        unsigned c = p[i];
        if (c >= 0x80) {
            int seq = utf8_seq(p + i, n - i);
            if (seq == 3 && c == 0xE2 && p[i + 1] == 0x80 && (p[i + 2] == 0xA8 || p[i + 2] == 0xA9)) {
                json_put(j, p[i + 2] == 0xA8 ? "\\u2028" : "\\u2029", 6);
            } else if (seq > 1) {
                json_put(j, s + i, (size_t)seq);
            } else {
                json_lit(j, "\\ufffd");
                seq = 1;
            }
            i += (size_t)seq;
            continue;
        }
        char e[6];
        switch (c) {
        case '"':  json_lit(j, "\\\""); break;
        case '\\': json_lit(j, "\\\\"); break;
        case '\n': json_lit(j, "\\n"); break;
        case '\r': json_lit(j, "\\r"); break;
        case '\t': json_lit(j, "\\t"); break;
        default:
            e[0] = '\\'; e[1] = 'u'; e[2] = '0'; e[3] = '0'; e[4] = hex[c >> 4]; e[5] = hex[c & 15];
            json_put(j, e, 6);
        }
        ++i;
    }
    json_lit(j, "\"");
}

void http_json_key(http_json* j, const char* key) {
    if (j->depth == 0 || (j->in_array & (1ull << (j->depth - 1))) || j->after_key) { j->err = true; return; }
    uint64_t bit = 1ull << (j->depth - 1);
    if (j->has_items & bit) json_lit(j, ",");
    j->has_items |= bit;
    json_escaped(j, key, strlen(key));
    json_lit(j, ":");
    j->after_key = true;
}
void http_json_stringn(http_json* j, const char* s, size_t n) {
    json_value_start(j);
    if (!s) { json_lit(j, "null"); return; }
    json_escaped(j, s, n);
}
void http_json_string(http_json* j, const char* s) { http_json_stringn(j, s, s ? strlen(s) : 0); }
void http_json_int(http_json* j, long long v) {
    char b[24];
    json_value_start(j);
    int n = snprintf(b, sizeof b, "%lld", v);
    json_put(j, b, (size_t)n);
}
void http_json_double(http_json* j, double v) {
    char b[32];
    json_value_start(j);
    if (v != v || v > DBL_MAX || v < -DBL_MAX) { json_lit(j, "null"); return; }   /* NaN, infinities */
    int n = snprintf(b, sizeof b, "%.17g", v);
    json_put(j, b, (size_t)n);
}
void http_json_bool(http_json* j, bool v) {
    json_value_start(j);
    if (v) json_lit(j, "true"); else json_lit(j, "false");
}
void http_json_null(http_json* j) { json_value_start(j); json_lit(j, "null"); }
void http_json_raw(http_json* j, const char* json) {
    json_value_start(j);
    json_put(j, json, strlen(json));
}

http_str http_json_text(const http_json* j) {
    if (j->err || j->depth || j->after_key || !j->len) return (http_str){NULL, 0};
    return (http_str){j->buf, j->len};
}

void http_json_respond(http_ctx* x, int status, http_json* j) {
    http_str s = http_json_text(j);
    if (!s.ptr) {
        log_event(x->c->r, HTTP_LOG_ERROR, "json-writer", "a handler's JSON was incomplete or misused "
                  "(or out of memory): answered 500 instead");
        static const char msg[] = "internal server error\n";
        http_respond(x, 500, "text/plain", msg, sizeof msg - 1);
    } else {
        http_respond(x, status, "application/json", s.ptr, s.len);
    }
    http_json_free(j);
}

/* JSON reader (yyjson, in builds with HTTP_YYJSON): the buffered body,
   parsed once; the document is freed with the request. */
#ifdef HTTP_YYJSON
struct yyjson_doc* http_json_body(http_ctx* x) {
    if (x->json_doc) return x->json_doc;
    http_str b = http_body(x);
    if (!b.len) return NULL;
    yyjson_read_err err;
    x->json_doc = yyjson_read_opts((char*)(uintptr_t)b.ptr, b.len, YYJSON_READ_NOFLAG, NULL, &err);
    return x->json_doc;
}
#endif

/* ======================================================================== */
/* Redirects and content negotiation                                        */
/* ======================================================================== */

void http_redirect(http_ctx* x, int status, const char* location) {
    if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) status = 302;
    http_set_header(x, "Location", location);
    http_respond(x, status, "text/plain", "redirect\n", 9);
}

/* ======================================================================== */
/* Header lists and q-values                                                */
/* ======================================================================== */

static bool list_ows(char ch) { return ch == ' ' || ch == '\t'; }

/* Past a quoted string starting at p ("..." with \-escapes); an unended one
   runs to the end. */
static size_t list_skip_quoted(const char* v, size_t i, size_t n) {
    for (++i; i < n; ++i) {
        if (v[i] == '\\') ++i;
        else if (v[i] == '"') return i + 1;
    }
    return n;
}

/* A qvalue (RFC 9110 12.4.2): "0", "0.5", "1", "1.000"; anything else, or
   anything after it, refuses (0). In thousandths. */
static int list_qvalue(const char* p, const char* e) {
    while (e > p && list_ows(e[-1])) --e;
    if (p == e || (*p != '0' && *p != '1')) return 0;
    int v = (*p - '0') * 1000, scale = 1000;
    ++p;
    if (p < e && *p == '.') {
        ++p;
        for (int k = 0; k < 3 && p < e && *p >= '0' && *p <= '9'; ++k, ++p) {
            scale /= 10;
            v += (*p - '0') * scale;
        }
    }
    if (p != e || v > 1000) return 0;
    return v;
}

bool http_list_next(http_str value, size_t* it, http_str* item, int* q) {
    const char* v = value.ptr;
    size_t n = v ? value.len : 0, i = *it;
    for (;;) {
        while (i < n && (list_ows(v[i]) || v[i] == ',')) ++i;     /* (empty items are skipped) */
        if (i >= n) {
            *it = n;
            return false;
        }
        size_t a = i;
        while (i < n && v[i] != ',' && v[i] != ';') i = v[i] == '"' ? list_skip_quoted(v, i, n) : i + 1;
        size_t b = i;
        while (b > a && list_ows(v[b - 1])) --b;
        int qv = 1000;
        while (i < n && v[i] == ';') {                  /* parameters: only q counts */
            ++i;
            while (i < n && list_ows(v[i])) ++i;
            size_t ps = i;
            while (i < n && v[i] != ',' && v[i] != ';') i = v[i] == '"' ? list_skip_quoted(v, i, n) : i + 1;
            if (i - ps >= 2 && (v[ps] == 'q' || v[ps] == 'Q') && v[ps + 1] == '=')
                qv = list_qvalue(v + ps + 2, v + i);
        }
        if (b == a) continue;                           /* (";q=1" alone: no item) */
        *item = (http_str){v + a, b - a};
        *q = qv;
        *it = i;
        return true;
    }
}

int http_header_q(const http_ctx* x, const char* name, const char* token) {
    size_t nl = strlen(name), tl = strlen(token);
    int exact = -1, star = -1;
    bool any = false;
    for (int i = 0; i < x->nheaders; ++i) {
        const http_header* h = &x->headers[i];
        if (h->name.len != nl || strncasecmp(h->name.ptr, name, nl) != 0) continue;
        any = true;
        size_t it = 0;
        http_str item;
        int q;
        while (http_list_next(h->value, &it, &item, &q)) {
            if (item.len == tl && strncasecmp(item.ptr, token, tl) == 0) { if (q > exact) exact = q; }
            else if (item.len == 1 && item.ptr[0] == '*') { if (q > star) star = q; }
        }
    }
    if (!any) return -1;
    return exact >= 0 ? exact : star >= 0 ? star : 0;
}

bool http_header_int(const http_ctx* x, const char* name, long long* out) {
    http_str v = http_header_get(x, name);
    char buf[24];
    if (!v.ptr || v.len >= sizeof buf) return false;
    memcpy(buf, v.ptr, v.len);
    buf[v.len] = 0;
    return parse_ll(buf, out);
}

/* How specifically one media range ("type/sub", without parameters) names
   `type`: 3 exact, 2 "type/x", 1 "x/x", 0 no match. */
static int accept_match(http_str range, const char* type) {
    const char* p = range.ptr;
    size_t mlen = range.len, tlen = strlen(type);
    const char* slash = strchr(type, '/');
    size_t tmajor = slash ? (size_t)(slash - type) : tlen;
    if (mlen == 3 && memcmp(p, "*/*", 3) == 0) return 1;
    if (mlen == tmajor + 2 && strncasecmp(p, type, tmajor) == 0 && memcmp(p + tmajor, "/*", 2) == 0) return 2;
    if (mlen == tlen && strncasecmp(p, type, tlen) == 0) return 3;
    return 0;
}

bool http_accepts(const http_ctx* x, const char* type) {
    int best = 0, best_q = 0;
    bool any = false;
    for (int i = 0; i < x->nheaders; ++i) {
        const http_header* h = &x->headers[i];
        if (h->name.len != 6 || strncasecmp(h->name.ptr, "accept", 6) != 0) continue;
        any = true;
        size_t it = 0;
        http_str range;
        int q;
        while (http_list_next(h->value, &it, &range, &q)) {
            int m = accept_match(range, type);
            if (m > best || (m == best && m && q > best_q)) { best = m; best_q = q; }
        }
    }
    return !any || (best > 0 && best_q > 0);       /* no Accept header: anything goes */
}
