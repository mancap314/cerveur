# Hooks, route groups and application state

[All guides](README.md) · [API reference](../api/README.md) · [Production checklist](../PRODUCTION.md)

Hooks run code around handlers, for the whole server
(`http_server_config.hooks`), a group of routes, or one route:

```c
static http_hook_result require_token(http_ctx* x) {
    if (!http_str_eq(http_header_get(x, "authorization"), "Bearer s3cret")) {
        http_respond(x, 401, "text/plain", "unauthorized\n", 13);
        return HTTP_DONE;                   /* the handler never runs */
    }
    http_local_set(x, user_key, "alice");   /* for the handler: http_local_get() */
    return HTTP_NEXT;
}
static const http_hooks auth = {.before = require_token};
static const http_hooks request_id = HTTP_REQUEST_ID_HOOKS;
static const http_hooks* const api_hooks[] = {&request_id, &auth, NULL};

static const http_route api[] = {
    {"GET",  "/me",     .handle = me},          /* GET /api/me */
    {"POST", "/upload", .handle = upload},
    {0},
};
static const http_route routes[] = {
    {"GET", "/", .handle = home},
    {.pattern = "/api/", .group = api, .hooks = api_hooks},
    {0},
};
```

- **`before`** runs once the route is known and before the request body is
  read; it can answer instead of the handler (`HTTP_DONE`). `Expect:
  100-continue` is answered only after every `before` hook agreed, so a
  refused upload is never sent.
- **`on_response_head`** runs just before the response head is written, to
  add headers.
- **`after`** runs exactly once per request, after the response is sent or
  when the request ended early, with its status, bytes in and out,
  duration, and outcome (`ok`, `rejected`, `timeout`, `client_gone`,
  `too_slow`, `limit`, `shutdown`): the place for access logs and metrics.
- Order: server, outer groups, inner groups, route (`after` in reverse).
  Hooks run on the reactor and must not block; a hook that has to wait uses
  `before_async` (below).
- **Hooks that wait** (`before_async`): a `before` hook written as a
  coroutine, like a streaming handler, that can await a job, the HTTP client
  or a timer, for instance to check a session with another service. It
  answers instead of the handler by responding, or lets the request go on
  by ending without a response; the hooks after it wait for it, and
  `100 Continue` too. It can't read the body (not accepted yet). If the
  client leaves, it is stopped and its `cco_finalize` runs.

  ```c
  struct session_task { HTTP_TASK; http_client* c; };
  static int check_session(void* p) {
      struct session_task* t = p;
      cco_async (t) {
          t->c = http_client_request(t->x, &(http_client_options){.url = "http://10.0.0.7/session",
                                                                  .headers = ...});
          cco_await(http_client_done(t->x, t->c));
          if (http_client_status(t->c) != 200)
              http_respond(t->x, 401, "text/plain", "unauthorized\n", 13);   /* stops here */
      cco_finalize:
          http_client_free(t->c);
      }
      return cco_DONE;
  }
  static const http_hooks session = {.before_async = check_session,
                                     .before_task_size = sizeof(struct session_task)};
  ```
- **Route timeouts** (`.timeout_ms` on a route or a group): the response
  must start within this time of the request's head, while waiting hooks
  and a streaming handler run; otherwise they are stopped and the client
  gets `503` (counted as `route_timeout` in `cerveur_limit_events_total`).
  The demo's `GET /account` uses both: its hook asks an auth service (the
  demo itself, `GET /auth/check`) with the HTTP client.
- **Groups** match a prefix (ending in `/`, parameters allowed) and look the
  rest of the path up in their own table, up to 4 levels deep.
- **State**: `http_server_config.app` (`http_app(x)`), `http_route.data`
  (`http_route_data(x)`, falling back to the enclosing groups'), per-request
  slots (`http_local_key()` at startup, `http_local_set/get`), and
  `http_hook_arg(x)` for a hook's own configuration.
- **Error pages**: `http_server_config.error_page` replaces the built-in
  text of 400, 404, 405, 408, 413, 429, 431, 500 and 503 responses (e.g. with
  JSON); the status can't be changed.
- **Built-in hooks**: `HTTP_REQUEST_ID_HOOKS` (`X-Request-Id`, kept only
  from `--trust-proxy` peers, else generated; `http_request_id(x)`),
  `HTTP_CORS_HOOKS(&options)` (exact origins, preflights answered, never
  reflecting an arbitrary origin), `HTTP_SECURITY_HEADERS_HOOKS(&options)`
  (`nosniff`, `Referrer-Policy`, `X-Frame-Options`, optional CSP, HSTS only
  over https).
- **Route tables are checked at startup**: a pattern without a leading `/`,
  a route with no or several handlers, a duplicate, a misplaced `*`, a group
  without a trailing `/`, a waiting hook without `before_task_size`, a
  negative `timeout_ms`: every mistake is listed and the server doesn't
  start (exit status 2).

The demo's `/api/` routes use all of this (`src/demo.c`).

## Trace context

A request's W3C trace context (`traceparent`, `tracestate`) is taken from a
`--trust-proxy` peer only, and only if well formed; otherwise a new trace
starts. `http_trace_id(x)` and `http_span_id(x)` give the trace ID and this
request's span ID; the HTTP client passes the trace on with a new span ID;
`HTTP_REQUEST_ID_TRACE_HOOKS` uses the trace ID as the request ID; and the
access log has a `trace_id` field. See [Operations](operations.md#logging).
