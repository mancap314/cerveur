# cerveur

[![CI](https://github.com/mancap314/cerveur/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/mancap314/cerveur/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

A multi-core HTTP/1.1 server in C, built from a single source file
(`server.c`, which includes the parts in `src/`). It parses HTTP with
[llhttp](https://github.com/nodejs/llhttp) (Node.js's parser) and runs every
connection as a stackless coroutine from [STC](https://github.com/stclib/STC),
one event loop per CPU core, moving busy connections between cores when one
of them runs hot.

It runs on Linux (epoll) and on Windows 10 1703 or later (I/O completion
ports). It can be built as a stand-alone demo program or as a library for
your own C or C++ program.

## Features

- **HTTP/1.1**: keep-alive, pipelining, chunked request and response bodies,
  `Expect: 100-continue`, `413`/`431`/`400` for oversized or malformed
  requests, lingering close so error responses reach clients that are still
  uploading.
- **Router** with `:name` path parameters and a trailing `*name` wildcard;
  `404`, and `405` with an `Allow` header; `HEAD` served by `GET` routes. The
  first matching route in table order wins; a tree built at startup finds it
  at the same cost for 10 routes or 1,000.
- **Three kinds of handlers**: buffered (the whole body is read first),
  streaming (a coroutine that reads the body chunk by chunk and writes the
  response as it goes, with backpressure in both directions), and WebSocket.
- **WebSockets** (RFC 6455): fragmentation, UTF-8 validation, ping/pong,
  close handshake, keepalive pings, and detection of peers that stop reading.
- **Server-sent events** with keepalive comments.
- **File uploads**: `multipart/form-data` read as a stream, part by part,
  with limits on parts, part headers and total size.
- **Static files**: `ETag`/`Last-Modified` and `304`, byte ranges,
  `index.html`, precompressed `.br`/`.gz` variants, opened beneath their root
  so no path can leave it.
- **HTTP client** for handlers: requests to other servers on the worker pool,
  with a connection pool, timeouts, limits, and the body whole or streamed.
- **Request and response helpers**: query strings, forms, cookies with safe
  defaults, a JSON writer and reader, redirects, content negotiation, integer
  headers and comma-separated header lists with q-values.
- **Tests without sockets**: the real connection loop on in-memory buffers
  with a fake clock, for an application's own C tests.
- **Timers** a handler can wait on, alone or together with other events.
- **Blocking work on a worker pool**: a handler hands a slow call (a database
  client, file I/O, a heavy computation) to a pool of threads and awaits the
  result, so its reactor keeps serving every other connection.
- **Publish/subscribe between connections** on any thread (chat rooms, live
  feeds), with per-subscriber mailboxes that never block the publisher.
- **Load-based rebalancing**: every 250 ms each core measures its CPU load and,
  if it is clearly the busiest, hands its heaviest connections to the least
  loaded one, mid-request if need be.
- **Reverse-proxy aware**: the real client address from `X-Forwarded-For` (only
  from trusted proxies) or the PROXY protocol v1/v2, and
  `X-Forwarded-Proto`. TLS, HTTP/2 and HTTP/3 are left to the proxy by design;
  example configs for Caddy, nginx and HAProxy are included.
- **Limits against abuse**, on by default: connections in all and per
  client address, slow uploads and slow readers, memory for buffered bodies,
  requests per connection, and an optional rate limit per address and per
  route. See [Limits and abuse protection](#limits-and-abuse-protection).
- **Hooks (middleware) and route groups**: code before and after handlers,
  per server, group or route; request IDs, CORS and security headers
  built in; custom error pages; application state.
- **Logs and metrics**: access and error logs that never block a request,
  Prometheus metrics with per-route latency histograms, `/healthz` and
  `/readyz` on a separate admin listener.
- **Graceful shutdown** on SIGINT/SIGTERM (Ctrl+C / Ctrl+Break on Windows).

## How it works

**One reactor per core.** The server starts one thread per CPU (or as many as
you ask for), each pinned to its core with its own event loop. On Linux every
reactor has its own `SO_REUSEPORT` listener and epoll set, so the kernel
spreads new connections. On Windows every reactor has an I/O completion port;
reactor 0 accepts with `AcceptEx` and deals connections out round-robin.

**One coroutine per connection.** A connection is an STC stackless coroutine:
a plain struct plus a `switch`-based resume point. An idle connection costs
about 17 KB (its 16 KB input buffer and ~660 bytes of state); a request in
progress adds a 44 KB context (header space and response buffer), recycled
between requests. A WebSocket or event stream waiting with nothing to send
keeps a 4 KB response buffer instead of 16 KB. The three sizes are settings:
`--read-buffer` (4–64 KB), `--response-buffer` (8–128 KB) and
`--header-buffer` (2–64 KB; a request head larger than it gets `431`). A
send larger than the response buffer grows it, so `HTTP_SEND_MAX` doesn't
depend on it. The coroutine reads the request head, routes it, runs the
handler, flushes the response, and loops for keep-alive. It is only resumed
when its socket is ready, its timer fires or pub/sub mail arrives, so there
is no thread per connection and no locking on the request path.

**Handlers are coroutines too.** A streaming or WebSocket handler awaits
events with `cco_await`: a body chunk (`http_body_ready`), room in the output
buffer (`http_send`), a WebSocket message (`ws_recv_ready`), a timer
(`http_timer_done`) or pub/sub mail (`ps_ready`), or any combination of them.
While it waits, the connection does the I/O it is waiting for. A handler that
writes faster than the client reads is simply resumed less often.

**Migration is a pointer handoff.** Because a suspended connection, including
its handler, is just a struct, moving it to another core means passing a
pointer through that core's inbox. On Windows the socket must first be moved to
the other reactor's completion port, which is only possible with no I/O
pending, so the connection's posted read is cancelled first.

**I/O.** On Linux: level-triggered epoll and non-blocking `recv`/`send`. On
Windows: overlapped `WSARecv`/`WSASend` straight into the connection's buffers,
with sockets in "skip completion on success" mode so that a read that finds
data already waiting costs one call, like `recv`. Small writes between two
flushes are merged into one chunk. A connection's input buffer grows from
16 KB to 64 KB while it receives bulk data, and shrinks back when it goes idle.

**Formatting.** `http_sendf`, `http_respondf`, `ws_sendf` and the response
headers use a small built-in formatter for the common conversions (`%d %u %x
%s %c` with widths and length modifiers), falling back to `vsnprintf` for
anything else: printf was the main cost of handlers that format their output.

## Building

The server needs two dependencies, downloaded next to `server.c` at the
versions it is tested with (STC's coroutine header at a fixed commit, checked
against its SHA-256, and an llhttp release tag):

    deploy/fetch_deps.sh

or by hand (the versions are in that script):

    mkdir -p stc && curl -sSLo stc/coroutine.h \
        https://raw.githubusercontent.com/stclib/stcsingle/581b925fbeacea9c125e61c7a9e4f9a4721c2923/stc/coroutine.h
    git clone --depth 1 --branch release/v9.4.3 https://github.com/nodejs/llhttp.git

**Linux** (gcc or clang):

    gcc -std=gnu11 -O2 -Wall -pthread -Illhttp/include -o server server.c \
        llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c

**Windows** (MinGW-w64 gcc with posix threads, for example from Git Bash):

    gcc -std=gnu11 -O3 -Wall -pthread -Illhttp/include -o server.exe server.c \
        llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c -lws2_32

**CMake or Meson** build the library (static and shared), the demo
(`cerveur-demo`), and install them with the header, a CMake package and a
pkg-config file:

    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
    cmake --build build && cmake --install build --prefix /usr/local

    meson setup mbuild --buildtype=release && meson install -C mbuild

Options: `CERVEUR_BUILD_SHARED`, `CERVEUR_BUILD_STATIC`, `CERVEUR_BUILD_DEMO`,
`CERVEUR_TESTS` and `CERVEUR_HARDENING` (all on; Meson: `demo`, `tests`,
`hardening`, and `default_library` for shared and static). `ctest` or
`meson test` runs the C tests.
A program then uses it through either:

    find_package(cerveur 0.4 REQUIRED)                  # CMake
    target_link_libraries(app PRIVATE cerveur::cerveur)

    cc app.c $(pkg-config --cflags --libs cerveur)      # anything else

with `#include <cerveur/server.h>` ([deploy/consumer/](deploy/consumer/) is a
complete example).

**Hardened build.** `CERVEUR_HARDENING` (and the release builds) add
`-D_FORTIFY_SOURCE=3 -fstack-protector-strong -fstack-clash-protection
-fcf-protection` and PIE with full RELRO and a non-executable stack
(`-Wl,-z,relro,-z,now,-z,noexecstack`); with MinGW,
`-Wl,--dynamicbase,--nxcompat,--high-entropy-va`. Measured in CI, they cost
about one instruction per request (3,890.8 instead of 3,889.9), so there is
no reason to leave them out. Add them to the one-line builds above too.

Useful compile-time options:

| Option | Effect |
|---|---|
| `-DSERVER_NO_MAIN` | Build as a library: leaves out the demo routes and `main()` (see below). |
| `-DOUT_CAP=131072` | Larger starting response buffer per active request (default 32768), at the cost of memory for every open WebSocket or SSE stream. Rarely needed now: a streamed response that produces bulk data grows its buffer to 128 KB for the rest of the request. |
| `-DIO_STATS` | Count system calls per request (reads, writes, wasted calls, accepts), shown by `GET /stats` and by `bench.py`. |
| `-DTIMEOUT_MS=…`, `-DWS_PING_MS=…`, … | Shorter timers, used by the test build (`deploy/build_test_server.sh`). |

## Running the demo

    ./server [options] [port] [threads]          # defaults: 8080, one thread per CPU

| Option | Meaning |
|---|---|
| `--bind=ADDR` | Listen address (default `0.0.0.0`; `::` for dual stack; `127.0.0.1` behind a proxy). |
| `--trust-proxy=LIST` | Comma-separated addresses/CIDRs of your proxies, e.g. `127.0.0.1,::1,10.0.0.0/8`; only these may set `X-Forwarded-*` or send PROXY headers. |
| `--proxy-protocol` | Every connection starts with a PROXY v1/v2 header. |
| `--blocking-threads=N` | Worker threads for blocking jobs (default 16; 0 runs jobs inline on the reactor). |
| `--header-timeout=MS` | Time for a whole request head to arrive (default 10000). |
| `--idle-timeout=MS` | Time without a byte moving while a request is handled (default 10000). |
| `--keepalive=MS` | Idle keep-alive between requests (default 75000; at least the header timeout). |
| `--body-limit=SIZE` | Largest buffered request body, unless the route sets its own (default 1M; `K`, `M`, `G` suffixes). |
| `--ws-max-message=SIZE` | Largest incoming WebSocket message; larger ones close the connection with 1009 (default 1M). |
| `--ws-ping=MS`, `--ws-pong=MS` | Ping a quiet WebSocket after this long (default 20000), and close it if nothing answers within this (default 10000). |
| `--ws-stall=MS` | How long a WebSocket peer may take none of our data (default 60000). |
| `--sse-keepalive=MS` | Comment line on a quiet server-sent-event stream (default 20000). |
| `--linger=MS` | Lingering close: how long to discard unread input before closing (default 2000). |
| `--access-log=WHERE`, `--error-log=WHERE` | Logs: `stderr`, `stdout`, a file, or `off` (see [Logging](#logging)). |
| `--log-format=json\|text`, `--log-level=LEVEL`, `--log-query`, `--access-log-sample=N` | Log format, error-log level, query strings, sampling. |
| `--admin=ADDR:PORT`, `--drain-ms=MS` | Admin listener for `/metrics`, `/healthz`, `/readyz`; drain time on shutdown (see [Metrics](#metrics-and-health-checks)). |
| `--max-connections`, `--rate-limit`, ... | Limits: see [Limits and abuse protection](#limits-and-abuse-protection). |
| `--user=NAME`, `--group=NAME` | Linux, started as root: drop to this user (and group; default the user's) after binding and opening the logs. |
| `--seccomp[=on\|log\|client\|off]` | Linux: allow only the system calls the server makes (others fail with `EPERM`; `log` only logs them; `client` also allows outgoing connections, for the HTTP client). |
| `--print-config` | Print the settings that would be used, and exit. |

Every value is checked at startup: a bad one stops the server with a message
(exit status 2) instead of being adjusted silently. `--print-config` shows
what a deployment actually runs with.

The demo routes show every feature:

    open http://localhost:8080/chat in two browser tabs    # pub/sub chat over WebSockets
    open http://localhost:8080/ws-test                     # WebSocket echo and clock
    curl -d 'hello room' localhost:8080/rooms/lobby        # publish into the chat over HTTP
    curl -N 'localhost:8080/events?n=5'                    # server-sent events, one per second
    curl 'localhost:8080/users/42?verbose=1'               # path parameter and query string
    curl -N 'localhost:8080/stream?n=5'                    # streamed response
    curl 'localhost:8080/blocking?ms=500'                  # a blocking call run on the worker pool
    curl --data-binary @bigfile localhost:8080/echo | cmp - bigfile   # full-duplex streaming
    curl localhost:8080/stats                              # per-core load, requests, migrations

On Windows, `localhost` tries `::1` first and a refused IPv6 connection takes
about 2 s to fall back to IPv4: start the server with `--bind=::` or use
`127.0.0.1`.

## Using it from your own program (C or C++)

Build `server.c` with `-DSERVER_NO_MAIN`, include `server.h` (plain C API,
`extern "C"` for C++), and start the server with your route table:

```c
#include "server.h"

static void hello(http_ctx* x) {
    http_str name = http_param(x, "name");
    http_respondf(x, 200, "text/plain", "Hello, %.*s!\n", (int)name.len, name.ptr);
}

static const http_route routes[] = {
    {"GET", "/hello/:name", hello},     /* method, pattern, handler, ... */
    {0},
};

int main(int argc, char** argv) { return http_server_main(argc, argv, routes); }
```

    gcc -c -O2 -pthread -Illhttp/include -DSERVER_NO_MAIN server.c llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c
    g++ -std=c++17 -O2 -pthread -Illhttp/include example.cpp *.o -o example    # Windows: add -lws2_32

`http_server_main` takes the same command-line options as the demo. To set
things from code instead, fill an `http_server_config`:

```c
http_server_config cfg;
http_config_init(&cfg);                 /* safe defaults */
cfg.port = 9000;
cfg.body_limit = 8 << 20;
int rc = http_config_parse_args(&cfg, argc, argv);   /* optional: command line on top */
if (rc >= 0) return rc;                 /* --help, --print-config, or a bad option */
return http_server_run(&cfg, routes);   /* checks every value first */
```
`example.cpp` shows a buffered handler (a plain function or a capture-less
lambda), a streaming handler with a timer, and a WebSocket handler in C++. The
demo handlers in `src/demo.c` cover the rest of the API.

### Streaming handlers: the one rule

Streaming and WebSocket handlers are stackless coroutines: at each
`cco_await` the function returns, and it is called again later from the top,
jumping back to where it waited. **Local variables do not survive a
`cco_await`.** Anything needed after an await goes in the task struct (which
starts with `HTTP_TASK`); `t->x`, the request, is always valid.

<table>
<tr><th>Wrong: locals across an await</th><th>Right: state in the task struct</th></tr>
<tr><td>

```c
struct task { HTTP_TASK; };

static int count(void* p) {
    struct task* t = p;
    http_ctx* x = t->x;
    long total = 0;   /* reset on every resume */
    cco_async (t) {
        for (;;) {
            cco_await(http_body_ready(x));
            if (http_body_done(x)) break;
            total += http_body_take(x).len;
        }
        http_respondf(x, 200, "text/plain",
                      "%ld\n", total);
    }
    return cco_DONE;
}
```

</td><td>

```c
struct task { HTTP_TASK; long total; };

static int count(void* p) {
    struct task* t = p;
    http_ctx* x = t->x;   /* fine: set again each time */
    cco_async (t) {
        for (;;) {
            cco_await(http_body_ready(x));
            if (http_body_done(x)) break;
            t->total += http_body_take(x).len;
        }
        http_respondf(x, 200, "text/plain",
                      "%ld\n", t->total);
    }
    return cco_DONE;
}
```

</td></tr>
</table>

The same applies to pointers into locals (a `char buf[64]` passed to a
function that keeps it) and to the loop counter of a loop with an await
inside: `for (t->i = 0; ...)`, as in `src/demo.c`.

- **Catching it:** build with `-DHTTP_DEBUG` (and `-O0`). Before each resume
  the server fills 16 KB of stack under the handler with `0xA5` bytes and
  moves the handler's frame to a different depth, so a local read after an
  await comes back as `0xA5A5A5A5` or a crash instead of the old value, which
  otherwise is often still there and hides the bug. It writes 16 KB on every
  resume: for development and tests, not production. With
  CMake: `-DCERVEUR_DEBUG=ON`; Meson: `-Dhandler_debug=true`.
- **Sending more than fits:** `http_send` takes at most `HTTP_SEND_MAX` bytes
  (about 32 KB; more is truncated and logged). For a larger buffer,
  `cco_await(http_send_all(x, data, len))` sends it piece by piece and keeps
  its position itself; the buffer must still be there on every resume
  (static, on the heap, or in the task struct, never a local). To produce
  the body as you go, `cco_await(http_send_from(x, fill, t))` calls
  `long fill(void* arg, char* buf, size_t cap)` to write straight into the
  output buffer until it returns 0 (done) or -1 (abort: the connection is
  closed and the client sees an incomplete response).
- In C++, also avoid initialized declarations between `cco_async` and the
  awaits, since the coroutine macros jump over them. `server.h` supplies a
  C++-compatible `cco_async`; on Windows, include `<windows.h>` (if you need
  it) before `server.h`.

### File uploads (multipart/form-data)

A streaming handler reads an HTML form's upload part by part, and each file in
pieces, so a large file never sits in memory (`POST /parts` in `src/demo.c`):

```c
struct upload_task { HTTP_TASK; http_multipart* m; http_str d; int ev; FILE* f; };
static int upload(void* p) {
    struct upload_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        t->m = http_multipart_begin(x, NULL);    /* NULL: default limits */
        if (!t->m) { http_respond(x, 400, "text/plain", "not a form upload\n", 18); cco_return; }
        for (;;) {
            cco_await(http_multipart_ready(x, t->m));
            t->ev = http_multipart_next(t->m, &t->d);
            if (t->ev == HTTP_MP_PART) {
                /* http_multipart_name(), _filename(), _content_type(), _header() */
            } else if (t->ev == HTTP_MP_DATA) {
                /* t->d: the next piece of the current part's data */
            } else {
                break;                           /* HTTP_MP_END or HTTP_MP_ERROR */
            }
        }
        if (t->ev == HTTP_MP_ERROR)
            http_respondf(x, http_multipart_status(t->m), "text/plain", "%s\n", http_multipart_error(t->m));
        else
            http_respond(x, 204, NULL, "", 0);
    }
    return cco_DONE;
}
```

- A piece of data, and a part's name, filename and headers, stay valid until
  the next `http_multipart_ready()`: copy what you keep. The parser itself
  is freed with the request.
- **Never use the filename as a path.** It is exactly what the client sent
  (`../../etc/passwd` included); make your own name and keep the client's
  for display.
- Limits, in `http_multipart_options` (pass `NULL` for the defaults): at most
  100 parts (`413` beyond), 8 KB of headers per part (`400`), and 64 MiB for
  the whole body (`413`). The route's `body_limit` doesn't apply to a
  streaming handler, so `max_body` is the one that counts.
- Refused with `400`: a body that ends before the closing boundary, a part
  without a `Content-Disposition: form-data` name, folded or malformed part
  headers, and a part that is itself multipart (deprecated by RFC 7578).
- If the client stops mid-upload, the handler is stopped like any other
  streaming handler (`cco_finalize` runs: close your file there).
- In a buffered handler, `http_multipart_field(x, "name", buf, sizeof buf)`
  copies one small field of a multipart body, NUL-terminated; it returns
  false if the field is missing or doesn't fit. For forms sent as
  `application/x-www-form-urlencoded`, use `http_form` as before.

### Hooks, route groups and application state

Hooks run code around handlers, for the whole server
(`http_server_config.hooks`), a group of routes, or one route:

```c
static http_hook_result require_token(http_ctx* x) {
    if (!http_str_eq(http_header_get(x, "authorization"), "Bearer s3cret")) {
        http_respond(x, 401, "text/plain", "unauthorized\n", 13);
        return HTTP_DONE;                   /* the handler never runs */
    }
    http_local_set(x, user_key, "alice");   /* for the handler: http_local_get() */
    return HTTP_NEXT;
}
static const http_hooks auth = {.before = require_token};
static const http_hooks request_id = HTTP_REQUEST_ID_HOOKS;
static const http_hooks* const api_hooks[] = {&request_id, &auth, NULL};

static const http_route api[] = {
    {"GET",  "/me",     .handle = me},          /* GET /api/me */
    {"POST", "/upload", .handle = upload},
    {0},
};
static const http_route routes[] = {
    {"GET", "/", .handle = home},
    {.pattern = "/api/", .group = api, .hooks = api_hooks},
    {0},
};
```

- **`before`** runs once the route is known and before the request body is
  read; it can answer instead of the handler (`HTTP_DONE`). `Expect:
  100-continue` is answered only after every `before` hook agreed, so a
  refused upload is never sent.
- **`on_response_head`** runs just before the response head is written, to
  add headers.
- **`after`** runs exactly once per request, after the response is sent or
  when the request ended early, with its status, bytes in and out,
  duration, and outcome (`ok`, `rejected`, `timeout`, `client_gone`,
  `too_slow`, `limit`, `shutdown`): the place for access logs and metrics.
- Order: server, outer groups, inner groups, route (`after` in reverse).
  Hooks run on the reactor and must not block; a hook that has to wait uses
  `before_async` (below).
- **Hooks that wait** (`before_async`): a `before` hook written as a
  coroutine, like a streaming handler, that can await a job, the HTTP client
  or a timer, for instance to check a session with another service. It
  answers instead of the handler by responding, or lets the request go on
  by ending without a response; the hooks after it wait for it, and
  `100 Continue` too. It can't read the body (not accepted yet). If the
  client leaves, it is stopped and its `cco_finalize` runs.

  ```c
  struct session_task { HTTP_TASK; http_client* c; };
  static int check_session(void* p) {
      struct session_task* t = p;
      cco_async (t) {
          t->c = http_client_request(t->x, &(http_client_options){.url = "http://10.0.0.7/session",
                                                                  .headers = ...});
          cco_await(http_client_done(t->x, t->c));
          if (http_client_status(t->c) != 200)
              http_respond(t->x, 401, "text/plain", "unauthorized\n", 13);   /* stops here */
      cco_finalize:
          http_client_free(t->c);
      }
      return cco_DONE;
  }
  static const http_hooks session = {.before_async = check_session,
                                     .before_task_size = sizeof(struct session_task)};
  ```
- **Route timeouts** (`.timeout_ms` on a route or a group): the response
  must start within this time of the request's head, while waiting hooks
  and a streaming handler run; otherwise they are stopped and the client
  gets `503` (counted as `route_timeout` in `cerveur_limit_events_total`).
  The demo's `GET /account` uses both: its hook asks an auth service (the
  demo itself, `GET /auth/check`) with the HTTP client.
- **Groups** match a prefix (ending in `/`, parameters allowed) and look the
  rest of the path up in their own table, up to 4 levels deep.
- **State**: `http_server_config.app` (`http_app(x)`), `http_route.data`
  (`http_route_data(x)`, falling back to the enclosing groups'), per-request
  slots (`http_local_key()` at startup, `http_local_set/get`), and
  `http_hook_arg(x)` for a hook's own configuration.
- **Error pages**: `http_server_config.error_page` replaces the built-in
  text of 400, 404, 405, 408, 413, 429, 431, 500 and 503 responses (e.g. with
  JSON); the status can't be changed.
- **Built-in hooks**: `HTTP_REQUEST_ID_HOOKS` (`X-Request-Id`, kept only
  from `--trust-proxy` peers, else generated; `http_request_id(x)`),
  `HTTP_CORS_HOOKS(&options)` (exact origins, preflights answered, never
  reflecting an arbitrary origin), `HTTP_SECURITY_HEADERS_HOOKS(&options)`
  (`nosniff`, `Referrer-Policy`, `X-Frame-Options`, optional CSP, HSTS only
  over https).
- **Route tables are checked at startup**: a pattern without a leading `/`,
  a route with no or several handlers, a duplicate, a misplaced `*`, a group
  without a trailing `/`, a waiting hook without `before_task_size`, a
  negative `timeout_ms`: every mistake is listed and the server doesn't
  start (exit status 2).

The demo's `/api/` routes use all of this (`src/demo.c`).

### Static files

```c
static const http_static_options assets = {
    .root = "./public",
    .cache_control = "public, max-age=3600",   /* NULL: "no-cache" (revalidate each time) */
    .index = true,                             /* a directory serves its index.html */
    .precompressed = true,                     /* app.js.br / app.js.gz next to app.js */
};
static const http_route routes[] = {
    HTTP_STATIC("/assets/", &assets),          /* GET and HEAD /assets/<path> */
    {0},
};
```

- `GET` and `HEAD`, with `Content-Length` and the content type from the
  extension (`http_content_type()`); `ETag` and `Last-Modified`, answering
  `If-None-Match` and `If-Modified-Since` with `304`; one byte range (`206`,
  `416` when it can't be satisfied, `If-Range` honoured; a request for
  several ranges gets the whole file). A directory serves its `index.html`
  if `.index` is set (`/docs` is redirected to `/docs/`), and is never
  listed.
- **Precompressed files** (`.precompressed`): when the client's
  `Accept-Encoding` takes it, `app.js` is answered with `app.js.br` or
  `app.js.gz` if that file exists next to it (Brotli first at equal q-values),
  with `Content-Encoding`, the variant's own `ETag` and length, and
  `Vary: Accept-Encoding` on every response of the route. Compress the files
  when you build the site (`brotli -k`, `gzip -k`); cerveur never compresses.
  A variant is only served when the original exists, and `Range` requests get
  the original.
- Files are opened and read on the worker pool (`--blocking-threads`), in
  pieces of up to 256 KB, never on a reactor. Most files are opened and
  read whole in one job.
- **What is refused (404):** `.` and `..`, hidden names (`.git`, `.env`),
  empty segments, backslashes, colons, control characters, Windows device
  names and 8.3 short names, names ending in a dot or a space; the same on
  every platform. Files are opened beneath the root (Linux: `openat2` with
  `RESOLVE_BENEATH`, so a symbolic link may point anywhere inside the root
  but not out of it; before Linux 5.6, symbolic links are refused; Windows:
  the opened file's final path must be inside the root's). Only regular
  files are served. See [docs/THREAT_MODEL.md](docs/THREAT_MODEL.md).
- With `--seccomp`, static files still work (`openat2` and `pread64` are
  allowed).
- For a body of known length from your own handler, `http_start_length(x,
  status, type, length)` sends `Content-Length` instead of chunked encoding;
  the sends that follow can't exceed it, and a body that ends short closes
  the connection.

### HTTP client

```c
struct fetch_task { HTTP_TASK; http_client* c; };
static int fetch(void* p) {
    struct fetch_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        t->c = http_client_request(x, &(http_client_options){
            .url = "http://10.0.0.5:8080/api/users?active=1",
            .headers = "Accept: application/json\r\n",
            .timeout_ms = 2000,
        });
        cco_await(http_client_done(x, t->c));
        if (http_client_status(t->c) != 200) {
            const char* why = http_client_error(t->c);   /* NULL if the server answered */
            http_respondf(x, 502, "text/plain", "upstream: %s", why ? why : "not 200");
        } else {
            http_str users = http_client_body(t->c);
            http_respond(x, 200, "application/json", users.ptr, users.len);
        }
    cco_finalize:
        http_client_free(t->c);
    }
    return cco_DONE;
}
```

- From streaming and WebSocket handlers. `http_client_request()` returns at
  once; the name lookup, connecting, sending and reading run on the worker
  pool (`--blocking-threads` bounds how many requests are in flight), and the
  handler awaits `http_client_done()` like any job. Always call
  `http_client_free()` (from `cco_finalize`, so it runs if the client goes
  away); a request still running then finishes on the pool and is dropped.
- `http://` only: TLS belongs to a proxy or sidecar. No redirects are
  followed and no cookies kept.
- `.method` (default `GET`), `.headers` (extra `Name: value\r\n` lines;
  `Host`, `Content-Length`, `Transfer-Encoding` and `Connection` are set by
  the client and refused there), `.body` and `.body_len` (sent with
  `Content-Length`). Urls with user names, spaces or control characters,
  invalid header lines and methods are refused before anything is sent.
- **The response:** `http_client_status()` (`0` if the request failed:
  `http_client_error()` says why: refused, timed out, invalid response,
  too large, ...), `http_client_header()`, `http_client_body()`. A `1xx`
  response before the real one is skipped (it never has a body, whatever
  its headers say); trailers are ignored.
- **Streaming the body:** with `.stream = true`, `http_client_done()` waits for
  the head only; then `cco_await(http_client_body_ready(x, c))` and
  `http_client_body_take(c)` give the body in pieces of up to 64 KB, until
  `http_client_body_done(c)`. A piece is valid until the next await.
- **Limits:** `.connect_timeout_ms` (5 s), `.timeout_ms` for the whole
  exchange (30 s), a 16 KB response head with at most 64 headers,
  `.max_body` (8 MiB; no limit with `.stream`). Responses are parsed by llhttp
  in strict mode, like requests.
- **Connections are reused:** idle ones are kept per host and port (up to 8
  each, 64 in all, for 30 s), and only when the response ended cleanly. A
  request on a kept connection that the server had closed is sent again
  once on a new one, if its method is idempotent (`GET`, `HEAD`, `PUT`,
  `DELETE`, `OPTIONS`).
- Under `--seccomp`, use `--seccomp=client`.
- Where the url comes from a client, check it first: the HTTP client reaches
  whatever the server can (internal addresses included).

## Reloading, draining and upgrading

**Settings from a file.** `--config=FILE` reads options from FILE, one per
line exactly as on the command line, before the real command line (which
wins):

    # /etc/cerveur.conf
    --body-limit=4M
    --rate-limit=50
    --trust-proxy=127.0.0.1,::1

**Reload (`SIGHUP`, `systemctl reload`).** The logs are reopened, and the
command line and its `--config` file are read again. What can change while
running does so at once, for new connections and requests: timeouts, sizes,
minimum rates, the per-address and rate limits (also turned on or off),
`--trust-proxy`, `--log-level`, `--log-query`, `--access-log-sample`,
`--drain-ms`. A change to anything else (addresses and port, threads, log
files and format, `--admin`, `--user`, `--seccomp`, ...) is logged as
needing a restart, and invalid settings change nothing. From code, on any
platform: `http_server_reload(&cfg)`, which returns how many changes need a
restart (or -1). The reactors pause for the swap, a few microseconds.

**Graceful shutdown.** On `SIGTERM` (or Ctrl+C), `/readyz` answers 503,
and for `--drain-ms` every response carries `Connection: close`, so
keep-alive clients reconnect elsewhere; then the remaining connections are
closed, WebSockets with 1001.

**Upgrades without refusing a connection (Linux).** Start the server with
`--handoff=/run/cerveur/handoff.sock`. To upgrade, start the new binary with
the same options: it connects to that socket, receives the running server's
listening sockets, starts serving on them and says so; the old server stops
accepting, drains for `--drain-ms` and exits. Both hold the same sockets in
between, so connections waiting in the kernel's queue are never refused (the
tests make requests through two upgrades in a row and check none fails).
The new server listens on the path in turn, for the next upgrade. The
socket is created with mode 0600: only the same user can take over.

**systemd socket activation.** With `LISTEN_FDS` set (a `.socket` unit),
the server uses the sockets systemd opened: one per reactor, or a single
one shared by all of them (each connection wakes one reactor). systemd
keeps the socket across restarts, so `systemctl restart` refuses nothing
either, though connections open in the old process are closed.

**On Windows** there is no handoff: run two instances on different ports
behind the proxy and upgrade them one at a time (the proxy's health checks
see `/readyz` go down while one drains).

## Running behind a reverse proxy

The proxy handles TLS, HTTP/2 (and HTTP/3 with Caddy) and compression; the
server speaks HTTP/1.1 on loopback. Pick one config:

| File          | Proxy   | How the client address reaches the server        | Start the server with |
|---------------|---------|--------------------------------------------------|-----------------------|
| `Caddyfile`   | Caddy   | `X-Forwarded-For` / `-Proto`                     | `./server --bind=127.0.0.1 --trust-proxy=127.0.0.1 8080` |
| `nginx.conf`  | nginx   | `X-Forwarded-For` / `-Proto`                     | `./server --bind=127.0.0.1 --trust-proxy=127.0.0.1 8080` |
| `haproxy.cfg` | HAProxy | PROXY protocol v2 (incl. "client used TLS" flag) | `./server --bind=127.0.0.1 --proxy-protocol 8080` |

Things that must line up (marked `[!]` in the configs):

- The proxy's upstream idle timeout must be shorter than the server's
  `--keepalive` (default 75 s), or the proxy may reuse a connection the server
  is closing. Caddy's default (2 min) is longer, so its config sets 60 s.
- `--bind=127.0.0.1` so clients can't bypass the proxy; `--trust-proxy` lists
  only the proxy's own address (never a range your clients could come from).
- nginx: `proxy_http_version 1.1`, the Upgrade/Connection headers for
  WebSockets, and a larger `client_max_body_size`.

No proxy timeout tuning is needed for WebSockets or server-sent events: the
server pings quiet WebSockets and sends SSE comment lines after 20 s of silence,
and SSE responses carry `X-Accel-Buffering: no` so nginx streams them.

In handlers, use `http_client_ip(x)` and `http_scheme(x)`; `GET /whoami` shows
what the server sees.

## Limits and abuse protection

Every limit is on by default with a value that a normal client never reaches,
except the rate limit, which depends on the application. Each one is a setting
(`http_server_config`) and a command-line option. Every refusal is counted:
the `limits` line of `GET /stats` in the demo shows the counters, summed over
the reactors.

| Limit (option) | Default | What the client sees | Counter |
|---|---|---|---|
| Open connections (`--max-connections`) | 90% of the file descriptor limit (raised to the hard limit at startup); Windows 65536 | Nothing: new connections wait in the kernel's backlog until we're below 90% again | `accept_paused_full` |
| Out of file descriptors or memory when accepting | always on | The same; accepting is retried every 100 ms | `accept_paused_error` |
| Connections per client address (`--max-conns-per-ip`) | 256 (IPv6: per `--ipv6-prefix`, /64) | The connection is reset at once | `refused_per_ip` |
| Requests per connection (`--max-requests-per-conn`) | 10000 | `Connection: close` on the last one | `closed_max_requests` |
| Request head (`--header-timeout`) | 10 s for the whole head, however it's sent | Connection closed | |
| Request body sent too slowly (`--body-min-rate`, `--min-rate-grace`) | 1 KB/s, after 10 s of waiting for the client | `408`, then close | `slow_body` |
| Buffered body taking too long (`--body-timeout`) | 60 s | `408`, then close | `body_timeout` |
| Response read too slowly (`--response-min-rate`) | 1 KB/s after 10 s, measured on bytes the client acknowledged | Connection closed | `slow_response` |
| Buffered request bodies in memory (`--max-buffered-total`) | 256 MB in all | `503` with `Retry-After: 1` | `body_memory` |
| Requests per client address (`--rate-limit`, `--rate-burst`; `http_route.rate_limit` per route) | off (burst 20) | `429` with `Retry-After`, the body not read; closed after 10 in a row | `rate_limited` |
| Response headers set by a handler | 4 KB | `500` rather than a response missing a header | `headers_overflow` |

Behind a proxy, connections are counted per client address only with the
PROXY protocol (the address arrives with the connection); with
`X-Forwarded-For` the address is known per request, so only the rate limit
applies to it, and the proxy should limit connections itself. Addresses in
`--trust-proxy` are never counted. The per-address table has a fixed size
(64K entries, about 3 MB, allocated only when a per-address limit is set):
when it is full, a new address is let through and counted as
`address_table_full`, and `--max-connections` still bounds the total.

The numbers worth an alert: `accept_paused_*` (at capacity, or out of
descriptors), and a sudden rise of `refused_per_ip`, `slow_*` or
`rate_limited` (someone is trying). They are also exported as
`cerveur_limit_events_total{event="..."}` (see below), and each event is
written to the error log, rate-limited.

## Logging

    ./server --access-log=/var/log/cerveur/access.log --error-log=stderr --log-format=json

- **Access log** (`--access-log`, off by default): one line per request,
  whatever happened to it: `ts`, `reactor`, `conn`, `req_id` (with
  `HTTP_REQUEST_ID_HOOKS`), `client` (the real client behind a trusted
  proxy), `method`, `path`, `status`, `bytes_in`, `bytes_out`, `dur_us`,
  `outcome` (`ok`, `rejected`, `timeout`, `client_gone`, `too_slow`,
  `limit`, `shutdown`), `ua`, `migrated`, and `trace_id` (see below). Query strings are left out unless
  `--log-query` (they often hold tokens). `--access-log-sample=N` keeps one
  successful request in N; errors are always logged.
- **Error log** (`--error-log`, stderr by default; `--log-level=error|warn|
  info|debug`, default `info`): limit events, failures, and what handlers
  write with `http_log(x, level, fmt, ...)`. The same message is written at
  most 10 times a second per reactor; the next line after a burst says how
  many were suppressed.
- **Formats**: `--log-format=json` (default, one object per line) or `text`
  (close to the common log format).
- **Never blocking**: each reactor writes lines into its own buffer and
  hands full buffers to one writer thread (at the latest after 100 ms). If
  the output can't keep up, lines are dropped and counted
  (`cerveur_log_dropped_total`) rather than slowing requests down.
- **Safe with hostile input**: everything taken from a request is escaped
  (quotes, backslashes, control characters, invalid UTF-8) and cut (path
  1 KB, user agent 256 bytes), so a request can't forge log lines.
- **Rotation**: on `SIGHUP` (Linux) the files are reopened, as logrotate
  expects; `http_log_reopen()` does the same from code. A program can also
  take the lines itself with `http_server_config.log_sink`.
- **Trace context** ([W3C](https://www.w3.org/TR/trace-context/)): a
  `traceparent` header (and `tracestate`) is taken only from a
  `--trust-proxy` peer, and only if it is well formed (exactly one, version
  `00` exactly 55 characters, lowercase hex, IDs not all zeros); anything
  else starts a new trace. `http_trace_id(x)` and `http_span_id(x)` give the
  request's trace ID and its own span ID (made on first use, so a request
  that never asks costs nothing). Requests made with the HTTP client during
  a request carry `traceparent` (the same trace, a new span ID) and
  `tracestate`, unless the handler set `traceparent` itself.
  `HTTP_REQUEST_ID_TRACE_HOOKS` is `HTTP_REQUEST_ID_HOOKS` with the trace ID
  as the request ID. The access log has `trace_id` (text: ` trace=<id>`) when
  the request used its trace context or a trusted proxy sent one.

Cost, measured by the performance gate (CI step "Cost of optional
features"): on the thread that serves the request, the access log adds
about 4.6% to a minimal keep-alive request (it stores a small binary record;
the writer thread turns it into a line). Counting the writer thread too,
it is 27% (text) to 32% (JSON), on another core. It is off by default. For
comparison, the rate limit adds 1.1–1.5%, metrics (always on) 1.1%, and the
request-ID, CORS and security-header hooks together 24%.

## Metrics and health checks

    ./server --admin=127.0.0.1:9090 --drain-ms=5000

`--admin` starts a separate listener (keep it on a private address) with:

- `/metrics`, in Prometheus text format: requests by route and status class
  (`cerveur_requests_total`), per-route latency histograms
  (`cerveur_request_duration_seconds`, 50 µs to 13 s), outcomes, limit
  events, bytes, open connections per reactor, reactor load, requests in
  progress, memory held by buffered bodies, WebSocket sessions and messages,
  pub/sub messages published, delivered and dropped, blocking jobs, dropped
  log lines;
- `/healthz` (the process answers) and `/readyz` (it accepts traffic).

On shutdown, `/readyz` answers 503 at once, and with `--drain-ms` the server
keeps serving that long before closing connections, so a load balancer has
time to take it out. `http_metrics_write(buf, cap)` gives the same text for
exposing it some other way.

A Prometheus scrape and some alerts worth having:

```yaml
scrape_configs:
  - job_name: cerveur
    static_configs: [{targets: ["10.0.0.5:9090"]}]

groups:
  - name: cerveur
    rules:
      - alert: ServerErrors          # more than 1% of requests answered 5xx
        expr: sum(rate(cerveur_requests_total{code="5xx"}[5m])) / sum(rate(cerveur_requests_total[5m])) > 0.01
      - alert: AtCapacity            # max_connections reached, or out of descriptors
        expr: increase(cerveur_limit_events_total{event=~"accept_paused_.*"}[5m]) > 0
      - alert: ReactorSaturated
        expr: max(cerveur_reactor_load_ratio) > 0.9
      - alert: LogLinesDropped       # the log output can't keep up
        expr: increase(cerveur_log_dropped_total[10m]) > 0
```

Metrics are always counted (about 40 instructions per request, 1% of a
minimal request, measured in CI against a build without them): one writer per counter, no locks, added up when `/metrics` is
read.

## Benchmarks

Measured with `bench.py` on a laptop: Intel Core i3-1115G4 (2 cores,
4 threads), Windows 11, over loopback. The server ran with 2 reactor threads
pinned to CPUs 0–1, and the load generator ([oha](https://github.com/hatoo/oha))
on CPUs 2–3. Medians of 5 runs of 4 s, with other programs using about half of
the machine at the time.

| Scenario | Requests/s | Latency p50 / p99 | Server CPU per request | Server CPU busy |
|---|---|---|---|---|
| `GET /`, 64 keep-alive connections | 83,700 | 0.58 / 4.6 ms | 12 µs | 45% |
| `GET /`, 32 connections, a new TCP connection per request | 5,400 | 5.0 / 28 ms | 81 µs | 20% |
| `GET /stream?n=2000` (2000 formatted lines, ~19 KB), 16 connections | 11,600 (219 MB/s) | 1.1 / 6.1 ms | 134 µs | 74% |
| `POST /echo` with 64 KB bodies, 16 connections | 21,300 (1.4 GB/s) | 0.55 / 4.5 ms | 63 µs | 66% |

In the first two scenarios the server's cores were less than half busy: the
load generator on the other two cores was the limit, so the server's own
ceiling there is higher than these figures. Server-sent events scheduled every
10 ms arrive every ~16 ms on Windows, which is the system timer's resolution.

**Caveats.** One laptop, loopback only, and a real network changes the cost
of sending. Run-to-run noise on this machine reached 10–30%, so compare
builds by alternating them and looking at paired differences rather than
single runs.

**On Linux.** `bench.py` on another laptop: Intel Core i5-10300H, Debian 12,
gcc 12, `performance` CPU governor; the server on 2 physical cores, oha on 2
others; medians of 3 runs of 5 s (`bench/baseline-linux.json`; details in
[docs/LINUX_RESULTS.md](docs/LINUX_RESULTS.md)):

| Scenario | Requests/s | Latency p50 / p99 | Server CPU per request | Server CPU busy |
|---|---|---|---|---|
| `GET /`, 64 keep-alive connections | 202,800 | 0.17 / 0.31 ms | 7.3 µs | 68% |
| `GET /`, 32 connections, a new TCP connection per request | 32,600 | 0.48 / 20.5 ms | 28.6 µs | 46% |
| `GET /stream?n=2000`, 16 connections | 15,500 (293 MB/s) | 1.0 / 2.1 ms | 129 µs | 99% |
| `POST /echo` with 64 KB bodies, 16 connections | 44,300 (2.9 GB/s) | 0.20 / 2.1 ms | 42.6 µs | 93% |

Run-to-run noise there was about 1%, much lower than on the Windows laptop.
These figures predate the stream and echo work, which raised `stream` to
about 24,000 and `echo` to about 54,000 requests per second (below).

**Compared with Axum.** On the same Linux laptop, against a minimal
[Axum](https://github.com/tokio-rs/axum) 0.8 server (`bench/axum`: Tokio
1.54, 2 worker threads, the same endpoints), `powersave` governor. Each server had
2 threads pinned to CPUs 0–1 and oha ran on CPUs 2–3; the two servers took
turns over three rounds, and the table shows medians. The runs were on
2026-12-05 at commit `3ec61c5`, and `stream` again after the formatter
change (`2b75455`). Details and every round:
[docs/LINUX_RESULTS.md](docs/LINUX_RESULTS.md).

| Scenario | Requests/s, cerveur | Requests/s, Axum | Server CPU per request, cerveur | Server CPU per request, Axum |
|---|---|---|---|---|
| Keep-alive `GET /` | 200,610 | 178,947 (−11%) | 7.3 µs | 11.1 µs (+52%) |
| New connection per request (oha on 4 CPUs) | 42,800–42,900 | 40,300–40,900 (−5%) | 28.3 µs | 42.7 µs (+51%) |
| 64 KB echo | 53,942 | 55,030 (+2%) | 33.2 µs | 35.7 µs (+7%) |
| 2000-line stream | 23,875 | 19,242 (−19%) | 83.3 µs | 103.4 µs (+24%) |

cerveur uses a third less CPU than Axum per small request and per new
connection, and serves more of them per second. On `echo`, oha on two CPUs is
the limit for both servers: with oha on four CPUs, cerveur handles 9–12%
more requests per second than Axum. On new connections, oha on two CPUs was
the limit too (both servers near 33,000 requests/s), hence the four-CPU row.
When Axum streams the 2000 lines as one chunk per line rather than building
the body in one buffer, it handles about a tenth of cerveur's requests
(1,220 against 13,930 per second, measured before the stream work, at
`f385b70`). Axum does far more (HTTP/2, TLS, middleware), so this compares
the core HTTP/1.1 path only. These numbers predate the last 0.2.0 changes,
which don't affect default requests (instruction counts: −0.7%).

**Since 0.1.0.** The limits, hooks, logging and metrics added in 0.2 were
measured two ways. Counting instructions under callgrind on Linux (CI's
performance gate, every feature at its default), a keep-alive `GET /`
costs 3,836 instructions against 5,547 in 0.1.0 (−31%), and a request on a
new connection 7,619 against 9,283 (−18%): writing response heads without
the printf-like formatter more than paid for the new features. On this
Windows laptop, four rounds alternating 0.1.0 and 0.2 builds on the
`hello`, `stream` and `echo` scenarios showed no difference beyond the
noise in either direction. On Linux, three alternating rounds put
throughput and CPU per request within 1.5% of 0.1.0 in every scenario,
with mixed signs between rounds: the new features cost nothing measurable.

**Routing.** A route is found through a tree on path segments, built at
startup, rather than by trying every route in order (as up to 0.4).
`bench/router.c` times both on tables like a REST API (`GET /resN` and
`GET /resN/:id`, every route asked for in turn, plus one path in ten that
matches nothing), best of 5, in nanoseconds per request:

| Routes | Index, Windows laptop | Table walk, Windows laptop | Index, Linux (CI) | Table walk, Linux (CI) |
|---|---|---|---|---|
| 10 | 35 | 53 | 17 | 32 |
| 100 | 43 | 378 | 29 | 232 |
| 1,000 | 64 | 3,502 | 38 | 2,200 |

The Windows laptop is the one above; Linux is a GitHub Actions runner (the
performance gate's job prints it on every push). A route without parameters
that nothing earlier in the table could match is found by its whole path in
a hash table, so `GET /` costs what it did before. The gate also counts
instructions for a request to the last of 100 extra routes in the demo
(`routes`), next to `GET /` (`keepalive`).

**Running the benchmark yourself:**

    python bench.py --oha path/to/oha --save before.json
    python bench.py --oha path/to/oha --compare before.json
    python bench.py --server path/to/other/server --only hello,echo

**Checking a change for performance regressions.** Timings on a laptop or a
shared CI runner are too noisy to catch a few percent, so CI counts work
instead: `bench/gate.py` (Linux, needs valgrind) measures the server's
instructions per request under callgrind and its system calls per request
with an `-DIO_STATS` build, for keep-alive requests and for a new connection
per request, and fails if instructions grow by more than 3% or system calls
by more than 0.05 per request over `bench/reference.json`:

    gcc -std=gnu11 -O2 -g -pthread -Illhttp/include -o server server.c $LLHTTP
    gcc -std=gnu11 -O2 -pthread -Illhttp/include -DIO_STATS -o server_io server.c $LLHTTP
    python3 bench/gate.py --server ./server --iostats-server ./server_io
    python3 bench/gate.py --server ./server --iostats-server ./server_io --update   # new reference

The reference depends on the compiler, so it is recorded with CI's gcc
(Ubuntu 24.04). A change that costs more on purpose updates it in the same
commit, with the reason. For throughput and latency, compare `bench.py` runs
(`bench/baseline-windows.json` is this laptop's baseline) by alternating the
builds, as described above.

`bench.py` pins the server and oha to separate CPUs (`--server-cpus`,
`--client-cpus`) and reports throughput, latency, the server's CPU time per
request (user and kernel) and how busy its cores were. Any server that takes
`--bind=ADDR port threads` and serves the same endpoints can be measured; with
a `-DIO_STATS` build it also shows system calls per request.

## Security

- **Reporting a vulnerability:** privately, as described in
  [SECURITY.md](SECURITY.md).
- **What the server defends against**, with every limit and its default, and
  what it leaves to the proxy or the application:
  [docs/THREAT_MODEL.md](docs/THREAT_MODEL.md).
- **Running it locked down on Linux:** [deploy/cerveur.service](deploy/cerveur.service)
  is a systemd unit with a dynamic user, a read-only file system, a system
  call filter and `--seccomp`. Without systemd, start it as root with
  `--user=www-data --seccomp` to bind port 80, then run as that user with no
  way back to root. Under `--seccomp`, a handler can't start programs or
  threads or open sockets of its own (see the threat model);
  `--seccomp=client` allows outgoing connections, for the HTTP client.

**Verifying a release.** Every file on a release is listed in `SHA256SUMS`,
which is signed with Sigstore by the release workflow (no key to trust: the
signature names the workflow that made it), and each archive has a build
provenance attestation:

    sha256sum -c SHA256SUMS --ignore-missing
    cosign verify-blob --bundle SHA256SUMS.sigstore.json \
        --certificate-identity-regexp '^https://github.com/mancap314/cerveur/.github/workflows/release.yml@refs/tags/v' \
        --certificate-oidc-issuer https://token.actions.githubusercontent.com SHA256SUMS
    gh attestation verify cerveur-0.4.0-linux-x86_64.tar.gz --repo mancap314/cerveur

The release also carries an SPDX SBOM (`cerveur-VERSION.spdx.json`) listing
the dependencies at their pinned versions.

## Testing

The test suites run against a running server (they need Python 3 and
`pip install websockets`, and exit with status 1 if a check fails):

    deploy/run_tests.sh ./server       # starts it, runs all nine suites, stops it

    ./server 8080 &                    # or by hand:
    python3 test_http.py 8080      # HTTP/1.1: routing, bodies, streaming, pipelining, limits (46 checks)
    python3 test_ws.py 8080        # WebSocket protocol, timers, idle timeouts (35 checks)
    python3 test_ps.py 8080        # pub/sub: rooms, fan-out, ordering, slow subscribers (14 checks)
    python3 test_config.py ./server    # settings, --config, reload, drain (starts its own servers)
    python3 test_limits.py ./server    # limits against abuse (starts its own servers)
    python3 test_hooks.py ./server     # hooks, route groups, built-in hooks (starts its own servers)
    python3 test_observability.py ./server   # logs, metrics, health checks (starts its own servers)
    python3 test_upgrade.py ./server   # Linux: --handoff and socket activation under load
    python3 test_smuggling.py 8080 # request smuggling: 36 malformed or ambiguous requests

`deploy/run_tests.sh` also fails if the server dies, if a sanitizer reports
anything, or (on Linux) if it doesn't shut down cleanly. On Windows, run it
from Git Bash with `PYTHON=python`.

The proxy tests use a build with shortened timers and real proxies (Linux):

    ./deploy/build_test_server.sh      # server_t with shortened timers
    ./deploy/start_test_stack.sh       # 3 servers + nginx, Caddy, HAProxy on 8443-8445
    python3 test_proxy.py              # 45 tests
    python3 test_smuggling.py --stack  # the smuggling cases through each proxy

On Windows, `deploy/build_test_server.sh` works from Git Bash, but
`start_test_stack.sh` is Linux-only; the proxy-independent parts of
`test_proxy.py` can be run against three `server_t` instances started by hand.

**Sanitizers.** Build with Clang and `-fsanitize=address,undefined` (or
`-fsanitize=thread`) and run `deploy/run_tests.sh` on the result.

**Fuzzing.** `fuzz/` has eleven targets for the code that handles untrusted input:
requests (`fuzz_http.c`: parser callbacks, router, bodies, query decoding,
`X-Forwarded-For`), WebSocket frames (`fuzz_ws.c`), PROXY protocol headers and
address parsing (`fuzz_proxy.c`), the formatter checked against the C
library's `vsnprintf` (`fuzz_fmt.c`), the per-address limits (`fuzz_limits.c`),
log escaping (`fuzz_log.c`), the request and response helpers (`fuzz_helpers.c`:
queries, forms, cookies, `Accept`, the JSON writer) and static files
(`fuzz_static.c`: the path check, `Range`, `If-None-Match`, dates), the HTTP
client's response parser and its url and header checks (`fuzz_client.c`) and
multipart bodies, fed whole and in pieces (`fuzz_multipart.c`), and the
router, checked against a plain walk through the table on random tables and
paths (`fuzz_router.c`). With Clang they build with libFuzzer:

    clang -g -O1 -fsanitize=fuzzer,address,undefined -Illhttp/include fuzz/fuzz_http.c \
        llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c -pthread -o fuzz_http
    ./fuzz_http -max_total_time=300 corpus/

With any other compiler, add `-DFUZZ_STANDALONE` (and `-lws2_32` on Windows)
for a simple built-in driver that mutates the targets' example inputs
(`FUZZ_SECONDS=60 ./fuzz_http`, or `./fuzz_http crash-file` to replay one).
`--write-seeds DIR` and `--write-dict FILE` give libFuzzer a starting corpus
and a dictionary.

**Continuous integration.** `.github/workflows/ci.yml` builds and tests on
Linux (gcc and clang, warnings as errors) and Linux ARM64 (with
ThreadSanitizer, and the suites under `--seccomp=client`), runs the suites under
AddressSanitizer + UndefinedBehaviorSanitizer, ThreadSanitizer and
MemorySanitizer, runs clang-tidy and the clang static analyzer, fuzzes each
target for a minute, runs the proxy and smuggling tests behind real nginx,
Caddy and HAProxy, tests the hardened build under `--seccomp`, `--user` and
the systemd unit (and the HTTP client under `--seccomp=client`), checks the CMake and Meson builds with a program built
against them, gates the instructions per request, and builds and tests on
Windows (MinGW-w64). `codeql.yml` runs CodeQL; `fuzz-nightly.yml` fuzzes each
target for an hour every night on a kept corpus and reports coverage;
`release.yml` builds, signs and publishes a tagged release.

## Files

| File | Contents |
|---|---|
| `server.c` | What you compile: overview, includes and tunable limits; includes the files in `src/` in order. |
| `src/` | The server's code by topic: `platform.c`, `runtime.c`, `http.c`, `websocket.c`, `pubsub.c`, `proxy.c`, `pool.c` (worker pool), `static.c` (static files), `client.c` (HTTP client), `connection.c`, `reactor.c`, `eventloop.c`, `sandbox.c` (`--user`, `--seccomp`), `demo.c` (demo routes), `main.c`. Not compiled on their own. |
| `server.h` | Public API for handlers, and `http_server_config` / `http_server_run()` for library builds. |
| `example.cpp` | Using the server from C++. |
| `bench.py` | Benchmark driver (oha-based). |
| `test_*.py`, `smuggling_cases.py` | Test suites. |
| `CMakeLists.txt`, `meson.build` | Library builds and install. |
| `SECURITY.md`, `docs/THREAT_MODEL.md` | Security policy and threat model. |
| `fuzz/` | Fuzz targets (libFuzzer, or a built-in driver). |
| `Caddyfile`, `nginx.conf`, `haproxy.cfg` | Reverse-proxy configurations. |
| `deploy/` | Scripts: fetch the dependencies, run the test suites, test build, local proxy stack; the systemd unit, the pkg-config template, the SBOM generator. |
| `.github/workflows/` | Continuous integration, CodeQL, nightly fuzzing, releases (GitHub Actions). |

## License

MIT, see [LICENSE](LICENSE). The dependencies are MIT-licensed as well:
[llhttp](https://github.com/nodejs/llhttp) and [STC](https://github.com/stclib/STC).
