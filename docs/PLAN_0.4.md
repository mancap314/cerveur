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

- [x] In-memory transport: `fill()` and `flush()` read and write a buffer pair
      when the connection has one; closing, resets and the WebSocket
      going-away frame are seen by the test.
- [x] `http_test_start(cfg, routes)` / `http_test_stop()`: the setup
      `http_server_run()` does, shared, without listening or threads (blocking
      jobs run inline).
- [x] `http_test_request()`: one request, the whole response (status, headers,
      de-chunked body); `http_test_header()`.
- [x] Connections: `http_test_connect()`, raw bytes in and out, half-close,
      client close, `http_test_closed()`; several connections (pub/sub).
- [x] `http_test_advance(ms)`: the fake clock fires handler timers and
      timeouts.
- [x] WebSocket helpers: send a masked frame, read a message.
- [x] `tests/test_unit.c`: a C test suite of our own using it, in CI on Linux
      (with sanitizers) and Windows.
- [x] Performance gate unchanged: the test connection is checked for only
      where `recv`/`send` fail (Linux), about 5 instructions per request
      (3,890 -> 3,895, within noise of the gate).

## 2. Request and response helpers (D1)

- [x] Query: `http_query_int()`, repeated keys (`http_query_next()`, raw pairs,
      and `http_url_decode()`); keys are now compared decoded.
- [x] Forms: `application/x-www-form-urlencoded` bodies (`http_form()`,
      `http_form_int()`), same decoder as the query.
- [x] Cookies: `http_cookie()`; `http_set_cookie()` with secure defaults
      (`HttpOnly`, `SameSite=Lax`, `Secure` over HTTPS), and options.
- [x] JSON writer: `http_json` builder writing into the response (objects,
      arrays, escaped strings, numbers, booleans, null), checked nesting.
- [x] JSON reader: yyjson 0.13.0, optional (`-DHTTP_YYJSON`; on in CMake and
      Meson), pinned and checked by `deploy/fetch_deps.sh`, in the SBOM;
      `http_json_body()` parses the request body into a document freed with
      the request.
- [x] `http_redirect()`, `http_accepts()` (content negotiation).
- [x] Fuzz target `fuzz_helpers`: query and form iteration, cookies (read and
      set: an accepted cookie can't add a header), Accept, the JSON writer
      (its output is checked to be valid JSON, misuse included).

## 3. Safer handlers (D3)

- [x] `http_send_all()` (a whole buffer of any size, its position kept in the
      request), `http_send_from()` (a callback fills the output buffer until
      it returns 0, or -1 to abort; built instead of `http_send_lines()`: it
      covers lines and anything else). `http_send()` past `HTTP_SEND_MAX` now
      logs `send-too-big`.
- [x] `-DHTTP_DEBUG` (CMake `CERVEUR_DEBUG`, Meson `handler_debug`): 16 KB of
      stack under the handler is filled with `0xA5` before each resume and the
      handler's frame moves by up to 512 bytes, so a local read after an await
      reads `0xA5A5A5A5`; a C test checks it (CI: gcc, clang, Windows, `-O0`).
- [x] Documentation: the rule, the wrong and right versions side by side
      (README, "Streaming handlers: the one rule").

## 4. Static files (F1)

- [x] `HTTP_STATIC(prefix, &options)` route (`http_static_serve`): `GET`/`HEAD`,
      content type from the extension (`http_content_type()`), `ETag` and
      `Last-Modified` with `304`, one `Range` (`206`/`416`, `If-Range`),
      `Cache-Control` (default `no-cache`), optional `index.html` (a directory
      without its `/` is redirected), no listings. Sent with a real
      `Content-Length`: new `http_start_length()`, which refuses bytes past
      the declared length.
- [x] Paths: decoded once (by the router); `.`/`..`, hidden names, empty
      segments, backslashes, colons, controls, device names, 8.3 short names
      and names ending in `.` or ` ` rejected on every platform; opened
      beneath the root (`openat2` with `RESOLVE_BENEATH`, a no-symlink walk
      before Linux 5.6, the final path on Windows); only regular files, and on
      Windows none hidden or system.
- [x] Files opened and read on the worker pool (one job for most files: open
      and the first 256 KB), never on the reactor; a job that outlives its
      handler closes the file itself.
- [x] Fuzz target `fuzz_static` (path check re-checked independently, ranges
      in bounds, date round trip); `test_static`: 38 traversal and naming
      attempts, symbolic links in and out of the root (Linux), validators,
      ranges, a file larger than the read buffer. `--seccomp` allows `openat2`
      and `pread64`.

## 5. Zero-downtime reload (F7)

- [x] `SIGHUP` (Linux) / `http_server_reload()`: limits, timeouts, rates,
      trusted proxies, log level, query logging and sampling change while
      running (the reactors park for the swap); the rest is logged as needing
      a restart; invalid settings change nothing. Settings come from the
      command line and a new `--config=FILE`, both read again on `SIGHUP`.
- [x] Graceful shutdown: `/readyz` down, drain with `Connection: close` on
      every response, WebSockets closed with 1001 (already so).
- [x] Binary upgrade (Linux): systemd socket activation (`LISTEN_FDS`, one
      socket per reactor or one shared with `EPOLLEXCLUSIVE`), and
      `--handoff=PATH`: the listeners passed to a new process over a Unix
      socket (`SCM_RIGHTS`); the old one stops accepting and drains for
      `--drain-ms`. `test_upgrade.py` checks no request fails through two
      upgrades in a row.

## 6. HTTP client (F2)

- [x] `http_client_request()` and `cco_await(http_client_done())` in
      handlers; the body whole, or with `.stream` in pieces
      (`http_client_body_ready()` / `http_client_body_take()`).
- [x] llhttp in response mode (strict; `1xx` skipped, trailers ignored);
      connection pool per host and port; timeouts (connect, whole
      exchange); limits on head (16 KB, 64 headers) and body (`max_body`).
- [x] Name resolution on the worker pool.
- [x] `--seccomp=client` allows outgoing connections.
- [x] Tests against a local server (`test_client`: a canned server thread);
      fuzz target `fuzz_client` (response parsing, url and header checks).

Deviation: the whole exchange (lookup, connect, send, receive) runs on the
worker pool with blocking sockets and `poll` deadlines, not on the reactors.
It keeps the reactors' code unchanged and the client simple; the cost is a
worker thread per request in flight (`--blocking-threads`), fine for calls
to a few backends, not for thousands of concurrent outgoing requests. For
the same reason the connection pool is global (with a lock), not per
reactor. "Timeout for the head" is folded into the whole-exchange one.

## Release

- [x] README, CHANGELOG, ROADMAP ticks; version 0.4.0; PR, tag, release.
