# Logging and metrics

The error log from handlers, metrics in Prometheus format.

Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run
`python3 docs/gen_api.py`. [All pages](README.md).

### `http_log`, `http_log_reopen`, `http_metrics_write`

```c
/* Logging, metrics. http_log writes to the error log, rate-limited (the same
   format string at most 10 times a second per reactor), with the request
   ID. Reactor threads only (handlers, hooks). */
void        http_log(http_ctx* x, int level, const char* fmt, ...) HTTP_PRINTF(3, 4);
int         http_log_reopen(void);              /* reopen log files (after rotation; SIGHUP does it) */
/* The metrics in Prometheus text format, for exposing them yourself (the
   admin listener serves them at /metrics). Writes at most cap bytes and
   returns the full length, like snprintf. Any thread. */
size_t      http_metrics_write(char* buf, size_t cap);
```
