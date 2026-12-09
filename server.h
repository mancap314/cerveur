/*
 * server.h - public API of server.c, for applications in C or C++.
 *
 * Copyright (c) 2026 Manuel Capel. SPDX-License-Identifier: MIT
 *
 * Build server.c as a library with -DSERVER_NO_MAIN (this leaves out its demo
 * routes and main()), and start the server from your own program with a
 * route table:
 *
 *   static const http_route routes[] = {
 *       {"GET", "/", hello},                  // method, pattern, handler, ...
 *       {},                                   // (C: {0}) ends the table
 *   };
 *   int main(int argc, char** argv) { return http_server_main(argc, argv, routes); }
 *
 * Linux:    gcc -c -O2 -pthread -Illhttp/include -DSERVER_NO_MAIN server.c llhttp/src/{api,http,llhttp}.c
 *           g++ -O2 -pthread app.cpp *.o -o app
 * Windows:  the same with -O3, linking -lws2_32 (MinGW-w64).
 * See example.cpp for buffered, streaming and WebSocket handlers in C++.
 *
 * The API is C (extern "C"), so it can be called from C++ as is. Streaming
 * and WebSocket handlers are STC coroutines (stc/coroutine.h). In C++, write
 * their bodies without initialized declarations between cco_async and the
 * last cco_await (the macros jump over them, which C++ rejects), keeping state
 * in the task struct instead; see example.cpp. On Windows, include
 * <windows.h> (if you need it) before this header.
 */
#ifndef SERVER_H
#define SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "stc/coroutine.h"

#ifdef __cplusplus
/* STC's cco_async begins with a dead `if (0) goto` (it only silences an
   unused-label warning) that C++ rejects, because it jumps over the
   initialization of _cco_st. The same macro, with _cco_st declared in an
   enclosing loop that runs once, before the part the jump crosses. */
#undef cco_async
#define cco_async(co) \
    for (_cco_state_t(co)* _cco_st = (_cco_assert_task_struct(co), (_cco_state_t(co)*) &(co)->base.state) \
         ; _cco_st; _cco_st = NULL) \
    if (0) goto _resume_lbl; \
    else for (; _cco_st->pos != cco_POS_DONE \
              ; _cco_st->pos = cco_POS_DONE, \
                (void)(sizeof((co)->base) > sizeof(cco_base) && (_cco_st->parent_grp ? --_cco_st->parent_grp->spawn_count : 0))) \
        _resume_lbl: switch (_cco_st->pos) case cco_POS_INIT:
#endif

#ifndef OUT_CAP                /* response buffer per active request (-DOUT_CAP=131072 moves
                                  large bodies with ~10% less CPU on Windows, but every open
                                  WebSocket / SSE stream keeps one for its whole life) */
#define OUT_CAP       32768
#endif

#if defined(__GNUC__) && defined(__MINGW32__) && !defined(__clang__)
#define HTTP_PRINTF(f, a) __attribute__((format(gnu_printf, f, a)))   /* MinGW gcc: C99 formats */
#elif defined(__GNUC__)
#define HTTP_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define HTTP_PRINTF(f, a)
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct { const char* ptr; size_t len; } http_str;
typedef struct { http_str name, value; } http_header;
typedef struct http_ctx http_ctx;

typedef void (*http_handler_fn)(http_ctx* x);
typedef int  (*http_stream_fn)(void* task);

/* Hooks (middleware): code that runs around handlers, for the whole server
   (http_server_config.hooks), a group of routes, or one route. Each level
   takes a NULL-terminated list of hook sets, e.g.
       static const http_hooks auth = {.before = check_token};
       static const http_hooks* const api_hooks[] = {&auth, NULL};
   They run in this order: server, outer groups to inner ones, the route
   (and `after` in the reverse order). They run on the reactor, so they must
   not block (a hook that has to wait: before_async, below). */
typedef enum { HTTP_NEXT, HTTP_DONE } http_hook_result;
typedef struct {
    int status;                /* status of the response sent (0: none was) */
    uint64_t bytes_in;         /* bytes received for this request (head and body) */
    uint64_t bytes_out;        /* bytes of the response handed to the kernel */
    int64_t duration_us;       /* from the request's first byte to now */
    const char* outcome;       /* "ok"; "rejected" (an error status we sent: 4xx/5xx);
                                  or how it ended early: "timeout", "client_gone",
                                  "too_slow", "limit", "shutdown" */
} http_request_info;
typedef struct http_hooks {
    /* Once the route is known, before the request body is read (so an auth
       check can refuse an upload before it starts; Expect: 100-continue is
       answered only after every `before` said HTTP_NEXT). Return HTTP_DONE
       after responding (http_respond) to skip the handler. Also called for
       a CORS preflight (OPTIONS with Origin and Access-Control-Request-
       Method) to a path that has routes for other methods only: a hook that
       answers it replaces the 405. */
    http_hook_result (*before)(http_ctx* x);
    /* Just before the response head is written: add headers here. */
    void (*on_response_head)(http_ctx* x, int status);
    /* Exactly once per request (one whose head arrived), whatever happened:
       after the response is sent, or when the request ended early. For a
       WebSocket, once when it closes (status 101). Hooks of the matched
       route and groups run only if one matched; the server's always run. */
    void (*after)(http_ctx* x, const http_request_info* info);
    const void* arg;           /* for the functions above: http_hook_arg(x) */
    /* A `before` hook that can wait: a coroutine like a streaming handler,
       whose task struct (HTTP_TASK first) is before_task_size bytes. It may
       await jobs (http_offload), the HTTP client and timers, but not the
       request body (it isn't read yet). To answer instead of the handler, it
       responds and ends; ending without responding lets the request go on.
       It runs after this set's `before` (if that said HTTP_NEXT), and the
       later hooks wait for it. Pass values on with http_local_set(). If the
       client leaves, it is stopped (its cco_finalize runs).
           struct auth_task { HTTP_TASK; http_client* c; };
           static int check_session(void* p) {
               struct auth_task* t = p;
               cco_async (t) {
                   t->c = http_client_request(t->x, &(http_client_options){.url = ...});
                   cco_await(http_client_done(t->x, t->c));
                   if (http_client_status(t->c) != 200)
                       http_respond(t->x, 401, "text/plain", "who are you?\n", 13);
               cco_finalize:
                   http_client_free(t->c);
               }
               return cco_DONE;
           }
           static const http_hooks auth = {.before_async = check_session,
                                           .before_task_size = sizeof(struct auth_task)}; */
    http_stream_fn before_async;
    size_t before_task_size;
} http_hooks;

typedef struct http_route {
    const char* method;        /* "GET", "POST", ... or NULL for any method */
    const char* pattern;       /* e.g. "/users/:id", or "/static/" followed by "*path";
                                  for a group, a prefix ending in "/" (e.g. "/api/") */
    http_handler_fn handle;    /* buffered handler, or ... */
    http_stream_fn  stream;    /* ... streaming handler coroutine, or ... */
    http_stream_fn  websocket; /* ... WebSocket handler coroutine */
    size_t task_size;          /* streaming/WebSocket: sizeof the task struct */
    size_t body_limit;         /* buffered: max request body (0 = default) */
    int rate_limit;            /* requests per second per client address on this route,
                                  counted separately from the server-wide limit (0 = none) */
    int rate_burst;            /* ... and its burst (0 = the server's rate_burst) */
    const http_hooks* const* hooks;  /* this route's (or group's) hooks, NULL-terminated */
    void* data;                /* for its handler: http_route_data(x) */
    const struct http_route* group;  /* a group: routes matched against the rest of the
                                  path (they start with "/"), up to 4 levels deep */
    int timeout_ms;            /* the response must start within this time of the
                                  request's head, while waiting hooks (before_async) and
                                  a streaming handler run; else they are stopped and the
                                  answer is 503. On a group: for its routes that set
                                  none. 0: no limit. (Buffered handlers answer as soon
                                  as they're called: only their waiting hooks count.) */
} http_route;

/* An error response (404, 405, 408, 413, 429, 431, 503, 500, 400) is about
   to be sent: respond with http_respond(x, status, ...) to replace the
   built-in text (e.g. with JSON). The status can't be changed; if nothing is
   sent, the built-in response is. */
typedef void (*http_error_fn)(http_ctx* x, int status);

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

    const http_hooks* const* hooks;  /* hooks for every request, NULL-terminated (or NULL) */
    void* app;                 /* application state, for handlers and hooks: http_app(x) */
    http_error_fn error_page;  /* custom error responses (or NULL) */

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

    /* Linux hardening (docs/THREAT_MODEL.md). */
    const char* user;          /* after binding, run as this user (start as root, e.g. for
                                  port 80); also sets no_new_privs. NULL (default): stay */
    const char* group;         /* ... and this group (default: the user's own) */
    int seccomp;               /* HTTP_SECCOMP_ON: once started, only the system calls the
                                  server makes are allowed (others fail with EPERM; handlers
                                  can't open sockets or files); HTTP_SECCOMP_LOG: allowed but
                                  logged by the kernel; HTTP_SECCOMP_OFF (default) */

    /* Upgrades without refusing a connection (Linux): a Unix socket path. A
       new server started with the same path takes the listening sockets of
       the one running there, which then drains (drain_ms) and exits. Also:
       systemd socket activation (LISTEN_FDS) is used when present. */
    const char* handoff;

    /* Buffers (sizes in bytes). Smaller ones cost less memory per connection:
       in_buffer_size for every open connection, out_buffer_size and
       header_buffer_size for each request in progress (a WebSocket or event
       stream that waits with nothing to send keeps a 4 KB response buffer). */
    size_t in_buffer_size;     /* socket reads (16 KB; 4 KB to 64 KB); grows to 64 KB for bulk input */
    size_t out_buffer_size;    /* the response (32 KB; 8 KB to 128 KB); grows to 128 KB for bulk output */
    size_t header_buffer_size; /* the request line and headers, and parameters (8 KB; 2 KB to
                                  64 KB): a larger request head gets 431 */
} http_server_config;

enum { HTTP_SECCOMP_OFF, HTTP_SECCOMP_ON, HTTP_SECCOMP_LOG,             /* seccomp */
       HTTP_SECCOMP_CLIENT };   /* ON, plus outgoing connections (http_client_request) */
enum { HTTP_LOG_ERROR, HTTP_LOG_WARN, HTTP_LOG_INFO, HTTP_LOG_DEBUG };   /* log levels */
enum { HTTP_LOG_JSON, HTTP_LOG_TEXT };                                   /* log formats */
enum { HTTP_LOG_ACCESS, HTTP_LOG_ERRORS };                               /* log_sink channels */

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

/* Every streaming task struct starts with these two fields. The connection
   allocates the struct zeroed, sets x, and resumes it until it's done.

   IMPORTANT (stackless coroutines): local variables do not survive a
   cco_await. Anything used after an await, including inside the awaited
   condition itself (it is re-evaluated on every resume), must be a field of
   the task struct. GCC's -Wmaybe-uninitialized usually catches mistakes. */
#define HTTP_TASK cco_base base; http_ctx* x

/* Request accessors */
http_str    http_method(const http_ctx* x);
http_str    http_path(const http_ctx* x);
http_str    http_header_get(const http_ctx* x, const char* name);
http_str    http_param(const http_ctx* x, const char* name);
bool        http_query(const http_ctx* x, const char* key, char* buf, size_t cap);
http_str    http_body(const http_ctx* x);           /* buffered handlers */
/* The real client's address: from the PROXY protocol, or from X-Forwarded-For
   when the connection comes from a --trust-proxy address (walking the list
   right to left past trusted hops, so clients can't spoof it). */
const char* http_client_ip(http_ctx* x);
const char* http_scheme(http_ctx* x);   /* "https" if a trusted proxy says so */

/* Streaming request body (streaming handlers) */
bool        http_body_ready(http_ctx* x);   /* await: a chunk is ready or the body ended */
bool        http_body_done(const http_ctx* x);
http_str    http_body_take(http_ctx* x);    /* valid until the next http_body_ready();
                                               at most HTTP_SEND_MAX bytes */

/* Responses */
void        http_set_header(http_ctx* x, const char* name, const char* value);
void        http_respond(http_ctx* x, int status, const char* ctype, const void* body, size_t len);
void        http_respondf(http_ctx* x, int status, const char* ctype, const char* fmt, ...) HTTP_PRINTF(4, 5);
void        http_start(http_ctx* x, int status, const char* ctype);    /* streamed body */
bool        http_send(http_ctx* x, const void* data, size_t len);      /* await: all-or-nothing */
bool        http_sendf(http_ctx* x, const char* fmt, ...) HTTP_PRINTF(2, 3);
void        http_end(http_ctx* x);
#define HTTP_SEND_MAX (OUT_CAP - 64)   /* largest single http_send() (whatever out_buffer_size is) */
/* A streamed body whose length is known up front: Content-Length instead of
   chunked encoding (a file, a download). The sends after it may add up to
   `length` bytes; more is dropped, and a body that ends short closes the
   connection (the client sees it incomplete). Never a body for HEAD, 204, 304. */
void        http_start_length(http_ctx* x, int status, const char* ctype, uint64_t length);

/* Sending more than fits, without keeping a position in the task struct:

   http_send_all: a buffer of any size, sent piece by piece as the output
   buffer empties; true once it is all queued. The position is kept in the
   request, so the buffer (data and len) must be the same on every resume:
   static data, the heap, or a field of the task struct, never a local.
       cco_await(http_send_all(x, t->report, t->report_len));

   http_send_from: a producer callback fills the output buffer directly:
   fn(arg, buf, cap) writes at most cap bytes (cap >= HTTP_FILL_MIN) and
   returns how many, 0 when it has no more, or -1 to abort the response (the
   connection closes and the client sees it incomplete). It is called again
   until it returns 0 or -1; its state lives in arg (the task struct, usually).
       cco_await(http_send_from(x, next_row, t));
   Both need the response started or start a 200 application/octet-stream. */
typedef long (*http_fill_fn)(void* arg, char* buf, size_t cap);
#define HTTP_FILL_MIN 1024
bool        http_send_all(http_ctx* x, const void* data, size_t len);      /* await */
bool        http_send_from(http_ctx* x, http_fill_fn fn, void* arg);       /* await */

/* ---- Helpers: query strings, forms, cookies, JSON, redirects ----
   Query and form values are decoded (%XX, + as space) into the caller's
   buffer; false if the key is missing or the value doesn't fit. Keys are
   compared decoded. The _int versions accept a whole decimal integer only. */
bool        http_query_int(const http_ctx* x, const char* key, long long* out);
/* Every pair in order, raw (still encoded: see http_url_decode), repeated
   keys included:  size_t it = 0; http_str k, v; while (http_query_next(x, &it, &k, &v)) ... */
bool        http_query_next(const http_ctx* x, size_t* it, http_str* key, http_str* value);
int         http_url_decode(http_str s, char* buf, size_t cap);   /* length, or -1 if it doesn't fit */
/* Forms: a buffered body with Content-Type application/x-www-form-urlencoded
   (anything else reads as an empty form). */
bool        http_form(const http_ctx* x, const char* key, char* buf, size_t cap);
bool        http_form_int(const http_ctx* x, const char* key, long long* out);
bool        http_form_next(const http_ctx* x, size_t* it, http_str* key, http_str* value);

/* Cookies. http_cookie: the value sent by the client (quotes removed), or
   {NULL, 0}. http_set_cookie adds a Set-Cookie header with safe defaults:
   HttpOnly, SameSite=Lax, Path=/, Secure when the request came over HTTPS
   (a trusted proxy said so); false (and nothing set) if the name isn't a
   token, the value has characters a cookie can't hold (space, quote, comma,
   semicolon, backslash, controls: encode it first), or headers are full. */
enum { HTTP_SAMESITE_LAX, HTTP_SAMESITE_STRICT, HTTP_SAMESITE_NONE };   /* NONE implies Secure */
enum { HTTP_COOKIE_SECURE_AUTO, HTTP_COOKIE_SECURE_ALWAYS, HTTP_COOKIE_SECURE_NEVER };
#define HTTP_COOKIE_EXPIRE (-1)        /* max_age: remove the cookie */
typedef struct {
    long long max_age;                 /* seconds; 0: until the browser closes; HTTP_COOKIE_EXPIRE */
    const char* path;                  /* NULL: "/" */
    const char* domain;                /* NULL: this host only */
    int same_site;                     /* HTTP_SAMESITE_* (default Lax) */
    int secure;                        /* HTTP_COOKIE_SECURE_* (default: auto) */
    bool script_access;                /* true: no HttpOnly (JavaScript may read it) */
} http_cookie_opts;
http_str    http_cookie(const http_ctx* x, const char* name);
bool        http_set_cookie(http_ctx* x, const char* name, const char* value, const http_cookie_opts* opts);

/* JSON writer. Strings are escaped (also <, > and &, so the output can sit
   in an HTML page), invalid UTF-8 becomes U+FFFD, NaN and infinities null.
   Misuse (a value without a key in an object, unbalanced ends, more than 64
   levels) or running out of memory is remembered: http_json_respond then
   answers 500 instead, and http_json_text returns {NULL, 0}.
       http_json j; http_json_init(&j);
       http_json_object(&j);
       http_json_key(&j, "id");   http_json_int(&j, 42);
       http_json_key(&j, "tags"); http_json_array(&j); http_json_string(&j, "a"); http_json_end(&j);
       http_json_end(&j);
       http_json_respond(x, 200, &j);           // sends it and frees the buffer */
typedef struct {
    char* buf;
    size_t len, cap;
    unsigned long long in_array, has_items;    /* one bit per level */
    int depth;
    bool after_key, err;
} http_json;
void        http_json_init(http_json* j);
void        http_json_object(http_json* j);
void        http_json_array(http_json* j);
void        http_json_end(http_json* j);       /* closes the innermost object or array */
void        http_json_key(http_json* j, const char* key);
void        http_json_string(http_json* j, const char* s);          /* NULL: null */
void        http_json_stringn(http_json* j, const char* s, size_t n);
void        http_json_int(http_json* j, long long v);
void        http_json_double(http_json* j, double v);
void        http_json_bool(http_json* j, bool v);
void        http_json_null(http_json* j);
void        http_json_raw(http_json* j, const char* json);           /* already JSON: not checked */
http_str    http_json_text(const http_json* j);                      /* the document, if complete */
void        http_json_respond(http_ctx* x, int status, http_json* j);   /* application/json; frees */
void        http_json_free(http_json* j);

/* JSON reader: the buffered request body parsed by yyjson (strict RFC 8259),
   or NULL if it isn't JSON. Parsed once, freed with the request; read it
   with yyjson's API (#include <cerveur/yyjson.h>, or yyjson/yyjson.h):
       yyjson_val* root = yyjson_doc_get_root(http_json_body(x));
       const char* name = yyjson_get_str(yyjson_obj_get(root, "name"));
   Only in builds with yyjson (CMake and Meson: on by default; by hand:
   -DHTTP_YYJSON and yyjson/yyjson.c, from deploy/fetch_deps.sh). */
struct yyjson_doc;
struct yyjson_doc* http_json_body(http_ctx* x);

void        http_redirect(http_ctx* x, int status, const char* location);   /* 301/302/303/307/308 */
/* Does the Accept header allow this media type ("application/json")? Wildcards
   and q-values count (q=0 refuses); no Accept header allows anything. */
bool        http_accepts(const http_ctx* x, const char* type);

/* multipart/form-data uploads (RFC 7578), read as a stream in a streaming
   handler: each part's headers, then its data in pieces, so a large upload
   never sits in memory.
       struct upload_task { HTTP_TASK; http_multipart* m; http_str d; };
       ...
       t->m = http_multipart_begin(x, NULL);     // NULL: not multipart/form-data
       if (!t->m) { http_respond(x, 400, ...); cco_return; }
       for (;;) {
           cco_await(http_multipart_ready(x, t->m));
           int ev = http_multipart_next(t->m, &t->d);
           if (ev == HTTP_MP_PART) ...          // a new part: http_multipart_name() etc.
           else if (ev == HTTP_MP_DATA) ...     // t->d: the next piece of its data
           else break;                          // HTTP_MP_END, or HTTP_MP_ERROR
       }
   A piece, and the part's name, filename and headers, are valid until the
   next http_multipart_ready(). The filename is as the client sent it: never
   use it as a path (make your own name). Quoted names and filenames are
   returned as sent, backslashes included (browsers send a '"' as %22, and
   older ones sent whole Windows paths). On HTTP_MP_ERROR, answer
   http_multipart_status() (400 or 413). The parser is freed with the
   request. Nested multipart parts are refused. */
typedef struct {
    int max_parts;             /* 0: 100 */
    size_t max_header_size;    /* one part's headers; 0: 8 KB (at most 64 KB) */
    uint64_t max_body;         /* the whole body; 0: 64 MiB (UINT64_MAX: no limit) */
} http_multipart_options;
typedef struct http_multipart http_multipart;
enum { HTTP_MP_PART, HTTP_MP_DATA, HTTP_MP_END, HTTP_MP_ERROR };
http_multipart* http_multipart_begin(http_ctx* x, const http_multipart_options* o);
bool        http_multipart_ready(http_ctx* x, http_multipart* m);           /* await */
int         http_multipart_next(http_multipart* m, http_str* data);
http_str    http_multipart_name(const http_multipart* m);          /* the form field's name */
http_str    http_multipart_filename(const http_multipart* m);      /* {NULL, 0}: not a file */
http_str    http_multipart_content_type(const http_multipart* m);  /* {NULL, 0}: none given */
http_str    http_multipart_header(const http_multipart* m, const char* name);   /* any case */
const char* http_multipart_error(const http_multipart* m);         /* after HTTP_MP_ERROR */
int         http_multipart_status(const http_multipart* m);        /* ... 400 or 413 */
/* Buffered handlers: the first field with this name of a multipart/form-data
   body, whole (decoded nowhere: as sent), NUL-terminated; false if missing,
   if it doesn't fit, or if the body isn't valid multipart/form-data. */
bool        http_multipart_field(const http_ctx* x, const char* name, char* buf, size_t cap);

/* Typed headers. http_header_int: the first such header, a whole decimal
   integer (no spaces, no sign but "-"), else false. */
bool        http_header_int(const http_ctx* x, const char* name, long long* out);
/* Comma-separated lists ("gzip;q=0.8, br, *;q=0"): each item without its
   parameters, and its q-value in thousandths (1000 if it has none; 0 if it
   is malformed, which refuses). Quoted strings may hold commas.
       size_t it = 0; http_str item; int q;
       while (http_list_next(http_header_get(x, "accept-encoding"), &it, &item, &q)) ... */
bool        http_list_next(http_str value, size_t* it, http_str* item, int* q);
/* The q-value (0-1000) a list header gives a token, over all its lines, case
   ignored: the token's own, else that of "*", else 0 (not acceptable); -1 if
   the request has no such header. http_header_q(x, "accept-encoding", "br") */
int         http_header_q(const http_ctx* x, const char* name, const char* token);

/* Static files: a route serving the files under a directory.
       static const http_static_options assets = {.root = "./public", .index = true};
       static const http_route routes[] = {
           HTTP_STATIC("/assets/", &assets),       // GET and HEAD /assets/<path>
           ...
   GET and HEAD; the content type from the extension; ETag and Last-Modified,
   with 304 for If-None-Match / If-Modified-Since; one byte range (206, or
   416 if unsatisfiable; If-Range honoured); never a directory listing.
   Refused with 404: "." and ".." segments, hidden names (starting with "."),
   empty segments, backslashes, colons, control characters, Windows device
   names (CON, NUL, COM1, ...), 8.3 short names, names ending in "." or " "
   (on every platform, so a site behaves the same everywhere), and anything
   that isn't a regular file. Files are opened beneath the root: on Linux
   with openat2(RESOLVE_BENEATH) (5.6+; before that, symbolic links are
   refused altogether), on Windows by checking the opened file's final path.
   Opening and reading happen on the worker pool, never on the reactor. */
typedef struct {
    const char* root;              /* the directory served */
    const char* cache_control;     /* Cache-Control value; NULL: "no-cache" (revalidate:
                                      a 304 when unchanged); "" sends none */
    bool index;                    /* a directory serves its index.html (a path without
                                      the trailing "/" is redirected to it) */
    bool precompressed;            /* serve file.br or file.gz, made beforehand, next to
                                      file, when Accept-Encoding takes it (not for Range
                                      requests); responses say Vary: Accept-Encoding */
} http_static_options;
int         http_static_serve(void* task);
#define HTTP_STATIC_TASK_SIZE ((size_t)2048)
#define HTTP_STATIC(prefix, opts) \
    {"GET", prefix "*path", NULL, http_static_serve, NULL, HTTP_STATIC_TASK_SIZE, 0, 0, 0, NULL, \
     (void*)(opts), NULL, 0}
/* The content type for a file name's extension ("application/octet-stream"
   if unknown). */
const char* http_content_type(const char* name);

/* Logging, metrics. http_log writes to the error log, rate-limited (the same
   format string at most 10 times a second per reactor), with the request
   ID. Reactor threads only (handlers, hooks). */
void        http_log(http_ctx* x, int level, const char* fmt, ...) HTTP_PRINTF(3, 4);
int         http_log_reopen(void);              /* reopen log files (after rotation; SIGHUP does it) */
/* The metrics in Prometheus text format, for exposing them yourself (the
   admin listener serves them at /metrics). Writes at most cap bytes and
   returns the full length, like snprintf. Any thread. */
size_t      http_metrics_write(char* buf, size_t cap);

/* Application state, route data, and values passed from hooks to handlers. */
void*       http_app(const http_ctx* x);           /* http_server_config.app */
void*       http_route_data(const http_ctx* x);    /* the route's data, or its group's */
const void* http_hook_arg(const http_ctx* x);      /* in a hook: its http_hooks.arg */
/* Per-request slots: get a key once at startup (up to 8 in all; -1 when none
   is left), then set a value in a hook and read it in the handler. Cleared
   for every request. */
int         http_local_key(void);
void        http_local_set(http_ctx* x, int key, void* value);
void*       http_local_get(const http_ctx* x, int key);

/* Built-in hooks (each optional), e.g.
       static const http_hooks req_id = HTTP_REQUEST_ID_HOOKS;
   Request ID: takes X-Request-Id from a --trust-proxy peer (1 to 64
   characters of [A-Za-z0-9._-]), otherwise makes one up; sends it back in
   X-Request-Id, and http_request_id(x) returns it. */
http_hook_result http_request_id_before(http_ctx* x);
void        http_request_id_head(http_ctx* x, int status);
#define HTTP_REQUEST_ID_HOOKS {http_request_id_before, http_request_id_head, NULL, NULL, NULL, 0}
const char* http_request_id(const http_ctx* x);    /* "" before the hook ran */
/* The same, with the request's trace ID (below) as its request ID. */
extern const char http_request_id_from_trace[];
#define HTTP_REQUEST_ID_TRACE_HOOKS {http_request_id_before, http_request_id_head, NULL, \
                                     http_request_id_from_trace, NULL, 0}

/* Trace context (W3C Trace Context): the request's trace ID (32 lowercase hex
   digits) and this server's span ID for it (16). They come from a
   traceparent header only when the peer is a trusted proxy (--trust-proxy)
   and the header is valid (version, lengths, lowercase hex, IDs not all
   zeros; one header): otherwise a new trace starts. Worked out on first use,
   so requests that don't ask pay nothing. http_client_request() sends
   traceparent (the trace ID, a new span ID, the flags) and a trusted
   tracestate on every outgoing request, unless its headers set traceparent;
   once known, the trace ID is in the access log. */
const char* http_trace_id(http_ctx* x);
const char* http_span_id(http_ctx* x);
/* CORS: allows the listed origins (exact match; "*" for any, never with
   credentials). Answers preflight OPTIONS requests (403 for other origins),
   and adds Access-Control-Allow-Origin to responses for allowed ones. */
typedef struct {
    const char* const* origins;    /* NULL-terminated list, e.g. "https://app.example.com" */
    const char* methods;           /* preflight: allowed methods (default "GET, POST, PUT,
                                      PATCH, DELETE") */
    const char* headers;           /* preflight: allowed request headers (default: none) */
    int max_age;                   /* preflight: seconds browsers may cache it (default 0) */
    bool credentials;              /* Access-Control-Allow-Credentials: true */
} http_cors_options;
http_hook_result http_cors_before(http_ctx* x);
void        http_cors_head(http_ctx* x, int status);
#define HTTP_CORS_HOOKS(opts) {http_cors_before, http_cors_head, NULL, (opts), NULL, 0}
/* Security headers: X-Content-Type-Options: nosniff, Referrer-Policy,
   X-Frame-Options, and if set Content-Security-Policy and (only when
   http_scheme() is "https") Strict-Transport-Security. opts may be NULL. */
typedef struct {
    const char* content_security_policy;   /* default: none */
    const char* referrer_policy;           /* default "strict-origin-when-cross-origin" */
    const char* frame_options;             /* default "DENY" */
    int hsts_max_age;                      /* seconds; 0 (default): no HSTS */
    bool hsts_include_subdomains;
} http_security_options;
void        http_security_head(http_ctx* x, int status);
#define HTTP_SECURITY_HEADERS_HOOKS(opts) {NULL, http_security_head, NULL, (opts), NULL, 0}

/* Timers, for streaming and WebSocket handlers. A handler can wait for a
   timer and other events at once:
       cco_await(ws_recv_ready(x) || http_timer_done(x, &t->tick));
   While a handler waits on a timer, the connection's idle timeout is paused. */
typedef struct { int64_t when; } http_timer;
void http_timer_start(http_ctx* x, http_timer* t, int64_t ms);
bool http_timer_done(http_ctx* x, http_timer* t);                  /* await */
bool http_timer_expired(const http_ctx* x, const http_timer* t);   /* check only */
#define http_sleep(x, t, ms) do { http_timer_start(x, t, ms); cco_await(http_timer_done(x, t)); } while (0)

/* WebSocket (RFC 6455). A route with .websocket upgrades the connection and
   runs the handler coroutine. The server unmasks and reassembles fragmented
   messages, validates UTF-8 in text messages, answers pings, and runs the
   close handshake; protocol violations close with the proper status code.
   Once the close handshake completes, the handler is stopped (its
   cco_finalize block runs). */
enum { WS_TEXT = 1, WS_BINARY = 2 };
typedef struct { int opcode; const char* data; size_t len; } ws_message;
bool       ws_recv_ready(http_ctx* x);     /* await: a message arrived, or the connection closed */
bool       ws_has_message(const http_ctx* x);
ws_message ws_recv(http_ctx* x);           /* valid until the next ws_recv_ready() */
bool       ws_closed(const http_ctx* x);   /* closed, and no messages left to read */
int        ws_close_code(const http_ctx* x);   /* peer's code; 1006 if dropped */
bool       ws_send(http_ctx* x, int opcode, const void* data, size_t len);   /* await */
bool       ws_sendf(http_ctx* x, const char* fmt, ...) HTTP_PRINTF(2, 3);
void       ws_close(http_ctx* x, int code, const char* reason);

/* Publish/subscribe between connections, across all reactor threads.
   Any handler can publish. Streaming and WebSocket handlers can subscribe
   (up to 16 topics) and then wait for messages, alone or together with other
   events:
       cco_await(ws_recv_ready(x) || ps_ready(x));
   Messages from one publisher arrive in order. Publishing never blocks: a
   subscriber's mailbox grows with its backlog, and if it falls too far
   behind, its oldest messages are dropped and counted (ps_lagged): every
   message is either delivered or reported as skipped. Subscriptions end
   automatically with the handler, and follow the connection when it
   migrates to another thread. */
typedef struct { const char* topic; int opcode; const char* data; size_t len; } ps_message;
int        ps_publish(const char* topic, int opcode, const void* data, size_t len);  /* -> subscribers reached */
bool       ps_subscribe(http_ctx* x, const char* topic);
void       ps_unsubscribe(http_ctx* x, const char* topic);
bool       ps_ready(http_ctx* x);          /* await: a message is waiting */
ps_message ps_recv(http_ctx* x);           /* valid until the next ps_ready() */
unsigned   ps_lagged(http_ctx* x);         /* messages dropped since the last call */

/* Blocking work on the worker pool (--blocking-threads, default 16), so a
   slow call (a database client, file I/O, a CPU-heavy computation) doesn't
   stall the reactor and every other connection on it. From a streaming or
   WebSocket handler:
       http_blocking(x, &t->job, lookup, t);     // runs lookup(t) on a worker, resumes here
   or start it and wait for it together with other events:
       http_offload(x, &t->job, lookup, t);
       cco_await(http_job_done(x, &t->job) || http_timer_done(x, &t->deadline));
   fn runs on another thread: it may use arg and ps_publish(), but no other
   function of this API. Keep what it uses in the task struct (or the heap).
   If the handler ends before the job does (the client left, shutdown), the
   job still runs to completion and the task struct is freed only after it;
   the handler's cco_finalize block runs right away, so it must not free what
   a running job uses. With j == NULL (or from a buffered handler) the job is
   detached: nothing waits for it and arg must outlive it. Jobs that have not
   started when the server shuts down are dropped. While a handler has jobs
   running, its connection stays on its reactor (no rebalancing). */
typedef void (*http_job_fn)(void* arg);
typedef struct { int state; } http_job;       /* zero-initialized: no job */
void http_offload(http_ctx* x, http_job* j, http_job_fn fn, void* arg);
bool http_job_done(http_ctx* x, const http_job* j);               /* await */
#define http_blocking(x, j, fn, arg) \
    do { http_offload(x, j, fn, arg); cco_await(http_job_done(x, j)); } while (0)

/* ---- HTTP client ----
   Requests to other servers from streaming and WebSocket handlers. The
   exchange runs on the worker pool (name lookup, connecting, sending,
   reading: --blocking-threads bounds how many run at once), never on the
   reactor; the handler awaits it like any job:

       struct task { HTTP_TASK; http_client* c; };
       ...
       cco_async (t) {
           t->c = http_client_request(x, &(http_client_options){.url = "http://10.0.0.5:8080/api/users"});
           cco_await(http_client_done(x, t->c));
           if (http_client_status(t->c) == 200) {
               http_str body = http_client_body(t->c);
               ...
           }
           cco_finalize:
           http_client_free(t->c);
       }

   http:// only (TLS belongs to a proxy or sidecar). Idle connections are kept
   per host and port (up to 8 each, 30 s) and reused; a request on one that
   turns out closed is retried once on a new connection, if its method is
   idempotent. Limits: a 16 KB response head, 64 headers, max_body. With
   .stream, http_client_done() waits for the head only, and the body comes in
   pieces: cco_await(http_client_body_ready(x, c)), then http_client_body_take(). */
typedef struct {
    const char* method;            /* NULL: "GET" */
    const char* url;               /* "http://host[:port]/path?query" */
    const char* headers;           /* extra "Name: value\r\n" lines, or NULL (not Host,
                                      Content-Length, Transfer-Encoding or Connection) */
    const void* body;              /* request body (copied), body_len bytes */
    size_t body_len;
    int connect_timeout_ms;        /* 0: 5000 */
    int timeout_ms;                /* the whole exchange, head and body; 0: 30000 */
    size_t max_body;               /* largest response body; 0: 8 MiB (with .stream:
                                      no limit, pieces of up to 64 KB) */
    bool stream;                   /* the body in pieces instead of whole */
} http_client_options;
typedef struct http_client http_client;
/* Starts the request (the options are copied). NULL only without memory. */
http_client* http_client_request(http_ctx* x, const http_client_options* o);
bool        http_client_done(http_ctx* x, http_client* c);             /* await */
int         http_client_status(const http_client* c);   /* 0: it failed (http_client_error) */
const char* http_client_error(const http_client* c);    /* NULL, or what went wrong */
http_str    http_client_header(const http_client* c, const char* name);    /* first, any case */
http_str    http_client_body(const http_client* c);     /* the whole body (not .stream) */
bool        http_client_body_ready(http_ctx* x, http_client* c);       /* await (.stream) */
http_str    http_client_body_take(http_client* c);      /* the next piece, until the next await;
                                                           {NULL, 0} at the end or after an error */
bool        http_client_body_done(const http_client* c);
/* In cco_finalize (or once done); NULL is fine. Safe while the exchange runs:
   it is then released when it finishes. */
void        http_client_free(http_client* c);

/* ---- Testing without sockets ----
   Runs an application in the test's own thread, on connections that are
   buffers in memory: the real parser, router, hooks, handlers (buffered,
   streaming, WebSocket), limits and logs, with a clock that only moves when
   the test says so. No port, no thread, no network.

       http_test* t = http_test_start(NULL, routes);      // NULL: default settings
       http_test_response res;
       assert(http_test_request(t, "GET", "/users/42", NULL, NULL, 0, &res) == 200);
       assert(http_str_eq(http_test_header(&res, "content-type"), "application/json"));
       http_test_stop(t);

   One test application at a time per process, and not next to
   http_server_run(). Blocking jobs (http_offload) run inline. Pointers in a
   response stay valid until the next call on its connection. */
typedef struct http_test http_test;
typedef struct http_test_conn http_test_conn;
typedef struct {
    int status;                /* 0: no complete response */
    http_str head;             /* status line and headers, as sent */
    http_str body;             /* the body, de-chunked */
} http_test_response;

http_test* http_test_start(const http_server_config* cfg, const http_route* routes);  /* NULL: invalid settings */
void       http_test_stop(http_test* t);
/* One request on the test's own keep-alive connection (a new one if the
   server closed it). headers: "Name: value\r\n" lines, or NULL; Host and
   Content-Length are added unless given. The response's status, or -1 if
   the connection closed without one, or 0 if none came (a handler waiting:
   see http_test_advance). */
int        http_test_request(http_test* t, const char* method, const char* target, const char* headers,
                             const void* body, size_t len, http_test_response* res);
http_str   http_test_header(const http_test_response* res, const char* name);   /* first one, any case */
/* The fake clock: move it forward, firing handler timers and timeouts. */
void       http_test_advance(http_test* t, int64_t ms);
int64_t    http_test_now(const http_test* t);                  /* ms */

/* Connections of their own: pipelining, raw bytes, several clients. */
http_test_conn* http_test_connect(http_test* t, const char* client_ip);   /* NULL: 127.0.0.1 */
void       http_test_send(http_test_conn* tc, const void* data, size_t len);            /* raw bytes */
void       http_test_send_request(http_test_conn* tc, const char* method, const char* target,
                                  const char* headers, const void* body, size_t len);
/* The next complete response: 1, or 0 if there is none yet (*res then holds
   what has arrived of it: status and head once they're there, the body so far,
   e.g. a server-sent event stream), or -1 if the connection closed first. */
int        http_test_next(http_test_conn* tc, http_test_response* res);
http_str   http_test_received(http_test_conn* tc);     /* raw bytes from the current response on */
void       http_test_shutdown(http_test_conn* tc);     /* the client sends nothing more (half-close) */
void       http_test_close(http_test_conn* tc);        /* the client goes away */
bool       http_test_closed(http_test_conn* tc);       /* the server closed the connection */
/* WebSocket, after a 101 response: send a (masked) message, read the next frame. */
void       http_test_ws_send(http_test_conn* tc, int opcode, const void* data, size_t len);
int        http_test_ws_recv(http_test_conn* tc, ws_message* msg);     /* 1, 0 none yet, -1 closed */

static inline bool http_str_eq(http_str s, const char* lit) {
    size_t n = strlen(lit);
    return s.len == n && memcmp(s.ptr, lit, n) == 0;
}

#ifdef __cplusplus
}
#endif

#endif /* SERVER_H */
