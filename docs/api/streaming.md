# Streaming, WebSocket and pub/sub

Streaming handlers (coroutines), timers, WebSocket, publish/subscribe between connections.

Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run
`python3 docs/gen_api.py`. [All pages](README.md).

### `HTTP_TASK`

```c
/* Every streaming task struct starts with these two fields. The connection
   allocates the struct zeroed, sets x, and resumes it until it's done.

   IMPORTANT (stackless coroutines): local variables do not survive a
   cco_await. Anything used after an await, including inside the awaited
   condition itself (it is re-evaluated on every resume), must be a field of
   the task struct. GCC's -Wmaybe-uninitialized usually catches mistakes. */
#define HTTP_TASK cco_base base; http_ctx* x
```

### `http_timer`, `http_timer_start`, `http_timer_done`, `http_timer_expired`, `http_sleep`

```c
/* Timers, for streaming and WebSocket handlers. A handler can wait for a
   timer and other events at once:
       cco_await(ws_recv_ready(x) || http_timer_done(x, &t->tick));
   While a handler waits on a timer, the connection's idle timeout is paused. */
typedef struct { int64_t when; } http_timer;
void http_timer_start(http_ctx* x, http_timer* t, int64_t ms);
bool http_timer_done(http_ctx* x, http_timer* t);                  /* await */
bool http_timer_expired(const http_ctx* x, const http_timer* t);   /* check only */
#define http_sleep(x, t, ms) do { http_timer_start(x, t, ms); cco_await(http_timer_done(x, t)); } while (0)
```

### `ws_message`, `ws_recv_ready`, `ws_has_message`, `ws_recv`, `ws_closed`, `ws_close_code`, `ws_send`, `ws_sendf`, `ws_close`

```c
/* WebSocket (RFC 6455). A route with .websocket upgrades the connection and
   runs the handler coroutine. The server unmasks and reassembles fragmented
   messages, validates UTF-8 in text messages, answers pings, and runs the
   close handshake; protocol violations close with the proper status code.
   Once the close handshake completes, the handler is stopped (its
   cco_finalize block runs). */
enum { WS_TEXT = 1, WS_BINARY = 2 };
typedef struct { int opcode; const char* data; size_t len; } ws_message;
bool       ws_recv_ready(http_ctx* x);     /* await: a message arrived, or the connection closed */
bool       ws_has_message(const http_ctx* x);
ws_message ws_recv(http_ctx* x);           /* valid until the next ws_recv_ready() */
bool       ws_closed(const http_ctx* x);   /* closed, and no messages left to read */
int        ws_close_code(const http_ctx* x);   /* peer's code; 1006 if dropped */
bool       ws_send(http_ctx* x, int opcode, const void* data, size_t len);   /* await */
bool       ws_sendf(http_ctx* x, const char* fmt, ...) HTTP_PRINTF(2, 3);
void       ws_close(http_ctx* x, int code, const char* reason);
```

### `ps_message`, `ps_publish`, `ps_subscribe`, `ps_unsubscribe`, `ps_ready`, `ps_recv`, `ps_lagged`

```c
/* Publish/subscribe between connections, across all reactor threads.
   Any handler can publish. Streaming and WebSocket handlers can subscribe
   (up to 16 topics) and then wait for messages, alone or together with other
   events:
       cco_await(ws_recv_ready(x) || ps_ready(x));
   Messages from one publisher arrive in order. Publishing never blocks: a
   subscriber's mailbox grows with its backlog, and if it falls too far
   behind, its oldest messages are dropped and counted (ps_lagged): every
   message is either delivered or reported as skipped. Subscriptions end
   automatically with the handler, and follow the connection when it
   migrates to another thread. */
typedef struct { const char* topic; int opcode; const char* data; size_t len; } ps_message;
int        ps_publish(const char* topic, int opcode, const void* data, size_t len);  /* -> subscribers reached */
bool       ps_subscribe(http_ctx* x, const char* topic);
void       ps_unsubscribe(http_ctx* x, const char* topic);
bool       ps_ready(http_ctx* x);          /* await: a message is waiting */
ps_message ps_recv(http_ctx* x);           /* valid until the next ps_ready() */
unsigned   ps_lagged(http_ctx* x);         /* messages dropped since the last call */
```
