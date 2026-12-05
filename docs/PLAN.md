# Production-readiness plan: limits, hooks, observability

This plan covers the first milestone toward production use. It has five
phases, done in this order:

| Phase | What | Why first |
|---|---|---|
| 0 | Baselines and guardrails | Every later change is checked against them. |
| 1 | Runtime configuration | Phases 2–4 add settings that must not need a recompile. |
| 2 | Protection against resource exhaustion | Security: the biggest risk today. |
| 3 | Application state and hooks (middleware) | Lets auth reject a request before its body is read; logging plugs into it. |
| 4 | Logging and metrics | Built on the hooks of phase 3 and the counters of phase 2. |

The broader roadmap is in [ROADMAP.md](ROADMAP.md).

**Rules for every item**

- **Performance:** nothing on the request path takes a lock, makes a system
  call or allocates memory when the feature is turned off. When it is turned
  on, its cost is measured (phase 0) and written next to the item. Data is
  kept per reactor and only added up when someone reads it.
- **Security:** limits are on by default with safe values, and turning one
  off is an explicit choice. Every new parser or decoder of untrusted input
  gets a fuzz target. Every rejection is counted, so an attack shows up in
  the metrics.
- **Done** means: code, tests (`deploy/run_tests.sh` and CI green on Linux
  and Windows, sanitizers included), the README and `server.h` comments
  updated, and a CHANGELOG entry.

---

## Phase 0: baselines and guardrails

- [x] Commit the work in progress, so this plan starts from a clean tree.
      *Done differently:* the worker pool (`src/pool.c`, `http_offload`) was
      unfinished and got finished, tested and committed; outbound TCP
      (`tcp_open`, `src/tcp.c` never existed) was dropped and is now part of
      ROADMAP §F2.
- [x] Linux benchmark: run `bench.py` on Linux (bare metal or a dedicated VM,
      not a shared CI runner) for cerveur; save the results as
      `bench/baseline-linux.json` and add a Linux table to the README. *Done
      on a Debian 12 laptop following docs/LINUX.md; results in
      docs/LINUX_RESULTS.md.*
- [x] The same for the Axum comparison server. *Its source is now in
      `bench/axum/` (Axum 0.8, the same endpoints and command line), built
      and checked in CI; running it is step 11 of docs/LINUX.md, on the
      Linux machine.* *Done on the Debian 12 laptop (`powersave` governor,
      three alternating rounds, `errors=0` everywhere; median rps, CPU µs
      per request user+kernel):*

      | scenario | cerveur rps | Axum rps | cerveur CPU µs | Axum CPU µs |
      |---|---|---|---|---|
      | hello | 202,390 | 181,118 | 7.5 | 11.1 |
      | newconn | 32,546 | 32,848 | 28.8 | 45.3 |
      | stream | 15,394 | 20,137 | 129.8 | 99.2 |
      | echo | 44,095 | 55,117 | 43.1 | 35.9 |

      *With one chunk per line (`/stream-items?n=2000`, 16 connections,
      5 s), Axum does 1,220 rps against cerveur's 13,930. Full results in
      docs/LINUX_RESULTS.md, step 11.*
- [x] `stream`: close the 30% gap to Axum. cerveur spends ~122 µs of user
      time per request against Axum's ~89, so the cost is in our own code
      (chunk formatting and copying); profile it with callgrind first.
      *Profile (bench/gate.py --scenarios stream): 73% of the instructions
      in the printf-like formatter, called 2,000 times per request through
      http_sendf. http_sendf now formats straight into the output buffer,
      and the formatter skips empty padding and writes decimals two digits
      at a time. CI load test, against Axum: 39,500–40,000 against
      38,800–39,300 requests/s (it was −24% to −31%). p99 is still higher
      (0.9–1.1 against 0.63 ms). Confirmed on the Linux laptop (step 11,
      second run): 19,490 against 20,136 requests/s (−3%, it was −31%),
      96 against 89 µs of user time per request; p99 1.84–1.88 against
      1.26 ms. Second profile: what was left was overhead around the
      digits (literal text scanned, then copied byte by byte; the number
      built in a temporary buffer and copied again). fmt_v now copies
      literal text while scanning it and writes a decimal with no field
      width straight into the output: 894,500 → 666,000 instructions per
      request (−26%), checked against vsnprintf with fuzz_fmt (22.5 million
      runs). On the laptop, three alternating rounds: 23,860–23,910 against
      Axum's 19,220–19,310 requests/s (+24%), 75 against 92 µs of user time
      per request, p99 1.44–1.60 against 1.43–1.47 ms.*
- [x] `echo`: close the 25% gap to Axum and fix its tail. cerveur's p99 is
      3–3.8 ms against Axum's 0.5–0.6 ms, and it spends ~35 µs per request in
      the kernel against ~27: look at how the body is read and written back
      (read sizes, number of `write` calls, buffer growth). *6 `send` calls
      per 64 KB echo: the streaming loop flushed after every handler step,
      and the 32 KB output buffer filled twice. Now the loop doesn't flush
      while more body is already buffered, and a streamed response that
      keeps filling its buffer gets a 128 KB one (as the input buffer grows):
      1 `send` per echo. CI load test: 77,000–79,500 against Axum's
      78,500–78,700 requests/s, p99 0.28–0.37 against 0.30 ms. On the Linux
      laptop (step 11, second run): 53,942 against 55,030 requests/s (−2%,
      it was −25%), 25.6 against 26.8 µs of kernel time per request. Its p99
      (2.7–4.5 ms against 0.5–1.0) comes from oha, not the server: oha's 2
      CPUs are 98% busy. With oha on 4 CPUs cerveur does 55,800–57,300
      against 51,100–51,600 requests/s, p99 0.69–0.80 against 0.68–0.69 ms;
      at a fixed 30,000 or 40,000 requests/s its p99 is the same as Axum's
      or lower (0.85–1.04 against 0.90–1.57 ms).*
- [x] `newconn`: same rps and 36% less CPU than Axum, but a p99 of 20.5 ms
      against 16.7 ms. Check the accept path (backlog, how many connections
      a reactor accepts per wakeup, `SO_REUSEPORT` spread). *Not reproduced
      in CI: on one runner cerveur was ahead (62,500 against 56,000
      requests/s, p99 0.63 against 1.04 ms), on another behind (33,000
      against 35,500, p99 1.5–1.8 against 1.1–1.2). Tried: one listener
      shared by the reactors with EPOLLEXCLUSIVE instead of SO_REUSEPORT:
      no difference, removed. Added `--defer-accept` (TCP_DEFER_ACCEPT,
      opt-in because a silent client then waits in the kernel): −6.7%
      instructions and one system call less per connection. On the laptop
      (step 11, second run) the 20 ms tail turned out to be oha's, for both
      servers: oha keeps its 2 CPUs 98% busy (cerveur's are 46% busy), its
      own lookup of `127.0.0.1` takes up to 32 ms, the TCP counters are
      clean (35 retransmits in 155,680 connections, no listen overflow), and
      p99 lands on the same 16.7 or 20.5 ms run after run. With oha on 4
      CPUs: cerveur 42,800–42,900 against Axum's 40,300–40,900 connections/s,
      p99 1.1 against 1.5–1.6 ms, 28 against 43 µs of CPU per connection.
      `--defer-accept`: 8% less kernel time per connection, the same
      latency.*
- [x] `bench.py`: with oha on 2 CPUs, `newconn` and `echo` measure oha, not
      the server (step 11, second run, in docs/LINUX_RESULTS.md). Give the
      client more CPUs for these two (e.g. `--client-cpus 2,3,6,7` on a
      4-core machine, as LINUX.md step 11 now does), or report the client's
      CPU use next to the server's so a saturated client shows. Changing
      the default makes new results incomparable with the saved baselines.
      *Done the second way: `client_util` (oha's CPU use, 1.0 = all its
      CPUs) in every result, and a warning above 0.9. The defaults stay.*
- [x] Save the matching Windows baseline as `bench/baseline-windows.json`.
      (The laptop was busy: p99 latencies of 33 ms show the noise.)
- [x] CI gate that doesn't depend on timing: a job that runs 10,000 keep-alive
      `GET /` requests against a 1-thread server under
      `valgrind --tool=callgrind` and fails if instructions per request grow
      by more than 3% over the committed reference
      (`bench/reference.json`, written by `bench/gate.py --update`). Shared runners are too noisy for wall-clock
      numbers; instruction counts are stable.
- [x] Also record system calls per request from an `-DIO_STATS` build in the
      same job (reads, writes, wasted calls must not grow).
- [x] Document the procedure in the README ("Checking a change for
      performance regressions").

---

## Phase 1: runtime configuration

Today every limit is a `#define` in `server.c` (`TIMEOUT_MS`,
`DEFAULT_BODY_LIMIT`, `WS_MAX_MSG`, `WS_PING_MS`, `LINGER_MS`, ...), and only
four settings are command-line options. Phases 2–4 add about fifteen more.

**Design**

```c
typedef struct {
    uint32_t size;                 /* sizeof(http_server_config): lets fields be added later */
    const char* bind; int port; int threads; int blocking_threads;
    int header_timeout_ms;         /* whole request head must arrive within this */
    int idle_timeout_ms;           /* no bytes moving (today both are TIMEOUT_MS) */
    int keepalive_ms;
    size_t body_limit;             /* buffered handlers, default 1 MiB */
    size_t ws_max_message;
    int ws_ping_ms, ws_pong_ms, ws_stall_ms, sse_keepalive_ms;
    const char* trust_proxy; bool proxy_protocol;
    /* phase 2 limits, phase 3 hooks and app state, phase 4 logging: added there */
} http_server_config;

void http_config_init(http_server_config* cfg);            /* safe defaults */
int  http_config_parse_args(http_server_config* cfg, int argc, char** argv);  /* 0, or exit code */
int  http_server_run(const http_server_config* cfg, const http_route* routes);
/* http_server_main(argc, argv, routes) stays: init + parse_args + run. */
```

- Settings are copied into one read-only global (`g_cfg`) before the reactors
  start. Reactors only read it, so it needs no locking, and reading a field
  costs the same as using a constant.
- Buffer sizes that decide struct layouts (`IN_CAP`, `IN_BIG_CAP`, `OUT_CAP`,
  `HDR_ARENA`, `MAX_HEADERS`, `MAX_PARAMS`) stay compile-time for now: making
  them runtime values changes `struct conn` and `http_ctx` (see ROADMAP §P3).

**Tasks**

- [x] Add `http_server_config`, `http_config_init`, `http_config_parse_args`
      and `http_server_run` to `server.h`; rewrite `src/main.c` on top of them.
- [x] Split `TIMEOUT_MS` into `header_timeout_ms` and `idle_timeout_ms`.
      Deadlines are kept in a list sorted by appending (`arm_deadline` in
      `src/runtime.c`), which only stays sorted if every deadline is "now +
      the same delay". Keep one list per distinct delay, two lists here, and
      expire from the front of each.
- [x] Replace the remaining `#define` timeouts and limits with `g_cfg` fields;
      keep the `-D` overrides working as defaults for the test build
      (`deploy/build_test_server.sh`).
- [x] Check every value at startup (ranges, `keepalive >= idle`,
      `pong < ping`, ...) and print a clear error instead of fixing it up
      silently (today `--keepalive` below `TIMEOUT_MS` is quietly raised).
- [x] `--print-config`: print the effective settings and exit, so deployments
      can check what they run with.
- [x] Tests: argument parsing (good and bad values), and a server started
      with short timeouts through flags instead of a special build
      (`test_config.py`, run by `deploy/run_tests.sh`).
- [x] Phase 0 gate: no change in instructions per request. *Result:* +0.8%
      (keep-alive) and +0.9% (new connection): settings read from memory
      instead of constants, and the deadline list switched twice per request.
      System calls unchanged.

---

## Phase 2: protection against resource exhaustion

What a single client can do today:

- **Hold any number of connections.** There is no limit, globally or per
  address. Each idle connection costs about 17 KB, and one with a request in
  progress about 61 KB.
- **Send a body slowly.** The header phase has a hard 10 s deadline, but
  while a body is read, every byte that arrives re-arms the deadline
  (`touch(c)` in `src/connection.c`). A 1 MiB buffered body sent at one byte
  every 9 s keeps a connection and its context busy for months.
- **Read a response slowly**, the same way: progress re-arms the deadline.
- **Make the server use a lot of memory.** Many concurrent 1 MiB buffered
  bodies, with nothing capping the total.
- **Send requests without limit.** There is no rate limit.

There are also two bugs when the process runs out of file descriptors:

- **Linux:** when `accept4` fails with `EMFILE`/`ENFILE`, `accept_all`
  (`src/reactor.c`) stops, but the listener is level-triggered and still
  readable, so epoll reports it again at once. The reactor spins at 100% CPU
  until a descriptor is freed.
- **Windows:** when `WSASocketW` or `AcceptEx` fails in `accept_post`
  (`src/eventloop.c`), the accept slot is dropped and never posted again.
  After `ACCEPT_OPS` such failures the server stops accepting connections
  for good.

**Design**

- **Connection limits are applied by pausing accepts**, not by accepting and
  closing: extra clients wait in the kernel's backlog, which costs us
  nothing. Each reactor gets a share of the global limit
  (`max_connections / threads`), so the check is a local comparison. On
  Linux, `SO_REUSEPORT` spreads new connections across reactors, and a
  reactor that is full takes its listener out of epoll until it drops below
  90% of its share. On Windows, reactor 0 skips full reactors when it deals
  out connections and stops posting `AcceptEx` when all of them are full.
- **Per-address state** (connection counts, rate limits) lives in one fixed
  table shared by all reactors: open addressing, 64K entries by default,
  keyed by the 16-byte address. *As built:* 256 stripes, each behind a spin
  lock (the critical sections are a few dozen instructions; lock-free
  updates of 16-byte keys with replacement weren't worth the complexity).
  The table never grows, so an attacker with many addresses
  cannot make it use more memory; when it is full, the oldest idle entry is
  replaced. IPv6 addresses are grouped by /64 (configurable), since one
  client usually owns a whole /64.
- **Rate limiting** uses GCRA (one 64-bit "theoretical arrival time" per
  address, updated under the stripe's lock). It is exact across
  reactors and doesn't need a timer to refill buckets.
- **Which address counts:** the peer's address, except for `--trust-proxy`
  peers. For those it is the PROXY protocol address once the header is
  parsed, or the `X-Forwarded-For` address once the request head is parsed
  (connection limits can't apply to that one, only rate limits).

**Tasks: out of file descriptors (fix first)**

- [x] Linux: on `EMFILE`/`ENFILE`/`ENOBUFS`/`ENOMEM`, take the listener out
      of epoll and put it back after 100 ms (from the reactor's timer
      check); log the event once per pause (rate-limited, see phase 4) and
      count it. *Counted (`accept_paused_error`); the log line comes with
      phase 4.*
- [x] Windows: when posting an accept fails, keep the slot and retry it after
      100 ms; never let `naccept` fall to zero for good.
- [x] At startup, raise `RLIMIT_NOFILE` to its hard limit (Linux) and print
      the result (as the resulting connection limit, in the start-up line).
- [x] Test (Linux): `ulimit -n 64`, open 200 connections, and check that the
      server's CPU time stays low while it is full and that it accepts again
      once clients disconnect (`test_limits.py`, 100 connections).
- [x] Test (Windows): the same with a limit on handles via a job object, or
      a fault-injection hook (`-DFAULT_ACCEPT`). *Fault injection:
      `CERVEUR_FAULT_ACCEPT=N` fails the next N AcceptEx posts;
      test_limits.py (with `FAULT_SERVER`) checks every connection is still
      served, without spinning; a CI step on Windows.*

**Tasks: connection limits**

- [x] `max_connections` (default: 90% of `RLIMIT_NOFILE` minus what the pool,
      outbound TCP and logs need; Windows: 65,536). Pause accepting as
      described above. *On Windows:* open connections plus `AcceptEx`
      operations in flight never exceed the limit, which makes it exact
      (cancelling posted operations when full let some through).
- [x] `max_connections_per_ip` (default 256; 0 turns it off). Counted on
      accept and decremented on close, after the PROXY header when one is
      expected. Over the limit: close at once, with `SO_LINGER` 0 so no
      `TIME_WAIT` is left on our side.
- [x] `max_requests_per_connection` (default 10,000; 0 = unlimited), then
      `Connection: close`. It also lets load spread out again over time.
- [x] Count everything: connections refused per reason, accept pauses,
      current connections per reactor (shown by `/stats` now and by the
      metrics in phase 4).
- [x] Tests (`test_limits.py`): the global limit (connection number N+1
      waits and gets served once one closes), the per-address limit, the
      per-connection request limit, and per-address limits behind a trusted
      proxy (PROXY protocol).

**Tasks: slow clients**

- [x] `body_min_rate` (default 1,024 bytes/s, measured after a 10 s grace
      period; 0 turns it off): while a body is read, the connection is closed
      when its average rate falls below it. Answer `408` if nothing has been
      sent yet. *As built:* checked when body bytes arrive (two integer
      operations per read; a trickling client is caught at its next byte,
      a silent one by the idle timeout), and the rate counts only time spent
      waiting for the client, so a streaming handler that reads slowly
      doesn't count against it.
- [x] `body_timeout_ms` (default 60 s; 0 = off): the longest a buffered body
      may take in total. Streaming handlers use the minimum rate only, since
      they may legitimately stream for a long time.
- [x] `response_min_rate` (default 1,024 bytes/s after a 10 s grace period)
      for plain HTTP responses, computed from bytes the peer acknowledged
      (`sock_outq`, already used for WebSockets) rather than bytes written.
      Server-sent events and WebSockets keep their own rules (`WS_STALL_MS`).
      *Also:* such a connection is reset, not closed gracefully: the kernel
      would otherwise go on delivering megabytes it still holds, at the
      client's pace. Streamed (chunked) responses are not covered yet: their
      progress still pushes the deadline back.
- [x] Tests: a body sent at 100 bytes/s is cut off after the grace period;
      one sent at 10 KB/s is not; a client that reads 1 byte every 5 s is
      disconnected.

**Tasks: memory**

- [x] `max_buffered_body_total` (default 256 MiB, `max_buffered_total`): one global atomic counter
      of bytes held in buffered request bodies. When a request would go over
      it (by `Content-Length`, or chunk by chunk), answer `503` with
      `Retry-After: 1` and close. Changed once per body chunk, not per byte.
- [x] Cap what one WebSocket connection holds (message being assembled plus
      unsent output) and count when it is hit. *Already capped*
      (`ws_max_message`, the fixed `OUT_CAP` output buffer, `PS_QUEUE` for
      pub/sub mail); the 1009 closes are counted since phase 4
      (`cerveur_websocket_too_big_total`).
- [x] `http_set_header` silently drops a header when its 1 KB buffer is full
      (`xhdr` in `src/http.c`). The hooks of phase 3 will add more headers
      (CORS, request ID), so make the buffer 4 KB and turn an overflow into a
      `500` plus an error log, rather than a response missing a header that
      may matter for security. *Done, counted (`headers_overflow`) and
      logged at `error` since phase 4.*

**Tasks: rate limiting**

- [x] Shared per-address table (see design) with GCRA; `rate_limit` (requests
      per second, 0 = off by default) and `rate_burst`.
- [x] `http_route.rate_limit` / `.rate_burst` to override them per route
      (e.g. a login route).
- [x] Over the limit: `429` with `Retry-After`, without reading the body
      (`Connection: close` if a body was announced). After 10 rejections in a
      row on one connection, close it.
- [x] Fuzz: the table under random addresses and timestamps (counts never
      underflow, the table stays bounded). TSan: 4 reactors hitting the same
      entry.
- [x] Phase 0 gate: with rate limiting off, no change in instructions per
      request. *Result (whole phase, defaults):* keep-alive −0.5% (the
      header buffer moved out of the zeroed region paid for the rest), new
      connection +2.3% (per-address counting, on by default).
- [x] With rate limiting on, measure and record the cost (target under 2%).
      *Measured (CI step "Cost of optional features"): +6.1% per keep-alive
      request (~235 instructions: the client address, a hash, a spin lock),
      over the target.*
- [x] Bring rate limiting under 2%. *Done: +1.1% to +1.5% per keep-alive
      request (CI, three runs). The connection's own client needs no address
      lookup, its table entry is cached and checked by generation number, and
      the usual case (cached entry, request allowed) runs inline in the
      connection loop. An earlier round, with only the slot cached, stayed at
      +6.4%; it found and fixed a real bug: the limiter's millisecond clock
      let only `rate_burst` requests through per millisecond, whatever the
      rate (now microseconds).*

**Tasks: documentation**

- [x] A README section "Limits and abuse protection": every limit, its
      default, what the client sees when it is hit, and which numbers to
      watch.

---

## Phase 3: application state and hooks (middleware)

Handlers have no way to reach application state other than globals:
`http_route` has no user pointer and the server has no context. There is no
way to run shared code around handlers (auth, CORS, request IDs, logging),
and for a security check the timing matters: today `dispatch()` queues
`100 Continue` as soon as the route is found, so an unauthenticated client is
invited to upload its body.

**Design**

```c
typedef enum { HTTP_NEXT, HTTP_DONE } http_hook_result;   /* DONE: the hook responded */
typedef http_hook_result (*http_before_fn)(http_ctx* x);
typedef struct { int status; uint64_t bytes_in, bytes_out; int64_t duration_us;
                 const char* outcome; /* "ok", "timeout", "client_gone", "limit:rate", ... */
} http_request_info;
typedef void (*http_after_fn)(http_ctx* x, const http_request_info* info);

typedef struct {
    http_before_fn before;      /* after routing, before the body is read */
    http_after_fn  after;       /* when the response is finished, or the request failed */
    void (*on_response_head)(http_ctx* x, int status);    /* last chance to add headers */
} http_hooks;

/* In http_route:            const http_hooks* hooks; void* data;
   In http_server_config:    const http_hooks* hooks;  void* app;
   Accessors:                void* http_app(x);  void* http_route_data(x); */
```

- Order: server hooks first, then the route's hooks (before); the reverse for
  `after`. A list of hooks is a `NULL`-terminated array, so turning hooks off
  costs one `NULL` check per request.
- `before` runs on the reactor and must not block (no database calls). Hooks
  that need to wait, such as an auth service, will come later as coroutine
  hooks (ROADMAP §D2); until then, check in the handler with
  `http_blocking`.
- Route groups: `{ .pattern = "/api/", .group = api_routes, .hooks = &auth }`
  matches a prefix and then searches a nested table with the rest of the
  path. Groups can be nested.
- Per-request slots for passing values between hooks and handlers:
  `int http_local_key(void)` at startup, then `http_local_set(x, key, ptr)` /
  `http_local_get(x, key)`. A fixed array of 8 in `http_ctx`, cleared with
  the context.

**Tasks**

- [x] `void* data` in `http_route` and `void* app` in the configuration, with
      `http_route_data()` / `http_app()`. Port `src/demo.c` to use them
      (its `/api/` routes do).
- [x] Port `example.cpp` to them as well (app state, a hook on a route
      group with its configuration in `arg`, route data,
      `http_server_config`).
- [x] `before` hooks: run in `conn_run` (`src/connection.c`) right after
      `dispatch()`. Move the `100 Continue` out of `dispatch()` (`src/http.c`)
      so it is only sent once every `before` hook has said `HTTP_NEXT`. A hook
      that responds with a body announced gets `Connection: close` unless the
      body is small enough to drain (`MAX_DRAIN`).
- [x] `after` hooks: called exactly once per request on every path: normal
      end, error response, timeout, client gone, limit hit, shutdown. Needs
      `x->status` (set in `write_head`) and byte counts per request (taken
      from the existing connection totals). For a WebSocket: once at the
      upgrade (status 101) and once at close, with the session's duration.
      *As built:* a WebSocket gets one call, when it closes (status 101, the
      whole session's duration), keeping "exactly once per request".
- [x] `on_response_head` hooks: called before the header block is written
      (from `http_respond`/`http_start` and the WebSocket handshake, so a
      header that doesn't fit still turns the response into a 500).
- [x] Route groups with prefix matching; patterns are checked at startup
      (bad syntax, duplicates, a group without a trailing `/`), so mistakes
      fail at startup and not on a request.
- [x] Error pages: an optional `http_error_fn` in the configuration, used for
      404, 405, 408, 413, 429, 431 and 503 instead of the built-in text
      bodies (e.g. for JSON errors). It runs with the same limits as a
      handler and cannot change the status into a success.
- [x] Per-request slots (`http_local_*`).
- [x] Built-in hooks in a new file `src/middleware.c`, each optional:
  - [x] request ID: takes `X-Request-Id` from trusted proxies only (checked:
        at most 64 characters from `[A-Za-z0-9._-]`), otherwise generates
        one from the reactor number, a per-reactor counter and the start
        time (no shared state, no random-number call); adds it to the
        response.
  - [x] CORS: list of allowed origins (exact match; no reflecting the
        request's origin by default), answers preflight `OPTIONS`.
  - [x] security headers: `X-Content-Type-Options: nosniff`,
        `Referrer-Policy`, and optionally `Content-Security-Policy` and
        `Strict-Transport-Security` (only when `http_scheme()` is
        `https`).
- [x] Tests (`test_hooks.py`): order of hooks, short-circuit before the body
      (assert no `100 Continue` and that the body is never read), `after`
      called exactly once on each of the paths above, route groups and
      nested groups, error pages, CORS preflight, request ID from an
      untrusted versus a trusted peer.
- [x] Fuzz: extend `fuzz/fuzz_http.c` to route through groups (and run hooks).
- [x] Phase 0 gate: no hooks configured = no change in instructions per
      request. *Result:* the phase itself cost about 150 instructions per
      request (routing through groups, bookkeeping). The gate's new profile
      (printed on failure, here and at the reference's commit) showed that
      formatting response heads with the general printf-like formatter took
      ~2000 instructions per response; writing them directly brought the
      totals, against the reference from before phase 1, to −33.5% per
      keep-alive request (3,691) and −19.9% per new connection (7,435). The
      reference was then updated to these numbers.
- [x] Measure the cost of the request ID, CORS and security headers (the
      gate measures the plain path only). *`DEMO_BUILTIN_HOOKS=1` and
      `gate.py --server-env`: first +114% per keep-alive request (setting
      headers and making request IDs through the printf-like formatter),
      +24.6% after writing them with plain copies.*

---

## Phase 4: logging and metrics

Today the server prints a few lines at startup and shutdown, and `/stats` is a
demo route. There is no access log, no error log and no metrics an operator
can collect.

**Design**

- **Never block a reactor on logging.** Each reactor formats its log lines
  into its own 64 KB buffer. When the buffer is full, or every 100 ms, it
  hands the buffer to a single log thread and switches to a spare. If the
  log thread hasn't returned the spare yet (the disk is slow), lines are
  dropped and counted (`log_dropped`), never waited for.
- **Format:** one JSON object per line by default (`--log-format=json`), or a
  readable text format (`--log-format=text`). Every string taken from a
  request is escaped (quotes, backslash, control characters, invalid UTF-8)
  and truncated (path 1 KB, user agent 256 bytes), so a request cannot
  inject fake lines or blow up the log.
- **Outputs:** stderr (the default, for systemd/Docker), a file (reopened on
  `SIGHUP` on Linux, or with `http_log_reopen()`), or a callback
  `void (*log_sink)(const char* lines, size_t len)` called on the log
  thread.
- **Error log** with levels (`error`, `warn`, `info`, `debug`), rate-limited
  per reactor and per message (e.g. at most 10 a second for the same
  message, then "N similar messages suppressed"), so an attacker triggering
  errors cannot flood it.
- **Metrics** are per-reactor counters and histograms, written only by their
  own reactor (relaxed atomic stores, no read-modify-write between threads),
  and added up when read. Latency histograms use fixed buckets (from 50 µs
  to 10 s, doubling) per route. Time is taken with the monotonic clock
  (`clock_gettime(CLOCK_MONOTONIC)`, `QueryPerformanceCounter`): two reads
  per request, about 20 ns each.
- **Admin listener**, off by default (`--admin=127.0.0.1:9090`): a separate
  port with its own small route table, `/metrics` (Prometheus text format),
  `/healthz` (the process is alive) and `/readyz` (accepting; turns to 503
  while shutting down, so load balancers take the instance out first). It
  is separate so metrics are never reachable on the public port by
  accident.

**Tasks: access log**

- [x] Per-reactor buffers and the log thread, with handoff and drop counting;
      flushed at shutdown, after the reactors stop.
- [x] Access log written by an `after` hook (phase 3), using
      `http_request_info`. *As built:* written from `request_done()`, the
      one place every request ends (metrics, access log, then the `after`
      hooks), with the same information. Fields: `ts`, `reactor`, `conn`, `req_id`,
      `client`, `method`, `path` (no query string by default, since it often
      holds tokens; `--log-query` to include it), `status`, `bytes_in`,
      `bytes_out`, `dur_us`, `outcome`, `ua`, and `migrated` (whether the
      connection changed reactor during the request).
- [x] Options: `--access-log=PATH|stderr|off`, `--log-format=json|text`,
      sampling of successful requests (`--access-log-sample=N`; errors are
      always logged).
- [x] Fuzz target `fuzz/fuzz_log.c`: escaping and truncation of arbitrary
      bytes always give one valid JSON line.

**Tasks: error log**

- [x] `http_log(x, level, fmt, ...)` for handlers, and internal logging that
      replaces the `fprintf(stderr)` calls (`src/main.c`, `src/platform.c`).
      *Runtime events go to the error log; messages at startup (bad
      settings, a port in use) stay on stderr: the log isn't up yet.*
- [x] Log, with rate limiting: accept pauses, connections refused by limits
      (every limit event, at a level of its own).
- [x] Also log memory allocation failures, timeouts by type (at `debug`;
      they are counted as outcomes already), protocol errors (at `debug`,
      with llhttp's reason), worker pool queue growth (`warn` at 64 queued
      jobs, then each doubling).
- [x] `--log-level=LEVEL`.

**Tasks: metrics**

- [x] Counters: requests by route and status class, bytes in and out,
      connections accepted, closed and refused by reason, timeouts by type,
      rate-limit rejections, WebSocket sessions and messages, pub/sub
      published, delivered and dropped (`ps_lagged`), migrations, jobs
      queued, running and finished, outbound TCP connections and failures,
      log lines dropped. *Not yet:* connections closed, jobs queued and
      finished (submitted and running are there); outbound TCP was dropped
      (ROADMAP §F2). Also counted: WebSocket messages over the size limit
      (the 1009 closes left open in phase 2).
- [x] Gauges: open connections per reactor, requests in progress, buffered
      body bytes, reactor load (already measured for rebalancing).
- [x] Gauge: subscribers per topic count. *As built: totals
      (`cerveur_pubsub_topics`, `cerveur_pubsub_subscriptions`). Topics are
      user strings (chat rooms...), so a label per topic would make the
      metrics grow without bound.*
- [x] Histograms: request duration per route.
- [x] Histograms: time to first byte of the request head, job queue wait
      (`cerveur_request_head_seconds`, `cerveur_job_queue_wait_seconds`); also
      connections closed, jobs finished and jobs queued.
- [x] Prometheus text output on the admin listener; `http_metrics_write(buf,
      cap)` for applications that want to expose it themselves. *The admin
      listener is a small blocking thread of its own, not a reactor: scrapes
      never touch the request path. The demo's `/stats` keeps its own
      format (with the limit counters).*
- [x] `/healthz` and `/readyz`; `readyz` returns 503 from the moment shutdown
      starts, and shutdown waits `--drain-ms` (default 0) before closing
      connections, so a load balancer has time to notice.
- [x] Tests (`test_observability.py`): one access-log line per request with
      the right fields; escaping (request a path with quotes, newlines and
      invalid UTF-8; *llhttp refuses those in a path, so the test sends them
      in the User-Agent, and fuzz_log covers every byte sequence*); metric values after a known sequence of requests;
      `readyz` during shutdown; log lines dropped (not blocking) when the log
      output is a pipe nobody reads.
- [x] Phase 0 gate: logging off = no change in instructions per request;
      measure and record the cost with the access log on (target: under 5%)
      and with metrics only (target: under 2%). *Measured (CI step "Cost of
      optional features"):* metrics, always on: +3.9% per keep-alive request
      (~145 instructions, mostly a clock read), accepted into the reference;
      access log on: +33% (text) and +42% (JSON), ~1,300 to 1,600
      instructions per line after a first optimization (cached timestamps,
      no per-request address formatting, bulk escaping). Both miss their
      targets.
- [x] Bring the access log closer to its 5% target and metrics under 2%.
      *Done, measured in CI (instructions per keep-alive request):*
      - *Access log, request path (the reactor thread): +4.6%. The reactor
        stores a binary record (status, sizes, times, the client's address,
        the path, user agent and request ID as bytes); the writer thread turns
        it into a JSON or text line. Over all threads it is +32% (JSON) and
        +27% (text): escaping and formatting a few hundred bytes has a cost,
        but it no longer delays responses, and it runs on another core.*
      - *Metrics: +1.1% against a build without them (`-DCERVEUR_NO_METRICS`,
        measured in CI). Durations come from the CPU's time-stamp counter on
        x86, anchored to the monotonic clock at every poll (elsewhere,
        `clock_gettime`), and the last route's statistics slot is cached.*

**Tasks: documentation**

- [x] README sections "Logging", "Metrics and health checks", with a sample
      Prometheus configuration and the alerts worth setting (refused
      connections, 5xx rate, dropped log lines, reactor load).

---

## Done when

- [x] All phases checked, CI green on Linux and Windows with sanitizers and
      fuzzing.
- [x] Windows benchmark re-run against the phase 0 baseline with every
      feature at its default, and the results in the README: no difference
      beyond this laptop's noise (four alternating rounds against the 0.1.0
      build); the instruction counts show −31% / −18%.
- [x] Linux benchmark: same throughput and CPU per request as 0.1.0, within
      1.5% (docs/LINUX_RESULTS.md).
- [x] A release, `0.2.0`, with the changes in the CHANGELOG.
