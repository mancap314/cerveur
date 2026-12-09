# Roadmap

Everything after the first milestone ([PLAN.md](PLAN.md): runtime
configuration, limits, hooks, logging and metrics). Items are grouped by
area and numbered so they can be referred to (e.g. §S2). Within each area
they are in priority order; the release plan at the end orders them across
areas.

**Priorities:** security first, then performance, then features. The rules
from PLAN.md apply to every item: no cost on the request path when a feature
is off, a measured cost when it's on (instruction-count gate in CI), safe
defaults, fuzz targets for every parser of untrusted input.

Size: **S** = days, **M** = 1–3 weeks, **L** = more than a month.

---

## S: security and hardening

### S1. Request smuggling and protocol conformance tests (M)

llhttp handles most of this, but nothing proves our use of it is safe.

- [x] A test suite of known smuggling cases: `Content-Length` together with
      `Transfer-Encoding`, duplicate or conflicting `Content-Length`,
      `Transfer-Encoding: chunked` not last, obs-fold, bare `LF`, spaces
      before the colon, invalid chunk sizes, `NUL` in headers, oversized
      chunk extensions. `smuggling_cases.py`, `test_smuggling.py`: 36 cases,
      plus Host and chunk extension checks added to the server.
- [x] Run each case against cerveur alone and behind each proxy config
      (nginx, Caddy, HAProxy, as `test_proxy.py` does) and check that
      the proxy and the server agree on where every request ends.
      `test_smuggling.py --stack`, in the CI proxy job.
- [x] Check that llhttp's lenient flags all stay off, and assert it at
      startup.
- [x] Add the cases to the fuzz corpus of `fuzz/fuzz_http.c`.

### S2. Security policy and threat model (S)

- [x] `SECURITY.md`: supported versions, how to report a vulnerability
      privately (GitHub private advisories), what to expect after a report.
- [x] `docs/THREAT_MODEL.md`: what the server defends against (malformed
      input, resource exhaustion, spoofed client addresses) and what it
      leaves to the proxy or the application (TLS, auth, DDoS at the network
      level), with every limit and its default.

### S3. Continuous fuzzing (S)

- [x] Apply to OSS-Fuzz, or run a nightly CI job with longer runs (1 hour
      per target) that keeps its corpus between runs.
      `.github/workflows/fuzz-nightly.yml`, with a dictionary per target;
      the corpus is minimised and kept in the Actions cache.
- [x] Coverage report of the fuzz targets (the nightly job's summary and an
      HTML report).
- [x] Add targets for whatever untrusted input they don't reach (cookies and
      forms from §D1, multipart, static file paths from §F1, when they exist).
      0.4: `fuzz_helpers`, `fuzz_static`; 0.5: `fuzz_multipart`.

### S4. Hardening the build and the process (S)

- [x] Hardened build flags documented and used in CI release builds:
      `-D_FORTIFY_SOURCE=3`, `-fstack-protector-strong`, `-fPIE -pie`,
      `-Wl,-z,relro,-z,now`, `-fcf-protection` (and the MinGW equivalents:
      `--dynamicbase`, `--nxcompat`, `--high-entropy-va`). On by default in
      CMake and Meson; about one instruction per request.
- [x] Linux: optional `--user`/`--group` to drop privileges after binding
      (for port 80 without a proxy), `PR_SET_NO_NEW_PRIVS`, and an optional
      seccomp filter allowing only the system calls the server uses.
      `src/sandbox.c`; tested in CI as root with `--user=nobody --seccomp`.
- [x] Example systemd unit with sandboxing (`ProtectSystem=strict`,
      `NoNewPrivileges`, `PrivateTmp`, `RestrictAddressFamilies`, ...).
      `deploy/cerveur.service`, started and reloaded in CI.

### S5. Static analysis in CI (S)

- [x] clang-tidy (security and bugprone checks) and `scan-build` on every
      push; CodeQL for C on GitHub.
- [x] MSan job (uninitialized reads; useful because `conn_new` and
      `ctx_acquire` deliberately leave buffers uninitialized).

### S6. Request ID and trace propagation (S)

- [x] W3C `traceparent`/`tracestate`: taken from trusted proxies only,
      checked, passed to the access log and available to handlers
      (`http_trace_id(x)`), so a request can be followed from the proxy into
      the application. 0.5, with the HTTP client passing it on and
      `HTTP_REQUEST_ID_TRACE_HOOKS`.

---

## P: performance

Every item starts with a measurement showing the problem, and ends with the
Linux and Windows benchmarks re-run against the baselines from PLAN.md
phase 0.

### P1. Linux tuning (M)

The Linux build has had no performance work yet; Windows did.

- [ ] Profile the keep-alive, new-connection, stream and echo scenarios with
      `perf` and write down where the time goes.
- [ ] Edge-triggered epoll (`EPOLLET`) for connections, to drop the
      `epoll_ctl` calls that `set_interest` makes when interest changes;
      compare system calls per request.
- [ ] `TCP_DEFER_ACCEPT` on listeners (wake only when the first bytes
      arrive), and `SO_INCOMING_CPU` or a `SO_ATTACH_REUSEPORT_CBPF` program
      so a connection is handled on the CPU that receives its packets.
- [ ] `writev` the response head and body together instead of copying the
      body into `out` (bodies larger than a threshold).
- [ ] Batch accepts and wake-ups: measure `accept4` calls per connection in
      the new-connection scenario.

### P2. Router (S)

- [x] `dispatch()` (`src/http.c`) compares the path with every route in
      order. Build a tree (radix tree on path segments) at startup, so
      routing cost no longer grows with the number of routes. Keep the
      current behaviour exactly: first match in table order, `405` with the
      right `Allow`, `HEAD` on `GET`. The fuzzer compares the old and new
      routers on random tables and paths. 0.5 (`fuzz_router`).
- [x] Benchmark with 10, 100 and 1,000 routes. 0.5 (`bench/router.c`).

### P3. Runtime buffer sizes (M)

- [x] Make `IN_CAP`, `OUT_CAP`, `HDR_ARENA`, `MAX_HEADERS` and `MAX_PARAMS`
      runtime settings: allocate `struct conn` and `http_ctx` with their
      buffers in one block of a size computed at startup, instead of fixed
      arrays. This lets people use larger output buffers (about 10% less CPU
      for large bodies) without recompiling. 0.5: `--read-buffer`,
      `--response-buffer`, `--header-buffer`; `MAX_HEADERS` and
      `MAX_PARAMS` stay compile-time (arrays in the context, rarely changed).
- [x] Give WebSocket and SSE streams a smaller output buffer than
      request/response traffic (today every open stream keeps a full
      `OUT_CAP`), growing only when they send in bulk, as the input buffer
      already does. 0.5: a waiting stream whose buffer held more than 4 KB
      keeps a 4 KB one; one that never did keeps its buffer (its unused
      pages aren't resident).

### P4. io_uring backend on Linux (L)

- [ ] A third backend next to epoll and IOCP, chosen at startup when the
      kernel supports it: multishot accept and receive, provided buffers
      (so idle connections don't each hold a 16 KB buffer, a large memory
      saving for many idle WebSockets), linked send and close.
- [ ] Windows' IOCP code already works with completions, so the backend can
      follow its structure (`src/eventloop.c`).
- [ ] Only kept if it beats epoll by a clear margin in the benchmarks; it
      stays optional.

### P5. Zero-copy for large responses (M)

- [ ] `sendfile` (Linux) and `TransmitFile` (Windows) for files (§F1).
- [ ] `MSG_ZEROCOPY` for large in-memory bodies, measured: it only pays off
      above roughly 10 KB.

### P6. Memory per connection (S)

- [x] Measure memory per idle connection, per idle WebSocket and per SSE
      stream at 100,000 connections, and publish the numbers in the README
      (a common question for anyone comparing with nginx). 0.5:
      `bench/memory.py`, the CI job `memory`.
- [ ] Free the 44 KB request context when a streaming handler is only
      waiting on timers or pub/sub mail with nothing left to send (most
      long-lived SSE streams).

---

## F: features compared with nginx

### F1. Static files (M)

- [x] `http_static(prefix, root_dir, options)` building a route: `GET`/`HEAD`,
      `Content-Type` from the extension (built-in table), `ETag` (size and
      modification time) and `Last-Modified` with `304` answers, `Range` with
      a single range (`206`/`416`), `Cache-Control` per option, optional
      `index.html`, no directory listings. 0.4: `HTTP_STATIC(prefix, &options)`.
- [x] Security: decode the path once, reject `..`, `NUL`, backslashes and
      drive letters (Windows), open files relative to a directory handle
      (`openat` with `RESOLVE_BENEATH` on Linux 5.6+), refuse symbolic links
      leaving the root, no hidden files by default. A fuzz target for path
      handling, and a test suite of traversal attempts. 0.4 (`fuzz_static`,
      38 attempts in `test_static`).
- [x] Files are opened and read on the worker pool, never on the reactor;
      the transfer uses §P5. 0.4: read in pieces of up to 256 KB (§P5 later).
- [x] Precompressed files: serve `file.br` / `file.gz` next to `file` when
      the client accepts them (no compression at request time). 0.5 (`.precompressed`).

### F2. HTTP client (M)

`tcp_open` gives raw TCP. An HTTP client on top of it, with the same
coroutine style:

- [x] `http_client_request(x, &t->req, "GET", url, headers, body)` then
      `cco_await(http_client_done(&t->req))`; response head, then the body
      as a stream (same API shape as `http_body_ready` / `http_body_take`).
      0.4: `http_client_request(x, &options)`, the exchange on the worker pool.
- [x] llhttp in response mode for parsing; connection pooling per
      (host, port) on each reactor; timeouts for connect, head and whole
      request; limits on response head and body size. 0.4: one pool for the
      process, `fuzz_client`, `--seccomp=client`.
- [ ] No TLS at first (calls to services on a private network); TLS once §F4
      exists.

### F3. Reverse proxy (L)

Built on §F2: a route that forwards to upstreams.

- [ ] `http_proxy_route(prefix, upstreams, options)`: forwards the request
      and streams both bodies with backpressure in both directions, adds
      `X-Forwarded-*`, removes hop-by-hop headers, forwards WebSocket
      upgrades.
- [ ] Load balancing (round-robin, least connections), passive health checks
      (take an upstream out after N failures) and active ones (periodic
      `GET`), retries only for idempotent requests that sent nothing yet.
- [ ] Smuggling tests (§S1) with cerveur as the proxy.

### F4. TLS, optional (L)

Today TLS is left to a proxy. Optional TLS removes that sidecar for simple
deployments:

- [ ] Behind a compile-time switch, so the default build stays free of
      dependencies. One library (OpenSSL 3, or rustls through its C API),
      used through memory buffers so it works the same on epoll, IOCP and
      io_uring.
- [ ] TLS 1.2 and 1.3 only, modern cipher list, certificate reload without
      restart, SNI with several certificates, ALPN (`http/1.1` only until
      §F6).
- [ ] Handshakes are CPU-heavy: count them in the reactor load used for
      rebalancing; measure handshakes per second per core.
- [ ] Automatic certificates (ACME) stay out of scope: use certbot or a
      proxy.

### F5. Response compression (M)

- [ ] gzip (zlib) and optionally brotli, chosen by `Accept-Encoding`, for
      compressible types above a minimum size, for buffered and streamed
      responses. Off by default.
- [ ] Never for responses that mix secrets with input an attacker controls
      (BREACH): document it, and let routes turn compression off.
- [ ] Compression runs on the reactor for small bodies and on the worker
      pool above a threshold; measure both.

### F6. HTTP/2 (L)

- [ ] Only once everything above is done, and only if users ask for it
      without a proxy in front. Uses nghttp2 for framing; each stream maps to
      the existing request context and handler API.
- [ ] HTTP/2 has its own attacks (rapid reset, CONTINUATION floods, HPACK
      bombs): limits and fuzzing for each before release.
- [ ] HTTP/3 stays out of scope.

### F7. Zero-downtime reload and upgrade (M)

- [x] Configuration reload on `SIGHUP` (Linux) or `http_server_reload()`:
      new limits, trusted proxies and log settings for new connections
      without a restart. Only for settings that can change safely; the rest
      require a restart and say so. 0.4, with `--config=FILE`.
- [x] Binary upgrade on Linux: the old process passes its listening sockets
      to the new one (over a Unix socket, or systemd socket activation with
      `LISTEN_FDS`), stops accepting, and drains its connections for up to
      `--drain-ms`. On Windows, document the alternative (two instances
      behind the proxy). 0.4: `--handoff=PATH`, `LISTEN_FDS`.
- [x] Shutdown: stop accepting, mark `/readyz` as down, wait `--drain-ms`,
      send `Connection: close` on the next response of every keep-alive
      connection, close WebSockets with code 1001, then stop. 0.4.

### F8. More platforms (M)

- [ ] macOS and FreeBSD with kqueue; CI on macOS.
- [ ] MSVC (Visual Studio) builds next to MinGW: replace GNU extensions and
      `getopt`, test on CI.
- [x] ARM64 Linux in CI (the atomics and memory orderings have only been
      tested on x86, which forgives more). 0.5: job `arm64`, with ThreadSanitizer.

---

## D: developer experience (compared with Axum)

### D1. Request and response helpers (M)

Every one of these parses untrusted input: each gets a fuzz target and limits.

- [x] Cookies: `http_cookie(x, name)` and `http_set_cookie(x, name, value,
      options)` with secure defaults (`HttpOnly`, `Secure` when the scheme is
      `https`, `SameSite=Lax`). 0.4.
- [x] Forms: `application/x-www-form-urlencoded` body fields
      (`http_form(x, key, buf, cap)`, the same shape as `http_query`). 0.4.
- [x] Multipart (`multipart/form-data`) as a stream: a streaming handler
      receives each part's headers, then its data in chunks, so large
      uploads never sit in memory. Limits on the number of parts and header
      size. 0.5.
- [x] JSON: no built-in parser; documented integration with yyjson (fast,
      MIT), with an example reading a request and writing a response, and a
      small helper to write escaped JSON strings with the built-in
      formatter. 0.4: yyjson built in as an option (`http_json_body()`), and a
      JSON writer (`http_json`).
- [x] `http_redirect(x, status, location)`, `Accept` negotiation helper.
      0.4 (`http_redirect()`, `http_accepts()`).
- [x] Typed header helpers (`http_header_int`, ...). 0.5: `http_header_int()`, `http_list_next()`, `http_header_q()`.

### D2. Hooks that can wait (M)

- [x] `before` hooks written as coroutines (like streaming handlers), so a
      hook can call an auth service with §F2 or a database through
      `http_blocking`, without blocking the reactor, before the body is
      read.
- [x] Per-route timeout hook: answer `503` if the handler hasn't responded
      within a given time. 0.5: `before_async`, `timeout_ms`.

### D3. Safer coroutine handlers (M)

The rule "local variables don't survive a `cco_await`" is the easiest way to
get a bug with this library.

- [x] A debug build mode (`-DHTTP_DEBUG`) that fills the stack area a handler
      used with a pattern before each resume, so a local read after an
      await gives an obviously wrong value instead of an occasionally right
      one. Document it next to the rule. 0.4.
- [x] Helpers for the common shapes, so fewer handlers need to be written as
      coroutines: send a whole buffer of any size (`http_send_all`), send
      lines from a callback until it returns false, forward an outbound
      stream to the client. 0.4: `http_send_all()`, `http_send_from()`
      (forwarding: with the HTTP client's `.stream`).
- [ ] More C++ examples covering the pitfalls, and a check in CI that
      `example.cpp` builds with `-Werror` on GCC, Clang and MSVC.

### D4. Testing without sockets (M)

- [x] An in-process test client: `http_test_request(app, "GET", "/users/42",
      headers, body)` returning status, headers and body, running the real
      parser, router, hooks and handlers on a reactor without a socket.
      Works for streaming handlers, and for WebSockets with a scripted peer.
      0.4: `http_test_*`, with a fake clock.
- [x] Use it for a C unit test suite of our own, run in CI, next to the
      Python suites. 0.4: `tests/test_unit.c`.

### D5. Documentation (M)

- [x] An API reference generated from `server.h` (one page per area). 0.5:
      `docs/gen_api.py`, checked in CI.
- [x] Guides: deploying behind each proxy, writing a streaming handler, using
      a database (worker pool and outbound TCP), securing an application
      (limits, hooks, headers), tuning for many idle connections. 0.5:
      `docs/guides/`.

---

## O: packaging and operations

### O1. Build systems and distribution (M)

- [x] CMake (also used by vcpkg and Conan) and Meson builds producing a
      static and a shared library plus the demo; a pkg-config file;
      `install` targets. Checked in CI on Linux and Windows with a program
      built against the installed library (`deploy/consumer/`).
- [x] Pin the dependencies: llhttp and STC versions and checksums in one
      file, checked by `deploy/fetch_deps.sh`, and updated on purpose (with
      Dependabot or Renovate watching for new releases). Today they are taken
      from the latest `release` branch and `main`.
- [x] Remove `server.exe` and `server_t.exe` from the repository and ignore
      them; release binaries come from CI instead.

### O2. Releases and API stability (S)

- [x] Release workflow: tagged builds for Linux (x86-64, ARM64) and Windows,
      checksums, signed with Sigstore or minisign, SBOM.
      `.github/workflows/release.yml`: cosign bundle for `SHA256SUMS`, build
      provenance attestations, SPDX SBOM.
- [ ] An API stability promise from 1.0: what may change in minor versions,
      `size` fields in public structs (as `http_server_config` has),
      deprecation warnings for one minor version before removal.
- [ ] A container image (distroless or Alpine, non-root user) for the demo
      and as a base image.

### O3. Production checklist (S)

- [x] A README page listing what to set before going to production: limits,
      proxy settings, log output and rotation, metrics and alerts, file
      descriptor limits, systemd unit, kernel settings (`somaxconn`,
      `tcp_max_syn_backlog`, port ranges for outbound connections). 0.5:
      [PRODUCTION.md](PRODUCTION.md).

---

## Release plan

| Release | Contents | Theme |
|---|---|---|
| 0.2 | [PLAN.md](PLAN.md) | Limits, hooks, logging and metrics |
| 0.3 | S1, S2, S3, S4, S5, O1, O2 (signed releases) | Security hardening, reproducible builds |
| 0.4 | D4, D1, D3, F1, F7, F2 | Usability: test client, helpers (JSON, cookies, query and forms), safer handlers, static files, zero-downtime reload, HTTP client |
| 0.5 | D2, D1 (multipart, typed headers), P2, P3, P6, S6, D5, O3, F8 (ARM64 CI) ([PLAN_0.5.md](PLAN_0.5.md)) | Real applications: waiting hooks, uploads, router, memory per connection, trace context, documentation |
| 0.6 | P1, P5, O2 (container image) ([PLAN_0.6.md](PLAN_0.6.md)) | Linux performance |
| 0.7 | F4, F5, F8 | Optional TLS, compression, macOS/FreeBSD/MSVC |
| 1.0 | O2 (API promise), the rest of S3 | Stable API |
| Later | F3, P4, F6 | Reverse proxy, io_uring, HTTP/2: only if users need them |

1.0 doesn't need TLS, HTTP/2 or a reverse proxy: it is a fast, safe, well
observed HTTP/1.1 application server behind a proxy, which is where it
already competes with Axum.
