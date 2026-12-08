# Security and limits

[All guides](README.md) · [API reference](../api/README.md) · [Production checklist](../PRODUCTION.md)

What the server defends against, and what it leaves to the proxy or the
application, is in the [threat model](../THREAT_MODEL.md). This guide is the
practical side: the limits and their settings, sandboxing, and what an
application must check itself.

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

## Sandboxing (Linux)

- **systemd:** [deploy/cerveur.service](../../deploy/cerveur.service) runs the
  server with a dynamic user, a read-only file system, no capabilities, a
  system call filter, and `--seccomp`.
- **Without systemd:** start it as root with `--user=www-data --seccomp` to
  bind port 80; it drops to that user after binding and opening the logs,
  with no way back.
- **`--seccomp`** allows only the system calls the server makes: a handler
  can't start programs or threads or open sockets of its own (others fail
  with `EPERM`). `--seccomp=client` also allows outgoing connections, for the
  HTTP client and database clients; `--seccomp=log` only logs what would be
  refused, to try it first.
- **Hardened builds:** the release builds and `CERVEUR_HARDENING` add
  `_FORTIFY_SOURCE=3`, stack protection, PIE, full RELRO and CET, for about
  one instruction per request.

## Response headers

`HTTP_SECURITY_HEADERS_HOOKS(&options)` adds `X-Content-Type-Options:
nosniff`, `Referrer-Policy`, `X-Frame-Options`, an optional
`Content-Security-Policy`, and HSTS (only over https, as the trusted proxy
reports it). `HTTP_CORS_HOOKS(&options)` answers preflights for the listed
origins only, and never reflects an arbitrary `Origin`. See
[Hooks](hooks.md).

## In your handlers

The server checks HTTP itself (framing, sizes, timeouts, smuggling), not
what the application does with the request:

- **Path parameters and query values are the client's.** Parse numbers
  with `http_query_int` / `http_form_int` (whole integers only), check
  lengths, and use parameterized database queries.
- **An upload's filename is never a path:** it is exactly what the client
  sent, `../` included. Make your own name.
- **The HTTP client reaches whatever the server can**, internal addresses
  included: never fetch a url a client chose without checking it.
- **The client's address** is `http_client_ip(x)`; it comes from
  `X-Forwarded-For` only through `--trust-proxy` peers, so list only your
  proxies there, never a range your clients could come from.
- **Output:** the JSON writer escapes `<`, `>` and `&` too, so its output can
  sit in HTML; text you format yourself into HTML must be escaped by you.
- **Cookies:** `http_set_cookie` defaults to `HttpOnly`, `Secure` over https
  and `SameSite=Lax`; keep them unless you need otherwise.
- **Error pages** (`error_page`) replace the built-in text: don't put
  internal details in them.
- **Body sizes:** `--body-limit` (1 MB) applies to buffered handlers; set
  `.body_limit` per route where more is needed, rather than raising it for
  all. Streaming handlers read as they go and set their own limits
  (multipart: `max_body`).

## Reporting a vulnerability

Privately, as described in [SECURITY.md](../../SECURITY.md).
