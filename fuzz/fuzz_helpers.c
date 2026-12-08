/*
 * fuzz_helpers.c - the request and response helpers (src/helpers.c): query
 * strings and forms, cookies (read and set), Accept and header lists, typed
 * headers, and the JSON writer.
 * SPDX-License-Identifier: MIT
 *
 * Input: fields separated by 0x00 bytes: a query string, a Cookie header, an
 * Accept header, a form body, a cookie name and value to set, a media type,
 * and a string for the JSON writer. Besides crashes, it checks:
 *   - every JSON document the writer completes is valid JSON (strict: escapes,
 *     UTF-8, no control characters);
 *   - a cookie http_set_cookie accepts can't add a header or end the head;
 *   - header list items lie inside the header, aren't empty, have no space
 *     around them, come in order, and have a q-value of 0-1000.
 */
#define FUZZ_NAME "fuzz_helpers"
#include "fuzz.h"

/* A strict JSON validator for the writer's output (RFC 8259). */
static const unsigned char* jv_value(const unsigned char* p, const unsigned char* e, int depth);
static const unsigned char* jv_ws(const unsigned char* p, const unsigned char* e) {
    while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) ++p;
    return p;
}
static const unsigned char* jv_string(const unsigned char* p, const unsigned char* e) {
    if (p >= e || *p != '"') return NULL;
    for (++p; p < e; ) {
        if (*p == '"') return p + 1;
        if (*p < 0x20) return NULL;
        if (*p == '\\') {
            if (++p >= e) return NULL;
            if (*p == 'u') {
                if (e - p < 5) return NULL;
                for (int i = 1; i <= 4; ++i) if (hexval((char)p[i]) < 0) return NULL;
                p += 5;
            } else if (strchr("\"\\/bfnrt", *p)) {
                ++p;
            } else {
                return NULL;
            }
            continue;
        }
        int n = utf8_seq(p, (size_t)(e - p));
        if (!n) return NULL;
        p += n;
    }
    return NULL;
}
static const unsigned char* jv_number(const unsigned char* p, const unsigned char* e) {
    const unsigned char* s = p;
    if (p < e && *p == '-') ++p;
    if (p >= e || *p < '0' || *p > '9') return NULL;
    if (*p == '0') ++p; else while (p < e && *p >= '0' && *p <= '9') ++p;
    if (p < e && *p == '.') { ++p; if (p >= e || *p < '0' || *p > '9') return NULL; while (p < e && *p >= '0' && *p <= '9') ++p; }
    if (p < e && (*p == 'e' || *p == 'E')) {
        ++p;
        if (p < e && (*p == '+' || *p == '-')) ++p;
        if (p >= e || *p < '0' || *p > '9') return NULL;
        while (p < e && *p >= '0' && *p <= '9') ++p;
    }
    return p > s ? p : NULL;
}
static const unsigned char* jv_value(const unsigned char* p, const unsigned char* e, int depth) {
    if (depth > 100) return NULL;
    p = jv_ws(p, e);
    if (p >= e) return NULL;
    if (*p == '"') return jv_string(p, e);
    if (*p == '{' || *p == '[') {
        bool obj = *p == '{';
        p = jv_ws(p + 1, e);
        if (p < e && *p == (obj ? '}' : ']')) return p + 1;
        for (;;) {
            if (obj) {
                if (!(p = jv_string(jv_ws(p, e), e))) return NULL;
                p = jv_ws(p, e);
                if (p >= e || *p != ':') return NULL;
                ++p;
            }
            if (!(p = jv_value(p, e, depth + 1))) return NULL;
            p = jv_ws(p, e);
            if (p < e && *p == ',') { ++p; continue; }
            if (p < e && *p == (obj ? '}' : ']')) return p + 1;
            return NULL;
        }
    }
    if (e - p >= 4 && memcmp(p, "true", 4) == 0) return p + 4;
    if (e - p >= 5 && memcmp(p, "false", 5) == 0) return p + 5;
    if (e - p >= 4 && memcmp(p, "null", 4) == 0) return p + 4;
    return jv_number(p, e);
}
static void json_check(const http_json* j) {
    http_str s = http_json_text(j);
    if (!s.ptr) return;
    const unsigned char* p = (const unsigned char*)s.ptr;
    const unsigned char* end = jv_value(p, p + s.len, 0);
    if (!end || jv_ws(end, p + s.len) != p + s.len) {
        fprintf(stderr, "invalid JSON from the writer: %.*s\n", (int)s.len, s.ptr);
        abort();
    }
}

/* A copy of a field as a C string (the APIs take them). */
static char* fz_cstr(const uint8_t* p, size_t n) {
    char* s = malloc(n + 1);
    if (!s) abort();
    memcpy(s, p, n);
    s[n] = 0;
    return s;
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fz_init_common();
    http_str f[8] = {{0}};
    size_t nf = 0, start = 0;
    for (size_t i = 0; i <= size && nf < 8; ++i)
        if (i == size || data[i] == 0) { f[nf++] = (http_str){(const char*)data + start, i - start}; start = i + 1; }
    for (; nf < 8; ++nf) f[nf] = (http_str){"", 0};

    struct conn* c = fz_conn();
    fz_ip(c, "10.1.2.3");                       /* a trusted proxy: X-Forwarded-Proto counts */
    http_ctx* x = c->x = ctx_acquire(c);
    if (!x) return 0;
    x->query = f[0];
    x->headers[0] = (http_header){{"Cookie", 6}, f[1]};
    x->headers[1] = (http_header){{"Accept", 6}, f[2]};
    x->headers[2] = (http_header){{"Content-Type", 12}, {"application/x-www-form-urlencoded", 33}};
    x->headers[3] = (http_header){{"X-Forwarded-Proto", 17}, {"https", 5}};
    x->nheaders = 4;
    x->body = malloc(f[3].len ? f[3].len : 1);
    if (!x->body) abort();
    memcpy(x->body, f[3].ptr, f[3].len);
    x->body_len = f[3].len;
    x->body_mode = BODY_BUFFER;
    x->msg_done = true;

    /* query and form */
    char buf[64];
    long long n;
    size_t it = 0;
    http_str k, v;
    while (http_query_next(x, &it, &k, &v)) {
        (void)http_url_decode(k, buf, sizeof buf);
        (void)http_url_decode(v, buf, sizeof buf);
    }
    it = 0;
    while (http_form_next(x, &it, &k, &v)) (void)http_url_decode(v, buf, sizeof buf);
    (void)http_query(x, "a", buf, sizeof buf);
    (void)http_query_int(x, "n", &n);
    (void)http_form(x, "a", buf, sizeof buf);
    (void)http_form_int(x, "n", &n);
    char* key = fz_cstr((const uint8_t*)f[4].ptr, f[4].len);
    (void)http_query(x, key, buf, 4);           /* small buffer: values that don't fit */

    /* cookies */
    (void)http_cookie(x, key);
    (void)http_cookie(x, "sid");
    char* val = fz_cstr((const uint8_t*)f[5].ptr, f[5].len);
    int before = x->xhdr_len;
    http_cookie_opts o = {.max_age = (long long)f[5].len - 3, .path = f[6].len ? val : NULL,
                          .same_site = (int)(f[5].len % 3), .secure = (int)(f[4].len % 3)};
    if (http_set_cookie(x, key, val, &o)) {
        /* exactly one header line was added: no CR or LF before its end */
        const char* line = x->xhdr + before;
        size_t len = (size_t)(x->xhdr_len - before);
        if (len < 2 || line[len - 2] != '\r' || line[len - 1] != '\n') abort();
        for (size_t i = 0; i + 2 < len; ++i)
            if (line[i] == '\r' || line[i] == '\n' || line[i] == 0) abort();
    }

    /* Accept */
    char* type = fz_cstr((const uint8_t*)f[6].ptr, f[6].len);
    (void)http_accepts(x, type);
    (void)http_accepts(x, "application/json");

    /* header lists (the Accept field), q-values and integers */
    size_t lit = 0, last_end = 0;
    http_str item;
    int q;
    while (http_list_next(f[2], &lit, &item, &q)) {
        size_t off = (size_t)(item.ptr - f[2].ptr);
        if (!item.len || off < last_end || off + item.len > f[2].len || lit > f[2].len || lit < off + item.len)
            abort();
        if (item.ptr[0] == ' ' || item.ptr[0] == '\t' || item.ptr[0] == ','
            || item.ptr[item.len - 1] == ' ' || item.ptr[item.len - 1] == '\t')
            abort();
        if (q < 0 || q > 1000) abort();
        last_end = lit;
    }
    int hq = http_header_q(x, "accept", type);
    if (hq < 0 || hq > 1000 || http_header_q(x, "x-none", "a") != -1) abort();
    (void)http_header_int(x, "accept", &n);

    /* JSON: the string as a key and as values, nested by the control field */
    http_json j;
    http_json_init(&j);
    http_json_object(&j);
    http_json_key(&j, key);
    http_json_stringn(&j, f[7].ptr, f[7].len);
    http_json_key(&j, "list");
    http_json_array(&j);
    for (size_t i = 0; i < f[5].len && i < 70; ++i) {   /* misuse too: the writer must refuse it */
        switch ((unsigned char)f[5].ptr[i] % 7) {
        case 0: http_json_array(&j); break;
        case 1: http_json_object(&j); break;
        case 2: http_json_end(&j); break;
        case 3: http_json_key(&j, val); break;
        case 4: http_json_stringn(&j, f[7].ptr, f[7].len); break;
        case 5: http_json_double(&j, (double)(int8_t)f[5].ptr[i] / 3.0); break;
        default: http_json_int(&j, (long long)i * -7919); break;
        }
    }
    while (j.depth > 0 && !j.err) {
        if (j.after_key) http_json_null(&j);
        http_json_end(&j);
    }
    json_check(&j);
    http_json_free(&j);

#define FZ_ASSERT(c) do { if (!(c)) abort(); } while (0)
    /* trace context: what the parser accepts is the input, checked again */
    for (int k = 0; k < 2; ++k) {
        http_str tv = k ? f[7] : f[4];
        char tid[33], pid[17];
        uint8_t tfl = 0;
        if (traceparent_parse(tv, tid, pid, &tfl)) {
            FZ_ASSERT(tv.len >= 55 && (tv.len == 55 || tv.ptr[55] == '-'));
            FZ_ASSERT(!(tv.ptr[0] == '0' && tv.ptr[1] == '0') || tv.len == 55);
            FZ_ASSERT(!(tv.ptr[0] == 'f' && tv.ptr[1] == 'f'));
            FZ_ASSERT(memcmp(tid, tv.ptr + 3, 32) == 0 && tid[32] == 0);
            FZ_ASSERT(memcmp(pid, tv.ptr + 36, 16) == 0 && pid[16] == 0);
            FZ_ASSERT(strspn(tid, "0123456789abcdef") == 32 && strspn(tid, "0") < 32);
            FZ_ASSERT(strspn(pid, "0123456789abcdef") == 16 && strspn(pid, "0") < 16);
            char fl[3];
            snprintf(fl, sizeof fl, "%02x", tfl);
            FZ_ASSERT(memcmp(fl, tv.ptr + 53, 2) == 0);
        }
        if (tracestate_ok(tv)) FZ_ASSERT(tv.len >= 1 && tv.len <= 512);
    }

    free(key);
    free(val);
    free(type);
    ctx_release(c);
    return 0;
}

static const fz_seed fuzz_seeds[] FZ_UNUSED = {
    FZ_SEED("a=1&n=-42&a+b=%41%42&&k\0sid=abc; a=\"q\" ; b\0text/html, application/*;q=0.5, */*;q=0\0a=x&n=7\0sid\0value\0/app\0hello \"world\"\n\x01\xe2\x80\xa8\xff<>&"),
    FZ_SEED("n=99999999999999999999&n=1\0a=1;sid=\0*/*\0\0name\0a;b\0image/png\0\xc3\xa9\xf0\x9f\x98\x80"),
    FZ_SEED("%zz=%&+\0;;;=;\0application/json;q=0.001\0=&=\0k\0\x01\x02\x03\x04\0text/*\0\\u0000"),
    /* lists: quoted commas, an unended quote, bad q-values, empty items */
    /* trace context in fields 4 and 7 */
    FZ_SEED("\0\0\0\0" "00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01\0\0\0" "cc-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-09-what"),
    FZ_SEED("\0\0\0\0" "00-00000000000000000000000000000000-b7ad6b7169203331-01\0\0\0" "rojo=00f067aa0ba902b7,congo=t61rcWkgMzE"),
    FZ_SEED("\0\0text/html;level=\"a,b\";q=0.2 ,, \t*;q=1.000, a;q=1.5, b;q=, \"x\\\"y,\" ;Q=0.9, c;p=\"open\0\0\0\0text/html\0"),
};
static const fz_seed fuzz_dict[] FZ_UNUSED = {
    FZ_SEED("&"), FZ_SEED("="), FZ_SEED("%"), FZ_SEED("+"), FZ_SEED("; "), FZ_SEED("\""), FZ_SEED(";q="),
    FZ_SEED("*/*"), FZ_SEED("text/*"), FZ_SEED("\\"), FZ_SEED("\xe2\x80\xa8"), FZ_SEED("\xed\xa0\x80"),
    FZ_SEED("\xf4\x90\x80\x80"), FZ_SEED("\xc0\xaf"), FZ_SEED("<"), FZ_SEED("\0"),
    FZ_SEED(","), FZ_SEED(";q=0."), FZ_SEED(";q=1.000"), FZ_SEED("\t"), FZ_SEED("br"), FZ_SEED("gzip"),
    FZ_SEED("00-"), FZ_SEED("-01"), FZ_SEED("ff-"), FZ_SEED("0af7651916cd43dd8448eb211c80319c"),
    FZ_SEED("b7ad6b7169203331"), FZ_SEED("congo=t61rcWkgMzE"),
};

#include "fuzz_main.h"
