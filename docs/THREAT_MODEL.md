# Threat model

What cerveur defends against, how, and what it leaves to the reverse proxy in
front of it or to the application. Reports go through [SECURITY.md](../SECURITY.md).

## The deployment it is built for

    client ──TLS, HTTP/1.1 or 2──▶ proxy (nginx, Caddy, HAProxy, a load balancer)
                                     ──HTTP/1.1, loopback or private network──▶ cerveur

cerveur speaks plain HTTP/1.1. The supported setups are:

1. **Behind a reverse proxy** (the configs in the repository): the proxy
   ends TLS, speaks HTTP/2 to clients, and forwards the client's address with
   `X-Forwarded-For` or the PROXY protocol. cerveur listens on loopback or a
   private address (`--bind`), trusts only the proxy's address
   (`--trust-proxy`), and never sees a client directly.
2. **Facing clients directly**, without TLS: for internal services or tests.
   Every defence below still applies, but anyone on the path can read and
   change the traffic.

## Who the attacker is

- **Any remote client**, without credentials: it can open many connections,
  send any bytes, send them slowly or not at all, and read responses slowly or
  not at all.
- **A client of the proxy**, trying to make the proxy and cerveur disagree
  about requests (smuggling) or to pass as another address.
- **Not** the proxy itself, the machine, or the application's own code. A
  trusted proxy can set any client address; handlers are C code running in
  the server's process.

## What is protected

| Asset | Threat | Defence |
|---|---|---|
| Availability | Exhausting connections, memory, CPU or threads | Limits on everything a client controls (table below), all on by default except the rate limit |
| Request framing | Request smuggling, response splitting | Strict parser, no lenient modes, one interpretation of every request (below) |
| Client identity | A spoofed address in `X-Forwarded-For` or PROXY headers | Taken only from `--trust-proxy` peers (below) |
| Memory safety | Crashes, reads or writes out of bounds | Bounded buffers, fuzzing, sanitizers (below) |
| Logs | Forged lines, terminal escapes | Everything a client sends is escaped and cut (below) |

### Malformed input and request smuggling

- **Parser:** [llhttp](https://github.com/nodejs/llhttp) (Node.js's parser,
  pinned to a release in `deploy/fetch_deps.sh`), in strict mode. None of its
  lenient flags is ever set, and the server refuses to start if one is on by
  default.
- **Rejected with `400` and the connection closed** (so nothing after the bad
  request is read as a request): `Content-Length` together with
  `Transfer-Encoding`; duplicate, listed, signed or non-decimal
  `Content-Length`; `Transfer-Encoding` other than a final `chunked`, or in an
  HTTP/1.0 request; folded header lines (obs-fold); bare `LF` or `CR`; `NUL`
  and spaces in header names; a space before the colon; invalid chunk sizes
  or chunk data not ending in `CRLF`; chunk extensions over 4 KB per request;
  an HTTP/1.1 request without `Host`, or any request with two.
- **Checked against proxies:** `test_smuggling.py` sends each of these cases
  to cerveur alone and through nginx, Caddy and HAProxy (in CI, the
  "Behind nginx, Caddy and HAProxy" job), and checks that cerveur never
  answers a request the proxy didn't send as one.
- **Responses:** header names set by handlers must be tokens, and header
  values and the content type may hold no control character but tab, so a
  value taken from a request can't split a response; a handler that tries
  gets a `500` and a `bad-header` log line instead.

### Resource exhaustion

Every limit is a setting (`http_server_config`) and a command-line option
unless marked as a build-time constant (`server.c`). Each refusal is counted
in `/metrics` (`cerveur_limit_events_total`) and logged, rate-limited.

| What | Limit (default) | What the client gets |
|---|---|---|
| Open connections | `--max-connections` (90% of the file descriptor limit; Windows 65536) | Waits in the kernel backlog |
| Connections per address | `--max-conns-per-ip` (256; IPv6 per `/64`) | Reset |
| Requests per address | `--rate-limit`, `--rate-burst` (off; burst 20), per route `rate_limit` | `429` |
| Requests per connection | `--max-requests-per-conn` (10,000) | `Connection: close` |
| Time to send the request head | `--header-timeout` (10 s, for the whole head) | Closed |
| Idle between requests | `--keepalive` (75 s) | Closed |
| No bytes either way during a request | `--idle-timeout` (10 s) | Closed |
| Request head size | 8 KB, 64 headers (build time) | `431` |
| Request body, buffered | `body_limit` per route (1 MiB) | `413` |
| Request body sent too slowly | `--body-min-rate` (1 KB/s after 10 s), `--body-timeout` (60 s) | `408` |
| Unread body drained to keep a connection | 1 MiB (build time) | Closed |
| Chunk extensions | 4 KB per request (build time) | `400` |
| Buffered bodies in memory, all connections | `--max-buffered-total` (256 MB) | `503` |
| Response read too slowly | `--response-min-rate` (1 KB/s after 10 s) | Closed |
| Response headers set by a handler | 4 KB (build time) | `500` |
| WebSocket message | `--ws-max-message` (1 MiB) | Close `1009` |
| Silent WebSocket peer | `--ws-ping` (20 s), `--ws-pong` (10 s), `--ws-stall` (60 s) | Closed |
| Blocking jobs | `--blocking-threads` (16 threads, queued beyond that) | Waits |

Input and output buffers per connection have fixed maximum sizes, so memory
per connection is bounded (a few tens of KB), and `--max-connections` bounds
the total.

### Client addresses behind a proxy

- `X-Forwarded-For` and `X-Forwarded-Proto` are read only when the peer is in
  `--trust-proxy` (at most 32 addresses or ranges); otherwise they are
  ignored. The list is read from right to left, skipping trusted hops, so a
  client can't insert an address that the proxy then appends to.
- A PROXY protocol header (v1 or v2) is accepted only with `--proxy-protocol`
  and only from trusted peers; a malformed one closes the connection. A v1
  line must follow the specification exactly (six fields one space apart,
  ports 0 to 65535, addresses matching `TCP4` or `TCP6`).
- With `X-Forwarded-For` the address is known per request, so connections per
  address can only be limited with the PROXY protocol; the proxy should
  limit connections itself.

### Static files and path traversal

An `HTTP_STATIC` route must never serve a file outside its root, nor a
hidden one inside it. Two independent layers:

- The path is decoded exactly once (by the router) and checked by a pure
  function (`static_path_ok`, fuzzed by `fuzz_static`): no `.` or `..`
  segment and no hidden name, no empty segment (so no absolute path), no
  backslash, colon, NUL or other control character, no Windows device name
  (`CON`, `NUL`, `COM1`, ...) and no 8.3 short name (`PROGRA~1`), no name
  ending in a dot or a space. The same rules on every platform. Anything
  refused is a plain 404.
- The file is then opened beneath the root by the kernel: `openat2` with
  `RESOLVE_BENEATH` on Linux 5.6 and later (a symbolic link or `..` that
  would leave the root fails), a component-by-component walk refusing every
  symbolic link on older kernels, and on Windows a check that the opened
  file's final path (links and junctions resolved) is still inside the
  root's. Only regular files are served (no FIFO, device or socket), and on
  Windows none marked hidden or system.

The C tests try 38 traversal and naming tricks (`tests/test_unit.c`,
`test_static`), and on Linux symbolic links in and out of the root.

### Responses read by the HTTP client

A server a handler calls with `http_client_request()` is less trusted than
the application: it may be compromised, or simply broken. Its responses are
parsed by llhttp in strict mode (the same as requests; duplicate
`Content-Length`, bad chunk sizes and a status below 100 are refused; a `1xx` never has a body), into
a head of at most 16 KB and 64 headers and a body of at most `max_body`
(8 MiB by default; pieces of up to 64 KB when streamed). Every step has a
deadline (connect, and the whole exchange), so a server that stops answering
holds a worker thread no longer than `timeout_ms`. A connection goes back
to the pool only after a complete response with nothing after it. The parser
is fuzzed by `fuzz_client`, with the checks on urls and extra request
headers (no user names, spaces or control characters; whole `CRLF` lines,
no `Host`/`Content-Length`/`Transfer-Encoding`/`Connection`), so a value
from a request can't add headers or a second request. Which hosts a handler
may reach is the application's call: a url built from client input can
reach internal addresses (SSRF).

### Memory safety

The server is C. What keeps that in check:

- Bounded buffers everywhere, with lengths checked before every copy; no
  `sprintf` into fixed buffers with client data.
- Fuzzing with libFuzzer, AddressSanitizer and UndefinedBehaviorSanitizer on
  every push for each parser of untrusted input: HTTP requests through the
  router and handlers (`fuzz_http`), WebSocket frames (`fuzz_ws`), PROXY
  headers (`fuzz_proxy`), the response formatter (`fuzz_fmt`), the
  per-address limits (`fuzz_limits`), log escaping (`fuzz_log`), the request
  helpers (`fuzz_helpers`: queries, forms, cookies, the JSON writer) and
  static-file paths and headers (`fuzz_static`), and the HTTP client's
  response parser and request checks (`fuzz_client`).
- A nightly fuzzing run of an hour per target, on a corpus kept and
  minimised from night to night, with a coverage report of what the corpora
  reach in `src/` (`.github/workflows/fuzz-nightly.yml`).
- The whole test suite under AddressSanitizer, UndefinedBehaviorSanitizer,
  ThreadSanitizer and MemorySanitizer on every push.
- Static analysis on every push: clang-tidy (bugprone, CERT and clang
  analyzer checks; any finding fails the build), the clang static analyzer
  (`scan-build`) and CodeQL (security-extended queries).
- Warnings are errors in the server's own code, with gcc and clang.

### The process

- **Hardened build:** the release builds and the CMake and Meson builds (on
  by default) use `-D_FORTIFY_SOURCE=3`, `-fstack-protector-strong`,
  `-fstack-clash-protection`, `-fcf-protection`, PIE and full RELRO
  (`-z relro -z now`, non-executable stack); with MinGW, ASLR with high
  entropy and DEP. CI checks the result with `readelf`, and measures what it
  costs per request.
- **Privileges (Linux):** started as root to bind port 80, `--user=NAME`
  (and `--group`) drops to that user after binding and opening the logs,
  checks that root can't be regained, and sets `PR_SET_NO_NEW_PRIVS`.
- **System calls (Linux):** `--seccomp` installs a filter, on every thread,
  that allows only the system calls the server makes; any other fails with
  `EPERM` (`--seccomp=log` only logs it, to find what a handler needs). It
  limits what an attacker can do with a bug in the server or a handler: no
  new programs, threads, sockets or outgoing connections.
  `--seccomp=client` also allows `socket`, `connect` and `bind`, for the
  HTTP client (and a database client); it gives up "no outgoing
  connections", the rest stays.
- **systemd:** `deploy/cerveur.service` runs it with a dynamic user, a
  read-only file system except the log directory, no new privileges, and
  only IPv4, IPv6 and Unix sockets, alongside `--seccomp`.

### Logs

Paths, user agents and other values a client sends are escaped (quotes,
backslashes, control characters, invalid UTF-8) and cut (path 1 KB, user
agent 256 bytes) before they are written, so a request can't add a line,
break the JSON or send terminal escapes. When the log output can't keep up,
lines are dropped and counted rather than slowing the server down. Log files
are created readable by their owner and group only (`0640`): access logs
hold client addresses and paths.

## Left to the proxy or the application

| What | Why, and where it belongs |
|---|---|
| TLS | The proxy. cerveur sends and receives plain text. |
| HTTP/2 and HTTP/3, and their attacks (rapid reset, HPACK) | The proxy, which speaks HTTP/1.1 to cerveur. |
| Network-level denial of service (SYN floods, volumetric attacks) | The kernel (SYN cookies), the proxy, the network or a DDoS service. cerveur's limits are per connection and per address; they don't stop many addresses at once. |
| Authentication, authorization, sessions, CSRF | The application (a `before` hook is the place for it). |
| Which origins may call it (CORS policy) | The application: the built-in CORS hook does what it is configured to. |
| Validating request content (JSON, forms, uploaded files) | The application. |
| Handler bugs | Handlers are C (or C++) running in the server's process: a bug there is a bug in the server. |
| Secrets in logs | The application: query strings are left out of the access log by default (`--log-query` adds them), headers aren't logged except the user agent. |

## Known limits of these defences

- **The per-address table** (64K addresses) is fixed in size. When it is
  full, a new address is let through without per-address limits, and counted
  (`address_table_full`); `--max-connections` still bounds the total.
- **Many addresses:** the limits are per address (IPv6 per prefix), so an
  attacker with many addresses gets each address's allowance.
- **Rate limit off by default:** it depends on the application; set it, or
  let the proxy do it.
- **One process:** handlers run in the server's process with its privileges
  and its seccomp filter; there is no separation between the parser and the
  application. `--user` and `--seccomp` are Linux only; on Windows, run it
  as a dedicated low-privilege account.
- **The seccomp filter allows what the server needs**, which includes
  opening, reading and writing files: it stops new programs, threads and
  sockets, not every misuse of the process's own files and connections.
