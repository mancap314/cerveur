/*
 * src/client.c - the HTTP client (http_client_request): requests to other
 * servers from handlers.
 *
 * Every step that can block (name lookup, connect, send, receive) runs as a
 * job on the worker pool, with deadlines; the handler awaits the job. The
 * response is parsed by llhttp in response mode (the same strict parser as
 * requests), through cl_receive(), which the fuzz target feeds directly.
 * Idle connections are kept in a small pool per host and port.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
#include <ctype.h>
#ifndef _WIN32
#include <netdb.h>
#include <poll.h>
#endif

#define CL_HEAD_MAX     16384          /* response head */
#define CL_HEADERS_MAX  64
#define CL_PIECE_MAX    65536          /* .stream: largest piece */
#define CL_POOL_MAX     64             /* idle connections in all ... */
#define CL_POOL_PER_KEY 8              /* ... and per host and port */
#define CL_POOL_IDLE_MS 30000

struct http_client {
    http_ctx* x;
    http_job job;
    _Atomic int inflight;              /* 0 no job, 1 a job runs, 2 freed while it ran (the job frees) */
    /* the request */
    char host[256], key[272];          /* host name or address; "host:port" for the pool */
    char port_s[12];
    char* req;                         /* request line, headers and body, ready to send */
    size_t req_len;
    bool idempotent, is_head, stream;
    int connect_ms;
    int64_t deadline;                  /* ms (now_ns() clock) */
    size_t max_body;
    /* the connection */
    sock_t fd;
    bool reused;
    /* the response */
    llhttp_t p;
    llhttp_settings_t s;
    char* head;                        /* raw bytes while the head arrives (and some body) */
    size_t head_len;
    struct { uint32_t no, nl, vo, vl; } hdr[CL_HEADERS_MAX];
    int nhdr;
    bool in_value, head_done, msg_done, informational, paused_msg;
    int status;
    const char* error;
    char* body;                        /* whole body, or the current piece (.stream) */
    size_t body_len, body_cap;
    bool taken;                        /* .stream: the piece was handed out */
    size_t leftover;                   /* bytes after the response's end (then not reused) */
};

/* ---- Parsing (llhttp callbacks) ---- */

static int cl_on_field(llhttp_t* p, const char* at, size_t len) {
    struct http_client* c = p->data;
    if (c->head_done) return 0;                         /* trailers (after a chunked body): ignored */
    if (!c->nhdr || c->in_value) {
        if (c->nhdr == CL_HEADERS_MAX) { c->error = "too many response headers"; return -1; }
        c->hdr[c->nhdr].no = (uint32_t)(at - c->head);
        c->hdr[c->nhdr].nl = 0;
        c->hdr[c->nhdr].vo = c->hdr[c->nhdr].vl = 0;
        c->nhdr++;
        c->in_value = false;
    }
    c->hdr[c->nhdr - 1].nl += (uint32_t)len;   /* (a name split across reads stays contiguous) */
    return 0;
}
static int cl_on_value(llhttp_t* p, const char* at, size_t len) {
    struct http_client* c = p->data;
    if (c->head_done) return 0;
    if (!c->nhdr) return -1;
    if (!c->in_value) {
        c->hdr[c->nhdr - 1].vo = (uint32_t)(at - c->head);
        c->in_value = true;
    }
    c->hdr[c->nhdr - 1].vl += (uint32_t)len;
    return 0;
}
static int cl_on_headers_complete(llhttp_t* p) {
    struct http_client* c = p->data;
    c->status = p->status_code;
    if (c->status < 100) {                              /* (llhttp takes "000") */
        c->error = "invalid response status";
        return -1;
    }
    if (c->status < 200) {         /* 103 Early Hints...: the real one follows */
        c->informational = true;
        return 1;               /* a 1xx has no body, whatever its headers say (llhttp
                                   would read one for 102, 103, ...: found by fuzz_client) */
    }
    c->head_done = true;                                /* (later bytes aren't kept: headers point
                                                           into c->head, the body is copied) */
    return c->is_head ? 1 : 0;                          /* HEAD: no body, whatever the headers say */
}
static int cl_on_body(llhttp_t* p, const char* at, size_t len) {
    struct http_client* c = p->data;
    size_t limit = c->stream ? CL_PIECE_MAX : c->max_body;
    if (len > limit - c->body_len) {
        c->error = c->stream ? "response body piece too large" : "response body larger than max_body";
        return -1;
    }
    if (c->body_len + len > c->body_cap) {
        size_t cap = c->body_cap ? c->body_cap : 4096;
        while (cap < c->body_len + len) cap *= 2;
        if (cap > limit) cap = limit;
        char* nb = realloc(c->body, cap);
        if (!nb) { c->error = "out of memory"; return -1; }
        c->body = nb;
        c->body_cap = cap;
    }
    memcpy(c->body + c->body_len, at, len);
    c->body_len += len;
    return 0;
}
static int cl_on_message_complete(llhttp_t* p) {
    struct http_client* c = p->data;
    c->paused_msg = true;
    return HPE_PAUSED;
}

static void cl_parser_init(struct http_client* c) {
    llhttp_settings_init(&c->s);
    c->s.on_header_field = cl_on_field;
    c->s.on_header_value = cl_on_value;
    c->s.on_headers_complete = cl_on_headers_complete;
    c->s.on_body = cl_on_body;
    c->s.on_message_complete = cl_on_message_complete;
    llhttp_init(&c->p, HTTP_RESPONSE, &c->s);
    c->p.data = c;
    c->head_len = 0;
    c->nhdr = 0;
    c->in_value = c->head_done = c->msg_done = c->informational = false;
    c->status = 0;
    c->body_len = 0;
}

/* Run the parser over d[0..n), handling its pauses. 1: the response is
   complete; 0: more is needed; -1: invalid (c->error says why). */
static int cl_execute(struct http_client* c, const char* d, size_t n) {
    for (;;) {
        c->paused_msg = false;
        enum llhttp_errno e = llhttp_execute(&c->p, d, n);
        if (e == HPE_OK) return 0;
        if (e != HPE_PAUSED || !c->paused_msg) {
            if (!c->error) c->error = "invalid response";
            return -1;
        }
        const char* pos = llhttp_get_error_pos(&c->p);
        llhttp_resume(&c->p);
        n -= (size_t)(pos - d);
        d = pos;
        if (c->informational) {                         /* 1xx: the real response follows */
            c->informational = false;
            c->nhdr = 0;
            c->in_value = false;
            c->status = 0;
            c->body_len = 0;
            if (n == 0) return 0;
            continue;
        }
        c->msg_done = true;
        c->leftover = n;
        return 1;
    }
}

/* Bytes from the server. Until the head is complete they are kept (headers
   point into them); after that, only the body is. */
static int cl_receive(struct http_client* c, const char* d, size_t n) {
    if (c->msg_done) { c->leftover += n; return 1; }
    if (c->head_done) return cl_execute(c, d, n);
    if (n > CL_HEAD_MAX - c->head_len) {
        c->error = "response head too large";
        return -1;
    }
    memcpy(c->head + c->head_len, d, n);
    size_t at = c->head_len;
    c->head_len += n;
    return cl_execute(c, c->head + at, n);
}

/* The connection ended (EOF): a body that runs to the close is complete. */
static int cl_eof(struct http_client* c) {
    if (c->msg_done) return 1;
    c->paused_msg = false;
    enum llhttp_errno e = llhttp_finish(&c->p);
    if ((e == HPE_OK || e == HPE_PAUSED) && c->paused_msg && c->head_done) {
        c->msg_done = true;
        return 1;
    }
    if (!c->error) c->error = c->head_done ? "connection closed before the end of the body"
                                           : "connection closed before the response";
    return -1;
}

/* ---- The request ---- */

static bool cl_token(const char* s, size_t n) {
    if (!n) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)s[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              (ch && strchr("!#$%&'*+-.^_`|~", ch)))) return false;
    }
    return true;
}

/* "http://host[:port]/target": host (brackets kept for IPv6), port, target.
   NULL, or what's wrong with it. */
static const char* cl_parse_url(const char* url, char* host, size_t hcap, int* port, http_str* target) {
    if (!url) return "no url";
    if (strncasecmp(url, "https://", 8) == 0) return "https:// isn't supported (TLS belongs to a proxy)";
    if (strncasecmp(url, "http://", 7) != 0) return "the url must start with http://";
    const char* a = url + 7;
    const char* e = a + strcspn(a, "/?#");
    if (memchr(a, '@', (size_t)(e - a))) return "user names in urls aren't supported";
    const char* colon = NULL;
    if (*a == '[') {
        const char* rb = memchr(a, ']', (size_t)(e - a));
        if (!rb || rb == a + 1) return "invalid IPv6 address in the url";
        for (const char* q = a + 1; q < rb; ++q)
            if (!isxdigit((unsigned char)*q) && *q != ':' && *q != '.') return "invalid IPv6 address in the url";
        if (rb + 1 < e) {
            if (rb[1] != ':') return "invalid url";
            colon = rb + 1;
        }
        if (rb - a + 2 > (ptrdiff_t)hcap) return "host name too long";
        memcpy(host, a + 1, (size_t)(rb - a - 1));     /* (without brackets: for getaddrinfo) */
        host[rb - a - 1] = 0;
    } else {
        colon = memchr(a, ':', (size_t)(e - a));
        const char* he = colon ? colon : e;
        if (he == a) return "no host in the url";
        if ((size_t)(he - a) >= hcap) return "host name too long";
        for (const char* q = a; q < he; ++q)
            if (!isalnum((unsigned char)*q) && *q != '.' && *q != '-' && *q != '_') return "invalid host name in the url";
        memcpy(host, a, (size_t)(he - a));
        host[he - a] = 0;
    }
    *port = 80;
    if (colon) {
        long v = 0;
        if (colon + 1 == e) return "invalid port in the url";
        for (const char* q = colon + 1; q < e; ++q) {
            if (*q < '0' || *q > '9' || (v = v * 10 + (*q - '0')) > 65535) return "invalid port in the url";
        }
        if (v == 0) return "invalid port in the url";
        *port = (int)v;
    }
    const char* t = e;
    size_t tl = strcspn(t, "#");
    for (size_t i = 0; i < tl; ++i)
        if ((unsigned char)t[i] <= 0x20 || t[i] == 0x7F) return "the url has spaces or control characters";
    *target = (http_str){t, tl};
    return NULL;
}

/* Whether the extra request headers (checked) have a line for this name. */
static bool cl_has_header(const char* h, const char* name) {
    size_t n = strlen(name);
    for (; h && *h; h = strstr(h, "\r\n") + 2)
        if (strncasecmp(h, name, n) == 0 && h[n] == ':') return true;
    return false;
}

/* Extra request headers: whole lines, names that are tokens, values without
   control characters, none of the ones we set. NULL or what's wrong. */
static const char* cl_check_headers(const char* h) {
    static const char* const ours[] = {"host", "content-length", "transfer-encoding", "connection"};
    while (h && *h) {
        const char* eol = strstr(h, "\r\n");
        if (!eol) return "request headers must end with CRLF";
        const char* colon = memchr(h, ':', (size_t)(eol - h));
        if (!colon || !cl_token(h, (size_t)(colon - h))) return "invalid request header name";
        for (const char* q = colon + 1; q < eol; ++q)
            if (((unsigned char)*q < 0x20 && *q != '\t') || *q == 0x7F) return "invalid request header value";
        for (size_t i = 0; i < sizeof ours / sizeof ours[0]; ++i)
            if (strlen(ours[i]) == (size_t)(colon - h) && strncasecmp(h, ours[i], (size_t)(colon - h)) == 0)
                return "request headers may not set Host, Content-Length, Transfer-Encoding or Connection";
        h = eol + 2;
    }
    return NULL;
}

/* ---- Sockets with deadlines ---- */

#ifdef _WIN32
#define cl_poll WSAPoll
static int cl_last_error_inprogress(void) { return WSAGetLastError() == WSAEWOULDBLOCK; }
static void cl_nonblock(sock_t s) { u_long on = 1; ioctlsocket(s, FIONBIO, &on); }
#define CL_SEND_FLAGS 0
#else
#define cl_poll poll
static int cl_last_error_inprogress(void) { return errno == EINPROGRESS || errno == EAGAIN; }
static void cl_nonblock(sock_t s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK); }
#define CL_SEND_FLAGS MSG_NOSIGNAL
#endif

static int64_t cl_now(void) { return now_ns() / 1000000; }

/* Wait for events on s until the deadline: 1 ready, 0 timed out, -1 error. */
static int cl_wait(sock_t s, short events, int64_t deadline) {
    for (;;) {
        int64_t left = deadline - cl_now();
        if (left <= 0) return 0;
        struct pollfd pf = {.fd = s, .events = events};
        int r = cl_poll(&pf, 1, left > 1000 ? 1000 : (int)left);
        if (r > 0) return 1;
        if (r < 0) {
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            return -1;
        }
    }
}

static const char* cl_connect(struct http_client* c) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int g = getaddrinfo(c->host, c->port_s, &hints, &res);
    if (g != 0 || !res) return "name lookup failed";
    const char* err = "connection refused";
    int64_t until = cl_now() + c->connect_ms;
    if (until > c->deadline) until = c->deadline;
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
        sock_t s = socket(ai->ai_family, SOCK_STREAM, 0);
        if (s == BAD_SOCK) {
#ifndef _WIN32
            if (errno == EPERM || errno == EACCES) {     /* (a seccomp filter, an LSM) */
                err = "socket not allowed (the HTTP client needs --seccomp=client)";
                continue;
            }
#endif
            err = "could not open a socket";
            continue;
        }
        cl_nonblock(s);
        int r = connect(s, ai->ai_addr, (socklen_t)ai->ai_addrlen);
        if (r != 0 && cl_last_error_inprogress()) {
            int w = cl_wait(s, POLLOUT, until);
            int soerr = 0;
            socklen_t sl = sizeof soerr;
            if (w == 1 && getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soerr, &sl) == 0 && soerr == 0) r = 0;
            else if (w == 0) err = "connect timed out";
        }
        if (r == 0) {
            int one = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
            c->fd = s;
            freeaddrinfo(res);
            return NULL;
        }
        sock_close(s);
        if (cl_now() >= until) break;
    }
    freeaddrinfo(res);
    return err;
}

static bool cl_send_all(struct http_client* c) {
    size_t off = 0;
    while (off < c->req_len) {
        int w = cl_wait(c->fd, POLLOUT, c->deadline);
        if (w <= 0) { c->error = w == 0 ? "timed out sending the request" : "send failed"; return false; }
        size_t chunk = c->req_len - off > (1u << 20) ? (1u << 20) : c->req_len - off;
        long n = (long)send(c->fd, c->req + off, (int)chunk, CL_SEND_FLAGS);
        if (n <= 0) {
            if (n < 0 && cl_last_error_inprogress()) continue;
            c->error = "connection closed while sending the request";
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

/* Receive and parse until the head is complete (or the whole response, or
   at least one body byte with stream_piece). 1 done, -1 failed. *got: whether
   any byte came (a reused connection that gives none was stale). */
static int cl_read(struct http_client* c, bool until_piece, bool* got) {
    char buf[16384];
    for (;;) {
        if (c->msg_done) return 1;
        if (c->head_done && (until_piece ? c->body_len > 0 : c->stream)) return 1;
        int w = cl_wait(c->fd, POLLIN, c->deadline);
        if (w <= 0) {
            c->error = w == 0 ? (c->head_done ? "timed out reading the response body"
                                              : "timed out waiting for the response") : "receive failed";
            return -1;
        }
        long n = (long)recv(c->fd, buf, sizeof buf, 0);
        if (n < 0) {
            if (cl_last_error_inprogress()) continue;
            if (!c->error) c->error = "connection reset";
            return -1;
        }
        if (n == 0) return cl_eof(c) < 0 ? -1 : 1;
        if (got) *got = true;
        if (cl_receive(c, buf, (size_t)n) < 0) return -1;
    }
}

/* ---- The pool of idle connections ---- */

static struct {
    pthread_mutex_t mu;
    struct { char key[272]; sock_t fd; int64_t since; } e[CL_POOL_MAX];
    int n;
} g_clpool = {.mu = PTHREAD_MUTEX_INITIALIZER};

static sock_t cl_pool_take(const char* key) {
    sock_t fd = BAD_SOCK;
    int64_t now = cl_now();
    pthread_mutex_lock(&g_clpool.mu);
    for (int i = g_clpool.n - 1; i >= 0 && fd == BAD_SOCK; --i) {
        if (strcmp(g_clpool.e[i].key, key) != 0) continue;
        sock_t s = g_clpool.e[i].fd;
        bool old = now - g_clpool.e[i].since > CL_POOL_IDLE_MS;
        g_clpool.e[i] = g_clpool.e[--g_clpool.n];
        struct pollfd pf = {.fd = s, .events = POLLIN};
        if (old || cl_poll(&pf, 1, 0) != 0) sock_close(s);     /* closed by the server, or junk */
        else fd = s;
    }
    pthread_mutex_unlock(&g_clpool.mu);
    return fd;
}

static void cl_pool_put(const char* key, sock_t fd) {
    sock_t drop = BAD_SOCK;
    pthread_mutex_lock(&g_clpool.mu);
    int same = 0;
    for (int i = 0; i < g_clpool.n; ++i) same += strcmp(g_clpool.e[i].key, key) == 0;
    if (same >= CL_POOL_PER_KEY) {
        drop = fd;
    } else {
        if (g_clpool.n == CL_POOL_MAX) {                /* full: the oldest goes */
            drop = g_clpool.e[0].fd;
            memmove(&g_clpool.e[0], &g_clpool.e[1], sizeof g_clpool.e[0] * (size_t)(CL_POOL_MAX - 1));
            --g_clpool.n;
        }
        snprintf(g_clpool.e[g_clpool.n].key, sizeof g_clpool.e[0].key, "%s", key);
        g_clpool.e[g_clpool.n].fd = fd;
        g_clpool.e[g_clpool.n].since = cl_now();
        ++g_clpool.n;
    }
    pthread_mutex_unlock(&g_clpool.mu);
    if (drop != BAD_SOCK) sock_close(drop);
}

/* The response is complete: keep the connection for another request if
   that's allowed and nothing extra came after it, else close it. */
static void cl_release_conn(struct http_client* c) {
    if (c->fd == BAD_SOCK) return;
    if (c->msg_done && !c->leftover && !c->error && llhttp_should_keep_alive(&c->p)) cl_pool_put(c->key, c->fd);
    else sock_close(c->fd);
    c->fd = BAD_SOCK;
}

/* ---- Jobs (worker pool) ---- */

static void cl_destroy(struct http_client* c) {
    if (c->fd != BAD_SOCK) sock_close(c->fd);
    free(c->req);
    free(c->head);
    free(c->body);
    free(c);
}
static void cl_job_end(struct http_client* c) {
    if (atomic_exchange(&c->inflight, 0) == 2) cl_destroy(c);
}

#ifdef _WIN32
static pthread_once_t g_cl_wsa_once = PTHREAD_ONCE_INIT;
static void cl_wsa_init(void) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); }
#endif

/* Connect (or reuse), send, and read the head, and the whole body unless
   streaming. A reused connection that turns out closed before any byte of
   the response: once more on a new one, for idempotent methods. */
static void cl_job_head(void* arg) {
    struct http_client* c = arg;
#ifdef _WIN32
    pthread_once(&g_cl_wsa_once, cl_wsa_init);
#endif
    for (int attempt = 0; attempt < 2 && !c->error; ++attempt) {
        c->fd = attempt == 0 ? cl_pool_take(c->key) : BAD_SOCK;
        c->reused = c->fd != BAD_SOCK;
        if (!c->reused) {
            const char* err = cl_connect(c);
            if (err) { c->error = err; break; }
        }
        bool got = false;
        bool sent = cl_send_all(c);
        int r = sent ? cl_read(c, false, &got) : -1;
        if (r > 0) break;
        if (c->reused && !got && c->idempotent && cl_now() < c->deadline) {   /* stale: again */
            sock_close(c->fd);
            c->fd = BAD_SOCK;
            c->error = NULL;
            cl_parser_init(c);
            continue;
        }
        break;
    }
    if (c->error) c->status = 0;
    if (c->error || c->msg_done) cl_release_conn(c);
    cl_job_end(c);
}

static void cl_job_piece(void* arg) {
    struct http_client* c = arg;
    if (cl_read(c, true, NULL) < 0) c->status = 0;
    if (c->error || c->msg_done) cl_release_conn(c);
    cl_job_end(c);
}

/* ---- The handler's side ---- */

http_client* http_client_request(http_ctx* x, const http_client_options* o) {
    struct http_client* c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->x = x;
    c->fd = BAD_SOCK;
    c->head = malloc(CL_HEAD_MAX);
    if (!c->head) { free(c); return NULL; }
    cl_parser_init(c);
    const char* method = o && o->method ? o->method : "GET";
    int port = 80;
    http_str target = {0};
    const char* err = !o ? "no options" : !cl_token(method, strlen(method)) ? "invalid method"
                    : cl_parse_url(o->url, c->host, sizeof c->host, &port, &target);
    if (!err) err = cl_check_headers(o->headers);
    if (err) {
        c->error = err;
        return c;
    }
    snprintf(c->port_s, sizeof c->port_s, "%d", port);
    bool v6 = strchr(c->host, ':') != NULL;
    snprintf(c->key, sizeof c->key, "%s%s%s:%d", v6 ? "[" : "", c->host, v6 ? "]" : "", port);
    c->is_head = strcmp(method, "HEAD") == 0;
    c->idempotent = c->is_head || !strcmp(method, "GET") || !strcmp(method, "PUT") || !strcmp(method, "DELETE")
                    || !strcmp(method, "OPTIONS");
    c->stream = o->stream;
    c->max_body = o->max_body ? o->max_body : (size_t)8 << 20;
    c->connect_ms = o->connect_timeout_ms > 0 ? o->connect_timeout_ms : 5000;
    c->deadline = cl_now() + (o->timeout_ms > 0 ? o->timeout_ms : 30000);

    bool body = o->body_len > 0 || !strcmp(method, "POST") || !strcmp(method, "PUT") || !strcmp(method, "PATCH");
    size_t hl = o->headers ? strlen(o->headers) : 0;
    char trace[640];                                    /* traceparent (and tracestate), unless set */
    size_t tl = x && !cl_has_header(o->headers, "traceparent") ? trace_outgoing(x, trace, sizeof trace) : 0;
    size_t cap = strlen(method) + target.len + strlen(c->key) + hl + tl + o->body_len + 96;
    if (!(c->req = malloc(cap))) { c->error = "out of memory"; return c; }
    /* Host: the pool key ("host:port", "[v6]:port") without ":80" */
    int hostlen = (int)strlen(c->key) - (port == 80 ? 3 : 0);
    int n = snprintf(c->req, cap, "%s %s%.*s HTTP/1.1\r\nHost: %.*s\r\n", method, target.len && target.ptr[0] == '/'
                     ? "" : "/", (int)target.len, target.ptr, hostlen, c->key);
    memcpy(c->req + n, o->headers ? o->headers : "", hl);
    n += (int)hl;
    memcpy(c->req + n, trace, tl);
    n += (int)tl;
    if (body) n += snprintf(c->req + n, cap - (size_t)n, "Content-Length: %zu\r\n", o->body_len);
    c->req[n++] = '\r';                                 /* the empty line ending the head */
    c->req[n++] = '\n';
    if (o->body_len) memcpy(c->req + n, o->body, o->body_len);
    c->req_len = (size_t)n + o->body_len;

    atomic_store(&c->inflight, 1);
    http_offload(x, &c->job, cl_job_head, c);
    return c;
}

bool http_client_done(http_ctx* x, http_client* c) {
    return !c || http_job_done(x, &c->job);            /* (idle if the request was refused) */
}
int         http_client_status(const http_client* c) { return c && !c->error ? c->status : 0; }
const char* http_client_error(const http_client* c) { return !c ? "out of memory" : c->error; }

http_str http_client_header(const http_client* c, const char* name) {
    size_t nl = strlen(name);
    if (!c || c->error || !c->head_done) return (http_str){NULL, 0};
    for (int i = 0; i < c->nhdr; ++i)
        if (c->hdr[i].nl == nl && strncasecmp(c->head + c->hdr[i].no, name, nl) == 0)
            return (http_str){c->head + c->hdr[i].vo, c->hdr[i].vl};
    return (http_str){NULL, 0};
}

http_str http_client_body(const http_client* c) {
    if (!c || c->error || c->stream || !c->msg_done) return (http_str){NULL, 0};
    return (http_str){c->body ? c->body : "", c->body_len};
}

bool http_client_body_ready(http_ctx* x, http_client* c) {
    if (!c) return true;
    if (!http_job_done(x, &c->job)) return false;       /* a piece is being read */
    if (c->error || !c->stream) return true;
    if (c->taken) {                                     /* the last one was handed out */
        c->taken = false;
        c->body_len = 0;
    }
    if (c->body_len || c->msg_done || c->error) return true;
    atomic_store(&c->inflight, 1);
    http_offload(x, &c->job, cl_job_piece, c);
    return http_job_done(x, &c->job);                   /* (inline in tests) */
}
http_str http_client_body_take(http_client* c) {
    if (!c || c->error || !c->stream || c->taken || !c->body_len) return (http_str){NULL, 0};
    c->taken = true;
    return (http_str){c->body, c->body_len};
}
bool http_client_body_done(const http_client* c) {
    return !c || c->error || (c->msg_done && (!c->stream || c->taken || !c->body_len));
}

void http_client_free(http_client* c) {
    if (!c) return;
    if (c->x && c->x->c) job_forget_user(c->x->c, &c->job);
    if (atomic_exchange(&c->inflight, 2) == 1) return;  /* a job still runs: it frees */
    cl_destroy(c);
}
