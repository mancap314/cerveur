# Routes, handlers and hooks

Route tables, groups, handlers, hooks (middleware), application and per-request state, the built-in hooks (request ID, trace context, CORS, security headers).

Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run
`python3 docs/gen_api.py`. [All pages](README.md).

### `http_str`, `http_header`, `http_ctx`

```c
typedef struct { const char* ptr; size_t len; } http_str;
typedef struct { http_str name, value; } http_header;
typedef struct http_ctx http_ctx;
```

### `http_handler_fn`, `http_stream_fn`

```c
typedef void (*http_handler_fn)(http_ctx* x);
typedef int  (*http_stream_fn)(void* task);
```

### `http_hook_result`, `http_request_info`, `http_hooks`

```c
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
```

### `http_route`

```c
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
```

### `http_app`, `http_route_data`, `http_hook_arg`, `http_local_key`, `http_local_set`, `http_local_get`

```c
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
```

### `http_request_id_before`, `http_request_id_head`, `HTTP_REQUEST_ID_HOOKS`, `http_request_id`, `HTTP_REQUEST_ID_TRACE_HOOKS`

```c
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
```

### `http_trace_id`, `http_span_id`, `http_cors_options`, `http_cors_before`, `http_cors_head`, `HTTP_CORS_HOOKS`, `http_security_options`, `http_security_head`, `HTTP_SECURITY_HEADERS_HOOKS`

```c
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
```
