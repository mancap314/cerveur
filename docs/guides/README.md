# Guides

How to do things with cerveur, with the pitfalls. Every function is listed in
the [API reference](../api/README.md); before deploying, go through the
[production checklist](../PRODUCTION.md).

| Guide | What it covers |
|---|---|
| [Streaming handlers](streaming.md) | Coroutines and the one rule (state in the task struct), sending large bodies, waiting on several events, server-sent events, WebSocket, pub/sub, clients that leave. |
| [Hooks, route groups and state](hooks.md) | Code around handlers, hooks that wait, route timeouts, groups, application and per-request state, error pages, the built-in hooks. |
| [File uploads](uploads.md) | `multipart/form-data` read as a stream, limits, filenames. |
| [Static files](static-files.md) | Serving a directory: caching, ranges, precompressed files, what is refused. |
| [Databases and other services](databases.md) | Blocking clients on the worker pool, one connection per worker, timeouts; the HTTP client. |
| [Behind nginx, Caddy or HAProxy](proxies.md) | The configs, the client's real address, what must line up. |
| [Security and limits](security.md) | Every limit with its default and counter, sandboxing, and what an application must check itself. |
| [Operations](operations.md) | Settings files, reloads, graceful shutdown, upgrades without refused connections, logs, metrics and alerts. |
