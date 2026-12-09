/*
 * src/testing.c - testing without sockets (http_test_*): the connection
 * coroutine on in-memory buffers, on a reactor the test drives.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 *
 * A test connection is a struct conn like any other, with c->mem pointing to
 * the buffers below instead of a socket: fill() and flush() read and write
 * them (mem_fill, mem_flush), and the rest of the code doesn't know. The test
 * plays the reactor: it resumes a connection when the events it waits for
 * hold (input there, or always writable), fires handler timers and deadlines
 * when the test moves the clock, and delivers pub/sub mail. Responses are
 * parsed with llhttp in response mode.
 */
/* ======================================================================== */
/* Testing without sockets                                                  */
/* ======================================================================== */

struct http_test_conn {
    http_test* t;
    struct http_test_conn* next;
    struct conn* c;                 /* NULL once the server has closed it */
    /* client -> server */
    char* in;
    size_t in_len, in_off, in_cap;
    bool in_eof;                    /* the client sends nothing more */
    /* server -> client */
    char* out;
    size_t out_len, out_cap;
    bool closed, reset;
    bool out_eof;                   /* the server sends nothing more (shutdown, or closed) */
    /* responses */
    llhttp_t rp;
    size_t resp_start;              /* the current response starts at out[resp_start] */
    size_t parsed;                  /* out[0 .. parsed) went through the parser */
    size_t ws_off;                  /* after a 101: WebSocket frames from here */
    bool upgraded, bad, msg_done, head_seen;
    int status;
    size_t head_len;
    char* body;
    size_t body_len, body_cap;
    unsigned heads;                 /* bit k: the k-th outstanding request is a HEAD */
    int nheads;                     /* outstanding requests sent with http_test_send_request */
    uint64_t sig;                   /* state when a resume last changed nothing */
    uint32_t mask_seed;
};

struct http_test {
    struct reactor r;
    http_test_conn* conns;
    http_test_conn* own;            /* http_test_request's connection */
    llhttp_settings_t rps;          /* response parser callbacks */
};

static bool tb_put(char** buf, size_t* len, size_t* cap, const void* p, size_t n) {
    if (*len + n > *cap) {
        size_t nc = *cap ? *cap : 4096;
        while (nc < *len + n) nc *= 2;
        char* b = realloc(*buf, nc);
        if (!b) return false;
        *buf = b;
        *cap = nc;
    }
    if (n) memcpy(*buf + *len, p, n);
    *len += n;
    return true;
}

/* ---- The transport (called from fill, flush and the connection's end) ---- */

static int mem_fill(struct conn* c) {
    http_test_conn* m = c->mem;
    size_t avail = m->in_len - m->in_off;
    if (!avail) return m->in_eof ? -1 : 0;
    size_t room = (size_t)(c->in_cap - c->in_len), n = avail < room ? avail : room;
    memcpy(c->in + c->in_len, m->in + m->in_off, n);
    m->in_off += n;
    if (m->in_off == m->in_len) m->in_off = m->in_len = 0;
    c->in_len += (int)n;
    c->rx_total += n;
    c->last_rx = c->r->now;
    if (c->in_len == c->in_cap && c->in == c->in_small) in_grow(c);
    return (int)n;
}

static void mem_write(struct conn* c, const void* p, size_t n) {
    http_test_conn* m = c->mem;
    if (m->in_eof && m->closed) return;
    if (!tb_put(&m->out, &m->out_len, &m->out_cap, p, n)) abort();   /* (a test: no recovery) */
    c->tx_total += n;
    c->last_tx = c->r->now;
}

/* Memory is always writable: everything queued goes out at once. */
static int mem_flush(struct conn* c) {
    http_ctx* x = c->x;
    close_chunk(x);
    if (x->out_len > x->out_peak) x->out_peak = x->out_len;
    size_t a = (size_t)(x->out_len - x->out_off), b = x->ext_len - x->ext_off;
    if (a + b && c->mem->closed) return -1;             /* the client went away */
    if (a) mem_write(c, x->out + x->out_off, a);
    if (b) mem_write(c, x->ext + x->ext_off, b);
    if (a + b) c->progress = true;
    x->out_off = x->out_len = 0;
    if (x->ext) {
        free(x->ext);
        x->ext = NULL;
        x->ext_len = x->ext_off = 0;
    }
    return 1;
}

static void mem_shutdown(struct conn* c) { c->mem->out_eof = true; }

static void mem_closed(struct conn* c) {
    http_test_conn* m = c->mem;
    m->out_eof = true;
    m->reset = c->reset;
    m->c = NULL;
    c->mem = NULL;
}

/* ---- Driving the connections ---- */

static void test_clock(struct reactor* r, int64_t ms) {
    r->now = ms;
    r->now_ns = ms * 1000000;
#ifdef HAVE_TSC
    r->tsc_anchor = __rdtsc();
#endif
}

/* What epoll would report for the connection now. */
static uint32_t test_events(const http_test_conn* m) {
    const struct conn* c = m->c;
    uint32_t ev = 0;
    if (c->interest & (EPOLLIN | EPOLLRDHUP)) {
        if (m->in_off < m->in_len && (c->interest & EPOLLIN)) ev |= EPOLLIN;
        if (m->in_eof && m->in_off == m->in_len) ev |= EPOLLIN | EPOLLRDHUP;
    }
    if (c->interest & EPOLLOUT) ev |= EPOLLOUT;
    return ev;
}

static uint64_t test_sig(const http_test_conn* m, uint32_t ev) {
    const struct conn* c = m->c;
    return ((uint64_t)m->in_off * 1000003 + m->in_len) * 1000003 + m->out_len
           + ((uint64_t)c->interest << 40) + ((uint64_t)ev << 20) + (uint64_t)(c->in_len - c->in_off);
}

/* Resume connections until none has anything to do. */
static void test_run(http_test* t) {
    struct reactor* r = &t->r;
    tls_reactor = r;
    for (long budget = 1000000;;) {
        bool ran = false;
        for (int round = 0; round < 4 && ps_drain(r) > 0; ++round) ran = true;
        for (http_test_conn* m = t->conns; m; m = m->next) {
            if (!m->c) continue;
            uint32_t ev = test_events(m);
            if (!ev) continue;
            uint64_t before = test_sig(m, ev);
            if (before == m->sig) continue;             /* the same again would change nothing */
            m->c->ready |= ev;
            resume(m->c);
            if (m->c && test_sig(m, ev) == before) m->sig = before;
            else if (m->c) m->sig = 0;
            ran = true;
            if (--budget == 0) {
                fprintf(stderr, "http_test: connections keep running without waiting\n");
                abort();
            }
        }
        bury_dead(r);
        if (!ran) break;
    }
    log_tick(r);
}

/* Fire what is due at r->now: handler timers, then deadlines (as reactor_run does). */
static void test_fire(http_test* t) {
    struct reactor* r = &t->r;
    while (r->nheap && r->heap[0]->wake_at <= r->now) {
        struct conn* c = r->heap[0];
        heap_remove(r, c);
        c->woken = true;
        resume(c);
    }
    for (dlink* L = first_list(r); L; L = next_list(r, L))
        while (!dlink_empty(L) && conn_of(L->next)->deadline <= r->now) {
            struct conn* c = conn_of(L->next);
            if (conn_still_wanted(r, c)) {
                arm_deadline(c);
                if (c->x && (c->x->ws_ping_due || c->x->sse_keepalive_due)) {
                    c->woken = true;
                    resume(c);
                }
                continue;
            }
            c->timed_out = true;
            resume(c);
        }
    bury_dead(r);
    test_run(t);
}

void http_test_advance(http_test* t, int64_t ms) {
    struct reactor* r = &t->r;
    int64_t target = r->now + (ms > 0 ? ms : 0);
    for (;;) {
        int64_t next = target;
        for (dlink* L = first_list(r); L; L = next_list(r, L))
            if (!dlink_empty(L) && conn_of(L->next)->deadline < next) next = conn_of(L->next)->deadline;
        if (r->nheap && r->heap[0]->wake_at < next) next = r->heap[0]->wake_at;
        if (next < r->now) next = r->now;
        test_clock(r, next);
        test_fire(t);
        if (next >= target) break;
    }
}

int64_t http_test_now(const http_test* t) { return t->r.now; }

/* ---- Responses ---- */

static http_test_conn* tc_of(llhttp_t* p) { return p->data; }

static int tr_begin(llhttp_t* p) {
    http_test_conn* m = tc_of(p);
    m->body_len = 0;
    m->head_seen = m->msg_done = false;
    m->status = 0;
    return 0;
}
static int tr_headers(llhttp_t* p) {
    http_test_conn* m = tc_of(p);
    m->status = p->status_code;
    m->head_seen = true;
    m->head_len = 0;
    for (size_t i = m->resp_start; i + 3 < m->out_len; ++i)
        if (memcmp(m->out + i, "\r\n\r\n", 4) == 0) { m->head_len = i + 4 - m->resp_start; break; }
    bool head = m->nheads > 0 && (m->heads & 1);
    return head || p->status_code == 204 || p->status_code == 304 ? 1 : 0;   /* 1: no body */
}
static int tr_body(llhttp_t* p, const char* at, size_t n) {
    http_test_conn* m = tc_of(p);
    return tb_put(&m->body, &m->body_len, &m->body_cap, at, n) ? 0 : -1;
}
static int tr_done(llhttp_t* p) {
    tc_of(p)->msg_done = true;
    return HPE_PAUSED;                              /* stop at the message's end */
}

/* Feed what arrived to the response parser, up to the end of the next message. */
static void tr_parse(http_test_conn* m) {
    if (m->upgraded || m->bad || m->msg_done) return;
    if (m->parsed < m->out_len) {
        const char* p = m->out + m->parsed;
        llhttp_errno_t e = llhttp_execute(&m->rp, p, m->out_len - m->parsed);
        if (e == HPE_OK) {
            m->parsed = m->out_len;
        } else if (e == HPE_PAUSED || e == HPE_PAUSED_UPGRADE) {
            m->parsed = (size_t)(llhttp_get_error_pos(&m->rp) - m->out);
            if (e == HPE_PAUSED_UPGRADE || (m->rp.upgrade && m->status == 101)) {
                m->upgraded = true;                 /* WebSocket frames from here */
                m->ws_off = m->parsed;
            } else {
                llhttp_resume(&m->rp);
            }
        } else {
            m->bad = true;
        }
    }
    if (!m->msg_done && m->out_eof && m->head_seen && llhttp_finish(&m->rp) == HPE_OK) {
        /* a body that ends with the connection */
    }
}

static void tr_fill(const http_test_conn* m, http_test_response* res) {
    *res = (http_test_response){0};
    if (!m->head_seen) return;
    res->status = m->status;
    res->head = (http_str){m->out + m->resp_start, m->head_len};
    res->body = (http_str){m->body ? m->body : "", m->body_len};
}

/* Drop what the test is done with: responses before the current one. */
static void tc_compact(http_test_conn* m) {
    size_t cut = m->upgraded ? m->ws_off : m->resp_start;
    if (!cut) return;
    memmove(m->out, m->out + cut, m->out_len - cut);
    m->out_len -= cut;
    if (m->upgraded) {
        m->parsed = m->resp_start = m->ws_off = 0;
    } else {
        m->parsed -= cut;
        m->resp_start = 0;
    }
}

int http_test_next(http_test_conn* tc, http_test_response* res) {
    http_test_response none;
    if (!res) res = &none;
    for (;;) {
        if (tc->msg_done) {                         /* the last one was handed out: next */
            tc->msg_done = false;
            tc->head_seen = false;
            tc->resp_start = tc->parsed;
        }
        tc_compact(tc);
        test_run(tc->t);
        tr_parse(tc);
        if (tc->msg_done) {
            tr_fill(tc, res);
            if (tc->status >= 100 && tc->status < 200 && tc->status != 101) continue;   /* 100 Continue */
            if (tc->nheads > 0) { tc->heads >>= 1; --tc->nheads; }
            return 1;
        }
        tr_fill(tc, res);
        return tc->closed || tc->out_eof ? -1 : 0;
    }
}

http_str http_test_received(http_test_conn* tc) {
    test_run(tc->t);
    size_t from = tc->upgraded ? tc->ws_off : tc->resp_start;
    if (!tc->out) return (http_str){"", 0};             /* (nothing arrived yet) */
    return (http_str){tc->out + from, tc->out_len - from};
}

http_str http_test_header(const http_test_response* res, const char* name) {
    size_t n = strlen(name);
    const char* p = res->head.ptr;
    const char* end = p ? p + res->head.len : NULL;
    if (!p) return (http_str){NULL, 0};
    while (p < end && *p != '\n') ++p;              /* past the status line */
    while (++p < end) {
        const char* eol = p;
        while (eol < end && *eol != '\r' && *eol != '\n') ++eol;
        if ((size_t)(eol - p) > n && p[n] == ':' && strncasecmp(p, name, n) == 0) {
            const char* v = p + n + 1;
            while (v < eol && (*v == ' ' || *v == '\t')) ++v;
            const char* ve = eol;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) --ve;
            return (http_str){v, (size_t)(ve - v)};
        }
        p = eol;
        if (p < end && *p == '\r') ++p;
    }
    return (http_str){NULL, 0};
}

/* ---- Connections ---- */

http_test_conn* http_test_connect(http_test* t, const char* client_ip) {
    struct reactor* r = &t->r;
    http_test_conn* m = calloc(1, sizeof *m);
    if (!m) return NULL;
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof ss);
    const char* ip = client_ip ? client_ip : "127.0.0.1";
    if (strchr(ip, ':')) {
        struct sockaddr_in6* s6 = (struct sockaddr_in6*)&ss;
        s6->sin6_family = AF_INET6;
        if (inet_pton(AF_INET6, ip, &s6->sin6_addr) != 1) { free(m); return NULL; }
    } else {
        struct sockaddr_in* s4 = (struct sockaddr_in*)&ss;
        s4->sin_family = AF_INET;
        if (inet_pton(AF_INET, ip, &s4->sin_addr) != 1) { free(m); return NULL; }
    }
    struct conn* c = conn_new(r, BAD_SOCK, (const struct sockaddr*)&ss);
    if (!c) { free(m); return NULL; }
    c->mem = m;
    m->c = c;
    m->t = t;
    m->mask_seed = 0x9E3779B9u;
    llhttp_init(&m->rp, HTTP_RESPONSE, &t->rps);
    m->rp.data = m;
    m->next = t->conns;
    t->conns = m;
    if (!conn_admit(r, c)) {                        /* max_connections_per_ip */
        m->reset = m->closed = true;
        m->c = NULL;
        free(c);
        return m;
    }
    c->id = ++r->conn_seq;
    MADD(r->accepted, 1);
    atomic_fetch_add_explicit(&r->active, 1, memory_order_relaxed);
    resume(c);                                      /* runs until it waits for the request */
    bury_dead(r);
    return m;
}

void http_test_send(http_test_conn* tc, const void* data, size_t len) {
    if (tc->in_eof) return;
    if (!tb_put(&tc->in, &tc->in_len, &tc->in_cap, data, len)) abort();
    test_run(tc->t);
}

void http_test_send_request(http_test_conn* tc, const char* method, const char* target,
                            const char* headers, const void* body, size_t len) {
    char head[8192];
    const char* h = headers ? headers : "";
    bool has_host = false, has_len = false;
    for (const char* p = h; *p; ) {                 /* which headers the caller gave */
        if (strncasecmp(p, "host:", 5) == 0) has_host = true;
        if (strncasecmp(p, "content-length:", 15) == 0 || strncasecmp(p, "transfer-encoding:", 18) == 0)
            has_len = true;
        const char* nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    int n = snprintf(head, sizeof head, "%s %s HTTP/1.1\r\n%s%s", method, target,
                     has_host ? "" : "Host: test\r\n", h);
    if (n < 0 || (size_t)n >= sizeof head - 40) { fprintf(stderr, "http_test: request head too long\n"); abort(); }
    if (body && !has_len) n += snprintf(head + n, sizeof head - (size_t)n, "Content-Length: %zu\r\n", len);
    n += snprintf(head + n, sizeof head - (size_t)n, "\r\n");
    if (tc->nheads < 32) {
        if (strcmp(method, "HEAD") == 0) tc->heads |= 1u << tc->nheads;
        ++tc->nheads;
    }
    if (!tb_put(&tc->in, &tc->in_len, &tc->in_cap, head, (size_t)n)) abort();
    if (body && len && !tb_put(&tc->in, &tc->in_len, &tc->in_cap, body, len)) abort();
    test_run(tc->t);
}

int http_test_request(http_test* t, const char* method, const char* target, const char* headers,
                      const void* body, size_t len, http_test_response* res) {
    if (!t->own || t->own->out_eof || t->own->closed) t->own = http_test_connect(t, NULL);
    if (!t->own) return -1;
    http_test_send_request(t->own, method, target, headers, body, len);
    http_test_response tmp;
    if (!res) res = &tmp;
    int rc = http_test_next(t->own, res);
    return rc == 1 ? res->status : rc;
}

void http_test_shutdown(http_test_conn* tc) {
    tc->in_eof = true;
    test_run(tc->t);
}

void http_test_close(http_test_conn* tc) {
    tc->in_eof = tc->closed = true;
    if (tc->c) {
        tc->c->ready |= EPOLLIN | EPOLLRDHUP | EPOLLHUP;
        resume(tc->c);
        if (tc->c) {                                /* still waiting on something else: stop it */
            cco_stop(tc->c);
            resume(tc->c);
        }
        bury_dead(&tc->t->r);
    }
    test_run(tc->t);
}

bool http_test_closed(http_test_conn* tc) {
    test_run(tc->t);
    return tc->out_eof;
}

/* ---- WebSocket ---- */

void http_test_ws_send(http_test_conn* tc, int opcode, const void* data, size_t len) {
    uint8_t h[14];
    size_t hn = 0;
    h[hn++] = (uint8_t)(0x80 | (opcode & 15));
    if (len < 126) h[hn++] = (uint8_t)(0x80 | len);
    else if (len <= 0xFFFF) { h[hn++] = 0x80 | 126; h[hn++] = (uint8_t)(len >> 8); h[hn++] = (uint8_t)len; }
    else { h[hn++] = 0x80 | 127; for (int s = 56; s >= 0; s -= 8) h[hn++] = (uint8_t)((uint64_t)len >> s); }
    tc->mask_seed = tc->mask_seed * 1664525u + 1013904223u;
    uint8_t mask[4];
    memcpy(mask, &tc->mask_seed, 4);
    memcpy(h + hn, mask, 4);
    hn += 4;
    if (!tb_put(&tc->in, &tc->in_len, &tc->in_cap, h, hn)) abort();
    size_t at = tc->in_len;
    if (len && !tb_put(&tc->in, &tc->in_len, &tc->in_cap, data, len)) abort();
    for (size_t i = 0; i < len; ++i) tc->in[at + i] ^= (char)mask[i & 3];
    test_run(tc->t);
}

int http_test_ws_recv(http_test_conn* tc, ws_message* msg) {
    test_run(tc->t);
    if (!tc->upgraded) { tr_parse(tc); if (!tc->upgraded) return tc->out_eof ? -1 : 0; }
    tc_compact(tc);
    const uint8_t* p = (const uint8_t*)tc->out + tc->ws_off;
    size_t avail = tc->out_len - tc->ws_off;
    if (avail >= 2) {
        uint64_t len = p[1] & 127;
        size_t hn = 2;
        if (len == 126) { hn = 4; if (avail >= 4) len = (uint64_t)p[2] << 8 | p[3]; }
        else if (len == 127) { hn = 10; if (avail >= 10) { len = 0; for (int i = 2; i < 10; ++i) len = len << 8 | p[i]; } }
        if (avail >= hn && avail - hn >= len) {
            *msg = (ws_message){p[0] & 15, (const char*)p + hn, (size_t)len};
            tc->ws_off += hn + (size_t)len;
            return 1;
        }
    }
    return tc->out_eof ? -1 : 0;
}

/* ---- The test application ---- */

static http_test* g_test;
static int app_setup(const http_server_config* cfg, const http_route* routes);   /* src/main.c */

http_test* http_test_start(const http_server_config* cfg, const http_route* routes) {
    if (g_reactors) { fprintf(stderr, "http_test_start: a server or a test is already running\n"); return NULL; }
    http_server_config set;
    if (cfg) set = *cfg;
    else http_config_init(&set);
    set.blocking_threads = 0;                       /* jobs run inline */
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    if (app_setup(&set, routes) != 0) return NULL;
    http_test* t = calloc(1, sizeof *t);
    if (!t) return NULL;
    struct reactor* r = &t->r;
    r->lfd = r->wakefd = r->inboxfd = r->psfd = r->jobfd = BAD_SOCK;
    r->ep = BAD_POLL;
    r->log_due = INT64_MAX;
    dlink_init(&r->live);
    dlink_init(&r->live_head);
    pthread_mutex_init(&r->inbox_lock, NULL);
    pthread_mutex_init(&r->wq_lock, NULL);
    pthread_mutex_init(&r->jq_lock, NULL);
    test_clock(r, now_ms());
    if (!g_cfg.max_connections) g_cfg.max_connections = 65536;
    r->conn_share = g_cfg.max_connections;
    g_reactors = r;
    g_nreactors = 1;
    llhttp_settings_init(&t->rps);
    t->rps.on_message_begin = tr_begin;
    t->rps.on_headers_complete = tr_headers;
    t->rps.on_body = tr_body;
    t->rps.on_message_complete = tr_done;
    if ((ipt_needed(routes) && !ipt_init()) || !metrics_init(routes) || !log_start()) {
        fprintf(stderr, "http_test_start: out of memory\n");
        http_test_stop(t);
        return NULL;
    }
    tls_reactor = r;
    atomic_store(&g_ready, true);
    g_test = t;
    return t;
}

void http_test_stop(http_test* t) {
    if (!t) return;
    struct reactor* r = &t->r;
    tls_reactor = r;
    stop_all(r);
    bury_dead(r);
    atomic_store(&g_ready, false);
    log_stop();
    for (http_test_conn* m = t->conns; m; ) {
        http_test_conn* next = m->next;
        free(m->in);
        free(m->out);
        free(m->body);
        free(m);
        m = next;
    }
    conn_cache_free(r);
    while (r->nctx_cache) {
        http_ctx* x = r->ctx_cache[--r->nctx_cache];
        free(x->out);
        free(x);
    }
    free(r->heap);
    for (int k = 0; k < r->nwq; ++k) ps_sub_unref(r->wq[k]);
    free(r->wq);
    free(r->wq_spare);
    pthread_mutex_destroy(&r->inbox_lock);
    pthread_mutex_destroy(&r->wq_lock);
    pthread_mutex_destroy(&r->jq_lock);
    metrics_free();
    ipt_free();
    g_reactors = NULL;
    g_nreactors = 0;
    tls_reactor = NULL;
    g_test = NULL;
    free(t);
}
