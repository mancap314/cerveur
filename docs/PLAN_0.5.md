# Plan for 0.5: real applications

Roadmap items D2, D1 (multipart, typed headers), P2, P3, P6, S6, D5, O3 and
part of F8 ([ROADMAP.md](ROADMAP.md)), plus what 0.4 left open. 0.4 gave
applications their tools; 0.5 closes the gaps an application hits next:
authentication that has to wait for something, file uploads, many routes,
many open streams, and knowing how to run it. Large new subsystems (TLS, a
reverse proxy, HTTP/2, io_uring) stay out.

Items are listed in the order they are built. Rules for all of them, as in
0.4:

- Nothing costs a request that doesn't use it: the performance gate stays
  green (`bench/gate.py`, instructions per request).
- Every new parser of untrusted input (multipart bodies, `traceparent`)
  gets limits, a fuzz target and tests of hostile input.
- Every feature is documented in the README and the changelog, tested in CI
  on Linux and Windows, and tested with `http_test_*` where it can be.

## 1. Leftovers from 0.4

Small items, done first so they don't drag on.

- [x] `--seccomp=client` tested at run time on Linux: a handler that calls a
      local server through `http_client_request()` works under the filter,
      and a system call outside it (in `log` mode) is reported. (Demo route
      `GET /client-probe`, which fetches the server's own `/`, by address and
      through a name lookup; the hardened CI job runs it under `client`,
      `on` and `log`.)
- [x] ARM64 Linux in CI (F8): the C tests and the Python suites on an ARM64
      runner, with ThreadSanitizer if the runner supports it. The atomics
      and memory orderings (`inflight`, the job pool, pub/sub, the log
      queue) have only been tested on x86, and we ship ARM64 builds. (Job
      `arm64`, gcc and TSan; the gcc run also runs the suites under
      `--seccomp=client`, which checks the aarch64 system call list.)
- [x] Precompressed static files (F1): serve `file.br` or `file.gz` next to
      `file` when `Accept-Encoding` allows it, with `Vary: Accept-Encoding`
      and the variant's own ETag. Opened beneath the root like every other
      file. Opt-in (`.precompressed`): each request then tries one or two
      more opens. A variant is served only when the original exists (so a
      client without the encoding sees the same files), and `Range`
      requests always get the original.
- [x] Typed header helpers (D1): `http_header_int()`, `http_list_next()` (a
      parser for comma-separated lists with quality values, shared with
      `http_accepts()`) and `http_header_q()`. In `fuzz_helpers`.

## 2. Hooks that can wait (D2)

Today a `before` hook must answer at once, so a check that needs a database
or another service ends up in every handler.

- [x] Waiting `before` hooks: a hook written as a coroutine (like streaming
      handlers) that can `cco_await` a job (`http_offload()`) or an HTTP
      client call, before the body is read. `Expect: 100-continue` is still
      answered only after every `before` hook said `HTTP_NEXT`.
      (`http_hooks.before_async` and `before_task_size`. It answers by
      responding and lets the request go on by ending without one, instead
      of returning `HTTP_NEXT`/`HTTP_DONE`. It runs in the connection's task
      slot, which the handler uses after it.)
- [x] Hooks that don't wait cost what they cost today: the gate's hook
      scenario doesn't move. (Accepted as it is. Not quite: +28 instructions per request with
      the three built-in hooks, 4,804 -> 4,832, +0.6%; a plain request +16,
      3,885 -> 3,901, +0.4%; run-to-run noise is about 3. The waiting-hook
      loop is out of line (`hooks_step`), the route timeout is worked out
      only when something waits, and whether a request's hooks wait is noted
      per request. What remains: the larger context reset, the per-hook
      check, and `on_response_head` keeping the running hook's arg.)
- [x] While a hook waits, the idle timeout still applies (the header timeout
      has ended: the head is in). A client that leaves is noticed (a
      request without a body is complete, so its FIN means gone), and the
      hook's work is abandoned like a handler's (`task_end`, its jobs
      orphaned, no use after free).
- [x] Per-route timeout: answer `503` when the handler hasn't started its
      response within a given time. Configured on the route or the group,
      and visible in the metrics (`route_timeout`). (No status of the
      route's own: `error_page` can change the body, and 503 with
      `Retry-After` is what a proxy expects. It counts from the request's
      head, over waiting hooks and streaming handlers; buffered handlers
      answer as soon as they're called.)
- [x] Tests with `http_test_*` and the fake clock: a hook waiting on a job,
      a hook refusing after waiting, a client leaving during the wait, a
      timeout firing, `100-continue` order. An example in the demo (an auth
      check that calls a service: `GET /account`, tested in
      `test_hooks.py`).

## 3. Multipart uploads, read as a stream (D1)

- [x] `multipart/form-data` parser that works on pieces of the body as they
      arrive: a streaming handler receives each part's headers (name,
      filename, content type), then its data in chunks, so a large upload
      never sits in memory.
- [x] A small helper for buffered handlers: small forms (no files) read like
      `http_form()`.
- [x] Limits, each a setting: number of parts, size of a part's headers,
      length of the boundary (70 bytes per RFC 2046), total size (the body
      limit). Filenames are returned as sent, never used as paths: the
      documentation says to make your own name. (The boundary is checked
      against RFC 2046's 70 characters always; the others are
      `http_multipart_options`.)
- [x] Fuzz target `fuzz_multipart`, fed in pieces of every size: boundaries
      split across pieces, a boundary-like text inside data, missing final
      boundary, nested multipart refused.
- [x] Tests: uploads through the real loop (chunked and with a length), a
      client that stops mid-upload, limits reached in each place.

## 4. Router (P2)

- [x] A tree built at startup (radix tree on path segments), so routing
      cost no longer grows with the number of routes.
- [x] Same behaviour exactly: first match in table order, `405` with the
      right `Allow`, `HEAD` on `GET`, groups and their hooks, static
      prefixes. A fuzz target compares the old and new routers on random
      tables and paths. The old one is kept as the reference, in the fuzz
      target only. (It stays in the server too, as the fallback when a path
      has the shape of more than 64 routes or the index couldn't be built.
      The tree's candidates are checked by the old matcher, so parameters
      are decoded exactly as before. `Allow` now lists a method once.)
- [x] Benchmarks with 10, 100 and 1,000 routes, in the README. The gate's
      scenarios must not get slower; a gate scenario with 100 routes added.
      (`bench/router.c`, 10/100/1,000 routes: 35/43/64 ns with the index
      against 53/378/3,502 ns for the walk on the Windows laptop, 17/29/38
      against 32/232/2,200 on Linux in CI. The gate: `GET /` 3,897.5
      instructions, as before; `routes` 4,962, now in the reference.)

## 5. Memory per connection (P3, P6)

- [x] Measure first: memory per idle connection, per idle WebSocket and per
      SSE stream at 100,000 connections on Linux. The numbers go in the
      README. `bench/memory.py`, CI job `memory`: 4.7 KB idle, 20.9 KB per
      WebSocket and per event stream (resident memory).
- [x] Runtime buffer sizes (P3): `IN_CAP`, `OUT_CAP` and the header arena
      become settings. `struct conn` and `http_ctx` are allocated with their
      buffers in one block of a size computed at startup. `HTTP_SEND_MAX`
      (a public macro based on `OUT_CAP`) becomes a function or stays the
      default's value: decide, and note it in the changelog. Done: it keeps
      its value, and a send that can't fit grows the buffer.
- [x] WebSocket and SSE streams start with a smaller output buffer and grow
      only when they send in bulk, as the input buffer already does. Done
      the other way round, after measuring: a waiting stream whose buffer
      held more than 4 KB swaps it for a 4 KB one. Swapping every waiting
      stream's buffer saved no resident memory (pages never written aren't
      resident) and cost 0.8 KB per stream in allocator overhead.
- [ ] Free the 44 KB request context while a streaming handler only waits on
      timers or pub/sub mail with nothing left to send (most long-lived SSE
      streams), if the measurement shows it's worth it. Not done: of the
      ~16 KB a waiting stream adds to an idle connection, most is pages the
      handler can still use (the request's headers and parameters in the
      context, its task struct), so freeing the context would mean copying
      them out first. Left in the roadmap (P6).
- [x] Measure again and publish the difference. The gate stays green.
      Resident memory: 4.7 KB idle (unchanged), 21.0 KB per WebSocket and
      20.9 KB per event stream (+0.4%). The gate: `newconn` −4% (closed
      connections' blocks are now recycled per reactor), `keepalive` +2%.

## 6. Trace context (S6)

- [x] W3C `traceparent` / `tracestate` taken from trusted proxies only
      (`--trust-proxy`), checked strictly (version, lengths, hex, not all
      zeros); a bad one is ignored and a new trace started.
- [x] `http_trace_id(x)` for handlers; the trace ID in the access log;
      `traceparent` sent on outgoing `http_client_request()` calls made from
      the handler, with a new span ID.
- [x] The existing request ID hook (`HTTP_REQUEST_ID_HOOKS`) can use the trace
      ID.
- [x] In `fuzz_helpers` (or its own target); tests for each rejected form.

## 7. Documentation (D5, O3)

- [x] An API reference generated from `server.h`, one page per area (server
      and config, routes and hooks, requests, responses, streaming and
      WebSockets, jobs, HTTP client, testing, static files). Generated in
      CI so it can't drift.
- [x] Guides: deploying behind nginx, Caddy and HAProxy; writing a
      streaming handler (and its pitfalls); using a database (the worker
      pool, the HTTP client); securing an application (limits, hooks,
      headers, seccomp); handling uploads.
- [x] Production checklist (O3): limits, proxy settings, log output and
      rotation, metrics and alerts, file descriptor limits, the systemd
      unit, kernel settings (`somaxconn`, `tcp_max_syn_backlog`, port ranges
      for outbound connections).
- [x] The README gets shorter: details move to the reference and guides, and
      it links to them.

## Release

- [x] README, CHANGELOG, ROADMAP ticks; version 0.5.0; PR, tag, release.
