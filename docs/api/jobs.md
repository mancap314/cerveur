# Blocking work

Running blocking code (files, databases) on the worker pool and awaiting it.

Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run
`python3 docs/gen_api.py`. [All pages](README.md).

### `http_job_fn`, `http_job`, `http_offload`, `http_job_done`, `http_blocking`

```c
/* Blocking work on the worker pool (--blocking-threads, default 16), so a
   slow call (a database client, file I/O, a CPU-heavy computation) doesn't
   stall the reactor and every other connection on it. From a streaming or
   WebSocket handler:
       http_blocking(x, &t->job, lookup, t);     // runs lookup(t) on a worker, resumes here
   or start it and wait for it together with other events:
       http_offload(x, &t->job, lookup, t);
       cco_await(http_job_done(x, &t->job) || http_timer_done(x, &t->deadline));
   fn runs on another thread: it may use arg and ps_publish(), but no other
   function of this API. Keep what it uses in the task struct (or the heap).
   If the handler ends before the job does (the client left, shutdown), the
   job still runs to completion and the task struct is freed only after it;
   the handler's cco_finalize block runs right away, so it must not free what
   a running job uses. With j == NULL (or from a buffered handler) the job is
   detached: nothing waits for it and arg must outlive it. Jobs that have not
   started when the server shuts down are dropped. While a handler has jobs
   running, its connection stays on its reactor (no rebalancing). */
typedef void (*http_job_fn)(void* arg);
typedef struct { int state; } http_job;       /* zero-initialized: no job */
void http_offload(http_ctx* x, http_job* j, http_job_fn fn, void* arg);
bool http_job_done(http_ctx* x, const http_job* j);               /* await */
#define http_blocking(x, j, fn, arg) \
    do { http_offload(x, j, fn, arg); cco_await(http_job_done(x, j)); } while (0)
```
