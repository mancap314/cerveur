# Behind nginx, Caddy or HAProxy

[All guides](README.md) · [API reference](../api/README.md) · [Production checklist](../PRODUCTION.md)

The proxy handles TLS, HTTP/2 (and HTTP/3 with Caddy) and compression; the
server speaks HTTP/1.1 on loopback. Pick one config:

| File          | Proxy   | How the client address reaches the server        | Start the server with |
|---------------|---------|--------------------------------------------------|-----------------------|
| `Caddyfile`   | Caddy   | `X-Forwarded-For` / `-Proto`                     | `./server --bind=127.0.0.1 --trust-proxy=127.0.0.1 8080` |
| `nginx.conf`  | nginx   | `X-Forwarded-For` / `-Proto`                     | `./server --bind=127.0.0.1 --trust-proxy=127.0.0.1 8080` |
| `haproxy.cfg` | HAProxy | PROXY protocol v2 (incl. "client used TLS" flag) | `./server --bind=127.0.0.1 --proxy-protocol 8080` |

Things that must line up (marked `[!]` in the configs):

- The proxy's upstream idle timeout must be shorter than the server's
  `--keepalive` (default 75 s), or the proxy may reuse a connection the server
  is closing. Caddy's default (2 min) is longer, so its config sets 60 s.
- `--bind=127.0.0.1` so clients can't bypass the proxy; `--trust-proxy` lists
  only the proxy's own address (never a range your clients could come from).
- nginx: `proxy_http_version 1.1`, the Upgrade/Connection headers for
  WebSockets, and a larger `client_max_body_size`.

No proxy timeout tuning is needed for WebSockets or server-sent events: the
server pings quiet WebSockets and sends SSE comment lines after 20 s of silence,
and SSE responses carry `X-Accel-Buffering: no` so nginx streams them.

In handlers, use `http_client_ip(x)` and `http_scheme(x)`; `GET /whoami` shows
what the server sees.

The configs are at the root of the repository: [Caddyfile](../../Caddyfile),
[nginx.conf](../../nginx.conf), [haproxy.cfg](../../haproxy.cfg). CI runs the
proxy and request-smuggling tests through all three (`test_proxy.py`,
`test_smuggling.py --stack`).

With `--trust-proxy`, a proxy's `X-Request-Id` and W3C `traceparent` are kept
too (by `HTTP_REQUEST_ID_HOOKS` and the trace context); from anyone else they
are ignored.
