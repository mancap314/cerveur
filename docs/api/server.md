# Server and settings

Starting the server, its settings (`http_server_config`), command-line options, reloading.

Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run
`python3 docs/gen_api.py`. [All pages](README.md).

### `http_error_fn`

```c
/* An error response (404, 405, 408, 413, 429, 431, 503, 500, 400) is about
   to be sent: respond with http_respond(x, status, ...) to replace the
   built-in text (e.g. with JSON). The status can't be changed; if nothing is
   sent, the built-in response is. */
typedef void (*http_error_fn)(http_ctx* x, int status);
```

```c
/* Server settings. Start from http_config_init() (safe defaults), change what
   you need, then http_server_run(). Every value is checked when the server
   starts: a bad one stops it with a message instead of being adjusted
   silently. Durations are in milliseconds; timeouts and keepalives are
   checked at the granularity of idle_timeout_ms (and header_timeout_ms for
   connections between requests). */
typedef struct http_server_config {
    uint32_t size;             /* sizeof(http_server_config), set by http_config_init */
    const char* bind;          /* listen address: "0.0.0.0" (default), "::", "127.0.0.1" */
    int port;                  /* default 8080 */
    int threads;               /* reactor threads; 0 (default) = one per CPU */
    int blocking_threads;      /* worker pool for http_offload; 0 runs jobs inline (default 16) */
    int header_timeout_ms;     /* a request head must arrive within this (default 10000) */
    int idle_timeout_ms;       /* no byte moving in either direction (default 10000) */
    int keepalive_ms;          /* idle time allowed between requests (default 75000) */
    size_t body_limit;         /* buffered request bodies, unless the route sets one (1 MiB) */
    size_t ws_max_message;     /* largest incoming WebSocket message, else close 1009 (1 MiB) */
    int ws_ping_ms;            /* ping a quiet WebSocket after this long (default 20000) */
    int ws_pong_ms;            /* ... and close it if nothing comes back within this (10000) */
    int ws_stall_ms;           /* a WebSocket peer may take none of our data this long (60000) */
    int sse_keepalive_ms;      /* comment line on a quiet server-sent-event stream (20000) */
    int linger_ms;             /* lingering close: max time to discard unread input (2000) */
    const char* trust_proxy;   /* proxies allowed to set X-Forwarded-* / send PROXY headers:
                                  comma-separated addresses or CIDRs, or NULL (default) */
    bool proxy_protocol;       /* every connection starts with a PROXY v1/v2 header */
```

```c
    /* Limits against resource exhaustion (0 turns one off, except where noted). */
    int max_connections;       /* open connections; 0 (default) = from the file
                                  descriptor limit (Linux) or 65536 (Windows). Over it,
                                  new clients wait in the kernel's backlog */
    int max_connections_per_ip;/* per client address (default 256); behind a trusted
                                  proxy, counted per PROXY-protocol address */
    int ipv6_prefix;           /* IPv6 clients are grouped by this prefix (default 64) */
    int max_requests_per_connection; /* then Connection: close (default 10000) */
    int body_min_rate;         /* bytes/s a client must keep up while we wait for its
                                  request body, after min_rate_grace_ms (default 1024) */
    int response_min_rate;     /* bytes/s a client must read a response at (default 1024) */
    int min_rate_grace_ms;     /* waiting time before the minimum rates apply (10000) */
    int body_timeout_ms;       /* longest a buffered request body may take (60000) */
    size_t max_buffered_total; /* memory held by all buffered request bodies (256 MiB);
                                  over it, new uploads get 503 */
    int rate_limit;            /* requests per second per client address (default 0 = off) */
    int rate_burst;            /* requests allowed at once before rate_limit applies (20) */
```

```c
    const http_hooks* const* hooks;  /* hooks for every request, NULL-terminated (or NULL) */
    void* app;                 /* application state, for handlers and hooks: http_app(x) */
    http_error_fn error_page;  /* custom error responses (or NULL) */
```

```c
    /* Logs and metrics. Writing a log never blocks a reactor: lines go through
       per-reactor buffers to a writer thread, and are dropped (and counted)
       if it falls behind. */
    const char* access_log;    /* "stderr", "stdout", a file path, or NULL / "off" (default) */
    const char* error_log;     /* "stderr" (default), "stdout", a file path, or "off" */
    int log_format;            /* HTTP_LOG_JSON (default: one JSON object per line) or HTTP_LOG_TEXT */
    int log_level;             /* error log: HTTP_LOG_ERROR .. HTTP_LOG_DEBUG (default HTTP_LOG_INFO) */
    int access_log_sample;     /* log 1 in N requests that succeeded; errors always (default 1) */
    bool log_query;            /* include query strings in the access log (they often hold tokens) */
    /* Receives log lines instead of the files (on the writer thread): channel
       is HTTP_LOG_ACCESS or HTTP_LOG_ERRORS; lines is whole lines, len bytes. */
    void (*log_sink)(int channel, const char* lines, size_t len);
    const char* admin;         /* "127.0.0.1:9090": a separate listener for /metrics
                                  (Prometheus), /healthz and /readyz; NULL (default): none */
    int drain_ms;              /* on shutdown, /readyz answers 503 this long before
                                  connections are closed (default 0) */
    bool defer_accept;         /* Linux: accept connections once their first bytes arrive
                                  (TCP_DEFER_ACCEPT): cheaper, but a silent client waits in
                                  the kernel before timeouts and limits see it (default off) */
```

```c
    /* Linux hardening (docs/THREAT_MODEL.md). */
    const char* user;          /* after binding, run as this user (start as root, e.g. for
                                  port 80); also sets no_new_privs. NULL (default): stay */
    const char* group;         /* ... and this group (default: the user's own) */
    int seccomp;               /* HTTP_SECCOMP_ON: once started, only the system calls the
                                  server makes are allowed (others fail with EPERM; handlers
                                  can't open sockets or files); HTTP_SECCOMP_LOG: allowed but
                                  logged by the kernel; HTTP_SECCOMP_OFF (default) */
```

```c
    /* Upgrades without refusing a connection (Linux): a Unix socket path. A
       new server started with the same path takes the listening sockets of
       the one running there, which then drains (drain_ms) and exits. Also:
       systemd socket activation (LISTEN_FDS) is used when present. */
    const char* handoff;
```

### `http_server_config`

```c
    /* Buffers (sizes in bytes). Smaller ones cost less memory per connection:
       in_buffer_size for every open connection, out_buffer_size and
       header_buffer_size for each request in progress (a WebSocket or event
       stream that waits with nothing to send keeps a 4 KB response buffer). */
    size_t in_buffer_size;     /* socket reads (16 KB; 4 KB to 64 KB); grows to 64 KB for bulk input */
    size_t out_buffer_size;    /* the response (32 KB; 8 KB to 128 KB); grows to 128 KB for bulk output */
    size_t header_buffer_size; /* the request line and headers, and parameters (8 KB; 2 KB to
                                  64 KB): a larger request head gets 431 */
} http_server_config;
```

```c
enum { HTTP_SECCOMP_OFF, HTTP_SECCOMP_ON, HTTP_SECCOMP_LOG,             /* seccomp */
       HTTP_SECCOMP_CLIENT };   /* ON, plus outgoing connections (http_client_request) */
enum { HTTP_LOG_ERROR, HTTP_LOG_WARN, HTTP_LOG_INFO, HTTP_LOG_DEBUG };   /* log levels */
enum { HTTP_LOG_JSON, HTTP_LOG_TEXT };                                   /* log formats */
enum { HTTP_LOG_ACCESS, HTTP_LOG_ERRORS };                               /* log_sink channels */
```

### `http_config_init`, `http_config_parse_args`, `http_server_run`, `http_server_main`, `http_server_reload`

```c
void http_config_init(http_server_config* cfg);
/* Apply command-line options (see --help) to cfg. Returns -1 to go on and run
   the server, or an exit code: 0 after --help or --print-config, 2 for a bad
   argument (with a message on stderr). */
int  http_config_parse_args(http_server_config* cfg, int argc, char* argv[]);
/* Run the server with these routes (a table ended by an all-zero entry) until
   SIGINT/SIGTERM (Windows: Ctrl+C / Ctrl+Break). Returns the process exit
   code (2 if a setting is invalid). */
int  http_server_run(const http_server_config* cfg, const http_route* routes);
/* The same from the command line: http_config_init, http_config_parse_args,
   then http_server_run. */
int  http_server_main(int argc, char* argv[], const http_route* routes);
/* Change the settings of the running server, from any thread. What can
   change does at once, for new connections and requests: the timeouts, sizes
   and rates, the per-address and rate limits, trust_proxy, log_level,
   log_query, access_log_sample, drain_ms. The rest (addresses, threads, log
   files and format, admin, hooks, user, seccomp, ...) is logged as needing a
   restart. Returns how many changed settings need a restart, or -1 if cfg
   is invalid (nothing changes). Strings are copied.
   SIGHUP does it with the command line and its --config file read again
   (http_server_main, or http_config_parse_args before http_server_run); on
   Windows, call it yourself. */
int  http_server_reload(const http_server_config* cfg);
```
