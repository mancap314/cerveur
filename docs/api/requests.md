# Requests

The method, path, headers, parameters, query strings, forms, cookies, bodies (buffered, streamed, JSON, multipart uploads), content negotiation.

Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run
`python3 docs/gen_api.py`. [All pages](README.md).

### `http_method`, `http_path`, `http_header_get`, `http_param`, `http_query`, `http_body`, `http_client_ip`, `http_scheme`

```c
/* Request accessors */
http_str    http_method(const http_ctx* x);
http_str    http_path(const http_ctx* x);
http_str    http_header_get(const http_ctx* x, const char* name);
http_str    http_param(const http_ctx* x, const char* name);
bool        http_query(const http_ctx* x, const char* key, char* buf, size_t cap);
http_str    http_body(const http_ctx* x);           /* buffered handlers */
/* The real client's address: from the PROXY protocol, or from X-Forwarded-For
   when the connection comes from a --trust-proxy address (walking the list
   right to left past trusted hops, so clients can't spoof it). */
const char* http_client_ip(http_ctx* x);
const char* http_scheme(http_ctx* x);   /* "https" if a trusted proxy says so */
```

### `http_body_ready`, `http_body_done`, `http_body_take`

```c
/* Streaming request body (streaming handlers) */
bool        http_body_ready(http_ctx* x);   /* await: a chunk is ready or the body ended */
bool        http_body_done(const http_ctx* x);
http_str    http_body_take(http_ctx* x);    /* valid until the next http_body_ready();
                                               at most HTTP_SEND_MAX bytes */
```

### `http_query_int`, `http_query_next`, `http_url_decode`, `http_form`, `http_form_int`, `http_form_next`

```c
/* ---- Helpers: query strings, forms, cookies, JSON, redirects ----
   Query and form values are decoded (%XX, + as space) into the caller's
   buffer; false if the key is missing or the value doesn't fit. Keys are
   compared decoded. The _int versions accept a whole decimal integer only. */
bool        http_query_int(const http_ctx* x, const char* key, long long* out);
/* Every pair in order, raw (still encoded: see http_url_decode), repeated
   keys included:  size_t it = 0; http_str k, v; while (http_query_next(x, &it, &k, &v)) ... */
bool        http_query_next(const http_ctx* x, size_t* it, http_str* key, http_str* value);
int         http_url_decode(http_str s, char* buf, size_t cap);   /* length, or -1 if it doesn't fit */
/* Forms: a buffered body with Content-Type application/x-www-form-urlencoded
   (anything else reads as an empty form). */
bool        http_form(const http_ctx* x, const char* key, char* buf, size_t cap);
bool        http_form_int(const http_ctx* x, const char* key, long long* out);
bool        http_form_next(const http_ctx* x, size_t* it, http_str* key, http_str* value);
```

### `HTTP_COOKIE_EXPIRE`, `http_cookie_opts`, `http_cookie`, `http_set_cookie`

```c
/* Cookies. http_cookie: the value sent by the client (quotes removed), or
   {NULL, 0}. http_set_cookie adds a Set-Cookie header with safe defaults:
   HttpOnly, SameSite=Lax, Path=/, Secure when the request came over HTTPS
   (a trusted proxy said so); false (and nothing set) if the name isn't a
   token, the value has characters a cookie can't hold (space, quote, comma,
   semicolon, backslash, controls: encode it first), or headers are full. */
enum { HTTP_SAMESITE_LAX, HTTP_SAMESITE_STRICT, HTTP_SAMESITE_NONE };   /* NONE implies Secure */
enum { HTTP_COOKIE_SECURE_AUTO, HTTP_COOKIE_SECURE_ALWAYS, HTTP_COOKIE_SECURE_NEVER };
#define HTTP_COOKIE_EXPIRE (-1)        /* max_age: remove the cookie */
typedef struct {
    long long max_age;                 /* seconds; 0: until the browser closes; HTTP_COOKIE_EXPIRE */
    const char* path;                  /* NULL: "/" */
    const char* domain;                /* NULL: this host only */
    int same_site;                     /* HTTP_SAMESITE_* (default Lax) */
    int secure;                        /* HTTP_COOKIE_SECURE_* (default: auto) */
    bool script_access;                /* true: no HttpOnly (JavaScript may read it) */
} http_cookie_opts;
http_str    http_cookie(const http_ctx* x, const char* name);
bool        http_set_cookie(http_ctx* x, const char* name, const char* value, const http_cookie_opts* opts);
```

### `http_json_body`

```c
/* JSON reader: the buffered request body parsed by yyjson (strict RFC 8259),
   or NULL if it isn't JSON. Parsed once, freed with the request; read it
   with yyjson's API (#include <cerveur/yyjson.h>, or yyjson/yyjson.h):
       yyjson_val* root = yyjson_doc_get_root(http_json_body(x));
       const char* name = yyjson_get_str(yyjson_obj_get(root, "name"));
   Only in builds with yyjson (CMake and Meson: on by default; by hand:
   -DHTTP_YYJSON and yyjson/yyjson.c, from deploy/fetch_deps.sh). */
struct yyjson_doc;
struct yyjson_doc* http_json_body(http_ctx* x);
```

### `http_redirect`, `http_accepts`

```c
void        http_redirect(http_ctx* x, int status, const char* location);   /* 301/302/303/307/308 */
/* Does the Accept header allow this media type ("application/json")? Wildcards
   and q-values count (q=0 refuses); no Accept header allows anything. */
bool        http_accepts(const http_ctx* x, const char* type);
```

### `http_multipart_options`, `http_multipart`, `http_multipart_begin`, `http_multipart_ready`, `http_multipart_next`, `http_multipart_name`, `http_multipart_filename`, `http_multipart_content_type`, `http_multipart_header`, `http_multipart_error`, `http_multipart_status`, `http_multipart_field`

```c
/* multipart/form-data uploads (RFC 7578), read as a stream in a streaming
   handler: each part's headers, then its data in pieces, so a large upload
   never sits in memory.
       struct upload_task { HTTP_TASK; http_multipart* m; http_str d; };
       ...
       t->m = http_multipart_begin(x, NULL);     // NULL: not multipart/form-data
       if (!t->m) { http_respond(x, 400, ...); cco_return; }
       for (;;) {
           cco_await(http_multipart_ready(x, t->m));
           int ev = http_multipart_next(t->m, &t->d);
           if (ev == HTTP_MP_PART) ...          // a new part: http_multipart_name() etc.
           else if (ev == HTTP_MP_DATA) ...     // t->d: the next piece of its data
           else break;                          // HTTP_MP_END, or HTTP_MP_ERROR
       }
   A piece, and the part's name, filename and headers, are valid until the
   next http_multipart_ready(). The filename is as the client sent it: never
   use it as a path (make your own name). Quoted names and filenames are
   returned as sent, backslashes included (browsers send a '"' as %22, and
   older ones sent whole Windows paths). On HTTP_MP_ERROR, answer
   http_multipart_status() (400 or 413). The parser is freed with the
   request. Nested multipart parts are refused. */
typedef struct {
    int max_parts;             /* 0: 100 */
    size_t max_header_size;    /* one part's headers; 0: 8 KB (at most 64 KB) */
    uint64_t max_body;         /* the whole body; 0: 64 MiB (UINT64_MAX: no limit) */
} http_multipart_options;
typedef struct http_multipart http_multipart;
enum { HTTP_MP_PART, HTTP_MP_DATA, HTTP_MP_END, HTTP_MP_ERROR };
http_multipart* http_multipart_begin(http_ctx* x, const http_multipart_options* o);
bool        http_multipart_ready(http_ctx* x, http_multipart* m);           /* await */
int         http_multipart_next(http_multipart* m, http_str* data);
http_str    http_multipart_name(const http_multipart* m);          /* the form field's name */
http_str    http_multipart_filename(const http_multipart* m);      /* {NULL, 0}: not a file */
http_str    http_multipart_content_type(const http_multipart* m);  /* {NULL, 0}: none given */
http_str    http_multipart_header(const http_multipart* m, const char* name);   /* any case */
const char* http_multipart_error(const http_multipart* m);         /* after HTTP_MP_ERROR */
int         http_multipart_status(const http_multipart* m);        /* ... 400 or 413 */
/* Buffered handlers: the first field with this name of a multipart/form-data
   body, whole (decoded nowhere: as sent), NUL-terminated; false if missing,
   if it doesn't fit, or if the body isn't valid multipart/form-data. */
bool        http_multipart_field(const http_ctx* x, const char* name, char* buf, size_t cap);
```

### `http_header_int`, `http_list_next`, `http_header_q`

```c
/* Typed headers. http_header_int: the first such header, a whole decimal
   integer (no spaces, no sign but "-"), else false. */
bool        http_header_int(const http_ctx* x, const char* name, long long* out);
/* Comma-separated lists ("gzip;q=0.8, br, *;q=0"): each item without its
   parameters, and its q-value in thousandths (1000 if it has none; 0 if it
   is malformed, which refuses). Quoted strings may hold commas.
       size_t it = 0; http_str item; int q;
       while (http_list_next(http_header_get(x, "accept-encoding"), &it, &item, &q)) ... */
bool        http_list_next(http_str value, size_t* it, http_str* item, int* q);
/* The q-value (0-1000) a list header gives a token, over all its lines, case
   ignored: the token's own, else that of "*", else 0 (not acceptable); -1 if
   the request has no such header. http_header_q(x, "accept-encoding", "br") */
int         http_header_q(const http_ctx* x, const char* name, const char* token);
```
