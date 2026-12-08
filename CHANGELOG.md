# Changelog

All notable changes to this project are listed here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[Semantic Versioning](https://semver.org/) (before 1.0, minor versions may
change the API).

## [Unreleased]

## [0.5.0] - 2026-12-09

Real applications: hooks that wait, file uploads, a router whose cost
doesn't grow with the routes, buffer sizes as settings, trace context, and
documentation (an API reference, guides, a production checklist).

### Added
- Documentation: an API reference generated from `server.h`
  (`docs/api/`, by `docs/gen_api.py`; CI checks it matches the header);
  guides (`docs/guides/`: streaming handlers, hooks, uploads, static files,
  databases and other services, proxies, security and limits, operations);
  a production checklist (`docs/PRODUCTION.md`).
- Precompressed static files: with `.precompressed` in
  `http_static_options`, `file.br` or `file.gz` is served for `file` when
  `Accept-Encoding` takes it, with `Content-Encoding`, its own `ETag`, and
  `Vary: Accept-Encoding`. Not for `Range` requests.
- Typed headers: `http_header_int()`; `http_list_next()` (comma-separated
  header lists, with q-values, quoted strings may hold commas);
  `http_header_q()` (the q-value a header gives a token, with `*`). In
  `fuzz_helpers`.
- Hooks that wait: `http_hooks.before_async` (with `before_task_size`), a
  `before` hook written as a coroutine that can await jobs, the HTTP client
  and timers before the handler runs (and before `100 Continue`). It answers
  by responding, or lets the request go on. Example in the demo:
  `GET /account`, whose hook calls an auth service.
- Route timeouts: `http_route.timeout_ms` (on a route or a group): `503` if
  waiting hooks and a streaming handler haven't started the response in
  time; counted as `route_timeout` in `cerveur_limit_events_total`.
- File uploads: `multipart/form-data` (RFC 7578) read as a stream in a
  streaming handler (`http_multipart_begin`, `_ready`, `_next`), each part's
  name, filename, content type and headers, then its data in pieces, in
  constant memory. Limits in `http_multipart_options`: parts (100), one
  part's headers (8 KB), the whole body (64 MiB). `http_multipart_field()`
  for one field in a buffered handler. A new fuzz target, `fuzz_multipart`,
  feeds bodies whole and in pieces and compares the two. Demo: `POST /parts`.
- Benchmarks: `bench/router.c` (routing cost with 10, 100 and 1,000 routes),
  and a `routes` scenario in the performance gate (a request to the last of
  100 extra routes in the demo, `GET /many/...`).
- Trace context (W3C): `traceparent` and `tracestate` taken from trusted
  proxies only and checked strictly (a fuzz check in `fuzz_helpers`);
  `http_trace_id()`, `http_span_id()`; the HTTP client passes the trace on
  (a new span ID); `HTTP_REQUEST_ID_TRACE_HOOKS` uses the trace ID as the
  request ID; `trace_id` in the access log.
- Buffer sizes as settings: `--read-buffer` (`in_buffer_size`, 16 KB),
  `--response-buffer` (`out_buffer_size`, 32 KB), `--header-buffer`
  (`header_buffer_size`, 8 KB). Fixed until a restart (a reload keeps them).
- CI: a `memory` job measures resident memory per idle connection, open
  WebSocket and event stream, 100,000 of each (`bench/memory.py`).
- CI: Linux ARM64 (tests, ThreadSanitizer, the suites under
  `--seccomp=client`), and the HTTP client tested under `--seccomp=client`,
  refused under `--seccomp`, and `--seccomp=log` checked to log. The demo's
  `GET /client-probe` fetches the server's own `/`.

### Changed
- Routing goes through a tree on path segments built at startup, instead of
  trying every route in order: the cost no longer grows with the number of
  routes (38 ns against 2.2 µs with 1,000 routes, on Linux). The result is the same:
  the first matching route in table order, `405` and its `Allow`, `HEAD` on
  `GET`, groups and their hooks. A new fuzz target, `fuzz_router`, checks
  that against the previous router on random tables and paths.
- `http_hooks` and `http_route` have new fields at the end: tables written
  with positional initializers (`{f, g, NULL, arg}`) still work, but
  `-Wextra` warns about the missing fields; designated initializers
  (`{.before = f}`) don't. The `HTTP_*_HOOKS` and `HTTP_STATIC` macros
  initialize them.
- `http_accepts()` uses the same list parser: a comma inside a quoted
  parameter no longer splits a media range, and a malformed q-value
  (`q=1.5`, `q=0.5x`) now refuses the range instead of being read loosely.
- A WebSocket or event stream waiting with nothing to send, whose response
  buffer held more than 4 KB, keeps a 4 KB one instead (it grows back to
  send). `HTTP_SEND_MAX` keeps its value: a send larger than the buffer
  grows it.
- The README is shorter: the details moved to the guides, and it links to
  them.
- Each reactor keeps up to 16 closed connections' blocks for the next ones,
  as it does for request contexts.
- HTTP client: when a seccomp filter refuses its socket, the error says so
  ("socket not allowed (the HTTP client needs --seccomp=client)") instead of
  "connection refused".

### Fixed
- `Allow` (on a `405`) named a method once per route: several `GET` routes
  of the same shape gave `GET, GET, ...`, and past 128 characters later
  methods were left out. Each method is now listed once.

## [0.4.0] - 2026-12-05

Usability: testing without sockets, request and response helpers, safer
streaming handlers, static files, reloading and upgrading without downtime,
and an HTTP client.

### Added
- Testing without sockets: `http_test_start()`, `http_test_request()`,
  `http_test_connect()` and `http_test_advance()` run the real connection
  loop on in-memory buffers with a fake clock (handlers, hooks, timeouts,
  limits, WebSocket, pub/sub). The server's own C tests (`tests/test_unit.c`)
  use it, in CI, `ctest` and `meson test`.
- Request and response helpers: `http_query_int()`, `http_query_next()`,
  `http_url_decode()`; form bodies (`http_form()`, `http_form_int()`);
  cookies (`http_cookie()`, `http_set_cookie()` with `HttpOnly`,
  `SameSite=Lax` and, over HTTPS, `Secure` by default); a JSON writer
  (`http_json`); `http_redirect()`, `http_accepts()`. Fuzz target
  `fuzz_helpers`.
- JSON reader: `http_json_body()` (yyjson 0.13.0, pinned and checksummed, on
  by default in CMake and Meson, `-DHTTP_YYJSON` otherwise).
- `http_send_all()` (a buffer of any size) and `http_send_from()` (a callback
  writes straight into the output buffer, and can abort the response).
- Static files: `HTTP_STATIC(prefix, &options)` routes serve a directory
  (`GET`/`HEAD`, content types, `ETag`/`Last-Modified` and `304`, one
  `Range` with `206`/`416` and `If-Range`, `Cache-Control`, optional
  `index.html`, no listings). Paths are checked (no `..`, hidden names,
  backslashes, device names, ...) and opened beneath the root (`openat2`
  with `RESOLVE_BENEATH` on Linux, the final path on Windows); files are read
  on the worker pool. Fuzz target `fuzz_static`. `--seccomp` allows
  `openat2` and `pread64` for them.
- `http_start_length()`: a streamed body with `Content-Length` instead of
  chunked encoding; sending more than declared is refused.
- Reloading settings: `--config=FILE` (options, one per line), read again
  with the command line on `SIGHUP`; `http_server_reload()` from code. Limits,
  timeouts, rates, trusted proxies and log level change while running; other
  changes are logged as needing a restart.
- Graceful shutdown: during `--drain-ms` every response says
  `Connection: close`.
- Upgrades without refusing a connection (Linux): `--handoff=PATH` passes the
  listening sockets to a new server, the old one drains and exits; systemd
  socket activation (`LISTEN_FDS`). New suite `test_upgrade.py`.
- HTTP client: `http_client_request()` and `cco_await(http_client_done())`
  from handlers, for `http://` servers. The exchange runs on the worker pool
  with connect and overall timeouts; llhttp parses the response (strict);
  limits on the head (16 KB, 64 headers) and body (`max_body`, 8 MiB by
  default); the body whole or in pieces (`.stream`); idle connections kept
  per host and port and reused, with one retry for idempotent methods on a
  connection the server had closed. `--seccomp=client` allows outgoing
  connections. Fuzz target `fuzz_client`.
- Handler debug mode, `-DHTTP_DEBUG` (CMake `CERVEUR_DEBUG`, Meson
  `handler_debug`): the stack is poisoned before each resume, so a local
  variable read after `cco_await` reads `0xA5A5A5A5` instead of a plausible
  stale value.

### Changed
- Query keys are compared decoded (`?a%62=1` matches `ab`).
- `http_send()` of more than `HTTP_SEND_MAX` bytes still truncates, and now
  logs `send-too-big`.

### Fixed
- Reopening the log files on `SIGHUP` could close a file while another
  thread (main, a worker) was writing a line to it; the files are now
  swapped under a lock (found by ThreadSanitizer).

## [0.3.0] - 2026-12-05

### Security
- Request smuggling: `test_smuggling.py` sends 36 malformed or ambiguous
  requests (`Content-Length` with `Transfer-Encoding`, duplicate lengths,
  obs-fold, bare `LF`/`CR`, `NUL`, bad chunk sizes, ...) to the server alone
  and through nginx, Caddy and HAProxy, and checks that the proxy and the
  server agree on where each request ends. The cases are in the fuzz corpus.
- An HTTP/1.1 request without `Host`, or any request with two, is rejected
  with `400`; chunk extensions over 4 KB per request too.
- The server refuses to start if any llhttp lenient flag is on.
- Response header names set by handlers must be tokens, and values and the
  content type may hold no control character but tab; otherwise `500` and a
  `bad-header` log line (before, only `CR` and `LF` were refused).
- PROXY v1 lines are parsed strictly (six fields one space apart, ports up
  to 65535, the address family matching `TCP4`/`TCP6`).
- Log files are created with mode `0640`.
- `SECURITY.md` (private reporting) and `docs/THREAT_MODEL.md`.

### Added
- `--user`/`--group` (Linux): drop root after binding, check it can't be
  regained, set `PR_SET_NO_NEW_PRIVS`.
- `--seccomp[=on|log|off]` (Linux): a system call filter on every thread
  allowing only what the server uses.
- `deploy/cerveur.service`: a sandboxed systemd unit.
- CMake and Meson builds: static and shared library, the demo
  (`cerveur-demo`), headers under `include/cerveur/`, a CMake package
  (`find_package(cerveur)`, `cerveur::cerveur`) and a pkg-config file.
  Hardened compiler and linker flags on by default.
- Release workflow: builds for Linux x86-64 and ARM64 and Windows x86-64,
  `SHA256SUMS` signed with Sigstore, build provenance attestations, an SPDX
  SBOM.
- CI: clang-tidy and the clang static analyzer, CodeQL, MemorySanitizer, the
  hardened build under `--seccomp`/`--user`/systemd, the CMake and Meson
  builds, a nightly hour of fuzzing per target with a kept corpus and a
  coverage report. The fuzz drivers can write a libFuzzer dictionary
  (`--write-dict`).

## [0.2.0] - 2026-12-05

### Added
- Worker pool for blocking work: `http_offload()`, `http_job_done()` and
  `http_blocking()` run a slow call on a pool of threads (`--blocking-threads`,
  default 16; 0 runs jobs inline) while the reactor keeps serving other
  connections. A handler that ends while its jobs run hands them its task
  struct, freed after the last one finishes. Demo route `GET /blocking`.
- Runtime configuration: `http_server_config`, `http_config_init()`,
  `http_config_parse_args()` and `http_server_run()`. Timeouts and limits
  that were compile-time constants are now settings and command-line
  options: `--header-timeout`, `--idle-timeout`, `--body-limit`,
  `--ws-max-message`, `--ws-ping`, `--ws-pong`, `--ws-stall`,
  `--sse-keepalive`, `--linger`. `--print-config` prints the settings in use.
- `test_config.py`: command-line checks, and timeouts set at run time.
- Limits against resource exhaustion, each a setting and an option, all on
  by default except the rate limit: `--max-connections` (accepting pauses;
  clients wait in the backlog), `--max-conns-per-ip`, `--max-requests-per-conn`,
  `--body-min-rate`, `--response-min-rate`, `--body-timeout`,
  `--max-buffered-total`, `--rate-limit` / `--rate-burst` and a per-route
  `http_route.rate_limit`. Every refusal is counted (`limits` in `/stats`).
  See "Limits and abuse protection" in the README.
- `test_limits.py` and `fuzz/fuzz_limits.c`.
- Hooks (middleware): `before`, `on_response_head` and `after` hooks for the
  server, a route group or a route; route groups (`http_route.group`,
  nested up to 4 deep); `http_app()`, `http_route_data()`, per-request slots
  (`http_local_*`); custom error pages (`http_server_config.error_page`);
  built-in hooks for request IDs, CORS and security headers. See "Hooks,
  route groups and application state" in the README.
- Route tables are checked at startup; mistakes stop the server (exit 2).
- Logging: an access log (`--access-log`) and an error log (`--error-log`),
  JSON or text, written through per-reactor buffers by a writer thread so
  that they never block a request (lines are dropped and counted instead);
  escaping of request data, sampling, rate-limited error messages,
  `http_log()`, reopening on `SIGHUP`, `log_sink`.
- Metrics in Prometheus format (requests by route and status, per-route
  latency histograms, outcomes, limits, connections, WebSockets, pub/sub,
  jobs, ...), on a separate admin listener (`--admin`) with `/healthz` and
  `/readyz`; `--drain-ms`; `http_metrics_write()`.
- `--defer-accept` (Linux): accept connections once their first bytes
  arrive (TCP_DEFER_ACCEPT); one system call less per connection.
- `bench/axum/`: the Axum server the benchmarks compare with.
- `test_observability.py`, `fuzz/fuzz_log.c`; the performance gate prints
  where instructions go when it fails, and reports the cost of optional
  features.
- `test_hooks.py`; the HTTP fuzz target routes through nested groups.

### Fixed
- Linux: running out of file descriptors made a reactor spin at 100% CPU
  (the level-triggered listener was reported again at once). The listener
  now pauses for 100 ms.
- Windows: an `AcceptEx` that couldn't be posted (out of sockets or memory)
  was dropped; after 16 such failures the server stopped accepting
  connections for good. It is now retried.
- A response header that didn't fit was dropped silently; the response is
  now a `500` (the buffer also grew from 1 KB to 4 KB).
- A request body or a response trickling one byte at a time kept a
  connection and its 44 KB request context busy indefinitely; the minimum
  rates now cut them off.

### Changed
- Streamed output: `http_sendf` formats straight into the output buffer;
  the formatter copies literal text while it scans it and writes decimal
  numbers straight into the output; the streaming loop doesn't flush while
  more request body is already buffered; a streamed response that keeps
  filling its 32 KB buffer gets a 128 KB one for the rest of the request.
  On Linux, `/stream` (2,000 formatted lines) went from 24–31% behind Axum
  to 24% ahead, and `/echo` (64 KB) from 20–25% behind to level (9–12%
  ahead when the load generator isn't the limit).
- Response heads are written without the printf-like formatter, and request
  contexts no longer zero arrays they only use up to a count: with every
  feature above at its default, a keep-alive request costs 31% fewer
  instructions than in 0.1.0 (3,836 against 5,547) and a new connection 18%
  fewer (7,619 against 9,283).
- Optional features cost less on the request path (instructions per
  keep-alive request, CI): the rate limit 1.1–1.5% (the connection's own
  client needs no lookup, its table entry is cached), the access log 4.6%
  on the reactor (binary records there, lines formatted on the writer
  thread), metrics 1.1% (request durations from the CPU's time-stamp counter
  on x86, anchored to the monotonic clock at every poll).
- The rate limiter counts in microseconds: with a millisecond clock, only
  `rate_burst` requests got through per millisecond, whatever the rate.
- The header timeout and the idle timeout are separate settings (both still
  default to 10 s).
- Every setting is checked at startup and a bad value stops the server with
  a message (exit status 2). `--keepalive` below the header timeout used to
  be raised silently; it is now an error. Numbers must be whole numbers
  (`--keepalive=abc` used to mean 0).
- `100 Continue` is sent after the route's checks (rate limits, `before`
  hooks) rather than as soon as the route is found.
- 204 and 304 responses no longer carry `Content-Length`.
- `deploy/fetch_deps.sh` pins STC (by commit and SHA-256) and llhttp (by
  release tag) instead of taking the latest versions.

## [0.1.0] - 2026-09-29

First release.

### Server
- Multi-core HTTP/1.1 server: one reactor thread per core, one STC stackless
  coroutine per connection, llhttp for parsing.
- Keep-alive, pipelining, chunked request and response bodies,
  `Expect: 100-continue`, `413`/`431`/`400` for oversized or malformed
  requests, lingering close.
- Router with `:name` parameters and a trailing `*name` wildcard; `404`, `405`
  with `Allow`; `HEAD` served by `GET` routes.
- Buffered, streaming and WebSocket handlers; timers; server-sent events with
  keepalive comments.
- WebSockets (RFC 6455): fragmentation, UTF-8 validation, ping/pong, close
  handshake, keepalive pings, detection of peers that stop reading.
- Publish/subscribe between connections across threads.
- Load-based rebalancing: busy connections move between cores, mid-request if
  need be.
- Reverse-proxy support: client address from `X-Forwarded-For` (trusted
  proxies only) or the PROXY protocol v1/v2, and `X-Forwarded-Proto`; example
  configurations for Caddy, nginx and HAProxy.
- Graceful shutdown on SIGINT/SIGTERM (Ctrl+C / Ctrl+Break on Windows).

### Platforms
- Linux: epoll, one `SO_REUSEPORT` listener per reactor.
- Windows 10 1703+ (MinGW-w64): I/O completion ports, overlapped reads and
  writes straight into the connection's buffers, `AcceptEx`.

### Using it
- Stand-alone demo program, or a library for C and C++ programs
  (`-DSERVER_NO_MAIN`, `server.h`, `http_server_main()`); `example.cpp`.

### Performance
- Built-in formatter for the common `printf` conversions, used by the
  `*printf` handler APIs and response headers.
- Input buffer that grows from 16 KB to 64 KB for bulk transfers and shrinks
  back when the connection goes idle.
- `-DOUT_CAP` to enlarge the response buffer for large-body workloads;
  `-DIO_STATS` for per-request system call counts.
- `bench.py`: benchmark driver (oha) reporting throughput, latency and server
  CPU per request.

### Quality
- Test suites for HTTP, WebSockets, pub/sub and proxy deployments;
  `deploy/run_tests.sh`.
- Fuzz targets for request parsing, WebSocket frames, PROXY headers and the
  formatter (libFuzzer, or a built-in driver).
- Continuous integration on Linux (gcc, clang, AddressSanitizer +
  UndefinedBehaviorSanitizer, ThreadSanitizer, fuzzing, proxy tests) and
  Windows.

[Unreleased]: https://github.com/mancap314/cerveur/compare/v0.5.0...HEAD
[0.5.0]: https://github.com/mancap314/cerveur/releases/tag/v0.5.0
[0.4.0]: https://github.com/mancap314/cerveur/releases/tag/v0.4.0
[0.3.0]: https://github.com/mancap314/cerveur/releases/tag/v0.3.0
[0.2.0]: https://github.com/mancap314/cerveur/releases/tag/v0.2.0
[0.1.0]: https://github.com/mancap314/cerveur/releases/tag/v0.1.0
