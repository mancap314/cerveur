/*
 * src/middleware.c - built-in hooks: request IDs, CORS, security headers.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
static uint32_t g_boot_id;                 /* distinguishes this process's IDs */

/* ======================================================================== */
/* Trace context (W3C traceparent / tracestate)                             */
/* ======================================================================== */

#define TRACE_HNAME(h, lit) ((h).len == sizeof(lit) - 1 && strncasecmp((h).ptr, lit, sizeof(lit) - 1) == 0)

static bool trace_hex(const char* p, size_t n, bool* zero) {
    *zero = true;
    for (size_t i = 0; i < n; ++i) {
        char ch = p[i];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;   /* lowercase only */
        if (ch != '0') *zero = false;
    }
    return true;
}

/* A traceparent value, checked as W3C Trace Context says: version 00 is
   exactly "00-<32 hex>-<16 hex>-<2 hex>"; a later version (not ff) may
   have more after a '-'. Lowercase hex; neither ID all zeros. On success,
   the trace ID, the parent's span ID and the flags. */
static bool traceparent_parse(http_str v, char trace[33], char parent[17], uint8_t* flags) {
    if (v.len < 55) return false;
    const char* p = v.ptr;
    bool zero;
    if (!trace_hex(p, 2, &zero) || (p[0] == 'f' && p[1] == 'f')) return false;
    bool v00 = p[0] == '0' && p[1] == '0';
    if (v00 ? v.len != 55 : v.len > 55 && p[55] != '-') return false;
    if (p[2] != '-' || p[35] != '-' || p[52] != '-') return false;
    if (!trace_hex(p + 3, 32, &zero) || zero) return false;
    if (!trace_hex(p + 36, 16, &zero) || zero) return false;
    if (!trace_hex(p + 53, 2, &zero)) return false;
    memcpy(trace, p + 3, 32);
    trace[32] = 0;
    memcpy(parent, p + 36, 16);
    parent[16] = 0;
    unsigned hi = (unsigned)(p[53] <= '9' ? p[53] - '0' : p[53] - 'a' + 10);
    unsigned lo = (unsigned)(p[54] <= '9' ? p[54] - '0' : p[54] - 'a' + 10);
    *flags = (uint8_t)(hi << 4 | lo);
    return true;
}

/* A tracestate value worth passing on: at most 512 characters, printable
   ASCII (its list members are checked by whoever reads them). */
static bool tracestate_ok(http_str v) {
    if (v.len == 0 || v.len > 512) return false;
    for (size_t i = 0; i < v.len; ++i)
        if ((unsigned char)v.ptr[i] < 0x20 || (unsigned char)v.ptr[i] > 0x7e) return false;
    return true;
}

/* n random hex digits (not cryptographic: trace IDs are identifiers). One
   generator per reactor (splitmix64), seeded from the clock, the process and
   the reactor; a request off any reactor (tests) uses a shared one. */
static void trace_random_hex(struct reactor* r, char* out, size_t n) {
    static const char hex[] = "0123456789abcdef";
    static uint64_t shared;
    uint64_t* s = r ? &r->trace_rng : &shared;
    if (!*s) *s = (uint64_t)now_ns() ^ ((uint64_t)g_boot_id << 32) ^ (uint64_t)(uintptr_t)s;
    for (size_t i = 0; i < n; ) {
        uint64_t z = (*s += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        z ^= z >> 31;
        for (int k = 0; k < 16 && i < n; ++k, ++i, z >>= 4) out[i] = hex[z & 15];
    }
    out[n] = 0;
}

static void trace_random_id(struct reactor* r, char* out, size_t n) {
    bool zero;
    do trace_random_hex(r, out, n); while (trace_hex(out, n, &zero) && zero);   /* (never all zeros) */
}

/* The request's trace context: a trusted proxy's traceparent (and
   tracestate), or a new trace; and this request's own span ID. Once. */
static void trace_make(http_ctx* x) {
    if (x->trace_known) return;
    x->trace_known = true;
    x->trace_state = (http_str){NULL, 0};
    struct reactor* r = x->c ? x->c->r : NULL;
    bool trusted = x->c && ip_trusted(&x->c->peer);
    if (trusted) {
        int n = 0, at = -1, ns = 0, sat = -1;
        for (int i = 0; i < x->nheaders; ++i) {
            if (TRACE_HNAME(x->headers[i].name, "traceparent")) { ++n; at = i; }
            else if (TRACE_HNAME(x->headers[i].name, "tracestate")) { ++ns; sat = i; }
        }
        char parent[17];
        if (n == 1 && traceparent_parse(x->headers[at].value, x->trace_id, parent, &x->trace_flags)) {
            x->trace_flags &= 1;                /* (sampled: the only flag passed on) */
            if (ns == 1 && tracestate_ok(x->headers[sat].value)) x->trace_state = x->headers[sat].value;
            trace_random_id(r, x->span_id, 16);
            return;
        }
    }
    trace_random_id(r, x->trace_id, 32);
    x->trace_flags = 0;                         /* (a new trace: not sampled; no tracer here decides) */
    trace_random_id(r, x->span_id, 16);
}

const char* http_trace_id(http_ctx* x) {
    trace_make(x);
    return x->trace_id;
}

const char* http_span_id(http_ctx* x) {
    trace_make(x);
    return x->span_id;
}

/* "traceparent: 00-<trace>-<a new span>-<flags>\r\n" (and tracestate) for an
   outgoing request: into out (cap at least 600 bytes); its length. */
static size_t trace_outgoing(http_ctx* x, char* out, size_t cap) {
    trace_make(x);
    char span[17];
    trace_random_id(x->c ? x->c->r : NULL, span, 16);
    int n = snprintf(out, cap, "traceparent: 00-%s-%s-%02x\r\n", x->trace_id, span, x->trace_flags);
    if (n < 0 || (size_t)n >= cap) return 0;
    if (x->trace_state.len) {
        int m = snprintf(out + n, cap - (size_t)n, "tracestate: %.*s\r\n", (int)x->trace_state.len,
                         x->trace_state.ptr);
        if (m > 0 && (size_t)m < cap - (size_t)n) n += m;
    }
    return (size_t)n;
}

/* ======================================================================== */
/* Request ID                                                               */
/* ======================================================================== */

const char http_request_id_from_trace[] = "trace";

static bool request_id_valid(http_str v) {
    if (v.len < 1 || v.len > 64) return false;
    for (size_t i = 0; i < v.len; ++i) {
        char ch = v.ptr[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')
              || ch == '.' || ch == '_' || ch == '-'))
            return false;
    }
    return true;
}

/* One from a trusted proxy, or a new one: <process>-<reactor>-<sequence>,
   with no shared state between reactors. */
static void request_id_make(http_ctx* x) {
    if (x->request_id[0]) return;
    if (x->hook_arg == (const void*)http_request_id_from_trace) {   /* HTTP_REQUEST_ID_TRACE_HOOKS */
        memcpy(x->request_id, http_trace_id(x), 33);
        return;
    }
    if (ip_trusted(&x->c->peer)) {              /* (only a proxy's is kept: look only then) */
        http_str in = http_header_get(x, "x-request-id");
        if (in.ptr && request_id_valid(in)) {
            memcpy(x->request_id, in.ptr, in.len);
            x->request_id[in.len] = 0;
            return;
        }
    }
    static const char hex[] = "0123456789abcdef";
    struct reactor* r = x->c->r;
    if (!r->reqid_prefix_len) {                 /* "<process>-<reactor>-", once per reactor */
        char* p = r->reqid_prefix;
        for (int s = 28; s >= 0; s -= 4) *p++ = hex[g_boot_id >> s & 15];
        *p++ = '-';
        unsigned id = (unsigned)r->id;
        int s = 28;
        while (s > 0 && !(id >> s & 15)) s -= 4;
        for (; s >= 0; s -= 4) *p++ = hex[id >> s & 15];
        *p++ = '-';
        r->reqid_prefix_len = (int)(p - r->reqid_prefix);
    }
    memcpy(x->request_id, r->reqid_prefix, sizeof r->reqid_prefix);
    char* p = x->request_id + r->reqid_prefix_len;
    uint64_t seq = ++r->reqid_seq;              /* then the sequence number, in hex */
    int digits = (67 - __builtin_clzll(seq)) / 4;
    for (int d = digits - 1; d >= 0; --d, seq >>= 4) p[d] = hex[seq & 15];
    p[digits] = 0;
}

http_hook_result http_request_id_before(http_ctx* x) {
    request_id_make(x);
    return HTTP_NEXT;
}

void http_request_id_head(http_ctx* x, int status) {
    (void)status;
    request_id_make(x);                         /* (error responses skip `before`) */
    set_header_lit(x, "X-Request-Id", x->request_id);
}

const char* http_request_id(const http_ctx* x) { return x->request_id; }

/* ======================================================================== */
/* CORS                                                                     */
/* ======================================================================== */

/* The configured origin matching the request's Origin, "*", or NULL. */
static const char* cors_allowed(const http_cors_options* o, http_str origin) {
    if (!o || !origin.ptr) return NULL;
    for (const char* const* p = o->origins; p && *p; ++p) {
        if (strcmp(*p, "*") == 0) return o->credentials ? NULL : "*";
        if (http_str_eq(origin, *p)) return *p;
    }
    return NULL;
}

static bool cors_is_preflight(const http_ctx* x) {
    return http_str_eq(x->method, "OPTIONS") && http_header_get(x, "origin").ptr
        && http_header_get(x, "access-control-request-method").ptr;
}

http_hook_result http_cors_before(http_ctx* x) {
    if (!cors_is_preflight(x)) return HTTP_NEXT;
    if (!cors_allowed(http_hook_arg(x), http_header_get(x, "origin"))) {
        static const char msg[] = "origin not allowed\n";
        http_respond(x, 403, "text/plain", msg, sizeof msg - 1);
        return HTTP_DONE;
    }
    http_respond(x, 204, NULL, "", 0);          /* the headers come from http_cors_head */
    return HTTP_DONE;
}

void http_cors_head(http_ctx* x, int status) {
    (void)status;
    const http_cors_options* o = http_hook_arg(x);
    const char* allowed = cors_allowed(o, http_header_get(x, "origin"));
    if (!allowed) return;
    http_set_header(x, "Access-Control-Allow-Origin", allowed);
    if (strcmp(allowed, "*") != 0) http_set_header(x, "Vary", "Origin");
    if (o->credentials) http_set_header(x, "Access-Control-Allow-Credentials", "true");
    if (!cors_is_preflight(x)) return;
    http_set_header(x, "Access-Control-Allow-Methods",
                    o->methods ? o->methods : "GET, POST, PUT, PATCH, DELETE");
    if (o->headers) http_set_header(x, "Access-Control-Allow-Headers", o->headers);
    if (o->max_age > 0) {
        char v[16];
        fmt_to(v, sizeof v, "%d", o->max_age);
        http_set_header(x, "Access-Control-Max-Age", v);
    }
}

/* ======================================================================== */
/* Security headers                                                         */
/* ======================================================================== */

void http_security_head(http_ctx* x, int status) {
    (void)status;
    const http_security_options* o = http_hook_arg(x);
    set_header_lits(x, "X-Content-Type-Options", "nosniff");
    if (o && o->referrer_policy) set_header_lit(x, "Referrer-Policy", o->referrer_policy);
    else set_header_lits(x, "Referrer-Policy", "strict-origin-when-cross-origin");
    if (o && o->frame_options) set_header_lit(x, "X-Frame-Options", o->frame_options);
    else set_header_lits(x, "X-Frame-Options", "DENY");
    if (o && o->content_security_policy)
        set_header_lit(x, "Content-Security-Policy", o->content_security_policy);
    if (o && o->hsts_max_age > 0 && strcmp(http_scheme(x), "https") == 0) {
        char v[64];
        fmt_to(v, sizeof v, "max-age=%d%s", o->hsts_max_age,
               o->hsts_include_subdomains ? "; includeSubDomains" : "");
        http_set_header(x, "Strict-Transport-Security", v);
    }
}
