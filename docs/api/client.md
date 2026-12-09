# HTTP client

Outgoing HTTP requests from handlers and hooks.

Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run
`python3 docs/gen_api.py`. [All pages](README.md).

### `http_client_options`, `http_client`, `http_client_request`, `http_client_done`, `http_client_status`, `http_client_error`, `http_client_header`, `http_client_body`, `http_client_body_ready`, `http_client_body_take`, `http_client_body_done`, `http_client_free`

```c
/* ---- HTTP client ----
   Requests to other servers from streaming and WebSocket handlers. The
   exchange runs on the worker pool (name lookup, connecting, sending,
   reading: --blocking-threads bounds how many run at once), never on the
   reactor; the handler awaits it like any job:

       struct task { HTTP_TASK; http_client* c; };
       ...
       cco_async (t) {
           t->c = http_client_request(x, &(http_client_options){.url = "http://10.0.0.5:8080/api/users"});
           cco_await(http_client_done(x, t->c));
           if (http_client_status(t->c) == 200) {
               http_str body = http_client_body(t->c);
               ...
           }
           cco_finalize:
           http_client_free(t->c);
       }

   http:// only (TLS belongs to a proxy or sidecar). Idle connections are kept
   per host and port (up to 8 each, 30 s) and reused; a request on one that
   turns out closed is retried once on a new connection, if its method is
   idempotent. Limits: a 16 KB response head, 64 headers, max_body. With
   .stream, http_client_done() waits for the head only, and the body comes in
   pieces: cco_await(http_client_body_ready(x, c)), then http_client_body_take(). */
typedef struct {
    const char* method;            /* NULL: "GET" */
    const char* url;               /* "http://host[:port]/path?query" */
    const char* headers;           /* extra "Name: value\r\n" lines, or NULL (not Host,
                                      Content-Length, Transfer-Encoding or Connection) */
    const void* body;              /* request body (copied), body_len bytes */
    size_t body_len;
    int connect_timeout_ms;        /* 0: 5000 */
    int timeout_ms;                /* the whole exchange, head and body; 0: 30000 */
    size_t max_body;               /* largest response body; 0: 8 MiB (with .stream:
                                      no limit, pieces of up to 64 KB) */
    bool stream;                   /* the body in pieces instead of whole */
} http_client_options;
typedef struct http_client http_client;
/* Starts the request (the options are copied). NULL only without memory. */
http_client* http_client_request(http_ctx* x, const http_client_options* o);
bool        http_client_done(http_ctx* x, http_client* c);             /* await */
int         http_client_status(const http_client* c);   /* 0: it failed (http_client_error) */
const char* http_client_error(const http_client* c);    /* NULL, or what went wrong */
http_str    http_client_header(const http_client* c, const char* name);    /* first, any case */
http_str    http_client_body(const http_client* c);     /* the whole body (not .stream) */
bool        http_client_body_ready(http_ctx* x, http_client* c);       /* await (.stream) */
http_str    http_client_body_take(http_client* c);      /* the next piece, until the next await;
                                                           {NULL, 0} at the end or after an error */
bool        http_client_body_done(const http_client* c);
/* In cco_finalize (or once done); NULL is fine. Safe while the exchange runs:
   it is then released when it finishes. */
void        http_client_free(http_client* c);
```
