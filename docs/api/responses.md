# Responses

Responding, headers, streamed bodies, sending large bodies, the JSON writer.

Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run
`python3 docs/gen_api.py`. [All pages](README.md).

### `http_set_header`, `http_respond`, `http_respondf`, `http_start`, `http_send`, `http_sendf`, `http_end`, `HTTP_SEND_MAX`, `http_start_length`

```c
/* Responses */
void        http_set_header(http_ctx* x, const char* name, const char* value);
void        http_respond(http_ctx* x, int status, const char* ctype, const void* body, size_t len);
void        http_respondf(http_ctx* x, int status, const char* ctype, const char* fmt, ...) HTTP_PRINTF(4, 5);
void        http_start(http_ctx* x, int status, const char* ctype);    /* streamed body */
bool        http_send(http_ctx* x, const void* data, size_t len);      /* await: all-or-nothing */
bool        http_sendf(http_ctx* x, const char* fmt, ...) HTTP_PRINTF(2, 3);
void        http_end(http_ctx* x);
#define HTTP_SEND_MAX (OUT_CAP - 64)   /* largest single http_send() (whatever out_buffer_size is) */
/* A streamed body whose length is known up front: Content-Length instead of
   chunked encoding (a file, a download). The sends after it may add up to
   `length` bytes; more is dropped, and a body that ends short closes the
   connection (the client sees it incomplete). Never a body for HEAD, 204, 304. */
void        http_start_length(http_ctx* x, int status, const char* ctype, uint64_t length);
```

### `http_fill_fn`, `HTTP_FILL_MIN`, `http_send_all`, `http_send_from`

```c
/* Sending more than fits, without keeping a position in the task struct:

   http_send_all: a buffer of any size, sent piece by piece as the output
   buffer empties; true once it is all queued. The position is kept in the
   request, so the buffer (data and len) must be the same on every resume:
   static data, the heap, or a field of the task struct, never a local.
       cco_await(http_send_all(x, t->report, t->report_len));

   http_send_from: a producer callback fills the output buffer directly:
   fn(arg, buf, cap) writes at most cap bytes (cap >= HTTP_FILL_MIN) and
   returns how many, 0 when it has no more, or -1 to abort the response (the
   connection closes and the client sees it incomplete). It is called again
   until it returns 0 or -1; its state lives in arg (the task struct, usually).
       cco_await(http_send_from(x, next_row, t));
   Both need the response started or start a 200 application/octet-stream. */
typedef long (*http_fill_fn)(void* arg, char* buf, size_t cap);
#define HTTP_FILL_MIN 1024
bool        http_send_all(http_ctx* x, const void* data, size_t len);      /* await */
bool        http_send_from(http_ctx* x, http_fill_fn fn, void* arg);       /* await */
```

### `http_json`, `http_json_init`, `http_json_object`, `http_json_array`, `http_json_end`, `http_json_key`, `http_json_string`, `http_json_stringn`, `http_json_int`, `http_json_double`, `http_json_bool`, `http_json_null`, `http_json_raw`, `http_json_text`, `http_json_respond`, `http_json_free`

```c
/* JSON writer. Strings are escaped (also <, > and &, so the output can sit
   in an HTML page), invalid UTF-8 becomes U+FFFD, NaN and infinities null.
   Misuse (a value without a key in an object, unbalanced ends, more than 64
   levels) or running out of memory is remembered: http_json_respond then
   answers 500 instead, and http_json_text returns {NULL, 0}.
       http_json j; http_json_init(&j);
       http_json_object(&j);
       http_json_key(&j, "id");   http_json_int(&j, 42);
       http_json_key(&j, "tags"); http_json_array(&j); http_json_string(&j, "a"); http_json_end(&j);
       http_json_end(&j);
       http_json_respond(x, 200, &j);           // sends it and frees the buffer */
typedef struct {
    char* buf;
    size_t len, cap;
    unsigned long long in_array, has_items;    /* one bit per level */
    int depth;
    bool after_key, err;
} http_json;
void        http_json_init(http_json* j);
void        http_json_object(http_json* j);
void        http_json_array(http_json* j);
void        http_json_end(http_json* j);       /* closes the innermost object or array */
void        http_json_key(http_json* j, const char* key);
void        http_json_string(http_json* j, const char* s);          /* NULL: null */
void        http_json_stringn(http_json* j, const char* s, size_t n);
void        http_json_int(http_json* j, long long v);
void        http_json_double(http_json* j, double v);
void        http_json_bool(http_json* j, bool v);
void        http_json_null(http_json* j);
void        http_json_raw(http_json* j, const char* json);           /* already JSON: not checked */
http_str    http_json_text(const http_json* j);                      /* the document, if complete */
void        http_json_respond(http_ctx* x, int status, http_json* j);   /* application/json; frees */
void        http_json_free(http_json* j);
```
