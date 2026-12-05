/*
 * src/metrics.c - metrics (Prometheus text), the end of every request
 * (metrics, access log, `after` hooks), and the admin listener
 * (/metrics, /healthz, /readyz).
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
/* ======================================================================== */
/* Metrics                                                                  */
/* ======================================================================== */
/*
 * Counters live in each reactor and are written only by it (relaxed stores,
 * like IOSTAT), so counting costs a few instructions and no lock; they are
 * added up when /metrics is read. Request durations go into per-route
 * histograms with fixed buckets (50 us, doubling, up to ~13 s).
 */

/* Every leaf route, numbered 1..n for the per-route stats (0: no route). */
static const http_route** g_mroutes;
static char** g_mroute_names;          /* "GET /api/v2/ping" */
static int g_nmroutes;
static const http_route** g_mhash;     /* route pointer -> its slot, open addressing */
static int* g_mhash_idx;
static unsigned g_mhash_mask;


static unsigned mhash(const http_route* rt) {
    uint64_t h = (uint64_t)(uintptr_t)rt * 0x9E3779B97F4A7C15u;
    return (unsigned)(h >> 32);
}

static int route_index(const http_route* rt) {
    if (!rt || !g_mhash) return 0;
    for (unsigned i = mhash(rt) & g_mhash_mask;; i = (i + 1) & g_mhash_mask) {
        if (g_mhash[i] == rt) return g_mhash_idx[i];
        if (!g_mhash[i]) return 0;
    }
}

static void mroutes_walk(const http_route* table, const char* prefix, bool count_only) {
    for (const http_route* rt = table; rt->pattern; ++rt) {
        char name[512];
        size_t pl = strlen(prefix), tl = strlen(rt->pattern);
        if (pl + tl + 16 > sizeof name) tl = sizeof name - pl - 16;
        if (rt->group) {
            memcpy(name, prefix, pl);
            memcpy(name + pl, rt->pattern, tl);
            name[pl + tl - (tl && rt->pattern[tl - 1] == '/')] = 0;      /* without its last '/' */
            mroutes_walk(rt->group, name, count_only);
            continue;
        }
        ++g_nmroutes;
        if (count_only) continue;
        snprintf(name, sizeof name, "%s %s%.*s", rt->method ? rt->method : "ANY", prefix, (int)tl, rt->pattern);
        g_mroutes[g_nmroutes] = rt;
        g_mroute_names[g_nmroutes] = strdup(name);
        unsigned i = mhash(rt) & g_mhash_mask;
        while (g_mhash[i]) i = (i + 1) & g_mhash_mask;
        g_mhash[i] = rt;
        g_mhash_idx[i] = g_nmroutes;
    }
}

/* Number the routes and allocate every reactor's stats (before they run). */
static bool metrics_init(const http_route* routes) {
    g_nmroutes = 0;
    mroutes_walk(routes, "", true);
    int n = g_nmroutes;
    unsigned size = 16;
    while (size < (unsigned)n * 2 + 2) size <<= 1;
    g_mhash_mask = size - 1;
    g_mroutes = calloc((size_t)n + 1, sizeof *g_mroutes);
    g_mroute_names = calloc((size_t)n + 1, sizeof *g_mroute_names);
    g_mhash = calloc(size, sizeof *g_mhash);
    g_mhash_idx = calloc(size, sizeof *g_mhash_idx);
    if (!g_mroutes || !g_mroute_names || !g_mhash || !g_mhash_idx) return false;
    g_mroute_names[0] = strdup("(none)");
    g_nmroutes = 0;
    mroutes_walk(routes, "", false);
    for (int i = 0; i < g_nreactors; ++i)
        if (!(g_reactors[i].rstats = calloc((size_t)g_nmroutes + 1, sizeof *g_reactors[i].rstats))) return false;
    return true;
}

static void metrics_free(void) {
    for (int i = 0; i <= g_nmroutes && g_mroute_names; ++i) free(g_mroute_names[i]);
    free(g_mroute_names); free(g_mroutes); free(g_mhash); free(g_mhash_idx);
    g_mroute_names = NULL; g_mroutes = NULL; g_mhash = NULL; g_mhash_idx = NULL;
    for (int i = 0; i < g_nreactors; ++i) { free(g_reactors[i].rstats); g_reactors[i].rstats = NULL; }
}




/* Now, in ns, for a request's duration: the reactor's poll time plus the TSC
   ticks since then (a few instructions), or the clock without a TSC. */
static inline int64_t req_clock_ns(struct reactor* r) {
#ifdef HAVE_TSC
    if (g_ns_per_tick > 0) return r->now_ns + (int64_t)((double)(__rdtsc() - r->tsc_anchor) * g_ns_per_tick);
#endif
    (void)r;
    return now_ns();
}

/* The request is over (it had a head): metrics, access log, `after` hooks.
   Exactly once; outcome OUT_NORMAL means it completed normally. */
static void request_done(struct conn* c, http_ctx* x, int outcome) {
    if (!x || !x->hooks_begun || x->after_done) return;
    x->after_done = true;
    int status = x->status;
    if (outcome == OUT_NORMAL) outcome = status && status < 400 ? OUT_OK : OUT_REJECTED;
    struct reactor* r = c->r;
    int64_t dur_us = (req_clock_ns(r) - x->start_ns) / 1000;
    if (dur_us < 0) dur_us = 0;
#ifndef CERVEUR_NO_METRICS             /* (a build to measure what metrics cost) */
    MADD(r->outcomes[outcome], 1);
    MADD(r->bytes_in, c->rx_total - x->rx_start);
    MADD(r->bytes_out, c->tx_total - x->tx_start);
    if (x->route != r->last_route) {           /* (usually the same as the last request's) */
        r->last_route = x->route;
        r->last_route_idx = x->route ? route_index(x->route) : 0;
    }
    struct route_stats* s = &r->rstats[r->last_route_idx];
    unsigned cls = (unsigned)status / 100;
    MADD(s->code[cls <= 5 ? cls : 0], 1);
    MADD(s->hist[hist_bucket(dur_us)], 1);
    MADD(s->sum_us, (uint64_t)dur_us);
#endif
    if (log_on(LOG_ACCESS)) log_access(c, x, outcome, dur_us);
    if (outcome > OUT_REJECTED && HTTP_LOG_DEBUG <= g_cfg.log_level)
        log_event(r, HTTP_LOG_DEBUG, outcome_names[outcome], "request ended early (%s) after %lld ms: %.*s %.*s",
                  outcome_names[outcome], (long long)(dur_us / 1000), (int)x->method.len,
                  x->method.ptr ? x->method.ptr : "", (int)x->path.len, x->path.ptr ? x->path.ptr : "");
    if (x->nhooks) hooks_after(c, x, outcome_names[outcome], dur_us);
}

/* ---- Prometheus text ---- */

typedef struct { char* p; size_t n, cap; } mout;
static void mo_printf(mout* o, const char* fmt, ...) HTTP_PRINTF(2, 3);
static void mo_printf(mout* o, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[1024];
    int k = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (k < 0) return;
    if ((size_t)k >= sizeof tmp) k = sizeof tmp - 1;
    if (o->n < o->cap) memcpy(o->p + o->n, tmp, (size_t)k <= o->cap - o->n ? (size_t)k : o->cap - o->n);
    o->n += (size_t)k;
}
/* A label value, escaped (backslash, quote, newline). */
static const char* mo_label(const char* s, char* buf, size_t cap) {
    size_t j = 0;
    for (; *s && j + 3 < cap; ++s) {
        if (*s == '\\' || *s == '"') { buf[j++] = '\\'; buf[j++] = *s; }
        else if (*s == '\n') { buf[j++] = '\\'; buf[j++] = 'n'; }
        else buf[j++] = *s;
    }
    buf[j] = 0;
    return buf;
}

#define SUM_R(field) ({ uint64_t _s = 0; for (int _i = 0; _i < g_nreactors; ++_i) { \
                        _s += atomic_load_explicit(&g_reactors[_i].field, memory_order_relaxed); } _s; })

size_t http_metrics_write(char* buf, size_t cap) {
    mout o = {buf, 0, cap};
    if (!g_reactors) return 0;
    mo_printf(&o, "# HELP cerveur_requests_total Requests, by route and status class.\n"
                  "# TYPE cerveur_requests_total counter\n");
    static const char* const cls[] = {"other", "1xx", "2xx", "3xx", "4xx", "5xx"};
    char lb[600];
    for (int ri = 0; ri <= g_nmroutes; ++ri)
        for (int k = 0; k < 6; ++k) {
            uint64_t v = 0;
            for (int i = 0; i < g_nreactors; ++i)
                if (g_reactors[i].rstats) v += atomic_load_explicit(&g_reactors[i].rstats[ri].code[k], memory_order_relaxed);
            if (v) mo_printf(&o, "cerveur_requests_total{route=\"%s\",code=\"%s\"} %llu\n",
                             mo_label(g_mroute_names[ri], lb, sizeof lb), cls[k], (unsigned long long)v);
        }
    mo_printf(&o, "# HELP cerveur_request_duration_seconds Time from a request's first byte to its end.\n"
                  "# TYPE cerveur_request_duration_seconds histogram\n");
    for (int ri = 0; ri <= g_nmroutes; ++ri) {
        uint64_t h[HIST_N] = {0}, sum = 0, count = 0;
        for (int i = 0; i < g_nreactors; ++i) {
            if (!g_reactors[i].rstats) continue;
            struct route_stats* s = &g_reactors[i].rstats[ri];
            for (int b = 0; b < HIST_N; ++b) h[b] += atomic_load_explicit(&s->hist[b], memory_order_relaxed);
            sum += atomic_load_explicit(&s->sum_us, memory_order_relaxed);
        }
        for (int b = 0; b < HIST_N; ++b) count += h[b];
        if (!count) continue;
        mo_label(g_mroute_names[ri], lb, sizeof lb);
        uint64_t cum = 0;
        for (int b = 0; b < HIST_N; ++b) {
            cum += h[b];
            if (b == HIST_N - 1)
                mo_printf(&o, "cerveur_request_duration_seconds_bucket{route=\"%s\",le=\"+Inf\"} %llu\n", lb, (unsigned long long)cum);
            else
                mo_printf(&o, "cerveur_request_duration_seconds_bucket{route=\"%s\",le=\"%g\"} %llu\n", lb,
                          50e-6 * (double)(1ull << b), (unsigned long long)cum);
        }
        mo_printf(&o, "cerveur_request_duration_seconds_sum{route=\"%s\"} %.6f\n", lb, (double)sum / 1e6);
        mo_printf(&o, "cerveur_request_duration_seconds_count{route=\"%s\"} %llu\n", lb, (unsigned long long)count);
    }
    mo_printf(&o, "# HELP cerveur_request_outcomes_total How requests ended.\n# TYPE cerveur_request_outcomes_total counter\n");
    for (int k = 0; k < NOUTCOMES; ++k)
        mo_printf(&o, "cerveur_request_outcomes_total{outcome=\"%s\"} %llu\n", outcome_names[k],
                  (unsigned long long)SUM_R(outcomes[k]));
    mo_printf(&o, "# TYPE cerveur_limit_events_total counter\n");
    for (int k = 0; k < LIM_N; ++k)
        mo_printf(&o, "cerveur_limit_events_total{event=\"%s\"} %llu\n", lim_names[k], (unsigned long long)SUM_R(lim[k]));
    uint64_t requests = SUM_R(requests), finished = 0;
    for (int k = 0; k < NOUTCOMES; ++k) finished += SUM_R(outcomes[k]);
    mo_printf(&o, "# TYPE cerveur_received_bytes_total counter\ncerveur_received_bytes_total %llu\n"
                  "# TYPE cerveur_sent_bytes_total counter\ncerveur_sent_bytes_total %llu\n"
                  "# TYPE cerveur_connections_open gauge\ncerveur_connections_open %llu\n"
                  "# TYPE cerveur_connections_accepted_total counter\ncerveur_connections_accepted_total %llu\n"
                  "# TYPE cerveur_requests_in_progress gauge\ncerveur_requests_in_progress %llu\n"
                  "# TYPE cerveur_migrations_total counter\ncerveur_migrations_total %llu\n"
                  "# TYPE cerveur_buffered_body_bytes gauge\ncerveur_buffered_body_bytes %llu\n",
              (unsigned long long)SUM_R(bytes_in), (unsigned long long)SUM_R(bytes_out),
              (unsigned long long)SUM_R(active), (unsigned long long)SUM_R(accepted),
              (unsigned long long)(requests > finished ? requests - finished : 0),
              (unsigned long long)SUM_R(migrated_out),
              (unsigned long long)atomic_load(&g_buffered_total));
    mo_printf(&o, "# TYPE cerveur_websocket_sessions_total counter\ncerveur_websocket_sessions_total %llu\n"
                  "# TYPE cerveur_websocket_messages_total counter\n"
                  "cerveur_websocket_messages_total{direction=\"in\"} %llu\n"
                  "cerveur_websocket_messages_total{direction=\"out\"} %llu\n"
                  "# TYPE cerveur_websocket_too_big_total counter\ncerveur_websocket_too_big_total %llu\n",
              (unsigned long long)SUM_R(ws_sessions), (unsigned long long)SUM_R(ws_in),
              (unsigned long long)SUM_R(ws_out), (unsigned long long)SUM_R(ws_too_big));
    mo_printf(&o, "# TYPE cerveur_pubsub_published_total counter\ncerveur_pubsub_published_total %llu\n"
                  "# TYPE cerveur_pubsub_delivered_total counter\ncerveur_pubsub_delivered_total %llu\n"
                  "# TYPE cerveur_pubsub_dropped_total counter\ncerveur_pubsub_dropped_total %llu\n"
                  "# TYPE cerveur_jobs_submitted_total counter\ncerveur_jobs_submitted_total %llu\n"
                  "# TYPE cerveur_jobs_running gauge\ncerveur_jobs_running %d\n"
                  "# TYPE cerveur_log_dropped_total counter\ncerveur_log_dropped_total %llu\n",
              (unsigned long long)atomic_load(&g_ps_published), (unsigned long long)atomic_load(&g_ps_delivered),
              (unsigned long long)atomic_load(&g_ps_dropped), (unsigned long long)atomic_load(&g_jobs_submitted),
              atomic_load(&g_pool.busy), (unsigned long long)atomic_load(&g_log.dropped));
    /* histograms that aren't per route */
    static const struct { const char* name; const char* help; size_t off; } hists[] = {
        {"cerveur_request_head_seconds", "From a request's first byte to its complete head.",
         offsetof(struct reactor, head_hist)},
        {"cerveur_job_queue_wait_seconds", "How long blocking jobs waited for a worker.",
         offsetof(struct reactor, job_wait_hist)},
    };
    for (size_t k = 0; k < sizeof hists / sizeof hists[0]; ++k) {
        uint64_t h[HIST_N] = {0}, cum = 0;
        for (int i = 0; i < g_nreactors; ++i) {
            const _Atomic uint64_t* a = (const _Atomic uint64_t*)((const char*)&g_reactors[i] + hists[k].off);
            for (int b = 0; b < HIST_N; ++b) h[b] += atomic_load_explicit(&a[b], memory_order_relaxed);
        }
        mo_printf(&o, "# HELP %s %s\n# TYPE %s histogram\n", hists[k].name, hists[k].help, hists[k].name);
        for (int b = 0; b < HIST_N; ++b) {
            cum += h[b];
            if (b == HIST_N - 1) mo_printf(&o, "%s_bucket{le=\"+Inf\"} %llu\n", hists[k].name, (unsigned long long)cum);
            else mo_printf(&o, "%s_bucket{le=\"%g\"} %llu\n", hists[k].name, 50e-6 * (double)(1ull << b),
                           (unsigned long long)cum);
        }
        mo_printf(&o, "%s_count %llu\n", hists[k].name, (unsigned long long)cum);
    }
    mo_printf(&o, "# TYPE cerveur_connections_closed_total counter\ncerveur_connections_closed_total %llu\n"
                  "# TYPE cerveur_jobs_finished_total counter\ncerveur_jobs_finished_total %llu\n"
                  "# TYPE cerveur_jobs_queued gauge\ncerveur_jobs_queued %d\n"
                  "# TYPE cerveur_pubsub_topics gauge\ncerveur_pubsub_topics %lld\n"
                  "# TYPE cerveur_pubsub_subscriptions gauge\ncerveur_pubsub_subscriptions %lld\n",
              (unsigned long long)SUM_R(closed), (unsigned long long)SUM_R(jobs_finished),
              atomic_load(&g_pool.queued_now), (long long)atomic_load(&g_ps_topics),
              (long long)atomic_load(&g_ps_subscriptions));
    mo_printf(&o, "# TYPE cerveur_reactor_load_ratio gauge\n");
    for (int i = 0; i < g_nreactors; ++i)
        mo_printf(&o, "cerveur_reactor_load_ratio{reactor=\"%d\"} %.3f\n", i,
                  atomic_load_explicit(&g_reactors[i].load_pm, memory_order_relaxed) / 1000.0);
    mo_printf(&o, "# TYPE cerveur_reactor_connections gauge\n");
    for (int i = 0; i < g_nreactors; ++i)
        mo_printf(&o, "cerveur_reactor_connections{reactor=\"%d\"} %d\n", i,
                  atomic_load_explicit(&g_reactors[i].active, memory_order_relaxed));
    mo_printf(&o, "# TYPE cerveur_ready gauge\ncerveur_ready %d\n", atomic_load(&g_ready) ? 1 : 0);
    if (o.n < cap) buf[o.n] = 0;
    return o.n;
}

/* ======================================================================== */
/* Admin listener: /metrics, /healthz, /readyz                              */
/* ======================================================================== */
/*
 * A separate, plain blocking listener on its own thread (off by default):
 * metrics are never reachable through the public port by accident, and
 * scrapes don't touch the reactors. One connection at a time, short
 * timeouts, small requests only.
 */
static struct { sock_t fd; pthread_t thread; _Atomic bool stopping; bool started; } g_admin = {.fd = BAD_SOCK};

static bool admin_parse(const char* spec, struct sockaddr_storage* ss, socklen_t* len) {
    char host[128];
    const char* colon = strrchr(spec, ':');
    if (!colon || colon == spec || (size_t)(colon - spec) >= sizeof host) return false;
    memcpy(host, spec, (size_t)(colon - spec));
    host[colon - spec] = 0;
    char* h = host;
    if (h[0] == '[') {                          /* [v6]:port */
        size_t hl = strlen(h);
        if (hl < 3 || h[hl - 1] != ']') return false;
        h[hl - 1] = 0;
        ++h;
    }
    char* end;
    long port = strtol(colon + 1, &end, 10);
    if (*end || port < 1 || port > 65535) return false;
    memset(ss, 0, sizeof *ss);
    struct sockaddr_in* a4 = (struct sockaddr_in*)ss;
    struct sockaddr_in6* a6 = (struct sockaddr_in6*)ss;
    if (inet_pton(AF_INET, h, &a4->sin_addr) == 1) {
        a4->sin_family = AF_INET; a4->sin_port = htons((uint16_t)port); *len = sizeof *a4;
    } else if (inet_pton(AF_INET6, h, &a6->sin6_addr) == 1) {
        a6->sin6_family = AF_INET6; a6->sin6_port = htons((uint16_t)port); *len = sizeof *a6;
    } else {
        return false;
    }
    return true;
}

static void admin_send(sock_t s, int status, const char* reason, const char* ctype, const char* body, size_t n) {
    char head[256];
    int k = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Connection: close\r\n\r\n", status, reason, ctype, n);
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;             /* a scraper that hangs up: no SIGPIPE */
#else
    const int flags = 0;
#endif
    send(s, head, k, flags);
    for (size_t off = 0; off < n; ) {
        int w = (int)send(s, body + off, (int)(n - off > 65536 ? 65536 : n - off), flags);
        if (w <= 0) break;
        off += (size_t)w;
    }
}

static void admin_serve(sock_t s) {
#ifdef _WIN32
    DWORD tmo = 2000;
#else
    struct timeval tmo = {2, 0};
#endif
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof tmo);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tmo, sizeof tmo);
    char req[4096];
    size_t n = 0;
    while (n < sizeof req - 1) {
        int k = (int)recv(s, req + n, (int)(sizeof req - 1 - n), 0);
        if (k <= 0) return;
        n += (size_t)k;
        req[n] = 0;
        if (strstr(req, "\r\n\r\n")) break;
    }
    if (!strstr(req, "\r\n\r\n")) { admin_send(s, 431, "Request Header Fields Too Large", "text/plain", "", 0); return; }
    if (strncmp(req, "GET /metrics ", 13) == 0 || strncmp(req, "GET /metrics?", 13) == 0) {
        size_t cap = (size_t)64 * 1024;
        for (;;) {
            char* buf = malloc(cap);
            if (!buf) break;
            size_t len = http_metrics_write(buf, cap);
            if (len < cap) {
                admin_send(s, 200, "OK", "text/plain; version=0.0.4", buf, len);
                free(buf);
                return;
            }
            free(buf);
            cap = len + 4096;
        }
        admin_send(s, 500, "Internal Server Error", "text/plain", "", 0);
    } else if (strncmp(req, "GET /healthz ", 13) == 0) {
        admin_send(s, 200, "OK", "text/plain", "ok\n", 3);
    } else if (strncmp(req, "GET /readyz ", 12) == 0) {
        if (atomic_load(&g_ready)) admin_send(s, 200, "OK", "text/plain", "ready\n", 6);
        else admin_send(s, 503, "Service Unavailable", "text/plain", "not ready\n", 10);
    } else {
        admin_send(s, 404, "Not Found", "text/plain", "not found\n", 10);
    }
}

static void* admin_thread(void* arg) {
    (void)arg;
    while (!atomic_load(&g_admin.stopping)) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(g_admin.fd, &rd);
        struct timeval tv = {0, 200000};        /* look at `stopping` five times a second */
        if (select((int)g_admin.fd + 1, &rd, NULL, NULL, &tv) <= 0) continue;
        sock_t s = accept(g_admin.fd, NULL, NULL);
        if (s == BAD_SOCK) continue;
        admin_serve(s);
        sock_close(s);
    }
    return NULL;
}

static bool admin_start(void) {
    if (!g_cfg.admin) return true;
    struct sockaddr_storage ss;
    socklen_t len;
    if (!admin_parse(g_cfg.admin, &ss, &len)) { fprintf(stderr, "invalid --admin address: %s\n", g_cfg.admin); return false; }
    sock_t s = socket(ss.ss_family, SOCK_STREAM, 0);
    if (s == BAD_SOCK) return false;
    int one = 1;
#ifdef _WIN32
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&one, sizeof one);
#else
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
    if (bind(s, (struct sockaddr*)&ss, len) < 0 || listen(s, 16) < 0) {
        net_error("admin listener (--admin)");
        sock_close(s);
        return false;
    }
    g_admin.fd = s;
    if (pthread_create(&g_admin.thread, NULL, admin_thread, NULL) != 0) return false;
    g_admin.started = true;
    return true;
}

static void admin_stop(void) {
    if (!g_admin.started) return;
    atomic_store(&g_admin.stopping, true);
    pthread_join(g_admin.thread, NULL);
    sock_close(g_admin.fd);
    g_admin.fd = BAD_SOCK;
    g_admin.started = false;
}
