/*
 * src/runtime.c - core structures: reactors, connections, requests; deadlines, timer heap.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
/* ======================================================================== */
/* Runtime structures                                                       */
/* ======================================================================== */

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static int64_t now_ms(void) { return now_ns() / 1000000; }

/* A cheap clock for request durations (metrics, access log): on x86, the
   CPU's time-stamp counter, converted with a factor measured at startup
   (tsc_calibrate) and anchored to the monotonic clock every time a reactor
   polls (tsc_anchor), so it can't drift. Elsewhere, clock_gettime. */
#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#define HAVE_TSC 1
#endif
#ifdef HAVE_TSC
static double g_ns_per_tick;           /* 0: not calibrated: use now_ns() */
#endif
static void tsc_calibrate(void) {
#ifdef HAVE_TSC
    int64_t n0 = now_ns();
    uint64_t t0 = __rdtsc();
    while (now_ns() - n0 < 2000000) {}  /* 2 ms */
    int64_t n1 = now_ns();
    uint64_t t1 = __rdtsc();
    if (t1 > t0) g_ns_per_tick = (double)(n1 - n0) / (double)(t1 - t0);
#endif
}
static int64_t thread_cpu_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* Intrusive doubly-linked list. */
typedef struct dlink { struct dlink *prev, *next; } dlink;
static void dlink_init(dlink* n) { n->prev = n->next = n; }
static bool dlink_empty(const dlink* l) { return l->next == l; }
static void dlink_remove(dlink* n) {
    n->prev->next = n->next;
    n->next->prev = n->prev;
    dlink_init(n);
}
static void dlink_insert_after(dlink* pos, dlink* n) {
    n->prev = pos;
    n->next = pos->next;
    pos->next->prev = n;
    pos->next = n;
}
static void dlink_push_back(dlink* l, dlink* n) { dlink_insert_after(l->prev, n); }

struct conn;
struct ps_sub;
struct job;
struct ipt_stripe;
struct ipt_entry;

/* An IPv4 or IPv6 address (IPv4 stored as IPv4-mapped IPv6). */
typedef struct { uint8_t b[16]; } ipaddr;
typedef struct { ipaddr net; int bits; } cidr;

/* A connection's server-wide rate-limit entry, kept between its requests:
   the address it was for (raw and grouped), and where its entry is. Checked
   before use: the entry may have been given to another address meanwhile. */
struct rl_cache {
    ipaddr raw, key;
    struct ipt_stripe* st;
    struct ipt_entry* e;       /* NULL: look it up */
    uint32_t gen;              /* e->gen when it was ours (a new owner bumps it) */
    bool own;                  /* raw is the connection's own client address */
};

/* Settings (http_server_config). Defaults here, so code that runs without
   http_server_run (the fuzz targets) sees sane values; http_server_run
   replaces them with the checked configuration before any thread starts,
   and from then on they are only read. */
#define HTTP_CONFIG_DEFAULTS {                                              \
    .size = sizeof(http_server_config), .bind = "0.0.0.0", .port = 8080,    \
    .threads = 0, .blocking_threads = DEFAULT_POOL_THREADS,                 \
    .header_timeout_ms = TIMEOUT_MS, .idle_timeout_ms = TIMEOUT_MS,         \
    .keepalive_ms = DEFAULT_KEEPALIVE_MS, .body_limit = DEFAULT_BODY_LIMIT, \
    .ws_max_message = WS_MAX_MSG, .ws_ping_ms = WS_PING_MS,                 \
    .ws_pong_ms = WS_PONG_MS, .ws_stall_ms = WS_STALL_MS,                   \
    .sse_keepalive_ms = SSE_KEEPALIVE_MS, .linger_ms = LINGER_MS,           \
    .trust_proxy = NULL, .proxy_protocol = false,                           \
    .max_connections = 0, .max_connections_per_ip = 256, .ipv6_prefix = 64, \
    .max_requests_per_connection = 10000,                                   \
    .body_min_rate = 1024, .response_min_rate = 1024,                       \
    .min_rate_grace_ms = 10000, .body_timeout_ms = 60000,                   \
    .max_buffered_total = (size_t)256 << 20,                                \
    .rate_limit = 0, .rate_burst = 20,                                      \
    .access_log = NULL, .error_log = "stderr", .log_format = HTTP_LOG_JSON, \
    .log_level = HTTP_LOG_INFO, .access_log_sample = 1, .drain_ms = 0,    \
    .in_buffer_size = IN_CAP, .out_buffer_size = OUT_CAP,                   \
    .header_buffer_size = HDR_ARENA }
static http_server_config g_cfg = HTTP_CONFIG_DEFAULTS;
/* The buffer sizes (from g_cfg, set by app_setup; the defaults until then). */
static int g_in_cap = IN_CAP, g_out_cap = OUT_CAP, g_hdr_cap = HDR_ARENA;
static bool    g_after_hooks;              /* some route, group or the server has an `after` hook */
static bool    g_route_timeouts;           /* ... a route or group has a timeout_ms */
static cidr    g_trusted[MAX_TRUSTED];     /* parsed from g_cfg.trust_proxy */
static int     g_ntrusted;

/* I/O counters for benchmarking, compiled in with -DIO_STATS and shown by
   GET /stats: how many syscalls each request costs, and how many were wasted. */
enum {
    IO_RECV, IO_RECV_EMPTY,     /* recv() calls, and those that found nothing
                                   (Windows: WSARecv, and those that had to wait) */
    IO_SEND, IO_SEND_FULL,      /* send() calls, and those that found the socket full
                                   (Windows: WSASend, and those that had to wait) */
    IO_SEND_SHORT,              /* send() calls that took only part of what was offered */
    IO_MOD, IO_MOD_ADD,         /* interest changes, and those adding events */
    IO_WAIT, IO_EVENTS,         /* epoll_wait() calls, and connection events delivered */
    IO_ACCEPT, IO_ACCEPT_EMPTY, /* accept() calls, and those that found nothing */
    IO_NSTATS
};
#ifdef IO_STATS                 /* single writer, so no atomic read-modify-write */
static const char* const io_stat_names[IO_NSTATS] = {
    "recv", "recv_empty", "send", "send_full", "send_short", "mod", "mod_add",
    "wait", "events", "accept", "accept_empty",
};
#define IOSTAT(r, k, n) atomic_store_explicit(&(r)->io[k], \
            atomic_load_explicit(&(r)->io[k], memory_order_relaxed) + (n), memory_order_relaxed)
#else
#define IOSTAT(r, k, n) ((void)0)
#endif

/* What the limits refused or cut off, per reactor (always counted: these are
   rare events, and how an attack shows up). Single writer, like IOSTAT. */
enum {
    LIM_ACCEPT_FULL,            /* accepting paused: max_connections reached */
    LIM_ACCEPT_ERROR,           /* accepting paused: out of file descriptors / memory */
    LIM_PER_IP,                 /* connection refused: max_connections_per_ip */
    LIM_MAX_REQUESTS,           /* connection closed after max_requests_per_connection */
    LIM_SLOW_BODY,              /* 408: body below body_min_rate */
    LIM_BODY_TIMEOUT,           /* 408: body took longer than body_timeout_ms */
    LIM_SLOW_RESPONSE,          /* closed: response read below response_min_rate */
    LIM_BODY_MEMORY,            /* 503: max_buffered_total reached */
    LIM_RATE,                   /* 429: rate_limit */
    LIM_TABLE_FULL,             /* per-address table full: not counted, let through */
    LIM_HEADERS_OVERFLOW,       /* 500: response headers didn't fit */
    LIM_ROUTE_TIMEOUT,          /* 503: a route's timeout_ms passed before the response started */
    LIM_N
};
static const char* const lim_names[LIM_N] = {
    "accept_paused_full", "accept_paused_error", "refused_per_ip", "closed_max_requests",
    "slow_body", "body_timeout", "slow_response", "body_memory", "rate_limited",
    "address_table_full", "headers_overflow", "route_timeout",
};
struct reactor;
static void lim_note(struct reactor* r, int k);    /* src/log.c: count it, and log it */
/* src/log.c: an error-log line, rate-limited per reactor and key (r NULL off the reactors) */
static void log_event(struct reactor* r, int level, const void* key, const char* fmt, ...) HTTP_PRINTF(4, 5);
#define LIMSTAT(r, k) lim_note(r, k)

/* Metrics counters: one writer per field (its reactor), so no read-modify-write. */
#define MADD(var, n) atomic_store_explicit(&(var), atomic_load_explicit(&(var), memory_order_relaxed) + (n), \
                                           memory_order_relaxed)
static _Atomic uint64_t g_ps_published, g_ps_delivered, g_ps_dropped, g_jobs_submitted;   /* any thread */
static _Atomic int64_t g_ps_topics, g_ps_subscriptions;                  /* gauges, any thread */

static _Atomic bool g_ready;                /* /readyz: serving, and not shutting down */
static _Atomic bool g_draining;             /* shutting down: responses say Connection: close */
static _Atomic bool g_stop_accepting;       /* handed over to a new process: close the listeners */

/* Stopping the world for a settings reload (http_server_reload). */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    _Atomic bool want;          /* reactors should park */
    int count;                  /* ... how many have */
    unsigned gen;               /* ... until this changes */
} g_park = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

/* "2026-12-04T16:57:02" for one second, so log lines in it don't format it again. */
struct iso_cache { time_t sec; char s[20]; };

/* Per-reactor log buffers (src/log.c) and message rate limiting. */
struct logbuf {
    char* cur;                 /* lines being added */
    size_t len;
    int64_t since;             /* r->now of its first line */
    char* spare;               /* given back by the writer; NULL while it's writing */
    char* full;                /* handed to the writer */
    size_t full_len;
};
#define LOG_RL_SLOTS 16
struct log_rl { const void* key; int64_t sec; int count, suppressed; };

/* Per-route request stats (src/metrics.c). */
#define HIST_N 20              /* duration buckets: 50 us x 2^k, k = 0..18, then +Inf */
enum { OUT_OK, OUT_REJECTED, OUT_TIMEOUT, OUT_CLIENT_GONE, OUT_TOO_SLOW, OUT_LIMIT, OUT_SHUTDOWN,
       NOUTCOMES, OUT_NORMAL = -1 };
static const char* const outcome_names[NOUTCOMES] = {"ok", "rejected", "timeout", "client_gone",
                                                     "too_slow", "limit", "shutdown"};
struct route_stats {
    _Atomic uint64_t code[6];  /* by status class: other, 1xx .. 5xx */
    _Atomic uint64_t hist[HIST_N];
    _Atomic uint64_t sum_us;
};

/* Duration histograms: bucket b holds durations up to 50 us * 2^b; the last, the rest. */
static int hist_bucket(int64_t us) {
    if (us < 50) return 0;
    uint64_t q = (uint64_t)us / 50;
    int b = 64 - __builtin_clzll(q);
    return b < HIST_N - 1 ? b : HIST_N - 1;
}

/* Per-thread reactor. Atomics are the only fields other threads read; the
   inbox is the only field they write (under its lock). */
struct reactor {
    int id, port;
    sock_t lfd, wakefd, inboxfd;
    poll_t ep;
    pthread_t thread;
    int64_t now;               /* cached monotonic ms, refreshed after each epoll_wait */
    int64_t now_ns;            /* ... the same in ns (when the batch's events arrived) */
    uint64_t tsc_anchor;       /* the TSC when now_ns was read (req_clock_ns) */
    const struct http_route* last_route;   /* metrics: the last request's route... */
    int last_route_idx;                    /* ... and its stats slot */
    /* Live connections, earliest deadline first, in two lists: deadlines are
       always "now + the list's delay", so appending keeps each list sorted. */
    dlink live;                /* idle timeout: a request or a stream in progress */
    dlink live_head;           /* header timeout: waiting for a request head */
    bool stopping;

    pthread_mutex_t inbox_lock;/* migration inbox: other reactors push, we drain */
    struct conn* inbox;
    bool inbox_closed;
    unsigned next_home;        /* Windows acceptor: round-robin cursor over reactors */

    int64_t next_tick, tick_wall_ns, tick_cpu_ns;
    uint64_t reqid_seq;        /* HTTP_REQUEST_ID_HOOKS: requests numbered per reactor */
    uint64_t trace_rng;        /* trace and span IDs (trace_random_hex) */
    char reqid_prefix[20];     /* ... after "<process>-<reactor>-" */
    int reqid_prefix_len;

    sock_t psfd;               /* wake-up handle: subscribers here have mail */
    pthread_mutex_t wq_lock;   /* pub/sub wake queue: any thread pushes, we drain */
    struct ps_sub** wq;
    int nwq, wq_cap;
    struct ps_sub** wq_spare;  /* swapped with wq while draining */
    int wq_spare_cap;

    struct conn** heap;        /* handler timers: min-heap ordered by conn->wake_at */
    int nheap, heap_cap;

    struct conn* graveyard;    /* finished connections, freed after the current batch */

    pthread_mutex_t jq_lock;   /* finished blocking jobs: pool workers push, we drain */
    struct job *jq_head, *jq_tail;
    bool jq_closed;            /* stopped: workers no longer wake us */
    sock_t jobfd;              /* wake-up handle: jobs finished (Linux) */

    http_ctx* ctx_cache[CTX_CACHE];
    int nctx_cache;
    struct conn* conn_cache[CONN_CACHE];   /* closed connections' blocks, for the next */
    int nconn_cache;
    int64_t date_until;        /* r->now when the Date below goes stale */
    int date_len;
    char date[40];             /* cached IMF-fixdate for the Date header */

    _Atomic int  load_pm;      /* CPU load over the last window, per mille of one core */
    _Atomic int  active;
    _Atomic long requests, migrated_in, migrated_out;
    _Atomic long io[IO_NSTATS];/* -DIO_STATS counters; only this reactor writes them */
    _Atomic long lim[LIM_N];   /* limits counters; only this reactor writes them */
    /* metrics (src/metrics.c), written only by this reactor */
    struct route_stats* rstats;            /* [0 .. number of routes] */
    _Atomic uint64_t bytes_in, bytes_out, accepted, outcomes[NOUTCOMES];
    _Atomic uint64_t ws_sessions, ws_in, ws_out, ws_too_big;
    _Atomic uint64_t closed, jobs_finished;
    _Atomic uint64_t head_hist[HIST_N];    /* first byte -> request head complete */
    _Atomic uint64_t job_wait_hist[HIST_N];/* blocking job: queued -> started on a worker */
    /* logs (src/log.c) */
    struct logbuf log[2];
    int64_t log_due;                       /* hand log buffers over at (INT64_MAX: none waits) */
    struct log_rl log_rl[LOG_RL_SLOTS];
    unsigned log_sample;
    int64_t wall_base_ms, mono_base_ms;    /* wall clock at r->now == mono_base_ms */
    struct iso_cache iso;                  /* the second's date and time, for error-log lines */
    uint64_t conn_seq;                     /* numbers connections, for the logs */
    int conn_share;            /* Linux: this reactor's part of max_connections */
    bool accept_full;          /* accepting paused until below 90% of the limit */
    int64_t accept_retry_at;   /* accepting paused until then (out of descriptors) */
    bool listening;            /* Linux: the listener is in the epoll set */
#ifdef _WIN32
    struct accept_op* acc;     /* reactor 0: its AcceptEx operations */
    int lfamily;               /* ... and the listener's address family */
    int naccept;               /* AcceptEx operations in flight */
    int nparked;               /* ... and kept aside (accepting paused, see accept_park) */
    int ndraining;             /* closed connections waiting for their last completion */
    int nlimbo;                /* connections migrating away, waiting for a cancelled read */
#endif
};

static struct reactor* g_reactors;
static int g_nreactors;
static const http_route* g_routes;
static llhttp_settings_t g_parser_settings;

/* Wake a reactor: stop, adopt its inbox, deliver pub/sub mail, or finished jobs. */
enum { NOTE_STOP, NOTE_INBOX, NOTE_PS, NOTE_JOB };
#ifdef _WIN32
enum { KEY_IO = 1, KEY_ACCEPT, KEY_STOP, KEY_INBOX, KEY_PS, KEY_KICK, KEY_JOB };   /* completion keys */
static void reactor_notify(struct reactor* r, int what) {
    static const ULONG_PTR keys[] = {KEY_STOP, KEY_INBOX, KEY_PS, KEY_JOB};
    PostQueuedCompletionStatus(r->ep, 0, keys[what], NULL);
}
#else
static void reactor_notify(struct reactor* r, int what) {
    sock_t fds[] = {r->wakefd, r->inboxfd, r->psfd, r->jobfd};
    notify_signal(fds[what]);
}
#endif

#ifndef _WIN32
/* epoll data.ptr tags for the non-connection fds */
static char LISTENER_TAG, WAKE_TAG, INBOX_TAG, PS_TAG, JOB_TAG;
#endif

static __thread struct reactor* tls_reactor;    /* the reactor running on this thread */

enum { BODY_DISCARD, BODY_BUFFER, BODY_STREAM };

#define MAX_GROUP_DEPTH 4      /* route groups inside groups */
#define MAX_HOOKS       16     /* hook sets on one request's path: server, groups, route */
#define HTTP_LOCALS     8      /* http_local_key() slots */

/* Per-request state. Allocated when a request's first byte arrives and
   recycled through the reactor's cache afterwards, so idle keep-alive
   connections only cost their socket buffer. */
struct http_ctx {
    struct conn* c;
    const http_route* route;

    /* request head (all strings point into arena) */
    http_str method, target, path, query;
    int version_major, version_minor;
    int nheaders;              /* headers[0 .. nheaders), below */
    int nparams;               /* params[0 .. nparams), below */
    int64_t content_length;    /* -1 if absent */
    bool chunked, expect_continue, is_head, keep_alive;
    bool head_done, msg_done;
    int hstate;                /* 0 none, 1 in header field, 2 in header value */

    /* request body */
    int body_mode;
    char* body;                /* buffered body (heap) */
    size_t body_len, body_cap, body_limit, discarded;
    http_str chunk;            /* streaming: current chunk, points into conn->in */
    bool want_body;            /* streaming handler is awaiting http_body_ready() */
    int64_t head_at;           /* ms the request head was complete */
    int64_t start_ns;          /* first byte (only measured if an `after` hook exists) */
    uint64_t rx_start, tx_start;   /* the connection's byte counts when it started */
    uint64_t body_rx;          /* body bytes received (body_min_rate) */
    int64_t body_wait_ms;      /* ... and time spent waiting for them */
    int64_t wait_from;         /* start of the current wait */
    size_t body_counted;       /* bytes of body_cap counted in g_buffered_total */

    /* response */
    int err;                   /* nonzero: respond with this status and stop */
    bool head_sent, ended, chunked_out, close, want_write, sent_continue;
    int open_chunk;            /* offset of the reserved chunk-size field in out, or -1 */
    char* ext;                 /* large buffered response body (heap) */
    size_t ext_len, ext_off;
    int64_t resp_at;           /* ms the response head was written */
    int status;                /* status of the response head written, 0 until then */
    const void* send_ptr;      /* http_send_all(): the buffer being sent... */
    size_t send_len, send_off; /* ... its length, and how much is queued */
    bool sized;                /* http_start_length(): the body has a declared length ... */
    uint64_t body_left;        /* ... of which this much is still to be queued */

    /* routing and hooks (the arrays below are valid up to their counts) */
    int nchain;                /* groups the route was found in: chain[0 .. nchain) */
    int nhooks;                /* hook sets that apply: hooks[0 .. nhooks) */
    const http_route* preflight;   /* OPTIONS to a path routed for other methods only */
    http_str allow;            /* 405: the methods the path allows (in the arena) */
    const void* hook_arg;      /* the running hook's http_hooks.arg */
    bool hooks_begun;          /* the request counts: `after` hooks will run */
    unsigned mig_start;        /* c->nmig when it began (access log: migrated?) */
    bool hook_done;            /* a `before` hook responded: no handler */
    int hook_i;                /* the `before` hook running (they may wait: before_async) */
    int hook_fail;             /* a waiting hook failed: this error status instead */
    int64_t until;             /* the route's timeout_ms: the response must start by
                                  then (ms, like r->now); 0: no limit. Worked out
                                  when something first waits (until_known). */
    bool until_known;
    bool hooks_wait;           /* one of hooks[] has a before_async */
    bool route_timeout;        /* ... and it didn't: 503 */
    bool after_done, in_head_hooks, in_error_page;
    int forced_status;         /* error page: the status it must keep */
    uint8_t locals_set;        /* which locals[] (below) hold a value */
    int ua_hdr;                /* the User-Agent header: headers[ua_hdr - 1]; 0: none */
    uint8_t nhost;             /* Host headers seen (HTTP/1.1 requires exactly one) */
    int expect_hdr;            /* the (first) Expect header: headers[expect_hdr - 1]; 0: none */
    uint32_t chunk_ext;        /* bytes of chunk extensions so far (MAX_CHUNK_EXT) */
    int xhdr_len;              /* bytes used in xhdr (below, not zeroed on reuse) */
    bool xhdr_overflow;        /* a header didn't fit: the response becomes a 500 */
    void* json_doc;            /* http_json_body()'s document (yyjson), freed with the request */
    struct http_multipart* multipart;   /* http_multipart_begin()'s parser, freed with the request */
    bool xhdr_bad;             /* a header or content type with CR, LF or another control
                                  character (it would split the response): a 500 too */
    bool trace_known;          /* trace_id etc. (below) are worked out (trace_make) */
    uint8_t trace_flags;       /* traceparent's flags (sampled) */
    http_str trace_state;      /* a trusted tracestate to pass on, or empty */

    /* proxy awareness */
    ipaddr client_addr;        /* resolved client address (client_addr()), cached... */
    bool client_known;         /* ... once this is set */
    char client_ip[INET6_ADDRSTRLEN];   /* resolved http_client_ip(), cached */
    bool sse;                  /* response is text/event-stream */
    int out_peak;              /* the most the response buffer has held (flush): a waiting
                                  stream gives back a buffer only if it was used */
    bool sse_keepalive_due;    /* reactor asks for a keepalive comment */

    /* WebSocket */
    bool ws;                   /* connection has been upgraded */
    bool ws_ping_due;          /* reactor asks for a keepalive ping */
    bool ws_ping_out;          /* ping sent, waiting to hear anything back */
    int64_t ws_ping_at;
    bool want_ws;              /* handler is awaiting ws_recv_ready() */
    bool ws_in_frame, ws_frame_fin, ws_in_msg, ws_msg_ready, ws_msg_held;
    bool ws_close_received, ws_close_queued, ws_close_pending, ws_close_sent, ws_failed;
    bool ws_pong_pending;
    int ws_msg_op, ws_close_code, ws_pong_len, ws_close_len;
    uint64_t ws_frame_left, ws_mask_pos;
    uint8_t ws_mask[4];
    char* ws_msg;              /* message being assembled (heap, up to WS_MAX_MSG) */
    size_t ws_msg_len, ws_msg_cap;
    char ws_pong[125], ws_closebuf[125];

    /* Not zeroed on reuse (that would cost every request ~3 KB of stores):
       arrays and buffers, valid only up to their counts and lengths above
       and below. */
    http_header headers[MAX_HEADERS];
    struct { http_str name, value; } params[MAX_PARAMS];
    void* locals[HTTP_LOCALS];
    const http_route* chain[MAX_GROUP_DEPTH];
    const http_hooks* hooks[MAX_HOOKS];
    char request_id[65];       /* HTTP_REQUEST_ID_HOOKS; request_id[0] is cleared */
    char trace_id[33], span_id[17];   /* valid once trace_known */
    char xhdr[4096];           /* extra response headers from http_set_header() */
    int out_off, out_len;
    int out_cap;               /* size of out: g_out_cap; OUT_BIG_CAP once grown (out_grow);
                                  STREAM_OUT_CAP while a stream waits (out_stream_shrink) */
    char* out;                 /* the response buffer (heap; kept with the context in the
                                  reactor's cache when it is g_out_cap long), or NULL */
    int arena_len;
    char arena[];              /* g_hdr_cap bytes (allocated with the context): last */
};

/* Connection task. Everything that must survive a suspension point lives
   here or in its http_ctx, which is also what makes migration a pointer handoff. */
cco_task_struct (conn) {
    conn_base base;            /* must be first */
    struct reactor* r;         /* current owner; changes on migration */
    dlink link;                /* position in r->live (deadline order) */
    struct conn* inbox_next;   /* link while queued in a reactor's inbox */
    int64_t deadline;
    int64_t win_ns;            /* coroutine run time in the current window */
    int64_t settled_at;        /* ms when it last migrated (cooldown reference) */
    int64_t last_io;           /* ms of the last byte in or out */
    int64_t last_rx, last_tx;  /* ms of the last byte received / sent */
    uint64_t tx_total;         /* bytes handed to the kernel */
    uint64_t rx_total;         /* bytes received */
    uint64_t id;               /* for the logs: reactor << 48 | sequence */
    unsigned nmig;             /* migrations so far */
    bool too_slow;             /* cut off by response_min_rate */
    uint64_t acked_last;       /* tx_total minus the kernel's send queue at the last check:
                                  bytes the peer has actually taken (WebSocket liveness) */
    int64_t kq_moved_at;       /* ms the peer was last seen taking our data */
    ipaddr peer;               /* the TCP peer (often the proxy) */
    ipaddr client;             /* the client: the peer, or from a PROXY header */
    bool client_tls;           /* PROXY v2 says the client connection used TLS */
    bool client_trusted;       /* the client (peer, or PROXY address) is in --trust-proxy:
                                  its requests' X-Forwarded-For says who the client is */
    bool served;               /* completed a request: now idling as keep-alive */
    char client_str[INET6_ADDRSTRLEN];
    int64_t wake_at;           /* handler timer, valid while heap_idx >= 0 */
    int heap_idx;              /* position in r->heap, or -1 */
    bool timer_moved;          /* timer detached during migration, re-add on arrival */
    bool fresh;                /* in an inbox, just accepted and not started yet */
    bool in_head;              /* waiting for a request head: on r->live_head */
    bool reset;                /* close with a reset (SO_LINGER 0): refused by a limit */
    int ipt;                   /* slot counting it in the per-address table, or -1 */
    int nreq;                  /* requests served on this connection */
    int rl_rejects;            /* 429s in a row on this connection */
    struct rl_cache rl;        /* the server-wide rate limit's entry for this client (limits.c) */
    uint64_t rate_acked;       /* response_min_rate: bytes acknowledged at the window start */
    int64_t rate_at;           /* ... and when that window started */
    bool timed_out, eof, paused, progress, woken, rdhup, linger;
    bool dead;                 /* finished; freed at the end of the loop iteration */
    struct conn* dead_next;
    size_t lingered;           /* bytes discarded during a lingering close */
    sock_t fd;
    uint32_t ready;            /* epoll events delivered by the reactor */
    uint32_t interest;         /* events currently registered with epoll */
    bool tx_full;              /* socket buffer full: don't send() until EPOLLOUT (Linux) */
#ifdef _WIN32
    struct io_op {             /* one overlapped read or write (see "I/O completion ports") */
        OVERLAPPED ov;         /* first: a completion hands back &ov */
        struct conn* c;
        int state;             /* IO_IDLE, IO_PENDING, or IO_DONE (completed, result not taken yet) */
        DWORD bytes;
        bool failed, cancelled;
        bool probe;            /* read: zero-byte, only to learn that data or a close arrived */
        size_t out_n;          /* write: how much of it came from x->out (the rest from x->ext) */
    } rd, wr;
    bool skip;                 /* immediate successes queue no completion (io_set_modes) */
    bool probe_seen;           /* a probe found data or a close: don't probe again until it reads */
    bool kick_pending;         /* `kick` is queued: run it again next round (resume) */
    OVERLAPPED kick;
    bool migrating;            /* moving to migrate_to once its cancelled read completes */
    bool shrink_wanted;        /* shrinking `in` once its cancelled read completes */
    bool buried;               /* dead: freed when its last operation completes */
    struct reactor* migrate_to;
#endif
    struct http_test_conn* mem;/* in-memory transport (http_test_*, src/testing.c): no socket */
    http_ctx* x;               /* current request, or NULL between requests */
    struct http_task* task;    /* current streaming/WebSocket handler, or NULL */
    http_stream_fn task_fn;    /* ... and its function */
    struct ps_sub* sub;        /* pub/sub subscription of the current handler, or NULL */
    struct job* jobs;          /* blocking jobs the current handler is waiting for */
    llhttp_t parser;
    int in_off, in_len;        /* unparsed input is in[in_off .. in_len) */
    int in_cap;                /* size of in: g_in_cap, or IN_BIG_CAP while grown (in_grow) */
    char* in;                  /* in_small, or a heap buffer while receiving bulk data */
    char in_small[];           /* g_in_cap bytes (allocated with the connection): last, not
                                  zeroed on accept */
};

#define conn_of(lnk) c_container_of(lnk, struct conn, link)

enum { IO_IDLE, IO_PENDING, IO_DONE };

/* The in-memory transport of http_test connections (src/testing.c). */
static int  mem_fill(struct conn* c);
static int  mem_flush(struct conn* c);
static void mem_closed(struct conn* c);
static void mem_shutdown(struct conn* c);
static void mem_write(struct conn* c, const void* p, size_t n);

/* Windows: the kernel owns part of `in` while a read is posted or its result
   hasn't been taken, and part of the output buffers while a write is. */
#ifdef _WIN32
static bool in_busy(const struct conn* c) { return c->rd.state != IO_IDLE && !c->rd.probe; }
static bool out_busy(const struct conn* c) { return c->wr.state == IO_PENDING; }
static bool io_busy(const struct conn* c) {
    return c->rd.state == IO_PENDING || c->wr.state == IO_PENDING || c->kick_pending;
}
#else
static bool in_busy(const struct conn* c) { (void)c; return false; }
static bool out_busy(const struct conn* c) { (void)c; return false; }
static bool io_busy(const struct conn* c) { (void)c; return false; }
#endif

/* ---- Deadlines ---- */

static dlink* deadline_list(struct reactor* r, const struct conn* c) {
    return c->in_head ? &r->live_head : &r->live;
}
/* Both deadline lists, for code that visits every live connection:
   for (dlink* L = first_list(r); L; L = next_list(r, L)) */
static dlink* first_list(struct reactor* r) { return &r->live; }
static dlink* next_list(struct reactor* r, dlink* L) { return L == &r->live ? &r->live_head : NULL; }

/* Deadlines armed here are now + the list's delay, so appending keeps it sorted. */
static void arm_deadline(struct conn* c) {
    c->deadline = c->r->now + (c->in_head ? g_cfg.header_timeout_ms : g_cfg.idle_timeout_ms);
    dlink_remove(&c->link);
    dlink_push_back(deadline_list(c->r, c), &c->link);
}

/* Switch between waiting for a request head and handling one, re-arming the
   deadline with the new list's delay. */
static void set_phase_head(struct conn* c, bool in_head) {
    c->in_head = in_head;
    c->last_io = c->r->now;
    arm_deadline(c);
}

/* Re-arm the deadline because bytes moved (or a request started). */
static void touch(struct conn* c) {
    c->last_io = c->r->now;
    arm_deadline(c);
}

/* A migrated connection keeps its original deadline, which may be earlier than
   ones already queued here, so walk back from the tail to its sorted place. */
static void insert_by_deadline(struct reactor* r, struct conn* c) {
    dlink* L = deadline_list(r, c);
    dlink* pos = L->prev;
    while (pos != L && conn_of(pos)->deadline > c->deadline)
        pos = pos->prev;
    dlink_insert_after(pos, &c->link);
}

/* What the connection waits for. On Linux this is its epoll registration
   (EPOLLRDHUP goes with EPOLLIN: a streaming handler that stops reading then
   just drops EPOLLIN). On Windows io_arm() acts on it after the coroutine
   yields: EPOLLIN or EPOLLRDHUP keep a read posted. */
static void set_interest(struct conn* c, uint32_t events) {
    if ((events & EPOLLIN) && !c->rdhup) events |= EPOLLRDHUP;
#ifdef _WIN32
    c->interest = events;
#else
    if (c->interest == events) return;
    IOSTAT(c->r, IO_MOD, 1);
    IOSTAT(c->r, IO_MOD_ADD, (events & ~c->interest) != 0);
    struct epoll_event ev = {.events = events, .data.ptr = c};
    epoll_ctl(c->r->ep, EPOLL_CTL_MOD, c->fd, &ev);
    c->interest = events;
#endif
}

/* ---- Handler timers: per-reactor binary min-heap on conn->wake_at ---- */

static void heap_swap(struct reactor* r, int i, int j) {
    struct conn* t = r->heap[i];
    r->heap[i] = r->heap[j];
    r->heap[j] = t;
    r->heap[i]->heap_idx = i;
    r->heap[j]->heap_idx = j;
}
static void heap_up(struct reactor* r, int i) {
    while (i > 0) {
        int p = (i - 1) / 2;
        if (r->heap[p]->wake_at <= r->heap[i]->wake_at) break;
        heap_swap(r, i, p);
        i = p;
    }
}
static void heap_down(struct reactor* r, int i) {
    for (;;) {
        int l = 2 * i + 1, rt = l + 1, m = i;
        if (l < r->nheap && r->heap[l]->wake_at < r->heap[m]->wake_at) m = l;
        if (rt < r->nheap && r->heap[rt]->wake_at < r->heap[m]->wake_at) m = rt;
        if (m == i) return;
        heap_swap(r, i, m);
        i = m;
    }
}
static bool heap_push(struct reactor* r, struct conn* c) {
    if (r->nheap == r->heap_cap) {
        int cap = r->heap_cap ? r->heap_cap * 2 : 64;
        struct conn** h = realloc(r->heap, (size_t)cap * sizeof *h);
        if (!h) return false;
        r->heap = h;
        r->heap_cap = cap;
    }
    r->heap[r->nheap] = c;
    c->heap_idx = r->nheap++;
    heap_up(r, c->heap_idx);
    return true;
}
static void heap_remove(struct reactor* r, struct conn* c) {
    int i = c->heap_idx;
    if (i < 0) return;
    int last = --r->nheap;
    if (i != last) {
        r->heap[i] = r->heap[last];
        r->heap[i]->heap_idx = i;
        heap_down(r, i);
        heap_up(r, i);
    }
    c->heap_idx = -1;
}
/* Wake the connection at `when` (keeping an earlier wake-up if one is set). */
static void timer_arm(struct conn* c, int64_t when) {
    if (c->heap_idx >= 0) {
        if (c->wake_at <= when) return;
        heap_remove(c->r, c);
    }
    c->wake_at = when;
    heap_push(c->r, c);
}

/* ---- Request contexts ---- */

static http_ctx* ctx_acquire(struct conn* c) {
    struct reactor* r = c->r;
    http_ctx* x;
    if (r->nctx_cache) {
        x = r->ctx_cache[--r->nctx_cache];      /* (usually with its response buffer) */
    } else {
        if (!(x = malloc(sizeof *x + (size_t)g_hdr_cap))) return NULL;
        x->out = NULL;
    }
    if (!x->out && !(x->out = malloc((size_t)g_out_cap))) { free(x); return NULL; }
    memset(x, 0, offsetof(http_ctx, xhdr));    /* not the buffers: their lengths say what's valid */
    x->c = c;
    x->content_length = -1;
    x->open_chunk = -1;
    x->arena_len = x->out_off = x->out_len = 0;
    x->out_cap = g_out_cap;
    x->request_id[0] = 0;
    x->rx_start = c->rx_total - (uint64_t)(c->in_len - c->in_off);  /* already buffered: ours */
    x->mig_start = c->nmig;
    x->tx_start = c->tx_total;
    x->start_ns = r->now_ns;   /* when this batch's input arrived: no clock read here */
    return x;
}

static _Atomic size_t g_buffered_total;   /* bytes reserved by buffered request bodies */

static void ctx_release(struct conn* c) {
    http_ctx* x = c->x;
    if (!x) return;
    if (x->body_counted) atomic_fetch_sub_explicit(&g_buffered_total, x->body_counted, memory_order_relaxed);
    free(x->body);
    free(x->ext);
    free(x->ws_msg);
#ifdef HTTP_YYJSON
    if (x->json_doc) yyjson_doc_free(x->json_doc);
#endif
    free(x->multipart);
    if (x->out_cap != g_out_cap) {             /* grown or shrunk: not kept */
        free(x->out);
        x->out = NULL;
    }
    struct reactor* r = c->r;
    if (r->nctx_cache < CTX_CACHE) {
        r->ctx_cache[r->nctx_cache++] = x;     /* with its response buffer */
    } else {
        free(x->out);
        free(x);
    }
    c->x = NULL;
}
