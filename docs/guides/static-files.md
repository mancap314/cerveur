# Static files

[All guides](README.md) · [API reference](../api/README.md) · [Production checklist](../PRODUCTION.md)

```c
static const http_static_options assets = {
    .root = "./public",
    .cache_control = "public, max-age=3600",   /* NULL: "no-cache" (revalidate each time) */
    .index = true,                             /* a directory serves its index.html */
    .precompressed = true,                     /* app.js.br / app.js.gz next to app.js */
};
static const http_route routes[] = {
    HTTP_STATIC("/assets/", &assets),          /* GET and HEAD /assets/<path> */
    {0},
};
```

- `GET` and `HEAD`, with `Content-Length` and the content type from the
  extension (`http_content_type()`); `ETag` and `Last-Modified`, answering
  `If-None-Match` and `If-Modified-Since` with `304`; one byte range (`206`,
  `416` when it can't be satisfied, `If-Range` honoured; a request for
  several ranges gets the whole file). A directory serves its `index.html`
  if `.index` is set (`/docs` is redirected to `/docs/`), and is never
  listed.
- **Precompressed files** (`.precompressed`): when the client's
  `Accept-Encoding` takes it, `app.js` is answered with `app.js.br` or
  `app.js.gz` if that file exists next to it (Brotli first at equal q-values),
  with `Content-Encoding`, the variant's own `ETag` and length, and
  `Vary: Accept-Encoding` on every response of the route. Compress the files
  when you build the site (`brotli -k`, `gzip -k`); cerveur never compresses.
  A variant is only served when the original exists, and `Range` requests get
  the original.
- Files are opened and read on the worker pool (`--blocking-threads`), in
  pieces of up to 256 KB, never on a reactor. Most files are opened and
  read whole in one job.
- **What is refused (404):** `.` and `..`, hidden names (`.git`, `.env`),
  empty segments, backslashes, colons, control characters, Windows device
  names and 8.3 short names, names ending in a dot or a space; the same on
  every platform. Files are opened beneath the root (Linux: `openat2` with
  `RESOLVE_BENEATH`, so a symbolic link may point anywhere inside the root
  but not out of it; before Linux 5.6, symbolic links are refused; Windows:
  the opened file's final path must be inside the root's). Only regular
  files are served. See [docs/THREAT_MODEL.md](../THREAT_MODEL.md).
- With `--seccomp`, static files still work (`openat2` and `pread64` are
  allowed).
- For a body of known length from your own handler, `http_start_length(x,
  status, type, length)` sends `Content-Length` instead of chunked encoding;
  the sends that follow can't exceed it, and a body that ends short closes
  the connection.
