# Databases and other services

[All guides](README.md) · [API reference](../api/README.md) · [Production checklist](../PRODUCTION.md)

Handlers run on a reactor thread shared by every connection on that core,
so a call that blocks (a database query with a blocking client library,
reading a large file, a slow computation) stalls all of them. There are two
ways to call something slow: run the blocking call on the worker pool, or,
for services that speak HTTP, use the built-in HTTP client, which runs on
that pool too.

## A blocking client on the worker pool

`http_offload` runs a function on one of the pool's threads
(`--blocking-threads`, default 16) and the handler awaits it with
`http_job_done`; `http_blocking` does both. The function gets a pointer
(usually the task struct) and puts its results there:

```c
struct user_task { HTTP_TASK; http_job job; long long id; int found; char name[128]; };

static void load_user(void* arg) {              /* on a worker thread */
    struct user_task* t = arg;
    PGconn* db = worker_db();                   /* this thread's own connection (below) */
    char id[24];
    snprintf(id, sizeof id, "%lld", t->id);
    const char* params[1] = {id};
    PGresult* r = PQexecParams(db, "SELECT name FROM users WHERE id = $1", 1, NULL, params,
                               NULL, NULL, 0);
    t->found = PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) == 1;
    if (t->found) snprintf(t->name, sizeof t->name, "%s", PQgetvalue(r, 0, 0));
    PQclear(r);
}

static int get_user(void* p) {
    struct user_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        if (!http_query_int(x, "id", &t->id)) {
            http_respond(x, 400, "text/plain", "id?\n", 4);
            cco_return;
        }
        http_blocking(x, &t->job, load_user, t);    /* the reactor serves others meanwhile */
        if (!t->found) http_respond(x, 404, "text/plain", "no such user\n", 13);
        else http_respondf(x, 200, "text/plain", "%s\n", t->name);
    }
    return cco_DONE;
}

static const http_route routes[] = {
    {"GET", "/user", .stream = get_user, .task_size = sizeof(struct user_task)},
    {0},
};
```

(PostgreSQL's libpq here; any blocking client works the same way.)

- **One connection per worker thread.** The pool's threads live as long as
  the server, so each can open its own database connection on first use and
  keep it, in a thread-local variable:

  ```c
  static _Thread_local PGconn* tl_db;
  static PGconn* worker_db(void) {
      if (!tl_db || PQstatus(tl_db) != CONNECTION_OK) {
          if (tl_db) PQfinish(tl_db);
          tl_db = PQconnectdb(getenv("DATABASE_URL"));
      }
      return tl_db;
  }
  ```

  `--blocking-threads` is then also the number of database connections, and
  the most queries in flight at once; jobs beyond it wait in a queue. Size it
  to what the database accepts, divided among the servers.
- **What the job may touch:** its argument, and `ps_publish()`; no other
  function of the API (they belong to the reactor). Keep inputs and results
  in the task struct or on the heap, never in the handler's locals.
- **If the client leaves**, the handler stops at once (its `cco_finalize`
  runs), but the job runs to completion and the task struct is freed only
  after it. Don't free in `cco_finalize` what a running job still uses.
- **Timeouts:** wait for the job and a timer together, and answer when the
  timer wins; the query still runs to its end, so also set one in the
  database (PostgreSQL: `statement_timeout`):

  ```c
  http_offload(x, &t->job, load_user, t);
  http_timer_start(x, &t->deadline, 2000);
  cco_await(http_job_done(x, &t->job) || http_timer_done(x, &t->deadline));
  if (!http_job_done(x, &t->job)) { http_respond(x, 504, "text/plain", "too slow\n", 9); cco_return; }
  ```

  A route's `.timeout_ms` does the same for the whole handler (`503`).
- **Buffered handlers** can't wait: `http_offload(x, NULL, fn, arg)` there
  starts a detached job (nothing waits for it; `arg` must outlive it), for
  work whose result the response doesn't need. To answer with a query's
  result, use a streaming handler as above.
- **Hooks** can wait for jobs too (`before_async`), for instance to look a
  session up before the handler runs ([Hooks](hooks.md)).
- Under `--seccomp`, a client library that opens its own sockets needs
  `--seccomp=client` (outgoing connections), and one that starts threads or
  programs can't run.

## Services over HTTP: the HTTP client

```c
struct fetch_task { HTTP_TASK; http_client* c; };
static int fetch(void* p) {
    struct fetch_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        t->c = http_client_request(x, &(http_client_options){
            .url = "http://10.0.0.5:8080/api/users?active=1",
            .headers = "Accept: application/json\r\n",
            .timeout_ms = 2000,
        });
        cco_await(http_client_done(x, t->c));
        if (http_client_status(t->c) != 200) {
            const char* why = http_client_error(t->c);   /* NULL if the server answered */
            http_respondf(x, 502, "text/plain", "upstream: %s", why ? why : "not 200");
        } else {
            http_str users = http_client_body(t->c);
            http_respond(x, 200, "application/json", users.ptr, users.len);
        }
    cco_finalize:
        http_client_free(t->c);
    }
    return cco_DONE;
}
```

- From streaming and WebSocket handlers. `http_client_request()` returns at
  once; the name lookup, connecting, sending and reading run on the worker
  pool (`--blocking-threads` bounds how many requests are in flight), and the
  handler awaits `http_client_done()` like any job. Always call
  `http_client_free()` (from `cco_finalize`, so it runs if the client goes
  away); a request still running then finishes on the pool and is dropped.
- `http://` only: TLS belongs to a proxy or sidecar. No redirects are
  followed and no cookies kept.
- `.method` (default `GET`), `.headers` (extra `Name: value\r\n` lines;
  `Host`, `Content-Length`, `Transfer-Encoding` and `Connection` are set by
  the client and refused there), `.body` and `.body_len` (sent with
  `Content-Length`). Urls with user names, spaces or control characters,
  invalid header lines and methods are refused before anything is sent.
- **The response:** `http_client_status()` (`0` if the request failed:
  `http_client_error()` says why: refused, timed out, invalid response,
  too large, ...), `http_client_header()`, `http_client_body()`. A `1xx`
  response before the real one is skipped (it never has a body, whatever
  its headers say); trailers are ignored.
- **Streaming the body:** with `.stream = true`, `http_client_done()` waits for
  the head only; then `cco_await(http_client_body_ready(x, c))` and
  `http_client_body_take(c)` give the body in pieces of up to 64 KB, until
  `http_client_body_done(c)`. A piece is valid until the next await.
- **Limits:** `.connect_timeout_ms` (5 s), `.timeout_ms` for the whole
  exchange (30 s), a 16 KB response head with at most 64 headers,
  `.max_body` (8 MiB; no limit with `.stream`). Responses are parsed by llhttp
  in strict mode, like requests.
- **Connections are reused:** idle ones are kept per host and port (up to 8
  each, 64 in all, for 30 s), and only when the response ended cleanly. A
  request on a kept connection that the server had closed is sent again
  once on a new one, if its method is idempotent (`GET`, `HEAD`, `PUT`,
  `DELETE`, `OPTIONS`).
- Under `--seccomp`, use `--seccomp=client`.
- Where the url comes from a client, check it first: the HTTP client reaches
  whatever the server can (internal addresses included).
