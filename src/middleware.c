/*
 * src/middleware.c - built-in hooks: request IDs, CORS, security headers.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
/* ======================================================================== */
/* Request ID                                                               */
/* ======================================================================== */

static uint32_t g_boot_id;                 /* distinguishes this process's IDs */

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
