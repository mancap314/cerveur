# Testing

Running requests through the real connection loop without sockets, with a fake clock.

Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run
`python3 docs/gen_api.py`. [All pages](README.md).

### `http_test`, `http_test_conn`, `http_test_response`

```c
/* ---- Testing without sockets ----
   Runs an application in the test's own thread, on connections that are
   buffers in memory: the real parser, router, hooks, handlers (buffered,
   streaming, WebSocket), limits and logs, with a clock that only moves when
   the test says so. No port, no thread, no network.

       http_test* t = http_test_start(NULL, routes);      // NULL: default settings
       http_test_response res;
       assert(http_test_request(t, "GET", "/users/42", NULL, NULL, 0, &res) == 200);
       assert(http_str_eq(http_test_header(&res, "content-type"), "application/json"));
       http_test_stop(t);

   One test application at a time per process, and not next to
   http_server_run(). Blocking jobs (http_offload) run inline. Pointers in a
   response stay valid until the next call on its connection. */
typedef struct http_test http_test;
typedef struct http_test_conn http_test_conn;
typedef struct {
    int status;                /* 0: no complete response */
    http_str head;             /* status line and headers, as sent */
    http_str body;             /* the body, de-chunked */
} http_test_response;
```

### `http_test_start`, `http_test_stop`, `http_test_request`, `http_test_header`, `http_test_advance`, `http_test_now`

```c
http_test* http_test_start(const http_server_config* cfg, const http_route* routes);  /* NULL: invalid settings */
void       http_test_stop(http_test* t);
/* One request on the test's own keep-alive connection (a new one if the
   server closed it). headers: "Name: value\r\n" lines, or NULL; Host and
   Content-Length are added unless given. The response's status, or -1 if
   the connection closed without one, or 0 if none came (a handler waiting:
   see http_test_advance). */
int        http_test_request(http_test* t, const char* method, const char* target, const char* headers,
                             const void* body, size_t len, http_test_response* res);
http_str   http_test_header(const http_test_response* res, const char* name);   /* first one, any case */
/* The fake clock: move it forward, firing handler timers and timeouts. */
void       http_test_advance(http_test* t, int64_t ms);
int64_t    http_test_now(const http_test* t);                  /* ms */
```

### `http_test_connect`, `http_test_send`, `http_test_send_request`, `http_test_next`, `http_test_received`, `http_test_shutdown`, `http_test_close`, `http_test_closed`, `http_test_ws_send`, `http_test_ws_recv`

```c
/* Connections of their own: pipelining, raw bytes, several clients. */
http_test_conn* http_test_connect(http_test* t, const char* client_ip);   /* NULL: 127.0.0.1 */
void       http_test_send(http_test_conn* tc, const void* data, size_t len);            /* raw bytes */
void       http_test_send_request(http_test_conn* tc, const char* method, const char* target,
                                  const char* headers, const void* body, size_t len);
/* The next complete response: 1, or 0 if there is none yet (*res then holds
   what has arrived of it: status and head once they're there, the body so far,
   e.g. a server-sent event stream), or -1 if the connection closed first. */
int        http_test_next(http_test_conn* tc, http_test_response* res);
http_str   http_test_received(http_test_conn* tc);     /* raw bytes from the current response on */
void       http_test_shutdown(http_test_conn* tc);     /* the client sends nothing more (half-close) */
void       http_test_close(http_test_conn* tc);        /* the client goes away */
bool       http_test_closed(http_test_conn* tc);       /* the server closed the connection */
/* WebSocket, after a 101 response: send a (masked) message, read the next frame. */
void       http_test_ws_send(http_test_conn* tc, int opcode, const void* data, size_t len);
int        http_test_ws_recv(http_test_conn* tc, ws_message* msg);     /* 1, 0 none yet, -1 closed */
```

### `http_str_eq`

```c
static inline bool http_str_eq(http_str s, const char* lit) {
    size_t n = strlen(lit);
    return s.len == n && memcmp(s.ptr, lit, n) == 0;
}
```
