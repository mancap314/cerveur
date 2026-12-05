# Plan for 0.4: usability

Roadmap items D4, D1, D3, F1, F7 and F2 ([ROADMAP.md](ROADMAP.md)), in the
order they are built: each later item is tested with the first one. Rules for
all of them:

- Nothing costs a request that doesn't use it: the performance gate stays
  green (`bench/gate.py`, instructions per request).
- Every new parser of untrusted input (cookies, forms, file paths, JSON,
  upstream responses) gets limits, a fuzz target and tests of hostile input.
- Every feature is documented in the README and the changelog, and tested
  in CI on Linux and Windows.

## 1. Testing without sockets (D4)

The real connection loop (`conn_run`) runs on in-memory buffers instead of a
socket, on a reactor the test drives, with a clock the test moves: parser,
router, hooks, handlers (buffered, streaming, WebSocket), timeouts, limits
and logs behave as in production.

- [ ] In-memory transport: `fill()` and `flush()` read and write a buffer pair
      when the connection has one; closing, resets and the WebSocket
      going-away frame are seen by the test.
- [ ] `http_test_start(cfg, routes)` / `http_test_stop()`: the setup
      `http_server_run()` does, shared, without listening or threads (blocking
      jobs run inline).
- [ ] `http_test_request()`: one request, the whole response (status, headers,
      de-chunked body); `http_test_header()`.
- [ ] Connections: `http_test_connect()`, raw bytes in and out, half-close,
      client close, `http_test_closed()`; several connections (pub/sub).
- [ ] `http_test_advance(ms)`: the fake clock fires handler timers and
      timeouts.
- [ ] WebSocket helpers: send a masked frame, read a message.
- [ ] `tests/test_unit.c`: a C test suite of our own using it, in CI on Linux
      (with sanitizers) and Windows.
- [ ] Performance gate unchanged.

## 2. Request and response helpers (D1)

- [ ] Query: `http_query_int()`, repeated keys (`http_query_next()`).
- [ ] Forms: `application/x-www-form-urlencoded` bodies (`http_form()`,
      `http_form_int()`), same decoder as the query.
- [ ] Cookies: `http_cookie()`; `http_set_cookie()` with secure defaults
      (`HttpOnly`, `SameSite=Lax`, `Secure` over HTTPS), and options.
- [ ] JSON writer: `http_json` builder writing into the response (objects,
      arrays, escaped strings, numbers, booleans, null), checked nesting.
- [ ] JSON reader: yyjson, optional (`-DHTTP_YYJSON`), pinned and checked by
      `deploy/fetch_deps.sh`; `http_json_body()` parses the request body into
      a document freed with the request.
- [ ] `http_redirect()`, `http_accepts()` (content negotiation).
- [ ] Fuzz targets: cookies, forms, the JSON writer's escaping.

## 3. Safer handlers (D3)

- [ ] `http_send_all()` (a whole buffer of any size, no coroutine needed),
      `http_send_lines()` (lines from a callback until it says stop).
- [ ] `-DHTTP_DEBUG`: the handler's stack area is filled with a pattern
      before each resume, so a local read after an await is obviously wrong.
- [ ] Documentation: the rule, the wrong and right versions side by side.

## 4. Static files (F1)

- [ ] `http_static(prefix, dir, options)` route: `GET`/`HEAD`, content type
      from the extension, `ETag`/`Last-Modified` and `304`, one `Range`
      (`206`/`416`), `Cache-Control`, optional `index.html`, no listings.
- [ ] Paths: decoded once; `..`, `NUL`, backslashes, drive letters and device
      names (Windows) rejected; files opened beneath the root directory
      (`openat2` with `RESOLVE_BENEATH` where available); symbolic links
      leaving the root and hidden files refused.
- [ ] Files read on the worker pool, never on the reactor.
- [ ] Fuzz target for path handling; a test suite of traversal attempts.

## 5. Zero-downtime reload (F7)

- [ ] `SIGHUP` (Linux) / `http_server_reload()`: limits, trusted proxies and
      log settings that can change apply to new connections and requests;
      the rest are reported as needing a restart.
- [ ] Graceful shutdown: `/readyz` down, drain, `Connection: close` on the
      next response, WebSockets closed with 1001.
- [ ] Binary upgrade (Linux): systemd socket activation (`LISTEN_FDS`), and
      handing the listeners to a new process over a Unix socket; the old one
      drains for `--drain-ms`.

## 6. HTTP client (F2)

- [ ] `http_client_request()` and `cco_await(http_client_done())` in
      handlers; response head, then the body as a stream (`http_body_ready`
      shape).
- [ ] llhttp in response mode; per-reactor connection pool per host and
      port; timeouts (connect, head, whole request); limits on head and body.
- [ ] Name resolution on the worker pool.
- [ ] `--seccomp` with an option allowing outgoing connections.
- [ ] Tests against a local server; fuzz target for response parsing.

## Release

- [ ] README, CHANGELOG, ROADMAP ticks; version 0.4.0; PR, tag, release.
