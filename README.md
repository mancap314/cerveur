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
  route. See [Limits and abuse protection](docs/guides/security.md#limits-and-abuse-protection).
- **Hooks (middleware) and route groups**: code before and after handlers,
  per server, group or route; request IDs, CORS and security headers
  built in; custom error pages; application state.
- **Logs and metrics**: access and error logs that never block a request,
  Prometheus metrics with per-route latency histograms, `/healthz` and
  `/readyz` on a separate admin listener.
- **Graceful shutdown** on SIGINT/SIGTERM (Ctrl+C / Ctrl+Break on Windows).

## Documentation

- [API reference](docs/api/README.md): every function, type and macro of
  `server.h`, one page per area, generated from the header.
- [Guides](docs/guides/README.md): [streaming handlers](docs/guides/streaming.md),
  [hooks and groups](docs/guides/hooks.md), [uploads](docs/guides/uploads.md),
  [static files](docs/guides/static-files.md),
  [databases and other services](docs/guides/databases.md),
  [proxies](docs/guides/proxies.md), [security and limits](docs/guides/security.md),
  [operations](docs/guides/operations.md).
- [Production checklist](docs/PRODUCTION.md).
- [Threat model](docs/THREAT_MODEL.md), [benchmarks](docs/BENCHMARKS.md),
  [testing](docs/TESTING.md), [changelog](CHANGELOG.md),
  [roadmap](docs/ROADMAP.md).

## How it works

**One reactor per core.** The server starts one thread per CPU (or as many as
you ask for), each pinned to its core with its own event loop. On Linux every
reactor has its own `SO_REUSEPORT` listener and epoll set, so the kernel
spreads new connections. On Windows every reactor has an I/O completion port;
reactor 0 accepts with `AcceptEx` and deals connections out round-robin.

**One coroutine per connection.** A connection is an STC stackless coroutine:
a plain struct plus a `switch`-based resume point. An idle connection
allocates about 17 KB (its 16 KB input buffer and ~800 bytes of state); a
request in progress adds a 48 KB context (header space and response
buffer), recycled between requests. Only the pages written count in
memory: measured in CI on Linux with 100,000 connections of each kind
(`bench/memory.py`), an idle connection takes 4.7 KB, and an open WebSocket
or event stream waiting for something to send about 21 KB. A stream whose
response buffer held more than 4 KB swaps it for a 4 KB one while it waits.
The three sizes are settings:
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

    find_package(cerveur 0.5 REQUIRED)                  # CMake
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
| `--access-log=WHERE`, `--error-log=WHERE` | Logs: `stderr`, `stdout`, a file, or `off` (see [Logging](docs/guides/operations.md#logging)). |
| `--log-format=json\|text`, `--log-level=LEVEL`, `--log-query`, `--access-log-sample=N` | Log format, error-log level, query strings, sampling. |
| `--admin=ADDR:PORT`, `--drain-ms=MS` | Admin listener for `/metrics`, `/healthz`, `/readyz`; drain time on shutdown (see [Metrics](docs/guides/operations.md#metrics-and-health-checks)). |
| `--max-connections`, `--rate-limit`, ... | Limits: see [Limits and abuse protection](docs/guides/security.md#limits-and-abuse-protection). |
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

### Next steps

- **Streaming and WebSocket handlers are coroutines.** Local variables don't
  survive a `cco_await`: anything needed after one goes in the task struct.
  [Streaming handlers](docs/guides/streaming.md) explains it with an example,
  and `-DHTTP_DEBUG` catches mistakes.
- [Hooks, route groups and state](docs/guides/hooks.md),
  [file uploads](docs/guides/uploads.md), [static files](docs/guides/static-files.md),
  [databases and other services](docs/guides/databases.md) (the worker pool,
  the HTTP client): the [guides](docs/guides/README.md).
- Every function, type and macro: the [API reference](docs/api/README.md).

## Deploying

Put it behind a reverse proxy for TLS and HTTP/2: configs for Caddy, nginx
and HAProxy, and what must line up, are in
[Behind nginx, Caddy or HAProxy](docs/guides/proxies.md). Then go through the
[production checklist](docs/PRODUCTION.md): limits, file descriptors,
kernel settings, logs, metrics, restarts and sandboxing.

- **Limits against abuse** are on by default: connections in all and per
  address, slow clients, buffered body memory, requests per connection, and
  an optional rate limit. Every one, with its default and its counter:
  [Security and limits](docs/guides/security.md).
- **Reloads, shutdown, upgrades:** `SIGHUP` re-reads the settings; on
  `SIGTERM` the server drains (`--drain-ms`); on Linux, `--handoff` or
  systemd socket activation upgrade the binary without refusing a
  connection. [Operations](docs/guides/operations.md).

## Logs and metrics

An access log (JSON or text, one line per request, sampling, `trace_id` from
the W3C trace context) and an error log, written by a separate thread so
they never block a request; Prometheus metrics with per-route latency
histograms, and `/healthz` and `/readyz`, on a separate admin listener
(`--admin`). Options, fields, alerts and their costs:
[Operations](docs/guides/operations.md#logging).

## Performance

On a Linux laptop (Core i5-10300H, the server on 2 cores, oha on 2 others;
the echo row is from a later run, after the streaming work):

| Scenario | Requests/s | Server CPU per request |
|---|---|---|
| `GET /`, 64 keep-alive connections | 202,800 | 7.3 µs |
| `GET /`, a new TCP connection per request | 32,600 | 28.6 µs |
| `POST /echo` with 64 KB bodies | 54,000 (3.5 GB/s) | 33 µs |

Against a minimal Axum server on the same machine, cerveur uses about a
third less CPU per small request and per new connection. CI counts the
instructions each request costs on every push and fails if they grow by
more than 3%. Methods, Windows figures, the Axum comparison, routing costs
and how to run them: [Benchmarks](docs/BENCHMARKS.md).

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
    gh attestation verify cerveur-0.5.0-linux-x86_64.tar.gz --repo mancap314/cerveur

The release also carries an SPDX SBOM (`cerveur-VERSION.spdx.json`) listing
the dependencies at their pinned versions.

## Testing

    deploy/run_tests.sh ./server       # all the Python suites against a running server

C unit tests (`tests/test_unit.c`, also `ctest` and `meson test`), nine Python
suites, tests behind real proxies, sanitizers, eleven fuzz targets, and CI
on Linux (x86-64 and ARM64) and Windows: [Testing](docs/TESTING.md).
Applications test their own handlers without sockets with `http_test_*`
([API](docs/api/testing.md)).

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
| `docs/` | API reference (`docs/api/`, generated by `docs/gen_api.py`), guides, production checklist, benchmarks, testing, threat model, plans. |
| `SECURITY.md` | Security policy. |
| `fuzz/` | Fuzz targets (libFuzzer, or a built-in driver). |
| `Caddyfile`, `nginx.conf`, `haproxy.cfg` | Reverse-proxy configurations. |
| `deploy/` | Scripts: fetch the dependencies, run the test suites, test build, local proxy stack; the systemd unit, the pkg-config template, the SBOM generator. |
| `.github/workflows/` | Continuous integration, CodeQL, nightly fuzzing, releases (GitHub Actions). |

## License

MIT, see [LICENSE](LICENSE). The dependencies are MIT-licensed as well:
[llhttp](https://github.com/nodejs/llhttp) and [STC](https://github.com/stclib/STC).
