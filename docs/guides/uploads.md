# File uploads

[All guides](README.md) · [API reference](../api/README.md) · [Production checklist](../PRODUCTION.md)

A streaming handler reads an HTML form's upload part by part, and each file in
pieces, so a large file never sits in memory (`POST /parts` in `src/demo.c`):

```c
struct upload_task { HTTP_TASK; http_multipart* m; http_str d; int ev; FILE* f; };
static int upload(void* p) {
    struct upload_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        t->m = http_multipart_begin(x, NULL);    /* NULL: default limits */
        if (!t->m) { http_respond(x, 400, "text/plain", "not a form upload\n", 18); cco_return; }
        for (;;) {
            cco_await(http_multipart_ready(x, t->m));
            t->ev = http_multipart_next(t->m, &t->d);
            if (t->ev == HTTP_MP_PART) {
                /* http_multipart_name(), _filename(), _content_type(), _header() */
            } else if (t->ev == HTTP_MP_DATA) {
                /* t->d: the next piece of the current part's data */
            } else {
                break;                           /* HTTP_MP_END or HTTP_MP_ERROR */
            }
        }
        if (t->ev == HTTP_MP_ERROR)
            http_respondf(x, http_multipart_status(t->m), "text/plain", "%s\n", http_multipart_error(t->m));
        else
            http_respond(x, 204, NULL, "", 0);
    }
    return cco_DONE;
}
```

- A piece of data, and a part's name, filename and headers, stay valid until
  the next `http_multipart_ready()`: copy what you keep. The parser itself
  is freed with the request.
- **Never use the filename as a path.** It is exactly what the client sent
  (`../../etc/passwd` included); make your own name and keep the client's
  for display.
- Limits, in `http_multipart_options` (pass `NULL` for the defaults): at most
  100 parts (`413` beyond), 8 KB of headers per part (`400`), and 64 MiB for
  the whole body (`413`). The route's `body_limit` doesn't apply to a
  streaming handler, so `max_body` is the one that counts.
- Refused with `400`: a body that ends before the closing boundary, a part
  without a `Content-Disposition: form-data` name, folded or malformed part
  headers, and a part that is itself multipart (deprecated by RFC 7578).
- If the client stops mid-upload, the handler is stopped like any other
  streaming handler (`cco_finalize` runs: close your file there).
- In a buffered handler, `http_multipart_field(x, "name", buf, sizeof buf)`
  copies one small field of a multipart body, NUL-terminated; it returns
  false if the field is missing or doesn't fit. For forms sent as
  `application/x-www-form-urlencoded`, use `http_form` as before.
