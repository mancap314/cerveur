# Streaming handlers

[All guides](README.md) · [API reference](../api/README.md) · [Production checklist](../PRODUCTION.md)

A route has one of three kinds of handlers. A buffered handler (`.handle`)
is a plain function called once the whole body is in memory. A streaming
handler (`.stream`) and a WebSocket handler (`.websocket`) are coroutines:
they wait for events (a piece of the body, room to send, a message, a timer,
pub/sub mail, a job) without holding a thread, so a reactor runs thousands
of them. Each has a task struct, starting with `HTTP_TASK`, whose size the
route gives (`.task_size`); the server allocates it zeroed and frees it when
the handler ends.

```c
struct echo_task { HTTP_TASK; http_str piece; };
static int echo(void* p) {
    struct echo_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        http_start(x, 200, "application/octet-stream");
        for (;;) {
            cco_await(http_body_ready(x));          /* a piece of the request body, or its end */
            if (http_body_done(x)) break;
            t->piece = http_body_take(x);
            cco_await(http_send(x, t->piece.ptr, t->piece.len));   /* room to send it */
        }
        http_end(x);
    }
    return cco_DONE;
}
static const http_route routes[] = {
    {"POST", "/echo", .stream = echo, .task_size = sizeof(struct echo_task)},
    {0},
};
```

## The one rule

Streaming and WebSocket handlers are stackless coroutines: at each
`cco_await` the function returns, and it is called again later from the top,
jumping back to where it waited. **Local variables do not survive a
`cco_await`.** Anything needed after an await goes in the task struct (which
starts with `HTTP_TASK`); `t->x`, the request, is always valid.

<table>
<tr><th>Wrong: locals across an await</th><th>Right: state in the task struct</th></tr>
<tr><td>

```c
struct task { HTTP_TASK; };

static int count(void* p) {
    struct task* t = p;
    http_ctx* x = t->x;
    long total = 0;   /* reset on every resume */
    cco_async (t) {
        for (;;) {
            cco_await(http_body_ready(x));
            if (http_body_done(x)) break;
            total += http_body_take(x).len;
        }
        http_respondf(x, 200, "text/plain",
                      "%ld\n", total);
    }
    return cco_DONE;
}
```

</td><td>

```c
struct task { HTTP_TASK; long total; };

static int count(void* p) {
    struct task* t = p;
    http_ctx* x = t->x;   /* fine: set again each time */
    cco_async (t) {
        for (;;) {
            cco_await(http_body_ready(x));
            if (http_body_done(x)) break;
            t->total += http_body_take(x).len;
        }
        http_respondf(x, 200, "text/plain",
                      "%ld\n", t->total);
    }
    return cco_DONE;
}
```

</td></tr>
</table>

The same applies to pointers into locals (a `char buf[64]` passed to a
function that keeps it) and to the loop counter of a loop with an await
inside: `for (t->i = 0; ...)`, as in `src/demo.c`.

- **Catching it:** build with `-DHTTP_DEBUG` (and `-O0`). Before each resume
  the server fills 16 KB of stack under the handler with `0xA5` bytes and
  moves the handler's frame to a different depth, so a local read after an
  await comes back as `0xA5A5A5A5` or a crash instead of the old value, which
  otherwise is often still there and hides the bug. It writes 16 KB on every
  resume: for development and tests, not production. With
  CMake: `-DCERVEUR_DEBUG=ON`; Meson: `-Dhandler_debug=true`.
- **Sending more than fits:** `http_send` takes at most `HTTP_SEND_MAX` bytes
  (about 32 KB; more is truncated and logged). For a larger buffer,
  `cco_await(http_send_all(x, data, len))` sends it piece by piece and keeps
  its position itself; the buffer must still be there on every resume
  (static, on the heap, or in the task struct, never a local). To produce
  the body as you go, `cco_await(http_send_from(x, fill, t))` calls
  `long fill(void* arg, char* buf, size_t cap)` to write straight into the
  output buffer until it returns 0 (done) or -1 (abort: the connection is
  closed and the client sees an incomplete response).
- In C++, also avoid initialized declarations between `cco_async` and the
  awaits, since the coroutine macros jump over them. `server.h` supplies a
  C++-compatible `cco_async`; on Windows, include `<windows.h>` (if you need
  it) before `server.h`.

## Waiting on several things

`cco_await` takes any condition, so a handler can wait for whichever comes
first. The condition is evaluated again each time the handler is resumed,
so it must only use the task struct (and `x`):

```c
cco_await(ws_recv_ready(x) || ps_ready(x) || http_timer_done(x, &t->tick));
```

While a handler waits on a timer, the connection's idle timeout is paused.
A handler waiting for a job (`http_job_done`) stays on its reactor: it isn't
moved to another core while the job runs.

## Server-sent events

A streaming handler that starts a `text/event-stream` response is an event
stream: the server sends a comment line after `--sse-keepalive` (20 s) of
silence, so proxies keep it open, and adds `X-Accel-Buffering: no` for
nginx. `GET /events` in `src/demo.c`:

```c
struct events_task { HTTP_TASK; http_timer tick; long i, n; };
static int s_events(void* p) {
    struct events_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        t->n = 5;
        http_set_header(x, "Cache-Control", "no-cache");
        http_start(x, 200, "text/event-stream");
        for (t->i = 1; t->i <= t->n; ++t->i) {
            cco_await(http_sendf(x, "id: %ld\ndata: tick %ld\n\n", t->i, t->i));
            if (t->i < t->n)
                http_sleep(x, &t->tick, 1000);
        }
        http_end(x);
    }
    return cco_DONE;
}
```

An open event stream or WebSocket takes about 21 KB of memory (measured
with 100,000 of them on Linux: the pages written for its request and
response). One whose response buffer held more than 4 KB, after sending a
large message, swaps it for a 4 KB one while it waits, and gets the larger
one back when it sends again: streams that send in bulk now and then don't
each keep a large buffer. See [Many open connections](operations.md#many-open-connections).

## WebSocket and pub/sub

A route with `.websocket` upgrades the connection and runs the handler once
the handshake is done. The server reassembles fragmented messages, checks
UTF-8, answers pings, pings quiet peers, and runs the close handshake; the
handler sees whole messages (`ws_recv_ready`, `ws_recv`) and sends with
`ws_send`/`ws_sendf` (awaited, like `http_send`).

`ps_subscribe(x, topic)` and `ps_publish(topic, ...)` pass messages between
connections on any reactor: chat rooms, live feeds. Publishing never blocks;
a subscriber that falls behind loses its oldest messages, and `ps_lagged`
says how many. `GET /chat` in the demo is a chat over WebSockets, and
`/rooms/:room/events` the same rooms as server-sent events.

## When the client leaves

If the client disconnects, a timeout fires or the server shuts down, the
handler is stopped at its current `cco_await` and its `cco_finalize` block
runs: free what the task struct points to there (files, HTTP client
requests, buffers). A job still running on the worker pool finishes first,
and the task struct is freed only after it, so the job may keep using it;
`cco_finalize` must not free what a running job uses.

## Pitfalls

- **Blocking calls** (a database client, `sleep`, reading a large file)
  stall every connection on the reactor: run them on the worker pool
  ([Databases and other services](databases.md)).
- **One response per request**: after `http_respond` or `http_end`, the
  handler should end; a second response is ignored.
- **Response headers** go before `http_start`: `http_set_header` after the
  head was sent is ignored.
- **The awaited condition** is evaluated again on every resume: no locals
  in it, and no side effects you wouldn't want twice.
