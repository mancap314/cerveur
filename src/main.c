/*
 * src/main.c - settings (http_server_config, command line) and http_server_run().
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
/* ======================================================================== */
/* Settings                                                                 */
/* ======================================================================== */

/* The numeric settings, in one table that drives the command line, the
   checks, --help and --print-config, so they can't disagree. */
typedef struct {
    const char* opt;           /* command-line option, without "--" */
    const char* field;         /* http_server_config field */
    size_t off;                /* offsetof the field */
    bool is_size;              /* size_t field taking K/M/G suffixes; else int */
    const char* unit;          /* for --help */
    long long min, max;
    const char* help;
} num_setting;

#define NUM_INT(opt, f, unit, lo, hi, h)  {opt, #f, offsetof(http_server_config, f), false, unit, lo, hi, h}
#define NUM_SIZE(opt, f, lo, hi, h) {opt, #f, offsetof(http_server_config, f), true, "SIZE", lo, hi, h}
static const num_setting num_settings[] = {
    NUM_INT ("blocking-threads", blocking_threads, "N", 0, 1024,
             "worker threads for blocking jobs (0 runs them inline on the reactor)"),
    NUM_INT ("header-timeout",   header_timeout_ms, "MS", 100, 3600000,
             "ms for a request head to arrive"),
    NUM_INT ("idle-timeout",     idle_timeout_ms, "MS", 100, 3600000,
             "ms without a byte moving during a request"),
    NUM_INT ("keepalive",        keepalive_ms, "MS", 100, 86400000,
             "ms of idle keep-alive between requests (>= header-timeout; set it longer\n"
             "                         than your proxy's upstream idle timeout)"),
    NUM_SIZE("body-limit",       body_limit, 1, 1LL << 40,
             "largest buffered request body, unless the route sets one (e.g. 4M)"),
    NUM_SIZE("ws-max-message",   ws_max_message, 125, 1LL << 30,
             "largest incoming WebSocket message"),
    NUM_INT ("ws-ping",          ws_ping_ms, "MS", 1000, 3600000, "ms before pinging a quiet WebSocket"),
    NUM_INT ("ws-pong",          ws_pong_ms, "MS", 100, 3600000,
             "ms to wait for an answer to a ping (< ws-ping)"),
    NUM_INT ("ws-stall",         ws_stall_ms, "MS", 1000, 3600000,
             "ms a WebSocket peer may take none of our data"),
    NUM_INT ("sse-keepalive",    sse_keepalive_ms, "MS", 1000, 3600000,
             "ms before a comment line on a quiet event stream"),
    NUM_INT ("linger",           linger_ms, "MS", 0, 60000,
             "ms to discard unread input before closing"),
    NUM_INT ("max-connections",  max_connections, "N", 0, 10000000,
             "open connections; beyond, clients wait in the backlog\n"
             "                         (0: from the file descriptor limit; Windows: 65536)"),
    NUM_INT ("max-conns-per-ip", max_connections_per_ip, "N", 0, 10000000,
             "connections per client address (0: no limit)"),
    NUM_INT ("ipv6-prefix",      ipv6_prefix, "BITS", 32, 128,
             "IPv6 clients are counted per prefix of this length"),
    NUM_INT ("max-requests-per-conn", max_requests_per_connection, "N", 0, 1000000000,
             "requests per connection, then Connection: close (0: no limit)"),
    NUM_INT ("body-min-rate",    body_min_rate, "B/S", 0, 1000000000,
             "bytes/s a client must keep up sending a request body (0: off)"),
    NUM_INT ("response-min-rate", response_min_rate, "B/S", 0, 1000000000,
             "bytes/s a client must keep up reading a response (0: off)"),
    NUM_INT ("min-rate-grace",   min_rate_grace_ms, "MS", 0, 3600000,
             "ms of waiting on the client before the minimum rates apply"),
    NUM_INT ("body-timeout",     body_timeout_ms, "MS", 0, 86400000,
             "ms a buffered request body may take in all (0: no limit)"),
    NUM_SIZE("max-buffered-total", max_buffered_total, 0, 1LL << 40,
             "memory for all buffered request bodies together; over it,\n"
             "                         uploads get 503 (0: no limit)"),
    NUM_INT ("rate-limit",       rate_limit, "N", 0, 1000000,
             "requests per second per client address (0: off)"),
    NUM_INT ("access-log-sample", access_log_sample, "N", 1, 1000000,
             "log 1 in N successful requests (errors are always logged)"),
    NUM_INT ("drain-ms",         drain_ms, "MS", 0, 600000,
             "on shutdown, /readyz says 503 this long before connections close"),
    NUM_INT ("rate-burst",       rate_burst, "N", 1, 1000000,
             "requests a client may send at once before rate-limit applies"),
};
#define NNUM ((int)(sizeof num_settings / sizeof num_settings[0]))

static long long num_get(const http_server_config* cfg, const num_setting* s) {
    const char* p = (const char*)cfg + s->off;
    return s->is_size ? (long long)*(const size_t*)p : (long long)*(const int*)p;
}
static void num_set(http_server_config* cfg, const num_setting* s, long long v) {
    char* p = (char*)cfg + s->off;
    if (s->is_size) *(size_t*)p = (size_t)v;
    else *(int*)p = (int)v;
}

/* A whole decimal number, with an optional K/M/G suffix (x1024) if allowed. */
static bool parse_number(const char* str, bool suffixes, long long* out) {
    char* end;
    errno = 0;
    long long v = strtoll(str, &end, 10);
    if (end == str || errno == ERANGE || v < 0) return false;
    if (suffixes && *end) {
        int shift = 0;
        switch (*end) {
        case 'k': case 'K': shift = 10; break;
        case 'm': case 'M': shift = 20; break;
        case 'g': case 'G': shift = 30; break;
        default: return false;
        }
        if (v > (LLONG_MAX >> shift)) return false;
        v <<= shift;
        ++end;
    }
    if (*end) return false;
    *out = v;
    return true;
}

/* Parse a --trust-proxy list into g_trusted (replacing what's there). */
static bool parse_trusted(const char* list, bool quiet) {
    g_ntrusted = 0;
    for (const char* p = list; *p; ) {
        const char* comma = strchr(p, ',');
        size_t n = comma ? (size_t)(comma - p) : strlen(p);
        if (n) {
            if (g_ntrusted == MAX_TRUSTED || !cidr_parse(p, n, &g_trusted[g_ntrusted])) {
                if (!quiet) fprintf(stderr, "invalid trust_proxy entry: %.*s\n", (int)n, p);
                g_ntrusted = 0;
                return false;
            }
            ++g_ntrusted;
        }
        p += n + (comma ? 1 : 0);
    }
    return true;
}

void http_config_init(http_server_config* cfg) {
    static const http_server_config defaults = HTTP_CONFIG_DEFAULTS;
    *cfg = defaults;
}

/* Check every setting; print what's wrong. */
static bool config_check(const http_server_config* cfg) {
    bool ok = true;
    if (cfg->size != sizeof *cfg) {
        fprintf(stderr, "invalid settings: start from http_config_init()\n");
        return false;
    }
    for (int i = 0; i < NNUM; ++i) {
        const num_setting* s = &num_settings[i];
        long long v = num_get(cfg, s);
        if (v < s->min || v > s->max) {
            fprintf(stderr, "invalid setting: %s = %lld (--%s; allowed: %lld to %lld)\n",
                    s->field, v, s->opt, s->min, s->max);
            ok = false;
        }
    }
    if (cfg->port < 1 || cfg->port > 65535) {
        fprintf(stderr, "invalid setting: port = %d (allowed: 1 to 65535)\n", cfg->port);
        ok = false;
    }
    if (cfg->threads < 0 || cfg->threads > 1024) {
        fprintf(stderr, "invalid setting: threads = %d (allowed: 0 = one per CPU, to 1024)\n", cfg->threads);
        ok = false;
    }
    struct in6_addr a6;
    if (!cfg->bind || (inet_pton(AF_INET, cfg->bind, &a6) != 1 && inet_pton(AF_INET6, cfg->bind, &a6) != 1)) {
        fprintf(stderr, "invalid setting: bind = %s (expected an IPv4 or IPv6 address)\n",
                cfg->bind ? cfg->bind : "(null)");
        ok = false;
    }
    if (cfg->keepalive_ms < cfg->header_timeout_ms) {
        fprintf(stderr, "invalid settings: keepalive_ms (%d) must be at least header_timeout_ms (%d): "
                "idle connections are checked at that interval\n", cfg->keepalive_ms, cfg->header_timeout_ms);
        ok = false;
    }
    if (cfg->ws_pong_ms >= cfg->ws_ping_ms) {
        fprintf(stderr, "invalid settings: ws_pong_ms (%d) must be less than ws_ping_ms (%d)\n",
                cfg->ws_pong_ms, cfg->ws_ping_ms);
        ok = false;
    }
    if (cfg->trust_proxy && !parse_trusted(cfg->trust_proxy, false)) ok = false;
    if (cfg->log_format != HTTP_LOG_JSON && cfg->log_format != HTTP_LOG_TEXT) {
        fprintf(stderr, "invalid setting: log_format = %d\n", cfg->log_format);
        ok = false;
    }
    if (cfg->log_level < HTTP_LOG_ERROR || cfg->log_level > HTTP_LOG_DEBUG) {
        fprintf(stderr, "invalid setting: log_level = %d\n", cfg->log_level);
        ok = false;
    }
#ifdef _WIN32
    if (cfg->user || cfg->group || cfg->seccomp) {
        fprintf(stderr, "invalid settings: user, group and seccomp are Linux only\n");
        ok = false;
    }
#endif
    if (cfg->group && !cfg->user) {
        fprintf(stderr, "invalid settings: group needs user\n");
        ok = false;
    }
    if (cfg->seccomp < HTTP_SECCOMP_OFF || cfg->seccomp > HTTP_SECCOMP_LOG) {
        fprintf(stderr, "invalid setting: seccomp = %d\n", cfg->seccomp);
        ok = false;
    }
    struct sockaddr_storage ss;
    socklen_t sl;
    if (cfg->admin && !admin_parse(cfg->admin, &ss, &sl)) {
        fprintf(stderr, "invalid setting: admin = %s (expected ADDR:PORT, e.g. 127.0.0.1:9090 or [::1]:9090)\n", cfg->admin);
        ok = false;
    }
    return ok;
}

static void print_config(const http_server_config* cfg) {
    int ncpu = online_cpus();
    printf("bind = %s\nport = %d\n", cfg->bind, cfg->port);
    if (cfg->threads) printf("threads = %d\n", cfg->threads);
    else printf("threads = 0 (one per CPU: %d)\n", ncpu > 0 ? ncpu : 1);
    for (int i = 0; i < NNUM; ++i)
        printf("%s = %lld\n", num_settings[i].field, num_get(cfg, &num_settings[i]));
    printf("trust_proxy = %s\n", cfg->trust_proxy ? cfg->trust_proxy : "(none)");
    printf("proxy_protocol = %s\n", cfg->proxy_protocol ? "true" : "false");
    printf("access_log = %s\nerror_log = %s\nlog_format = %s\nlog_level = %s\nlog_query = %s\nadmin = %s\n",
           cfg->access_log ? cfg->access_log : "off", cfg->error_log ? cfg->error_log : "off",
           cfg->log_format == HTTP_LOG_TEXT ? "text" : "json", log_level_names[cfg->log_level],
           cfg->log_query ? "true" : "false", cfg->admin ? cfg->admin : "(none)");
    printf("defer_accept = %s\n", cfg->defer_accept ? "true" : "false");
    static const char* const seccomp_names[] = {"off", "on", "log"};
    printf("user = %s\ngroup = %s\nseccomp = %s\n", cfg->user ? cfg->user : "(unchanged)",
           cfg->group ? cfg->group : cfg->user ? "(the user's)" : "(unchanged)",
           cfg->seccomp >= 0 && cfg->seccomp <= 2 ? seccomp_names[cfg->seccomp] : "?");
}

static void usage(const char* prog) {
    static const http_server_config d = HTTP_CONFIG_DEFAULTS;
    fprintf(stderr,
        "usage: %s [options] [port] [threads]      (defaults: %d, one thread per CPU)\n"
        "  --bind=ADDR            listen address (default %s; 127.0.0.1 behind a local proxy)\n"
        "  --trust-proxy=LIST     proxies allowed to set X-Forwarded-* / send PROXY headers,\n"
        "                         e.g. 127.0.0.1,::1,10.0.0.0/8\n"
        "  --proxy-protocol       expect a PROXY v1/v2 header on every connection\n",
        prog, d.port, d.bind);
    for (int i = 0; i < NNUM; ++i) {
        const num_setting* s = &num_settings[i];
        char opt[40];
        snprintf(opt, sizeof opt, "--%s=%s", s->opt, s->unit);
        if (strlen(opt) > 22) fprintf(stderr, "  %s\n  %-22s %s (default %lld)\n", opt, "", s->help, num_get(&d, s));
        else fprintf(stderr, "  %-22s %s (default %lld)\n", opt, s->help, num_get(&d, s));
    }
    fprintf(stderr,
        "  --access-log=WHERE     access log: stderr, stdout, a file path, or off (default off)\n"
        "  --error-log=WHERE      error log: stderr (default), stdout, a file path, or off\n"
        "  --log-format=FORMAT    json (default: one object per line) or text\n"
        "  --log-level=LEVEL      error, warn, info (default) or debug\n"
        "  --log-query            include query strings in the access log\n"
        "  --defer-accept         Linux: accept connections once their first bytes arrive\n"
        "  --admin=ADDR:PORT      admin listener: /metrics, /healthz, /readyz (e.g. 127.0.0.1:9090)\n"
        "  --user=NAME            Linux: run as this user once the ports are open (start as root)\n"
        "  --group=NAME           Linux: ... and this group (default: the user's own)\n"
        "  --seccomp[=on|log]     Linux: allow only the system calls the server makes (log: the\n"
        "                         kernel logs the others instead of refusing them)\n"
        "  --print-config         print the settings that would be used, and exit\n"
        "  --help                 this text\n");
}

int http_config_parse_args(http_server_config* cfg, int argc, char* argv[]) {
    enum { OPT_BIND = 1000, OPT_TRUST, OPT_PROXYPROTO, OPT_PRINT, OPT_HELP, OPT_ACCESS, OPT_ERRLOG,
           OPT_FORMAT, OPT_LEVEL, OPT_QUERY, OPT_ADMIN, OPT_DEFER, OPT_USER, OPT_GROUP, OPT_SECCOMP,
           OPT_NUM = 2000 };
    struct option opts[NNUM + 16];
    int n = 0;
    opts[n++] = (struct option){"bind", required_argument, 0, OPT_BIND};
    opts[n++] = (struct option){"trust-proxy", required_argument, 0, OPT_TRUST};
    opts[n++] = (struct option){"proxy-protocol", no_argument, 0, OPT_PROXYPROTO};
    opts[n++] = (struct option){"print-config", no_argument, 0, OPT_PRINT};
    opts[n++] = (struct option){"help", no_argument, 0, OPT_HELP};
    opts[n++] = (struct option){"access-log", required_argument, 0, OPT_ACCESS};
    opts[n++] = (struct option){"error-log", required_argument, 0, OPT_ERRLOG};
    opts[n++] = (struct option){"log-format", required_argument, 0, OPT_FORMAT};
    opts[n++] = (struct option){"log-level", required_argument, 0, OPT_LEVEL};
    opts[n++] = (struct option){"log-query", no_argument, 0, OPT_QUERY};
    opts[n++] = (struct option){"admin", required_argument, 0, OPT_ADMIN};
    opts[n++] = (struct option){"defer-accept", no_argument, 0, OPT_DEFER};
    opts[n++] = (struct option){"user", required_argument, 0, OPT_USER};
    opts[n++] = (struct option){"group", required_argument, 0, OPT_GROUP};
    opts[n++] = (struct option){"seccomp", optional_argument, 0, OPT_SECCOMP};
    for (int i = 0; i < NNUM; ++i)
        opts[n++] = (struct option){num_settings[i].opt, required_argument, 0, OPT_NUM + i};
    opts[n] = (struct option){0, 0, 0, 0};

    bool print = false;
    optind = 1;                 /* (in case a library user parses more than once) */
    opterr = 1;
    for (int ch; (ch = getopt_long(argc, argv, "", opts, NULL)) != -1; ) {
        if (ch >= OPT_NUM && ch < OPT_NUM + NNUM) {
            const num_setting* s = &num_settings[ch - OPT_NUM];
            long long v;
            if (!parse_number(optarg, s->is_size, &v) || v < s->min || v > s->max) {
                fprintf(stderr, "%s: --%s: expected %s from %lld to %lld, got '%s'\n", argv[0], s->opt,
                        s->is_size ? "a size in bytes (K, M, G suffixes allowed)" : "a whole number",
                        s->min, s->max, optarg);
                return 2;
            }
            num_set(cfg, s, v);
            continue;
        }
        switch (ch) {
        case OPT_BIND:       cfg->bind = optarg; break;
        case OPT_TRUST:      cfg->trust_proxy = optarg; break;
        case OPT_PROXYPROTO: cfg->proxy_protocol = true; break;
        case OPT_PRINT:      print = true; break;
        case OPT_ACCESS:     cfg->access_log = optarg; break;
        case OPT_ERRLOG:     cfg->error_log = optarg; break;
        case OPT_QUERY:      cfg->log_query = true; break;
        case OPT_ADMIN:      cfg->admin = optarg; break;
        case OPT_DEFER:      cfg->defer_accept = true; break;
        case OPT_USER:       cfg->user = optarg; break;
        case OPT_GROUP:      cfg->group = optarg; break;
        case OPT_SECCOMP:
            if (!optarg || strcmp(optarg, "on") == 0) cfg->seccomp = HTTP_SECCOMP_ON;
            else if (strcmp(optarg, "log") == 0) cfg->seccomp = HTTP_SECCOMP_LOG;
            else if (strcmp(optarg, "off") == 0) cfg->seccomp = HTTP_SECCOMP_OFF;
            else { fprintf(stderr, "%s: --seccomp: on, log or off, got '%s'\n", argv[0], optarg); return 2; }
            break;
        case OPT_FORMAT:
            if (strcmp(optarg, "json") == 0) cfg->log_format = HTTP_LOG_JSON;
            else if (strcmp(optarg, "text") == 0) cfg->log_format = HTTP_LOG_TEXT;
            else { fprintf(stderr, "%s: --log-format: json or text, got '%s'\n", argv[0], optarg); return 2; }
            break;
        case OPT_LEVEL: {
            int lv = -1;
            for (int i = 0; i < 4; ++i) if (strcmp(optarg, log_level_names[i]) == 0) lv = i;
            if (lv < 0) { fprintf(stderr, "%s: --log-level: error, warn, info or debug, got '%s'\n", argv[0], optarg); return 2; }
            cfg->log_level = lv;
            break;
        }
        case OPT_HELP:       usage(argv[0]); return 0;
        default:             usage(argv[0]); return 2;      /* getopt printed what's wrong */
        }
    }
    const char* names[] = {"port", "threads"};
    for (int k = 0; optind < argc; ++k, ++optind) {
        long long v;
        if (k == 2) { fprintf(stderr, "%s: unexpected argument '%s'\n", argv[0], argv[optind]); return 2; }
        if (!parse_number(argv[optind], false, &v) || v > (k == 0 ? 65535 : 1024)) {
            fprintf(stderr, "%s: %s: expected a whole number, got '%s'\n", argv[0], names[k], argv[optind]);
            return 2;
        }
        if (k == 0) cfg->port = (int)v;
        else cfg->threads = (int)v;
    }
    if (print) {
        if (!config_check(cfg)) return 2;
        print_config(cfg);
        return 0;
    }
    return -1;
}

/* ======================================================================== */
/* Running the server                                                       */
/* ======================================================================== */

/* What http_server_run() and http_test_start() share: check and install the
   settings and the routes, and set up the parser. 0, or an exit status. */
static int app_setup(const http_server_config* cfg, const http_route* routes) {
    if (!config_check(cfg)) return 2;
    g_cfg = *cfg;               /* from here on read-only, shared by every thread */
    g_after_hooks = hooks_have_after(g_cfg.hooks);
    if (count_hooks(g_cfg.hooks) > MAX_HOOKS) {
        fprintf(stderr, "invalid settings: more than %d server hook sets\n", MAX_HOOKS);
        return 2;
    }
    if (!routes || !routes_check(routes, 0, count_hooks(g_cfg.hooks), "")) {
        if (!routes) fprintf(stderr, "invalid settings: no route table\n");
        return 2;
    }
    g_boot_id = (uint32_t)(now_ns() ^ (int64_t)time(NULL) * 2654435761u);
    g_ntrusted = 0;
    if (g_cfg.trust_proxy) parse_trusted(g_cfg.trust_proxy, true);
    /* PROXY protocol without --trust-proxy: trust a local proxy only. Exactly
       the addresses it connects from, not all of 127/8: anything in the
       trusted set may also vouch for X-Forwarded-For entries. */
    if (g_cfg.proxy_protocol && g_ntrusted == 0) parse_trusted("127.0.0.1,::1", true);
    rate_init();
    tsc_calibrate();

    llhttp_settings_init(&g_parser_settings);
    g_parser_settings.on_url = on_url;
    g_parser_settings.on_header_field = on_header_field;
    g_parser_settings.on_header_value = on_header_value;
    g_parser_settings.on_headers_complete = on_headers_complete;
    g_parser_settings.on_body = on_body;
    g_parser_settings.on_message_complete = on_message_complete;
    g_parser_settings.on_chunk_extension_name = on_chunk_ext;
    g_parser_settings.on_chunk_extension_value = on_chunk_ext;
    {   /* None of llhttp's lenient modes (each relaxes a framing rule that
           request smuggling relies on) may ever be on. */
        llhttp_t probe;
        llhttp_init(&probe, HTTP_REQUEST, &g_parser_settings);
        if (probe.lenient_flags != 0) {
            fprintf(stderr, "llhttp starts with lenient flags 0x%x: refusing to run\n", (unsigned)probe.lenient_flags);
            return 1;
        }
    }
    g_routes = routes;
    return 0;
}

int http_server_run(const http_server_config* cfg, const http_route* routes) {
    if (g_reactors) { fprintf(stderr, "a server or a test is already running in this process\n"); return 1; }
    int rc = app_setup(cfg, routes);
    if (rc) return rc;

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { fprintf(stderr, "WSAStartup failed\n"); return 1; }
    iocp_init();
#endif
    int ncpu = online_cpus();
    int nthreads = g_cfg.threads ? g_cfg.threads : (ncpu > 0 ? ncpu : 1);
    int port = g_cfg.port;

    /* File descriptors: raise the soft limit to the hard one, and size
       max_connections from it if it isn't set, keeping some for the event
       loops and wake-ups, the worker pool and the application. */
#ifndef _WIN32
    long fds = 1024;
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rlim_t hard = rl.rlim_max == RLIM_INFINITY ? (rlim_t)1 << 20 : rl.rlim_max;
        if (rl.rlim_cur < hard) {
            struct rlimit nl = {hard, rl.rlim_max};
            if (setrlimit(RLIMIT_NOFILE, &nl) == 0) rl.rlim_cur = hard;
        }
        fds = rl.rlim_cur == RLIM_INFINITY ? 1L << 20 : (long)rl.rlim_cur;
    }
    if (!g_cfg.max_connections) {
        long m = (fds - 64 - 6L * nthreads - g_cfg.blocking_threads) * 9 / 10;
        g_cfg.max_connections = m < 16 ? 16 : m > 10000000 ? 10000000 : (int)m;
    }
#else
    if (!g_cfg.max_connections) g_cfg.max_connections = 65536;
#endif
    if (ipt_needed(routes) && !ipt_init()) { fprintf(stderr, "out of memory\n"); return 1; }

    stop_signals_init();        /* before starting threads, so they inherit the signal mask */

    g_nreactors = nthreads;
    g_reactors = calloc((size_t)nthreads, sizeof *g_reactors);
    if (!g_reactors) { perror("calloc"); return 1; }

    /* Open all listeners before starting threads, so a bind error fails fast. */
    for (int i = 0; i < nthreads; ++i) {
        struct reactor* r = &g_reactors[i];
        r->id = i;
        r->port = port;
        r->conn_share = (g_cfg.max_connections + nthreads - 1) / nthreads;
        if (reactor_open(r) < 0) { net_error("reactor setup (socket/bind/listen)"); return 1; }
    }
    if (!metrics_init(routes) || !log_start()) { fprintf(stderr, "could not set up logs and metrics\n"); return 1; }
    if (!admin_start()) return 1;              /* (its port is opened before dropping privileges) */
    /* Everything that needs privileges is open: drop them before any server
       thread runs (the log writer and admin threads change user with us). */
    if (!drop_privileges(g_cfg.user, g_cfg.group)) return 1;

    /* Workers first: reactors may hand them jobs as soon as they run. */
    if (g_cfg.blocking_threads > 0 && pool_start(g_cfg.blocking_threads) < g_cfg.blocking_threads) {
        fprintf(stderr, "could not start %d blocking-job threads\n", g_cfg.blocking_threads);
        return 1;
    }

    for (int i = 0; i < nthreads; ++i) {
        struct reactor* r = &g_reactors[i];
        if (pthread_create(&r->thread, NULL, reactor_run, r) != 0) {
            perror("pthread_create");
            return 1;
        }
        if (nthreads <= ncpu) pin_thread(r->thread, i);   /* reactor i on CPU i */
    }
    /* Every thread is running: the filter goes on all of them at once, so it
       can forbid starting new ones. */
    if (!seccomp_install(g_cfg.seccomp)) {
        fflush(stdout);
        _exit(1);                              /* (threads are running: no clean return) */
    }
    atomic_store(&g_ready, true);

    printf("listening on %s port %d with %d reactor thread(s)%s%s, %d trusted prox%s, "
           "%d blocking-job thread(s), up to %d connections%s%s%s\n",
           g_cfg.bind, port, nthreads, nthreads > 1 ? ", rebalancing on" : "",
           g_cfg.proxy_protocol ? ", PROXY protocol" : "", g_ntrusted, g_ntrusted == 1 ? "y" : "ies",
           g_pool.nthreads, g_cfg.max_connections, g_cfg.user ? ", running as " : "",
           g_cfg.user ? g_cfg.user : "", g_cfg.seccomp == HTTP_SECCOMP_ON ? ", seccomp on"
           : g_cfg.seccomp == HTTP_SECCOMP_LOG ? ", seccomp logging" : "");
    fflush(stdout);

    stop_signals_wait(log_reopen_on_hup);

    /* Shutting down: say so on /readyz first, so load balancers stop sending
       new requests, and keep serving for drain_ms. */
    atomic_store(&g_ready, false);
    if (g_cfg.drain_ms > 0) {
        printf("\ndraining for %d ms (/readyz now says 503)...\n", g_cfg.drain_ms);
        fflush(stdout);
        sleep_ms(g_cfg.drain_ms);
    }
    int active = 0;
    for (int i = 0; i < nthreads; ++i)
        active += atomic_load(&g_reactors[i].active);
    printf("\nshutting down, closing %d connection(s)...\n", active);

    for (int i = 0; i < nthreads; ++i)
        reactor_notify(&g_reactors[i], NOTE_STOP);
    for (int i = 0; i < nthreads; ++i)
        pthread_join(g_reactors[i].thread, NULL);
    /* Running jobs finish (queued ones are dropped); then whatever came back
       to a stopped reactor is released, with the task structs it kept alive. */
    pool_stop();
    admin_stop();
    log_stop();                                      /* (after the reactors: they log until the end) */
    for (int i = 0; i < nthreads; ++i) {             /* close after join: others wrote to them */
        struct reactor* r = &g_reactors[i];
        jobs_discard_all(r);
        pthread_mutex_destroy(&r->jq_lock);
#ifndef _WIN32
        sock_close(r->wakefd);
        sock_close(r->inboxfd);
        sock_close(r->psfd);
        sock_close(r->jobfd);
#endif
        pthread_mutex_destroy(&r->inbox_lock);
        /* wake-ups posted after a reactor stopped: just drop their references */
        for (int k = 0; k < r->nwq; ++k) ps_sub_unref(r->wq[k]);
        free(r->wq);
        free(r->wq_spare);
        pthread_mutex_destroy(&r->wq_lock);
    }

    long mig = 0;
    for (int i = 0; i < nthreads; ++i) mig += atomic_load(&g_reactors[i].migrated_out);
    printf("bye (%ld migration(s) performed)\n", mig);
#ifdef _WIN32
    WSACleanup();                                    /* (each reactor closed its own port) */
#endif
    metrics_free();
    free(g_reactors);
    g_reactors = NULL;
    ipt_free();
    return 0;
}

int http_server_main(int argc, char* argv[], const http_route* routes) {
    http_server_config cfg;
    http_config_init(&cfg);
    int rc = http_config_parse_args(&cfg, argc, argv);
    if (rc >= 0) return rc;
    return http_server_run(&cfg, routes);
}

#ifndef SERVER_NO_MAIN
int main(int argc, char* argv[]) { return demo_main(argc, argv); }   /* src/demo.c */
#endif
