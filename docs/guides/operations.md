# Operations

[All guides](README.md) · [API reference](../api/README.md) · [Production checklist](../PRODUCTION.md)

Settings files, reloads, graceful shutdown and upgrades; then logs, metrics
and health checks. The [production checklist](../PRODUCTION.md) says what
to set before going live.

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

## Many open connections

Memory per connection, measured in CI on Linux x86-64 with 100,000
connections of each kind (`bench/memory.py`, job `memory`; resident memory
of the server divided by the connections):

| Connection | Memory |
|---|---|
| Idle keep-alive connection | 4.7 KB |
| Open WebSocket, waiting for a message | 21.0 KB |
| Open event stream, waiting to send | 20.9 KB |

An idle connection allocates about 17 KB (its 16 KB input buffer and its
state), but only the pages written are resident: its state, and none of the
buffer until a request arrives. An open stream adds its request context
(the request's headers, the response headers, a response buffer) and the
handler's task struct; again only the pages written count. So 100,000 open
WebSockets take about 2 GB, and a million idle connections about 4.7 GB.

What helps when connections run into the hundreds of thousands:

- **File descriptors:** one per connection; `LimitNOFILE=1048576` (the
  systemd unit) and `--max-connections` if the default (90% of the limit)
  is too many for the memory.
- **Smaller buffers:** `--read-buffer=4096` and `--response-buffer=8192`
  bound what a busy connection can touch, at the cost of more system calls
  for large requests and responses (both still grow while moving bulk
  data). `--header-buffer` bounds the request head (`431` beyond).
- **Timeouts:** `--keepalive` (75 s) closes idle keep-alive connections;
  WebSockets are pinged after `--ws-ping` (20 s) and closed if the peer
  stops answering, and event streams get a comment line after
  `--sse-keepalive` (20 s), so dead peers are found.
- **Kernel memory:** each socket also has kernel buffers, outside the
  server's resident memory; `net.ipv4.tcp_rmem` and `tcp_wmem` set their
  sizes, and `net.ipv4.tcp_mem` the total.
- **Load-based rebalancing** moves busy connections between cores; idle
  ones cost nothing to keep where they are.
