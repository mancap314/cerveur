# Static files

Serving a directory: `HTTP_STATIC`, its options, content types.

Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run
`python3 docs/gen_api.py`. [All pages](README.md).

### `http_static_options`, `http_static_serve`, `HTTP_STATIC_TASK_SIZE`, `HTTP_STATIC`

```c
/* Static files: a route serving the files under a directory.
       static const http_static_options assets = {.root = "./public", .index = true};
       static const http_route routes[] = {
           HTTP_STATIC("/assets/", &assets),       // GET and HEAD /assets/<path>
           ...
   GET and HEAD; the content type from the extension; ETag and Last-Modified,
   with 304 for If-None-Match / If-Modified-Since; one byte range (206, or
   416 if unsatisfiable; If-Range honoured); never a directory listing.
   Refused with 404: "." and ".." segments, hidden names (starting with "."),
   empty segments, backslashes, colons, control characters, Windows device
   names (CON, NUL, COM1, ...), 8.3 short names, names ending in "." or " "
   (on every platform, so a site behaves the same everywhere), and anything
   that isn't a regular file. Files are opened beneath the root: on Linux
   with openat2(RESOLVE_BENEATH) (5.6+; before that, symbolic links are
   refused altogether), on Windows by checking the opened file's final path.
   Opening and reading happen on the worker pool, never on the reactor. */
typedef struct {
    const char* root;              /* the directory served */
    const char* cache_control;     /* Cache-Control value; NULL: "no-cache" (revalidate:
                                      a 304 when unchanged); "" sends none */
    bool index;                    /* a directory serves its index.html (a path without
                                      the trailing "/" is redirected to it) */
    bool precompressed;            /* serve file.br or file.gz, made beforehand, next to
                                      file, when Accept-Encoding takes it (not for Range
                                      requests); responses say Vary: Accept-Encoding */
} http_static_options;
int         http_static_serve(void* task);
#define HTTP_STATIC_TASK_SIZE ((size_t)2048)
#define HTTP_STATIC(prefix, opts) \
    {"GET", prefix "*path", NULL, http_static_serve, NULL, HTTP_STATIC_TASK_SIZE, 0, 0, 0, NULL, \
     (void*)(opts), NULL, 0}
```

### `http_content_type`

```c
/* The content type for a file name's extension ("application/octet-stream"
   if unknown). */
const char* http_content_type(const char* name);
```
