# Production checklist

[README](../README.md) · [Guides](guides/README.md) · [API reference](api/README.md)

What to check before a cerveur server takes real traffic, in order. Each
item links to where it is explained. `--print-config` shows the settings a
deployment actually runs with.

## 1. A proxy in front

- [ ] TLS, HTTP/2 and compression are done by a reverse proxy (Caddy, nginx
      or HAProxy: [configs](guides/proxies.md)).
- [ ] The server listens on loopback or a private address only:
      `--bind=127.0.0.1`.
- [ ] `--trust-proxy` lists the proxy's own addresses and nothing else (or
      `--proxy-protocol` with HAProxy). Check with `GET /whoami` in the demo,
      or `http_client_ip(x)` in a handler.
- [ ] The proxy's upstream idle timeout is shorter than `--keepalive`
      (75 s by default).
- [ ] The proxy limits connections per client: behind `X-Forwarded-For` the
      server can rate-limit per client but counts connections per proxy.

## 2. Limits

- [ ] Read the [limits table](guides/security.md#limits-and-abuse-protection):
      every limit is on by default except the rate limit.
- [ ] `--body-limit` is the largest buffered body most routes need; routes
      that need more set `.body_limit`.
- [ ] `--rate-limit` / `--rate-burst` (and `.rate_limit` per route for login
      or expensive routes) fit the application.
- [ ] Routes that call slow services have a `.timeout_ms`.

## 3. File descriptors and memory

- [ ] The file descriptor limit is high: `LimitNOFILE=1048576` in the systemd
      unit (as in [deploy/cerveur.service](../deploy/cerveur.service)), or
      `ulimit -n`. The server raises its soft limit to the hard limit at
      startup and accepts up to 90% of it (`--max-connections`).
- [ ] Memory: about 17 KB per idle connection, plus about 44 KB for each
      request in progress; an event stream or WebSocket waiting with nothing
      to send holds a 4 KB response buffer instead of 32 KB.
      `--read-buffer`, `--response-buffer` and `--header-buffer` change
      these.
- [ ] `--blocking-threads` (16) matches the blocking work: it is also the
      number of database connections when each worker keeps one
      ([Databases](guides/databases.md)).

## 4. Kernel settings (Linux)

```ini
# /etc/sysctl.d/90-cerveur.conf
net.core.somaxconn = 65535              # the listen backlog's ceiling (the server asks for SOMAXCONN)
net.ipv4.tcp_max_syn_backlog = 65535    # half-open connections waiting for their handshake
net.ipv4.ip_local_port_range = 1024 65535   # outbound connections: the proxy's to the server,
                                            # the HTTP client's and database clients'
```

`sysctl --system` applies them. On the proxy's host, many short connections
to the server can also run out of local ports in `TIME_WAIT`: keep-alive
between the proxy and the server (the configs enable it) avoids that.

## 5. Logs

- [ ] `--access-log=/var/log/cerveur/access.log` (off by default) and
      `--error-log` (stderr by default, which systemd keeps in the journal).
- [ ] Rotation reopens the files on `SIGHUP`:

      /var/log/cerveur/*.log {
          daily
          rotate 14
          compress
          delaycompress
          missingok
          notifempty
          postrotate
              systemctl reload cerveur >/dev/null 2>&1 || true
          endscript
      }

- [ ] Query strings stay out of the access log (they hold tokens) unless
      `--log-query` is needed.
- [ ] Logs never slow requests down: lines that can't be written are dropped
      and counted, so alert on `cerveur_log_dropped_total`.
      ([Logging](guides/operations.md#logging))

## 6. Metrics, health checks, alerts

- [ ] `--admin=127.0.0.1:9090` (or a private address): `/metrics`,
      `/healthz`, `/readyz` on their own listener, never public.
- [ ] Prometheus scrapes `/metrics`; the load balancer's liveness check uses
      `/healthz` and its readiness check `/readyz`.
- [ ] Alerts on 5xx rate, `accept_paused_*` (at capacity), reactor load and
      dropped log lines: [examples](guides/operations.md#metrics-and-health-checks).

## 7. Restarts and upgrades

- [ ] `--drain-ms` is longer than the load balancer needs to see `/readyz`
      fail (its interval times its failure threshold), and systemd's
      `TimeoutStopSec` is longer than `--drain-ms`.
- [ ] Upgrades refuse no connection: `--handoff=PATH` or systemd socket
      activation on Linux; two instances behind the proxy on Windows.
      ([Operations](guides/operations.md#reloading-draining-and-upgrading))
- [ ] Settings live in a `--config` file, so `systemctl reload` (SIGHUP)
      applies the ones that can change without a restart.

## 8. Locked down

- [ ] Built with the release flags (`CERVEUR_HARDENING`, or a release
      archive); not with `-DHTTP_DEBUG`.
- [ ] Runs as an unprivileged user: the systemd unit's `DynamicUser`, or
      `--user` when started as root.
- [ ] `--seccomp` (`--seccomp=client` if handlers make outgoing connections).
- [ ] The application's own checks: [In your handlers](guides/security.md#in-your-handlers).
