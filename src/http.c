/*
 * src/http.c - HTTP: parser callbacks, request accessors, response writing and formatting, router, timers.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
/* ======================================================================== */
/* llhttp callbacks: copy the request head into the context's arena, and    */
/* route body bytes according to the body mode                              */
/* ======================================================================== */

static http_ctx* parser_ctx(llhttp_t* p) { return ((struct conn*)p->data)->x; }

static int arena_append(http_ctx* x, const char* at, size_t n) {
    if (x->arena_len + n > g_hdr_cap) { x->err = 431; return -1; }
    memcpy(x->arena + x->arena_len, at, n);
    x->arena_len += (int)n;
    return 0;
}

static int on_url(llhttp_t* p, const char* at, size_t n) {
    http_ctx* x = parser_ctx(p);
    if (!x->target.ptr) x->target.ptr = x->arena + x->arena_len;
    if (arena_append(x, at, n) < 0) return -1;
    x->target.len += n;
    return 0;
}

static int on_header_field(llhttp_t* p, const char* at, size_t n) {
    http_ctx* x = parser_ctx(p);
    if (x->hstate != 1) {                       /* a new header begins */
        if (x->nheaders == MAX_HEADERS) { x->err = 431; return -1; }
        http_header* h = &x->headers[x->nheaders++];
        h->name = (http_str){x->arena + x->arena_len, 0};
        h->value = (http_str){"", 0};
        x->hstate = 1;
    }
    if (arena_append(x, at, n) < 0) return -1;
    x->headers[x->nheaders - 1].name.len += n;
    return 0;
}

static int on_header_value(llhttp_t* p, const char* at, size_t n) {
    http_ctx* x = parser_ctx(p);
    http_header* h = &x->headers[x->nheaders - 1];
    if (x->hstate != 2) {
        h->value = (http_str){x->arena + x->arena_len, 0};
        x->hstate = 2;
        /* Headers the server itself reads, noted as they arrive (no search later) */
        switch (h->name.len) {
        case 4: {                               /* Host: counted (exactly one in HTTP/1.1) */
            uint32_t w, host;                   /* compared as one word in any case: the name's
                                                   bytes are token characters, so OR 0x20 only
                                                   lowercases letters */
            memcpy(&w, h->name.ptr, 4);
            memcpy(&host, "host", 4);
            if ((w | 0x20202020u) == host && x->nhost < 255) ++x->nhost;
            break;
        }
        case 6:                                 /* Expect (100-continue) */
            if (!x->expect_hdr && strncasecmp(h->name.ptr, "expect", 6) == 0) x->expect_hdr = x->nheaders;
            break;
        case 10:                                /* User-Agent (the access log) */
            if (strncasecmp(h->name.ptr, "user-agent", 10) == 0) x->ua_hdr = x->nheaders;
            break;
        }
    }
    if (arena_append(x, at, n) < 0) return -1;
    h->value.len += n;
    return 0;
}

static int on_headers_complete(llhttp_t* p) {
    http_ctx* x = parser_ctx(p);
    const char* m = llhttp_method_name((llhttp_method_t)llhttp_get_method(p));
    x->method = (http_str){m, strlen(m)};
    x->version_major = llhttp_get_http_major(p);
    x->version_minor = llhttp_get_http_minor(p);
    /* RFC 9112 3.2: an HTTP/1.1 request has exactly one Host, and none has
       two (a proxy and the server could each pick a different one). */
    if (__builtin_expect(x->nhost != 1, 0) &&
        (x->nhost > 1 || x->version_major > 1 || x->version_minor >= 1)) {
        x->err = 400;
        return -1;
    }
    if (!x->target.ptr) x->target = (http_str){"/", 1};
    const char* q = memchr(x->target.ptr, '?', x->target.len);
    x->path = (http_str){x->target.ptr, q ? (size_t)(q - x->target.ptr) : x->target.len};
    x->query = q ? (http_str){q + 1, x->target.len - x->path.len - 1} : (http_str){"", 0};
    x->content_length = (p->flags & F_CONTENT_LENGTH) ? (int64_t)p->content_length : -1;
    x->chunked = (p->flags & F_CHUNKED) != 0;
    x->keep_alive = llhttp_should_keep_alive(p);
    x->is_head = http_str_eq(x->method, "HEAD");
    if (x->expect_hdr) {
        http_str ex = x->headers[x->expect_hdr - 1].value;
        x->expect_continue = ex.len == 12 && strncasecmp(ex.ptr, "100-continue", 12) == 0;
    }
    x->head_done = true;
    return HPE_PAUSED;          /* stop here: route before touching the body */
}

static void hooks_head(http_ctx* x, int status);      /* src/hooks.c */

/* Reserve `more` bytes of buffered body against max_buffered_total. */
static bool body_reserve(http_ctx* x, size_t more) {
    size_t total = atomic_fetch_add_explicit(&g_buffered_total, more, memory_order_relaxed) + more;
    if (g_cfg.max_buffered_total && total > g_cfg.max_buffered_total) {
        atomic_fetch_sub_explicit(&g_buffered_total, more, memory_order_relaxed);
        LIMSTAT(x->c->r, LIM_BODY_MEMORY);
        return false;
    }
    x->body_counted += more;
    return true;
}

static int on_body(llhttp_t* p, const char* at, size_t n) {
    http_ctx* x = parser_ctx(p);
    if (n == 0) return 0;       /* llhttp reports empty spans when resumed without input */
    switch (x->body_mode) {
    case BODY_STREAM:
        x->chunk = (http_str){at, n};           /* zero-copy: points into conn->in */
        return HPE_PAUSED;                      /* hold parsing until it's taken */
    case BODY_BUFFER:
        if (x->body_len + n > x->body_limit) { x->err = 413; return -1; }
        if (x->body_len + n > x->body_cap) {
            size_t cap = x->body_cap ? x->body_cap * 2 : 4096;
            while (cap < x->body_len + n) cap *= 2;
            if (cap > x->body_limit) cap = x->body_limit;
            if (!body_reserve(x, cap - x->body_cap)) { x->err = 503; return -1; }
            char* b = realloc(x->body, cap);
            if (!b) { x->err = 500; return -1; }
            x->body = b;
            x->body_cap = cap;
        }
        memcpy(x->body + x->body_len, at, n);
        x->body_len += n;
        return 0;
    default:                                    /* BODY_DISCARD */
        x->discarded += n;
        if (x->discarded > MAX_DRAIN) { x->close = true; return -1; }
        return 0;
    }
}

/* Chunk extensions are parsed and ignored, but they count against a small
   limit (MAX_CHUNK_EXT bytes per request). */
static int on_chunk_ext(llhttp_t* p, const char* at, size_t n) {
    http_ctx* x = parser_ctx(p);
    (void)at;
    x->chunk_ext += (uint32_t)(n < MAX_CHUNK_EXT ? n : MAX_CHUNK_EXT);
    if (x->chunk_ext > MAX_CHUNK_EXT) { x->err = 400; return -1; }
    return 0;
}

static int on_message_complete(llhttp_t* p) {
    parser_ctx(p)->msg_done = true;
    return HPE_PAUSED;          /* don't start parsing a pipelined request yet */
}

/* ---- Input ---- */

/* Parse buffered input. Returns 0, or -1 on a protocol error (x->err set). */
static int feed(struct conn* c) {
    http_ctx* x = c->x;
    const char* start = c->in + c->in_off;
    llhttp_errno_t e = llhttp_execute(&c->parser, start, (size_t)(c->in_len - c->in_off));
    if (e == HPE_OK) {
        c->in_off = c->in_len;
        c->paused = false;
    } else if (e == HPE_PAUSED) {
        c->in_off = (int)(llhttp_get_error_pos(&c->parser) - c->in);
        llhttp_resume(&c->parser);
        c->paused = true;       /* a zero-byte feed may still make progress */
    } else {
        if (!x->err) {                          /* HPE_USER keeps our own status */
            x->err = 400;
            log_event(c->r, HTTP_LOG_DEBUG, "bad-request", "malformed request (%s): %s",
                      llhttp_errno_name(e), llhttp_get_error_reason(&c->parser));
        }
        x->close = true;
        return -1;
    }
    if (c->in_off == c->in_len && !in_busy(c)) c->in_off = c->in_len = 0;
    return 0;
}

/* The input buffer starts as the one inside the connection (16 KiB by default). A read that
   fills it completely means more is waiting (a large body, a busy WebSocket),
   so it grows to IN_BIG_CAP: each recv() then moves 4x as much, and streaming
   handlers are resumed 4x less often, which matters most on Windows where each
   socket call costs more. It shrinks back once the connection sits idle
   between requests (in_shrink), so idle keep-alive connections stay small. */
static void in_grow(struct conn* c) {
    if (g_in_cap >= IN_BIG_CAP) return;         /* (already as large) */
    char* big = malloc(IN_BIG_CAP);
    if (!big) return;                           /* keep working with the small one */
    memcpy(big, c->in, (size_t)c->in_len);
    c->in = big;
    c->in_cap = IN_BIG_CAP;
}

static void in_shrink(struct conn* c) {
    if (c->in == c->in_small || c->in_len - c->in_off > g_in_cap || in_busy(c)) return;
    memcpy(c->in_small, c->in + c->in_off, (size_t)(c->in_len - c->in_off));
    free(c->in);
    c->in = c->in_small;
    c->in_cap = g_in_cap;
    c->in_len -= c->in_off;
    c->in_off = 0;
}

#ifdef _WIN32
/* Post an overlapped read into the free end of `in`: the data lands in place,
   with no copy and no separate recv(). Leaves rd PENDING, or DONE if it
   completed at once (data was already waiting).
   A probe reads zero bytes instead: it only tells a connection that isn't
   reading that data or a close arrived, and never writes into `in` (a
   handler may still hold a body chunk pointing into it). */
static void rd_post(struct conn* c, bool probe) {
    struct io_op* op = &c->rd;
    memset(&op->ov, 0, sizeof op->ov);
    static char none;
    WSABUF b = probe ? (WSABUF){0, &none} : (WSABUF){(ULONG)(c->in_cap - c->in_len), c->in + c->in_len};
    DWORD n = 0, flags = 0;
    IOSTAT(c->r, IO_RECV, 1);
    int rc = WSARecv(c->fd, &b, 1, &n, &flags, &op->ov, NULL);
    op->cancelled = false;
    op->probe = probe;
    if (!probe) c->probe_seen = false;
    if (rc == 0 && c->skip) {
        op->state = IO_DONE;
        op->bytes = n;
        op->failed = false;
    } else if (rc == 0 || WSAGetLastError() == WSA_IO_PENDING) {
        op->state = IO_PENDING;                 /* a completion will follow */
        IOSTAT(c->r, IO_RECV_EMPTY, 1);
    } else {
        op->state = IO_DONE;
        op->bytes = 0;
        op->failed = true;
    }
}

/* Take a completed read's result, like recv(): bytes, or -1 on EOF or error. */
static int rd_take(struct conn* c) {
    struct io_op* op = &c->rd;
    op->state = IO_IDLE;
    if (op->failed || op->bytes == 0) return -1;
    c->in_len += (int)op->bytes;
    c->rx_total += op->bytes;
    c->last_rx = c->r->now;
    if (c->in_len == c->in_cap && c->in == c->in_small) in_grow(c);
    return (int)op->bytes;
}

/* The event bits a completed read stands for. */
static uint32_t rd_bits(const struct conn* c) {
    return c->rd.failed ? EPOLLIN | EPOLLERR | EPOLLHUP : c->rd.bytes ? EPOLLIN : EPOLLIN | EPOLLRDHUP;
}

/* A probe completed: data waiting, the peer closed, or an error? (A zero-byte
   read completes the same way for data and for a close, so peek.) Returns the
   event bits, 0 if it was spurious; the read slot is free again either way. */
static uint32_t probe_result(struct conn* c) {
    c->rd.state = IO_IDLE;
    uint32_t bits;
    if (c->rd.failed) {
        bits = EPOLLIN | EPOLLERR | EPOLLHUP;
    } else {
        char b;
        int n = recv(c->fd, &b, 1, MSG_PEEK);
        bits = n > 0 ? EPOLLIN : n == 0 ? EPOLLIN | EPOLLRDHUP
             : WSAGetLastError() == WSAEWOULDBLOCK ? 0 : EPOLLIN | EPOLLERR | EPOLLHUP;
    }
    if (bits) c->probe_seen = true;     /* no new probe until it reads */
    return bits;
}
#endif

/* Read from the socket. Returns bytes read, 0 if nothing available (or no
   room), -1 on EOF or error. Only called when no stream chunk is outstanding,
   so compacting or growing the buffer can't invalidate a pointer a handler holds. */
static int fill(struct conn* c) {
#ifdef _WIN32
    if (c->rd.state == IO_PENDING) return 0;
    if (c->rd.state == IO_DONE) return rd_take(c);
#endif
    if (c->in_off > 0) {
        memmove(c->in, c->in + c->in_off, (size_t)(c->in_len - c->in_off));
        c->in_len -= c->in_off;
        c->in_off = 0;
    }
    if (c->in_len == c->in_cap) return 0;
#ifdef _WIN32
    if (c->mem) return mem_fill(c);             /* an http_test connection: no socket */
    rd_post(c, false);
    return c->rd.state == IO_DONE ? rd_take(c) : 0;
#else
    ssize_t n = sock_recv(c->fd, c->in + c->in_len, (size_t)(c->in_cap - c->in_len));
    IOSTAT(c->r, IO_RECV, 1);
    if (n > 0) {
        c->in_len += (int)n;
        c->rx_total += (uint64_t)n;
        c->last_rx = c->r->now;
        if (c->in_len == c->in_cap && c->in == c->in_small) in_grow(c);
        return (int)n;
    }
    if (n < 0 && would_block()) { IOSTAT(c->r, IO_RECV_EMPTY, 1); return 0; }
    /* An http_test connection has no socket (recv failed with EBADF): it is
       checked for only here, so it costs real connections nothing. */
    if (__builtin_expect(c->mem != NULL, 0)) return mem_fill(c);
    return -1;
#endif
}

/* ======================================================================== */
/* Request accessors                                                        */
/* ======================================================================== */

http_str http_method(const http_ctx* x) { return x->method; }
http_str http_path(const http_ctx* x) { return x->path; }
http_str http_body(const http_ctx* x) { return (http_str){x->body ? x->body : "", x->body_len}; }

http_str http_header_get(const http_ctx* x, const char* name) {
    size_t n = strlen(name);
    for (int i = 0; i < x->nheaders; ++i)
        if (x->headers[i].name.len == n && strncasecmp(x->headers[i].name.ptr, name, n) == 0)
            return x->headers[i].value;
    return (http_str){NULL, 0};
}

http_str http_param(const http_ctx* x, const char* name) {
    for (int i = 0; i < x->nparams; ++i)
        if (http_str_eq(x->params[i].name, name)) return x->params[i].value;
    return (http_str){NULL, 0};
}

static int hexval(int ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

/* Percent-decode src into dst (NUL-terminated). Returns length, or -1 if it
   doesn't fit. plus_is_space applies to query strings. */
static int url_decode(http_str src, char* dst, size_t cap, bool plus_is_space) {
    size_t j = 0;
    for (size_t i = 0; i < src.len; ++i) {
        char ch = src.ptr[i];
        if (ch == '%' && i + 2 < src.len
            && hexval(src.ptr[i + 1]) >= 0 && hexval(src.ptr[i + 2]) >= 0) {
            ch = (char)(hexval(src.ptr[i + 1]) * 16 + hexval(src.ptr[i + 2]));
            i += 2;
        } else if (ch == '+' && plus_is_space) {
            ch = ' ';
        }
        if (j + 1 >= cap) return -1;
        dst[j++] = ch;
    }
    if (cap) dst[j] = '\0';
    return (int)j;
}

/* ---- Streaming request body ---- */

bool http_body_ready(http_ctx* x) {
    if (x->chunk.len > 0 || x->msg_done) return true;
    x->want_body = true;        /* tells the connection to read and parse more */
    return false;
}
bool http_body_done(const http_ctx* x) { return x->msg_done && x->chunk.len == 0; }
/* At most HTTP_SEND_MAX bytes at a time, so a chunk can always be passed
straight to http_send(); the rest stays for the next call. */
http_str http_body_take(http_ctx* x) {
    http_str s = x->chunk;
    if (s.len > HTTP_SEND_MAX) s.len = HTTP_SEND_MAX;
    x->chunk.ptr += s.len;
    x->chunk.len -= s.len;
    if (!x->chunk.len) x->chunk.ptr = NULL;
    return s;
}

/* ======================================================================== */
/* Response writing                                                         */
/* ======================================================================== */

static const char* reason_phrase(int s) {
    switch (s) {
    case 100: return "Continue";            case 101: return "Switching Protocols";
    case 200: return "OK";                  case 426: return "Upgrade Required";
    case 201: return "Created";             case 202: return "Accepted";
    case 204: return "No Content";          case 301: return "Moved Permanently";
    case 302: return "Found";               case 304: return "Not Modified";
    case 400: return "Bad Request";         case 401: return "Unauthorized";
    case 403: return "Forbidden";           case 404: return "Not Found";
    case 405: return "Method Not Allowed";  case 408: return "Request Timeout";
    case 409: return "Conflict";            case 413: return "Content Too Large";
    case 414: return "URI Too Long";        case 415: return "Unsupported Media Type";
    case 422: return "Unprocessable Content"; case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error"; case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    default:  return "Unknown";
    }
}

/* The Date header's value, rebuilt when the wall-clock second changes. That
   moment is computed once per second from the reactor's cached monotonic
   time, so responses don't read the clock. */
static const char* cached_date(struct reactor* r) {
    if (r->now >= r->date_until) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        time_t t = ts.tv_sec;
        struct tm tm;
        gmtime_r(&t, &tm);
        r->date_len = (int)strftime(r->date, sizeof r->date, "%a, %d %b %Y %H:%M:%S GMT", &tm);
        r->date_until = r->now + 1000 - ts.tv_nsec / 1000000;
        r->wall_base_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;   /* (for the logs) */
        r->mono_base_ms = r->now;
    }
    return r->date;
}

/* Appending to a response head without printf (the general formatter cost
   ~2000 instructions per response, a third of a small request's). */
typedef struct { char* p; size_t n, cap; } head_buf;
static void hb_put(head_buf* b, const char* s, size_t len) {
    if (len > b->cap - b->n) len = b->cap - b->n;
    memcpy(b->p + b->n, s, len);
    b->n += len;
}
#define hb_lit(b, lit) hb_put(b, lit, sizeof lit - 1)
static void hb_str(head_buf* b, const char* s) { hb_put(b, s, strlen(s)); }
/* A header value from a handler (the content type). False if it holds a
   control character other than tab: a CR or LF would end the header or the
   head. Checked 8 bytes at a time (a byte below 0x20 sets its top bit in
   (w - 0x20..) & ~w, and DEL in the same test on w ^ 0x7F..), the last word
   overlapping the one before; only if one may hold such a byte, byte by byte
   (tab is allowed). */
static inline bool word_has_ctl(uint64_t w) {
    uint64_t del = w ^ 0x7F7F7F7F7F7F7F7Full;                    /* (DEL bytes become 0) */
    return ((((w - 0x2020202020202020ull) & ~w) | ((del - 0x0101010101010101ull) & ~del))
            & 0x8080808080808080ull) != 0;
}
static bool hb_value(head_buf* b, const char* s) {
    size_t n = strlen(s);
    bool maybe = false;
    uint64_t w;
    if (n >= 8) {
        for (size_t i = 0; i + 8 < n; i += 8) { memcpy(&w, s + i, 8); maybe |= word_has_ctl(w); }
        memcpy(&w, s + n - 8, 8);
        maybe |= word_has_ctl(w);
    } else {
        w = 0x4141414141414141ull;              /* ('A' where there are no bytes) */
        memcpy(&w, s, n);
        maybe = word_has_ctl(w);
    }
    if (__builtin_expect(maybe, 0))
        for (size_t i = 0; i < n; ++i) {
            unsigned char ch = (unsigned char)s[i];
            if ((ch < 0x20 && ch != '\t') || ch == 0x7F) return false;
        }
    hb_put(b, s, n);
    return true;
}
static void hb_uint(head_buf* b, uint64_t v) {
    char t[24];
    int i = (int)sizeof t;
    do t[--i] = (char)('0' + v % 10); while ((v /= 10));
    hb_put(b, t + i, sizeof t - (size_t)i);
}

/* ---- Formatting ----
   printf is the main cost of handlers that format their output: 40-75 ns a
   call on Windows, several times the cost of the work itself. So the *printf
   handler APIs and the response headers go through fmt_v(), which does the
   common conversions itself: %d %i %u %x %X %c %s and %%, with the l, ll and z
   length modifiers, the '-' and '0' flags, a field width, and a precision for
   %s (width and precision may be '*'). On anything else it starts over with
   vsnprintf, from a copy of the arguments taken on entry. Same result as
   vsnprintf: returns the full length, writes at most cap-1 characters and a NUL. */

typedef struct { char* p; size_t room, n; } fmt_out;    /* room: capacity minus the NUL */

static void fmt_put(fmt_out* o, const char* s, size_t len) {
    if (o->n < o->room) {
        size_t k = o->room - o->n;
        if (len < k) k = len;
        char* d = o->p + o->n;
        if (k <= 16) while (k--) *d++ = *s++;   /* most pieces are short: skip the call */
        else memcpy(d, s, k);
    }
    o->n += len;
}

static void fmt_pad(fmt_out* o, char c, size_t len) {
    if (!len) return;                           /* (the usual case: no width) */
    if (o->n < o->room) {
        size_t k = o->room - o->n;
        memset(o->p + o->n, c, len < k ? len : k);
    }
    o->n += len;
}

/* Decimal digits of w, written backwards so that the last one lands just
   before `end`; returns where the first one is. Two digits per division. */
static char* dec32_back(char* end, uint32_t w) {
    static const char pairs[] =
        "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
        "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    char* d = end;
    while (w >= 100) {
        uint32_t p = (w % 100) * 2;
        w /= 100;
        *--d = pairs[p + 1];
        *--d = pairs[p];
    }
    if (w >= 10) { *--d = pairs[(size_t)w * 2 + 1]; *--d = pairs[(size_t)w * 2]; }
    else *--d = (char)('0' + w);
    return d;
}

static size_t dec32_len(uint32_t w) {
    return w < 10 ? 1 : w < 100 ? 2 : w < 1000 ? 3 : w < 10000 ? 4 : w < 100000 ? 5
         : w < 1000000 ? 6 : w < 10000000 ? 7 : w < 100000000 ? 8 : w < 1000000000 ? 9 : 10;
}

static int fmt_v(char* buf, size_t cap, const char* f, va_list ap) {
    const char* start = f;
    va_list ap0;
    va_copy(ap0, ap);
    fmt_out o = {buf, cap ? cap - 1 : 0, 0};
    for (;;) {
        /* Literal text, copied while it is scanned for the next '%'. */
        char ch;
        size_t at = o.n;
        while ((ch = *f) && ch != '%') {
            if (at < o.room) o.p[at] = ch;
            ++at;
            ++f;
        }
        o.n = at;
        if (!ch) break;
        if (*++f == '%') { fmt_put(&o, "%", 1); ++f; continue; }
        bool left = false, zero = false;
        for (;; ++f) {
            if (*f == '-') left = true;
            else if (*f == '0') zero = true;
            else break;
        }
        int width = 0, prec = -1;
        if (*f == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left = true; width = width == INT_MIN ? INT_MAX : -width; }
            ++f;
        } else {
            while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        }
        bool has_prec = *f == '.';
        if (has_prec) {
            prec = 0;
            if (*++f == '*') { prec = va_arg(ap, int); ++f; }   /* negative: no precision */
            else while (*f >= '0' && *f <= '9') prec = prec * 10 + (*f++ - '0');
        }
        int size = 0;                                       /* 0 int, 1 long, 2 long long, 3 size_t */
        if (*f == 'l') { size = 1; if (*++f == 'l') { size = 2; ++f; } }
        else if (*f == 'z') { size = 3; ++f; }
        char conv = *f++;

        char tmp[24];
        const char* s;
        size_t n;
        bool neg = false;
        if (conv == 's' && size == 0) {
            s = va_arg(ap, const char*);
            if (!s) s = "(null)";
            if (prec >= 0) { const char* e = memchr(s, '\0', (size_t)prec); n = e ? (size_t)(e - s) : (size_t)prec; }
            else n = strlen(s);
            zero = false;
        } else if (conv == 'c' && size == 0 && !has_prec) {
            tmp[0] = (char)va_arg(ap, int);
            s = tmp;
            n = 1;
            zero = false;
        } else if ((conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X') && !has_prec) {
            unsigned long long v;
            if (conv == 'd' || conv == 'i') {
                long long sv = size == 0 ? va_arg(ap, int) : size == 1 ? va_arg(ap, long)
                             : size == 2 ? va_arg(ap, long long) : (long long)va_arg(ap, ptrdiff_t);
                neg = sv < 0;
                v = neg ? 0ULL - (unsigned long long)sv : (unsigned long long)sv;
            } else {
                v = size == 0 ? va_arg(ap, unsigned) : size == 1 ? va_arg(ap, unsigned long)
                  : size == 2 ? va_arg(ap, unsigned long long) : va_arg(ap, size_t);
            }
            bool hex = conv == 'x' || conv == 'X';
            if (!hex && v <= UINT32_MAX && width == 0) {    /* the usual case: straight into the output */
                size_t nd = dec32_len((uint32_t)v), len = nd + neg;
                if (o.n <= o.room && o.room - o.n >= len) {
                    char* q = o.p + o.n;
                    if (neg) *q = '-';
                    dec32_back(q + len, (uint32_t)v);
                    o.n += len;
                    continue;
                }
            }
            char* e = tmp + sizeof tmp;
            char* d = e;
            if (hex) {                              /* constant bases: shifts and multiplies */
                const char* digits = conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
                do *--d = digits[v & 15]; while ((v >>= 4));
            } else if (v <= UINT32_MAX) {           /* 32-bit division, two digits at a time */
                d = dec32_back(e, (uint32_t)v);
            } else {
                do *--d = (char)('0' + v % 10); while ((v /= 10));
            }
            s = d;
            n = (size_t)(e - d);
        } else {                                    /* not ours (or a stray '%' at the end) */
            int r = vsnprintf(buf, cap, start, ap0);
            va_end(ap0);
            return r;
        }
        size_t body = n + neg;
        size_t fill = (size_t)width > body ? (size_t)width - body : 0;
        if (!left && !zero) fmt_pad(&o, ' ', fill);
        if (neg) fmt_put(&o, "-", 1);
        if (!left && zero) fmt_pad(&o, '0', fill);
        fmt_put(&o, s, n);
        if (left) fmt_pad(&o, ' ', fill);
    }
    va_end(ap0);
    if (cap) buf[o.n < o.room ? o.n : o.room] = '\0';
    return o.n > INT_MAX ? INT_MAX : (int)o.n;
}

static int fmt_to(char* buf, size_t cap, const char* f, ...) PRINTF_LIKE(3, 4);
static int fmt_to(char* buf, size_t cap, const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    int n = fmt_v(buf, cap, f, ap);
    va_end(ap);
    return n;
}

static void out_compact(http_ctx* x) {
    if (x->out_off == 0 || out_busy(x->c)) return;     /* the kernel is still reading it */
    memmove(x->out, x->out + x->out_off, (size_t)(x->out_len - x->out_off));
    if (x->open_chunk >= 0) x->open_chunk -= x->out_off;
    x->out_len -= x->out_off;
    x->out_off = 0;
}

/* A streamed response produces data faster than the buffer empties: give it
   OUT_BIG_CAP for the rest of the request, so that bulk output goes out in
   fewer, larger writes (an echo of 64 KB took 4 writes with 32 KB, 2 with
   128 KB). Not while the kernel may still be reading the buffer (Windows). */
static bool out_resize(http_ctx* x, int cap) {
    if (out_busy(x->c)) return false;
    char* b = malloc((size_t)cap);
    if (!b) return false;
    memcpy(b, x->out, (size_t)x->out_len);     /* offsets (out_off, open_chunk) stay valid */
    free(x->out);
    x->out = b;
    x->out_cap = cap;
    return true;
}
/* (Also: room for `need` bytes that can't fit at all, as a stream's small
   buffer or a small out_buffer_size may not: the usual size if that's
   enough, else OUT_BIG_CAP.) */
static bool out_grow(http_ctx* x, size_t need) {
    int cap = x->out_cap < g_out_cap && need <= (size_t)g_out_cap ? g_out_cap : OUT_BIG_CAP;
    return cap > x->out_cap && out_resize(x, cap);
}

/* Room for `need` more bytes once what's queued is out: false means wait
   for a flush. Grows the buffer if they could never fit, or (bulk) if a
   large send finds output still queued. */
static bool out_make_room(http_ctx* x, size_t need, size_t len) {
    if (need > (size_t)x->out_cap) return out_grow(x, need);  /* (even an empty buffer is too small) */
    return len >= 4096 && x->out_len > x->out_off && out_grow(x, 0);
}

/* A WebSocket or event stream waiting with nothing to send: keep a small
   response buffer meanwhile (the usual one is freed; it grows back to send). */
static void out_stream_shrink(http_ctx* x) {
    if (x->out_cap <= STREAM_OUT_CAP || x->out_off != x->out_len || x->ext_off != x->ext_len
        || x->open_chunk >= 0 || !(x->ws || x->sse))
        return;
    /* Only a buffer that held more than the small one would: the pages of a
       buffer never written past its start aren't resident anyway. */
    if (x->out_cap == g_out_cap && x->out_peak <= STREAM_OUT_CAP) return;
    x->out_off = x->out_len = 0;
    if (out_resize(x, STREAM_OUT_CAP)) x->out_peak = 0;
}

static void set_header_n(http_ctx* x, const char* name, size_t nl, const char* value, size_t vl) {
    if (x->head_sent) return;
    size_t need = nl + vl + 4;                  /* "name: value\r\n" */
    if ((size_t)x->xhdr_len + need >= sizeof x->xhdr) {
        x->xhdr_overflow = true;                /* never send a response missing a header */
        return;
    }
    char* p = x->xhdr + x->xhdr_len;
    memcpy(p, name, nl);
    p[nl] = ':';
    p[nl + 1] = ' ';
    memcpy(p + nl + 2, value, vl);
    p[nl + 2 + vl] = '\r';
    p[nl + 3 + vl] = '\n';
    x->xhdr_len += (int)need;
}
/* With a literal name (and value): lengths known when compiling. */
#define set_header_lit(x, name, value) set_header_n(x, name, sizeof name - 1, value, strlen(value))
#define set_header_lits(x, name, value) set_header_n(x, name, sizeof name - 1, value, sizeof value - 1)

/* What may go into a response head (RFC 9110 5.1, 5.5): a header name is a
   token; a value has no control characters except tab, so a value taken from
   a request (a decoded %0d%0a) can't end the header or the head. */
static bool hdr_name_ok(const char* s, size_t n) {
    if (!n) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)s[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              (ch && strchr("!#$%&'*+-.^_`|~", ch)))) return false;
    }
    return true;
}
static bool hdr_value_ok(const char* s, size_t* len) {
    size_t i = 0;
    for (unsigned char ch; (ch = (unsigned char)s[i]); ++i)
        if ((ch < 0x20 && ch != '\t') || ch == 0x7F) return false;
    if (len) *len = i;
    return true;
}

void http_set_header(http_ctx* x, const char* name, const char* value) {
    size_t nl = strlen(name), vl;
    if (!hdr_name_ok(name, nl) || !hdr_value_ok(value, &vl)) {
        if (!x->head_sent) x->xhdr_bad = true;
        return;
    }
    set_header_n(x, name, nl, value, vl);
}

/* A header didn't fit (http_set_header): answer 500 instead of the response
   the handler meant to send. True if that happened (the response is done). */
static bool headers_overflowed(http_ctx* x) {
    if (!(x->xhdr_overflow | x->xhdr_bad) || x->head_sent) return false;
    x->xhdr_len = 0;
    x->close = true;
    if (x->xhdr_bad) {
        x->xhdr_bad = false;
        log_event(x->c->r, HTTP_LOG_ERROR, "bad-header", "a handler set a response header or content type with "
                  "a control character (CR, LF, ...) or an invalid name: answered 500 instead");
        static const char msg[] = "internal server error: invalid response header\n";
        http_respond(x, 500, "text/plain", msg, sizeof msg - 1);
        return true;
    }
    x->xhdr_overflow = false;
    LIMSTAT(x->c->r, LIM_HEADERS_OVERFLOW);
    static const char msg[] = "internal server error: response headers too large\n";
    http_respond(x, 500, "text/plain", msg, sizeof msg - 1);
    return true;
}

/* Status line + headers. content_length < 0 means a streamed body. */
/* Returns false, writing nothing, if ctype isn't a valid header value. */
static bool write_head(http_ctx* x, int status, const char* ctype, int64_t content_length) {
    if (x->head_sent) return true;
    if (x->forced_status) status = x->forced_status;     /* an error page */
    x->status = status;
    bool streamed = content_length < 0;
    x->chunked_out = streamed && (x->version_major > 1 || x->version_minor >= 1);
    if (streamed && !x->chunked_out) x->close = true;   /* HTTP/1.0: body ends at close */
    if (__builtin_expect(atomic_load_explicit(&g_draining, memory_order_relaxed), 0))
        x->close = true;                        /* shutting down: clients go elsewhere */
    bool keep = x->keep_alive && !x->close;

    struct conn* c = x->c;
    x->resp_at = c->r->now;                    /* response_min_rate: its window starts */
    c->rate_acked = c->tx_total;
    c->rate_at = c->r->now;
    out_compact(x);
    head_buf b = {x->out + x->out_len, 0, (size_t)(x->out_cap - x->out_len)};
    const char* date = cached_date(c->r);
    hb_lit(&b, "HTTP/1.1 ");
    hb_uint(&b, (uint64_t)(status < 100 || status > 999 ? 500 : status));
    hb_lit(&b, " ");
    hb_str(&b, reason_phrase(status));
    hb_lit(&b, "\r\nDate: ");
    hb_put(&b, date, (size_t)c->r->date_len);
    hb_lit(&b, "\r\n");
    if (ctype) {
        hb_lit(&b, "Content-Type: ");
        if (!hb_value(&b, ctype)) return false;
        hb_lit(&b, "\r\n");
    }
    if (streamed && ctype && strncmp(ctype, "text/event-stream", 17) == 0) {
        x->sse = true;          /* eligible for keepalive comments */
        hb_lit(&b, "X-Accel-Buffering: no\r\n");   /* nginx: don't buffer */
    }
    if (!streamed && status != 204 && status != 304) {  /* (those never have one) */
        hb_lit(&b, "Content-Length: ");
        hb_uint(&b, (uint64_t)content_length);
        hb_lit(&b, "\r\n");
    } else if (x->chunked_out) {
        hb_lit(&b, "Transfer-Encoding: chunked\r\n");
    }
    if (!keep) hb_lit(&b, "Connection: close\r\n");
    else if (x->version_minor == 0) hb_lit(&b, "Connection: keep-alive\r\n");
    hb_put(&b, x->xhdr, (size_t)x->xhdr_len);
    hb_lit(&b, "\r\n");
    x->out_len += (int)b.n;
    x->head_sent = true;
    return true;
}

void http_respond(http_ctx* x, int status, const char* ctype, const void* body, size_t len) {
    if (x->head_sent) return;
    hooks_head(x, status);
    if (headers_overflowed(x)) return;
    if (!write_head(x, status, ctype, (int64_t)len)) {     /* a bad content type: a 500 */
        x->xhdr_bad = true;
        headers_overflowed(x);
        return;
    }
    x->ended = true;
    if (x->is_head || len == 0) return;
    if (len <= (size_t)(x->out_cap - x->out_len)) {
        memcpy(x->out + x->out_len, body, len);
        x->out_len += (int)len;
    } else {                                    /* too big for the buffer: keep a copy */
        x->ext = malloc(len);
        if (!x->ext) { x->close = true; return; }
        memcpy(x->ext, body, len);
        x->ext_len = len;
        x->ext_off = 0;
    }
}

void http_respondf(http_ctx* x, int status, const char* ctype, const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = fmt_v(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n >= (int)sizeof buf) n = sizeof buf - 1;
    http_respond(x, status, ctype, buf, (size_t)n);
}

void http_start(http_ctx* x, int status, const char* ctype) {
    if (x->head_sent) return;
    hooks_head(x, status);
    if (headers_overflowed(x)) return;          /* (ended: later sends are dropped) */
    if (!write_head(x, status, ctype, -1)) {    /* a bad content type: a 500 */
        x->xhdr_bad = true;
        headers_overflowed(x);
    }
}

void http_start_length(http_ctx* x, int status, const char* ctype, uint64_t length) {
    if (x->head_sent) return;
    hooks_head(x, status);
    if (headers_overflowed(x)) return;
    if (!write_head(x, status, ctype, (int64_t)(length > INT64_MAX ? INT64_MAX : length))) {
        x->xhdr_bad = true;
        headers_overflowed(x);
        return;
    }
    if (x->status == 304 || x->status == 204) {         /* (never a body) */
        x->ended = true;
        return;
    }
    x->sized = !x->is_head;
    x->body_left = length;
}

/* Close the open chunk: fill in its reserved size field and add the CRLF. */
static void close_chunk(http_ctx* x) {
    if (x->open_chunk < 0) return;
    size_t size = (size_t)(x->out_len - x->open_chunk - 10);
    if (size == 0) {
        x->out_len = x->open_chunk;             /* nothing was written: drop the header */
    } else {
        char hdr[24];           /* size < OUT_BIG_CAP, so it always fits in 8 hex digits */
        fmt_to(hdr, sizeof hdr, "%08x\r\n", (unsigned)size);     /* leading zeros are valid */
        memcpy(x->out + x->open_chunk, hdr, 10);
        memcpy(x->out + x->out_len, "\r\n", 2);
        x->out_len += 2;
    }
    x->open_chunk = -1;
}

/* A response with a declared length (http_start_length): at most what's
   left of it goes out. More is dropped (and the connection closed after the
   response), since extra bytes would be read as the start of the next
   response. How many of n may go; the caller subtracts what it commits. */
static size_t sized_clip(http_ctx* x, size_t n) {
    if (n > x->body_left) {
        if (!x->close)
            log_event(x->c->r, HTTP_LOG_ERROR, "body-too-long", "a handler sent more than the "
                      "Content-Length it declared (http_start_length): the rest was dropped");
        n = (size_t)x->body_left;
        x->close = true;
    }
    return n;
}

/* Queue body bytes. All-or-nothing: returns false (and asks the connection to
   flush) if they don't fit yet, so handlers write cco_await(http_send(...)).
   Consecutive sends between flushes are coalesced into one chunk. */
bool http_send(http_ctx* x, const void* data, size_t len) {
    if (!x->head_sent) http_start(x, 200, "application/octet-stream");
    if (x->ended || x->is_head || len == 0) return true;
    if (len > HTTP_SEND_MAX) {                      /* contract violation: truncate */
        log_event(x->c->r, HTTP_LOG_ERROR, "send-too-big", "http_send() of %zu bytes, more than "
                  "HTTP_SEND_MAX: truncated (use http_send_all)", len);
        len = HTTP_SEND_MAX;
    }
    if (x->sized && (len = sized_clip(x, len)) == 0) return true;
    size_t need = len;
    if (x->chunked_out) need += (x->open_chunk < 0 ? 10 : 0) + 2 + 5;  /* size, CRLF, room for end */
    if (need > (size_t)(x->out_cap - x->out_len)) out_compact(x);
    if (need > (size_t)(x->out_cap - x->out_len) && !out_make_room(x, need, len)) {
        x->want_write = true;
        return false;
    }
    if (x->chunked_out && x->open_chunk < 0) {
        x->open_chunk = x->out_len;
        x->out_len += 10;
    }
    memcpy(x->out + x->out_len, data, len);
    x->out_len += (int)len;
    if (x->sized) x->body_left -= len;
    return true;
}

bool http_sendf(http_ctx* x, const char* fmt, ...) {
    if (!x->head_sent) http_start(x, 200, "application/octet-stream");
    if (x->ended || x->is_head) return true;
    /* Formatted straight into the output buffer when it fits (the usual
       case): no copy, and no limit on the length. The chunk framing is
       reserved as http_send() does. */
    bool open = x->chunked_out && x->open_chunk < 0;
    size_t frame = x->chunked_out ? (open ? 10 : 0) + 2 + 5 : 0;
    if ((size_t)(x->out_cap - x->out_len) < frame + 256) out_compact(x);
    size_t free_ = (size_t)(x->out_cap - x->out_len);
    if (free_ > frame) {
        size_t room = free_ - frame;            /* (fmt_v's NUL included: it stays inside) */
        char* dst = x->out + x->out_len + (open ? 10 : 0);
        va_list ap;
        va_start(ap, fmt);
        int n = fmt_v(dst, room, fmt, ap);
        va_end(ap);
        if (n < 0) return true;
        if ((size_t)n < room) {
            if (x->sized) {
                n = (int)sized_clip(x, (size_t)n);
                x->body_left -= (size_t)n;
            }
            if (n == 0) return true;
            if (open) {
                x->open_chunk = x->out_len;
                x->out_len += 10;
            }
            x->out_len += n;
            return true;
        }
    }
    /* Doesn't fit now: as before, through a buffer (http_send asks for a flush). */
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = fmt_v(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return true;
    if (n >= (int)sizeof buf) n = sizeof buf - 1;
    return http_send(x, buf, (size_t)n);
}

/* Room for at least `min` body bytes in the output buffer, chunk framing
   reserved: where to write them and how many fit (0: none, flush first). */
static char* out_room(http_ctx* x, size_t min, size_t* room) {
    bool open = x->chunked_out && x->open_chunk < 0;
    size_t frame = x->chunked_out ? (open ? 10 : 0) + 2 + 5 : 0;
    if ((size_t)(x->out_cap - x->out_len) < frame + min) out_compact(x);
    if ((size_t)(x->out_cap - x->out_len) < frame + min && !out_make_room(x, frame + min, min)) {
        *room = 0;
        return NULL;
    }
    *room = (size_t)(x->out_cap - x->out_len) - frame;
    if (x->sized && *room > x->body_left) *room = (size_t)x->body_left;
    return x->out + x->out_len + (open ? 10 : 0);
}

/* n bytes were written where out_room() said. */
static void out_commit(http_ctx* x, size_t n) {
    if (n == 0) return;
    if (x->sized) x->body_left -= n;
    if (x->chunked_out && x->open_chunk < 0) {
        x->open_chunk = x->out_len;
        x->out_len += 10;
    }
    x->out_len += (int)n;
}

bool http_send_all(http_ctx* x, const void* data, size_t len) {
    if (!x->head_sent) http_start(x, 200, "application/octet-stream");
    if (x->send_ptr != data || x->send_len != len) {   /* a new buffer */
        x->send_ptr = data;
        x->send_len = len;
        x->send_off = 0;
    }
    if (!x->ended && !x->is_head) {
        size_t end = x->sized ? x->send_off + sized_clip(x, len - x->send_off) : len;
        while (x->send_off < end) {
            size_t left = end - x->send_off, room;
            char* dst = out_room(x, left < 4096 ? left : 4096, &room);
            if (!dst) {
                x->want_write = true;
                return false;
            }
            size_t n = left < room ? left : room;
            memcpy(dst, (const char*)data + x->send_off, n);
            out_commit(x, n);
            x->send_off += n;
        }
    }
    x->send_ptr = NULL;                         /* done: the same buffer can be sent again */
    return true;
}

bool http_send_from(http_ctx* x, http_fill_fn fn, void* arg) {
    if (!x->head_sent) http_start(x, 200, "application/octet-stream");
    if (x->ended || x->is_head) return true;
    for (;;) {
        if (x->sized && x->body_left == 0) return true;    /* the declared length is reached */
        size_t room;
        char* dst = out_room(x, x->sized && x->body_left < HTTP_FILL_MIN ? (size_t)x->body_left
                                                                          : HTTP_FILL_MIN, &room);
        if (!dst) {
            x->want_write = true;
            return false;
        }
        long n = fn(arg, dst, room);
        if (n == 0) return true;
        if (n < 0 || (size_t)n > room) {        /* aborted (or wrote past cap: a bug) */
            if ((size_t)n > room && n > 0)
                log_event(x->c->r, HTTP_LOG_ERROR, "fill-overflow", "an http_send_from() callback "
                          "returned %ld for %zu bytes of room: response aborted", n, room);
            close_chunk(x);
            x->ended = true;                    /* no terminating chunk: the client sees */
            x->close = true;                    /* the response is incomplete */
            return true;
        }
        out_commit(x, (size_t)n);
    }
}

void http_end(http_ctx* x) {
    if (!x->head_sent) http_start(x, 200, "application/octet-stream");
    if (x->ended) return;
    x->ended = true;
    if (x->sized && x->body_left > 0) x->close = true;  /* short of the declared length: the
                                                          client sees it incomplete */
    if (!x->chunked_out || x->is_head) return;
    close_chunk(x);
    if (5 > x->out_cap - x->out_len) out_compact(x);
    memcpy(x->out + x->out_len, "0\r\n\r\n", 5);   /* space was reserved by http_send */
    x->out_len += 5;
}

#ifdef _WIN32
/* Largest single WSASend: an overlapped send completes only once all of it is
   handed over, and progress (last_tx) is only seen at completion, so a large
   body goes out in steps rather than as one multi-megabyte operation. */
#define SEND_STEP (256 * 1024)

/* Account for a completed write. -1 if it failed. */
static int wr_take(struct conn* c) {
    struct io_op* op = &c->wr;
    http_ctx* x = c->x;
    op->state = IO_IDLE;
    if (op->failed) return -1;
    size_t n = op->bytes, a = n < op->out_n ? n : op->out_n;
    x->out_off += (int)a;
    x->ext_off += n - a;
    if (n) {
        c->progress = true;
        c->last_tx = c->r->now;
        c->tx_total += n;
    }
    return 0;
}

/* Send what's queued: one overlapped WSASend covering x->out and x->ext.
   Returns 1 when everything went out, 0 while a send is in flight, -1 on
   error. Sets c->progress when bytes were handed over. */
static int flush(struct conn* c) {
    http_ctx* x = c->x;
    if (!x) return 1;
    if (__builtin_expect(c->mem != NULL, 0)) return mem_flush(c);
    for (;;) {
        if (c->wr.state == IO_PENDING) return 0;
        if (c->wr.state == IO_DONE && wr_take(c) < 0) return -1;
        close_chunk(x);
        if (x->out_len > x->out_peak) x->out_peak = x->out_len;
        size_t a = (size_t)(x->out_len - x->out_off), b = x->ext_len - x->ext_off;
        if (a + b == 0) break;
        if (a > SEND_STEP) a = SEND_STEP;
        if (b > SEND_STEP - a) b = SEND_STEP - a;
        WSABUF bufs[2];
        DWORD nb = 0, sent = 0;
        if (a) bufs[nb++] = (WSABUF){(ULONG)a, x->out + x->out_off};
        if (b) bufs[nb++] = (WSABUF){(ULONG)b, x->ext + x->ext_off};
        struct io_op* op = &c->wr;
        memset(&op->ov, 0, sizeof op->ov);
        op->out_n = a;
        op->cancelled = false;
        IOSTAT(c->r, IO_SEND, 1);
        int rc = WSASend(c->fd, bufs, nb, &sent, 0, &op->ov, NULL);
        if (rc == 0 && c->skip) {               /* done at once: account and go on */
            op->state = IO_DONE;
            op->bytes = sent;
            op->failed = false;
            continue;
        }
        if (rc == 0 || WSAGetLastError() == WSA_IO_PENDING) {
            op->state = IO_PENDING;
            IOSTAT(c->r, IO_SEND_FULL, 1);
            return 0;
        }
        return -1;
    }
    x->out_off = x->out_len = 0;
    if (x->ext) {
        free(x->ext);
        x->ext = NULL;
        x->ext_len = x->ext_off = 0;
    }
    return 1;
}
#else
/* Send buf[*off .. len). Returns 1 when all of it went out, 0 if the socket
   is full, -1 on error. Sets c->progress when any byte was written. */
static int send_from(struct conn* c, const char* buf, size_t len, size_t* off) {
    if (*off < len && c->tx_full) return 0;     /* until the reactor sees EPOLLOUT */
    while (*off < len) {
        size_t want = len - *off;
        ssize_t n = sock_send(c->fd, buf + *off, want);
        IOSTAT(c->r, IO_SEND, 1);
        if (n > 0) {
            *off += (size_t)n;
            c->progress = true;
            c->last_tx = c->r->now;
            c->tx_total += (uint64_t)n;
            /* A short write means the socket buffer just filled up: another
               send() now would only fail with EAGAIN, so wait for EPOLLOUT. */
            if ((size_t)n < want) IOSTAT(c->r, IO_SEND_SHORT, 1);
            if ((size_t)n < want && want <= INT_MAX) { c->tx_full = true; return 0; }
            continue;
        }
        if (n < 0 && would_block()) { IOSTAT(c->r, IO_SEND_FULL, 1); c->tx_full = true; return 0; }
        return -1;
    }
    return 1;
}

/* Send what's queued. Returns 1 when everything went out, 0 if the socket
   is full, -1 on error. Sets c->progress when any byte was written. */
static int flush(struct conn* c) {
    http_ctx* x = c->x;
    if (!x) return 1;
    close_chunk(x);
    if (x->out_len > x->out_peak) x->out_peak = x->out_len;
    size_t off = (size_t)x->out_off;
    int r = send_from(c, x->out, (size_t)x->out_len, &off);
    x->out_off = (int)off;
    if (r <= 0) goto failed;
    x->out_off = x->out_len = 0;
    r = send_from(c, x->ext, x->ext_len, &x->ext_off);
    if (r <= 0) goto failed;
    if (x->ext) {
        free(x->ext);
        x->ext = NULL;
        x->ext_len = x->ext_off = 0;
    }
    return 1;
failed:
    /* An http_test connection has no socket (send failed with EBADF): checked
       for only here, as in fill(). */
    if (__builtin_expect(r < 0 && c->mem != NULL, 0)) return mem_flush(c);
    return r;
}
#endif

static void respond_error(http_ctx* x) {
    const char* msg;
    switch (x->err) {
    case 404: msg = "not found\n"; break;
    case 405: msg = "method not allowed\n"; break;
    case 408: msg = "request timeout: the request body came in too slowly\n"; break;
    case 429: msg = "too many requests\n"; break;
    case 503: msg = x->route_timeout ? "service unavailable: the request took too long, try again\n"
                                     : "service unavailable: too many uploads in progress, try again\n"; break;
    case 413: msg = "request body too large\n"; break;
    case 431: msg = "request headers too large\n"; break;
    case 426: msg = "this endpoint requires a WebSocket upgrade\n"; break;
    case 500: msg = "internal server error\n"; break;
    default:  msg = "bad request\n"; break;
    }
    if (!x->head_sent) {
        if (x->err == 503) http_set_header(x, "Retry-After", "1");
        else if (x->err != 426 && x->err != 429)
            x->xhdr_len = 0;    /* keep only Upgrade / Retry-After headers */
        if (x->err == 405 && x->allow.len) http_set_header(x, "Allow", x->allow.ptr);
        if (g_cfg.error_page && !x->in_error_page) {
            x->in_error_page = true;
            x->forced_status = x->err;          /* it may replace the body, not the status */
            g_cfg.error_page(x, x->err);
            x->forced_status = 0;
        }
        http_respond(x, x->err, "text/plain", msg, strlen(msg));    /* (if it didn't) */
    } else {
        x->close = true;        /* a response was already under way: cut it off */
    }
}

/* ======================================================================== */
/* Router                                                                   */
/* ======================================================================== */

/* Match a pattern against x->path. ":name" matches one non-empty segment,
   "*name" (only at the end) matches the rest of the path. Parameters are
   percent-decoded into the arena. */
static bool match_pattern(http_ctx* x, const char* pat, size_t off, bool prefix, size_t* next) {
    const char* p = x->path.ptr + off;
    const char* pend = x->path.ptr + x->path.len;
    int param_mark = x->nparams, arena_mark = x->arena_len;
    while (*pat) {
        if (*pat == ':' || *pat == '*') {
            bool rest = *pat == '*';
            const char* name = ++pat;
            while (*pat && *pat != '/') ++pat;
            const char* seg = p;
            if (rest) p = pend;
            else while (p < pend && *p != '/') ++p;
            if (!rest && p == seg) goto fail;   /* ":param" must not be empty */
            if (x->nparams == MAX_PARAMS) goto fail;
            int cap = g_hdr_cap - x->arena_len;
            int n = url_decode((http_str){seg, (size_t)(p - seg)}, x->arena + x->arena_len,
                               (size_t)cap, false);
            if (n < 0) goto fail;
            x->params[x->nparams].name = (http_str){name, (size_t)(pat - name)};
            x->params[x->nparams].value = (http_str){x->arena + x->arena_len, (size_t)n};
            x->nparams++;
            x->arena_len += n + 1;
            continue;
        }
        if (p == pend || *p != *pat) goto fail;
        ++p, ++pat;
    }
    if (prefix) {               /* a group: the rest of the path, from its last "/" */
        *next = (size_t)(p - x->path.ptr) - 1;
        return true;
    }
    if (p == pend) return true;
fail:
    x->nparams = param_mark;
    x->arena_len = arena_mark;
    return false;
}

static bool method_matches(const http_route* rt, const http_ctx* x) {
    if (!rt->method) return true;
    if (http_str_eq(x->method, rt->method)) return true;
    return x->is_head && strcmp(rt->method, "GET") == 0;
}

/* What a route search found besides the route: the methods the path allows
   (for 405), and the first route whose path matched, with its groups (an
   OPTIONS request there may be a CORS preflight for the hooks to answer). */
struct route_search {
    char allow[128];
    size_t alen;
    const http_route* path_match;
    const http_route* path_chain[MAX_GROUP_DEPTH];
    int path_depth;
};

/* A method for the Allow header of a 405, once. */
static void allow_add(struct route_search* s, const char* method) {
    if (!method) return;
    size_t m = strlen(method);
    for (const char* p = s->allow; *p; ) {      /* "GET, POST": already there? */
        const char* e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == m && memcmp(p, method, m) == 0) return;
        p = e ? e + 2 : p + len;
    }
    if (s->alen + m + 3 < sizeof s->allow)
        s->alen += (size_t)snprintf(s->allow + s->alen, sizeof s->allow - s->alen, "%s%s",
                                    s->alen ? ", " : "", method);
}

/* Search a route table (and the groups in it) for the request, matching from
   path offset `off`. The groups it went through are x->chain[0 .. depth). */
static const http_route* find_route(http_ctx* x, const http_route* table, size_t off, int depth,
                                    struct route_search* s) {
    for (const http_route* rt = table; rt->pattern; ++rt) {
        int param_mark = x->nparams, arena_mark = x->arena_len;
        if (rt->group) {
            size_t next;
            if (depth == MAX_GROUP_DEPTH || !match_pattern(x, rt->pattern, off, true, &next)) continue;
            x->chain[depth] = rt;
            const http_route* found = find_route(x, rt->group, next, depth + 1, s);
            if (found) return found;
            x->nparams = param_mark;
            x->arena_len = arena_mark;
            continue;
        }
        if (!match_pattern(x, rt->pattern, off, false, NULL)) continue;
        if (method_matches(rt, x)) {
            x->nchain = depth;
            return rt;
        }
        if (!s->path_match) {
            s->path_match = rt;
            s->path_depth = depth;
            memcpy(s->path_chain, x->chain, (size_t)depth * sizeof x->chain[0]);
        }
        allow_add(s, rt->method);
        x->nparams = param_mark;
        x->arena_len = arena_mark;
    }
    return NULL;
}

/* The route index: a tree on path segments, built at startup, so that
   finding a route doesn't cost more with more routes. Every route (groups
   flattened in table order: an entry's index is its place in that order) is
   put in the tree by the segments of its whole pattern, its groups' prefixes
   included. A literal segment is an edge labelled with its text, ":name" is
   the node's one parameter edge (any non-empty segment), and "*name" puts the
   route in the node's wildcard list (the rest of the path, if a segment is
   left, even an empty one). A request walks the tree once to collect the
   routes whose shape its path has, then checks those in table order exactly
   as find_route() does: groups, parameters (decoded by match_pattern), the
   method, Allow. So the result is the same; fuzz_router compares the two.
   find_route() is still used when a path has the shape of more than
   RT_CAND_MAX routes, or if the index couldn't be built (out of memory). */
#define RT_CAND_MAX 64

struct rt_entry {
    const http_route* rt;
    const http_route* chain[MAX_GROUP_DEPTH];
    int depth;
    bool literal;               /* no parameter anywhere: the tree's match is the match */
};
struct rt_edge { const char* s; size_t len; int child; unsigned char c0; /* s[0], or 0 */ };
struct rt_list { int* v; int n, cap; };
struct rt_node {
    struct rt_edge* lit;        /* sorted by (length, bytes), for a binary search */
    int nlit, caplit;
    int param;                  /* the ":name" child, or -1 */
    struct rt_list term;        /* routes that end here */
    struct rt_list wild;        /* "*name" routes whose rest starts here */
};
static struct rt_entry* g_rt;
static int g_nrt, g_caprt;
static struct rt_node* g_rtn;
static int g_nrtn, g_caprtn;
static bool g_rt_ready;
struct rt_lit { const char* s; size_t len; int entry; };
static struct rt_lit* g_rtl;
static size_t g_rtl_mask;       /* (size - 1; size a power of two) */
static size_t g_rtl_maxlen;

static void rt_index_free(void) {
    for (int i = 0; i < g_nrtn; ++i) {
        free(g_rtn[i].lit);
        free(g_rtn[i].term.v);
        free(g_rtn[i].wild.v);
    }
    free(g_rtn);
    free(g_rt);
    if (g_rtl)
        for (size_t i = 0; i <= g_rtl_mask; ++i) free((void*)g_rtl[i].s);
    free(g_rtl);
    g_rtl = NULL, g_rtl_mask = 0, g_rtl_maxlen = 0;
    g_rtn = NULL, g_rt = NULL;
    g_nrtn = g_caprtn = g_nrt = g_caprt = 0;
    g_rt_ready = false;
}

static bool rt_grow(void** v, int* cap, int need, size_t elem) {
    if (need <= *cap) return true;
    int c = *cap ? *cap * 2 : 4;
    while (c < need) c *= 2;
    void* p = realloc(*v, (size_t)c * elem);
    if (!p) return false;
    *v = p, *cap = c;
    return true;
}

static int rt_node_new(void) {
    if (!rt_grow((void**)&g_rtn, &g_caprtn, g_nrtn + 1, sizeof *g_rtn)) return -1;
    memset(&g_rtn[g_nrtn], 0, sizeof *g_rtn);
    g_rtn[g_nrtn].param = -1;
    return g_nrtn++;
}

static bool rt_list_add(struct rt_list* l, int v) {
    if (!rt_grow((void**)&l->v, &l->cap, l->n + 1, sizeof *l->v)) return false;
    l->v[l->n++] = v;
    return true;
}

/* Down from node n by the segments of [s, end) ("/a/:b": "a", then a
   parameter), adding what's missing; the text is empty or starts with '/'.
   A "*name" segment ends it: *wild is set, and the node it starts at is
   returned. -1: out of memory. */
static int rt_descend(int n, const char* s, const char* end, bool* wild) {
    while (s < end) {                           /* *s == '/' */
        const char* seg = s + 1;
        const char* e = seg;
        while (e < end && *e != '/') ++e;
        size_t len = (size_t)(e - seg);
        s = e;
        if (len && *seg == '*') { *wild = true; return n; }
        if (len && *seg == ':') {
            if (g_rtn[n].param < 0) {
                int c = rt_node_new();
                if (c < 0) return -1;
                g_rtn[n].param = c;
            }
            n = g_rtn[n].param;
            continue;
        }
        int next = -1;
        for (int i = 0; i < g_rtn[n].nlit; ++i)
            if (g_rtn[n].lit[i].len == len && memcmp(g_rtn[n].lit[i].s, seg, len) == 0) {
                next = g_rtn[n].lit[i].child;
                break;
            }
        if (next < 0) {
            if ((next = rt_node_new()) < 0) return -1;
            if (!rt_grow((void**)&g_rtn[n].lit, &g_rtn[n].caplit, g_rtn[n].nlit + 1, sizeof(struct rt_edge)))
                return -1;
            g_rtn[n].lit[g_rtn[n].nlit++] = (struct rt_edge){seg, len, next, len ? (unsigned char)*seg : 0};
        }
        n = next;
    }
    return n;
}

static bool rt_add(const http_route* table, const http_route** chain, int depth) {
    for (const http_route* rt = table; rt->pattern; ++rt) {
        if (rt->group) {
            if (depth == MAX_GROUP_DEPTH) continue;     /* (skipped by find_route too; routes_check refuses it) */
            chain[depth] = rt;
            if (!rt_add(rt->group, chain, depth + 1)) return false;
            continue;
        }
        if (!rt_grow((void**)&g_rt, &g_caprt, g_nrt + 1, sizeof *g_rt)) return false;
        struct rt_entry* e = &g_rt[g_nrt];
        e->rt = rt;
        e->depth = depth;
        memcpy(e->chain, chain, (size_t)depth * sizeof chain[0]);
        e->literal = !strpbrk(rt->pattern, ":*");
        /* the groups' prefixes without their last '/' (the next pattern
           starts with it), then the route's own pattern */
        int n = 0;
        bool wild = false;
        for (int d = 0; d < depth && n >= 0; ++d) {
            const char* gp = chain[d]->pattern;
            if (strpbrk(gp, ":*")) e->literal = false;
            n = rt_descend(n, gp, gp + strlen(gp) - 1, &wild);
        }
        if (n >= 0 && !wild) n = rt_descend(n, rt->pattern, rt->pattern + strlen(rt->pattern), &wild);
        if (n < 0) return false;
        if (!rt_list_add(wild ? &g_rtn[n].wild : &g_rtn[n].term, g_nrt)) return false;
        ++g_nrt;
    }
    return true;
}

static int rt_edge_cmp(const void* a, const void* b) {
    const struct rt_edge* x = a;
    const struct rt_edge* y = b;
    if (x->len != y->len) return x->len < y->len ? -1 : 1;
    return memcmp(x->s, y->s, x->len);
}

static bool rt_lits_build(void);

/* Build the index of a route table (checked by routes_check). If it can't be
   built, routing falls back to find_route() (slower, same result). */
static void rt_index_build(const http_route* routes) {
    rt_index_free();
    const http_route* chain[MAX_GROUP_DEPTH];
    if (rt_node_new() != 0 || !rt_add(routes, chain, 0)) {
        rt_index_free();
        return;
    }
    for (int i = 0; i < g_nrtn; ++i)
        if (g_rtn[i].nlit > 1) qsort(g_rtn[i].lit, (size_t)g_rtn[i].nlit, sizeof(struct rt_edge), rt_edge_cmp);
    if (!rt_lits_build()) {
        rt_index_free();
        return;
    }
    g_rt_ready = true;
}

struct rt_cands { int v[RT_CAND_MAX]; int n; bool over; };

static inline void rt_take(struct rt_cands* c, const struct rt_list* l) {
    if (c->n + l->n > RT_CAND_MAX) { c->over = true; return; }
    for (int i = 0; i < l->n; ++i) c->v[c->n + i] = l->v[i];
    c->n += l->n;
}

/* The routes whose shape the path has, from node n: seg is where the next
   segment starts (after a '/'), or NULL if the path has no segment left.
   Down literal edges in a loop; a parameter edge is a recursive call. */
static void rt_walk(int n, const char* seg, const char* pend, struct rt_cands* c) {
    for (;;) {
        const struct rt_node* nd = &g_rtn[n];
        if (!seg) { if (nd->term.n) rt_take(c, &nd->term); return; }
        if (nd->wild.n) rt_take(c, &nd->wild);
        const char* e = seg;
        while (e < pend && *e != '/') ++e;
        const char* next = e < pend ? e + 1 : NULL;
        size_t len = (size_t)(e - seg);
        if (nd->param >= 0 && len) rt_walk(nd->param, next, pend, c);
        int lo = 0, hi = nd->nlit, child = -1;
        unsigned char c0 = len ? (unsigned char)*seg : 0;
        while (lo < hi) {           /* (the order of rt_edge_cmp: length, then bytes) */
            int mid = (lo + hi) / 2;
            const struct rt_edge* ed = &nd->lit[mid];
            int d = ed->len != len ? (ed->len < len ? -1 : 1)
                  : ed->c0 != c0 ? (ed->c0 < c0 ? -1 : 1)
                  : len > 1 ? memcmp(ed->s + 1, seg + 1, len - 1) : 0;
            if (d == 0) { child = ed->child; break; }
            if (d < 0) lo = mid + 1;
            else hi = mid;
        }
        if (child < 0) return;
        n = child, seg = next;
    }
}

/* Literal routes by their whole path: a route without parameters that comes
   first, in table order, of all the routes its path has the shape of (so
   nothing before it could match), found without walking the tree. */

static inline uint32_t rt_hash(const char* s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = (h ^ (unsigned char)s[i]) * 16777619u;
    return h;
}

/* (Called by rt_index_build once the tree is complete.) */
static bool rt_lits_build(void) {
    int nlit = 0;
    for (int i = 0; i < g_nrt; ++i) nlit += g_rt[i].literal;
    size_t size = 4;
    while (size < (size_t)nlit * 2) size *= 2;
    g_rtl = calloc(size, sizeof *g_rtl);
    if (!g_rtl) return false;
    g_rtl_mask = size - 1;
    for (int i = 0; i < g_nrt; ++i) {
        const struct rt_entry* e = &g_rt[i];
        if (!e->literal) continue;
        char path[1024];
        size_t len = 0;
        bool fits = true;
        for (int d = 0; d <= e->depth && fits; ++d) {    /* the groups' prefixes, then the route's pattern */
            const char* p = d < e->depth ? e->chain[d]->pattern : e->rt->pattern;
            size_t n = strlen(p) - (d < e->depth);
            if (len + n >= sizeof path) fits = false;
            else { memcpy(path + len, p, n); len += n; path[len] = 0; }
        }
        if (!fits) continue;
        struct rt_cands c;
        c.n = 0, c.over = false;
        rt_walk(0, path + 1, path + len, &c);
        int first = INT_MAX;
        for (int k = 0; k < c.n; ++k) if (c.v[k] < first) first = c.v[k];
        if (c.over || first != i) continue;                 /* something before it could match */
        char* s = malloc(len ? len : 1);
        if (!s) return false;
        memcpy(s, path, len);
        size_t h = rt_hash(s, len) & g_rtl_mask;
        while (g_rtl[h].s) h = (h + 1) & g_rtl_mask;
        g_rtl[h] = (struct rt_lit){s, len, i};
        if (len > g_rtl_maxlen) g_rtl_maxlen = len;
    }
    return true;
}

/* find_route(), with the index: the same route, x->chain/nchain, params and
   route_search. */
static const http_route* find_route_indexed(http_ctx* x, struct route_search* s) {
    const char* p = x->path.ptr;
    const char* pend = p + x->path.len;
    if (x->path.len <= g_rtl_maxlen) {          /* a literal route that comes first for its path */
        size_t h = rt_hash(p, x->path.len) & g_rtl_mask;
        for (; g_rtl[h].s; h = (h + 1) & g_rtl_mask)
            if (g_rtl[h].len == x->path.len && memcmp(g_rtl[h].s, p, x->path.len) == 0) {
                const struct rt_entry* e = &g_rt[g_rtl[h].entry];
                if (!method_matches(e->rt, x)) break;    /* (the tree: 405, or a later route) */
                memcpy(x->chain, e->chain, (size_t)e->depth * sizeof x->chain[0]);
                x->nchain = e->depth;
                return e->rt;
            }
    }
    struct rt_cands c;
    c.n = 0, c.over = false;
    if (x->path.len && *p == '/') rt_walk(0, p + 1, pend, &c);
    if (c.over) return find_route(x, g_routes, 0, 0, s);
    for (int i = 1; i < c.n; ++i)               /* (table order; usually one or two) */
        for (int j = i; j > 0 && c.v[j - 1] > c.v[j]; --j) {
            int t = c.v[j]; c.v[j] = c.v[j - 1]; c.v[j - 1] = t;
        }
    for (int i = 0; i < c.n; ++i) {
        const struct rt_entry* e = &g_rt[c.v[i]];
        const http_route* rt = e->rt;
        int param_mark = x->nparams, arena_mark = x->arena_len;
        if (!e->literal) {
            size_t off = 0;
            bool ok = true;
            for (int d = 0; d < e->depth && ok; ++d)
                ok = match_pattern(x, e->chain[d]->pattern, off, true, &off);
            if (!ok || !match_pattern(x, rt->pattern, off, false, NULL)) {
                x->nparams = param_mark;
                x->arena_len = arena_mark;
                continue;
            }
        }
        if (method_matches(rt, x)) {
            memcpy(x->chain, e->chain, (size_t)e->depth * sizeof x->chain[0]);
            x->nchain = e->depth;
            return rt;
        }
        if (!s->path_match) {
            s->path_match = rt;
            s->path_depth = e->depth;
            memcpy(s->path_chain, e->chain, (size_t)e->depth * sizeof e->chain[0]);
        }
        allow_add(s, rt->method);
        x->nparams = param_mark;
        x->arena_len = arena_mark;
    }
    return NULL;
}

/* Pick the route and body mode, or set x->err. */
static void dispatch(http_ctx* x) {
    struct route_search s;
    s.allow[0] = 0;
    s.alen = 0;
    s.path_match = NULL;
    x->route = g_rt_ready ? find_route_indexed(x, &s) : find_route(x, g_routes, 0, 0, &s);
    if (!x->route) {
        x->err = s.path_match ? 405 : 404;
        if (s.alen && (size_t)(g_hdr_cap - x->arena_len) > s.alen) {   /* for the 405 (respond_error) */
            memcpy(x->arena + x->arena_len, s.allow, s.alen + 1);
            x->allow = (http_str){x->arena + x->arena_len, s.alen};
            x->arena_len += (int)s.alen + 1;
        }
        x->body_mode = BODY_DISCARD;
        if (s.path_match && http_str_eq(x->method, "OPTIONS") && http_header_get(x, "origin").ptr
            && http_header_get(x, "access-control-request-method").ptr) {   /* a CORS preflight */
            x->preflight = s.path_match;
            x->nchain = s.path_depth;
            memcpy(x->chain, s.path_chain, (size_t)s.path_depth * sizeof x->chain[0]);
        }
        return;
    }
    bool has_body = x->content_length > 0 || x->chunked;
    if (x->route->websocket) {
        x->body_mode = BODY_DISCARD;
        if (has_body) { x->err = 400; x->close = true; }
        return;
    }
    if (x->route->stream) {
        x->body_mode = BODY_STREAM;
    } else {
        x->body_mode = BODY_BUFFER;
        x->body_limit = x->route->body_limit ? x->route->body_limit : g_cfg.body_limit;
        if (x->content_length > (int64_t)x->body_limit) {
            x->err = 413;                       /* reject before reading anything */
            x->close = true;                    /* the body isn't worth draining */
            x->body_mode = BODY_DISCARD;
            return;
        }
        if (x->content_length > 0 && g_cfg.max_buffered_total
            && atomic_load_explicit(&g_buffered_total, memory_order_relaxed) + (size_t)x->content_length
               > g_cfg.max_buffered_total) {
            LIMSTAT(x->c->r, LIM_BODY_MEMORY);
            x->err = 503;                       /* too many uploads in memory: come back later */
            x->close = true;
            x->body_mode = BODY_DISCARD;
            return;
        }
    }
}

/* The request may go ahead (routed, and every `before` hook agreed): a client
   waiting for our go-ahead before sending its body gets it. */
static void send_continue(http_ctx* x) {
    if (!x->expect_continue || !(x->content_length > 0 || x->chunked) || x->body_mode == BODY_DISCARD)
        return;
    static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
    memcpy(x->out + x->out_len, cont, sizeof cont - 1);
    x->out_len += (int)sizeof cont - 1;
    x->sent_continue = true;
}

/* ======================================================================== */
/* Handler timers                                                           */
/* ======================================================================== */

void http_timer_start(http_ctx* x, http_timer* t, int64_t ms) {
    t->when = x->c->r->now + ms;
}
bool http_timer_expired(const http_ctx* x, const http_timer* t) {
    return x->c->r->now >= t->when;
}
bool http_timer_done(http_ctx* x, http_timer* t) {
    if (http_timer_expired(x, t)) return true;
    timer_arm(x->c, t->when);   /* wake the connection then */
    return false;
}
