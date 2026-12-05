/*
 * src/pool.c - the worker pool: blocking jobs handed off by handlers (http_offload).
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
/* ======================================================================== */
/* Worker pool for blocking jobs                                            */
/* ======================================================================== */
/*
 * A handler that must make a blocking call (a database client library, file
 * I/O, a long computation) hands it to a pool of plain threads and awaits
 * the result, so its reactor keeps serving every other connection.
 *
 *   - One global FIFO queue (mutex + condition variable) feeds the workers,
 *     started with the server (--blocking-threads, default 16; 0 runs jobs
 *     inline on the reactor instead).
 *   - A finished job goes back to the reactor that submitted it, through that
 *     reactor's done queue (with a wake-up when the queue was empty). The
 *     reactor marks the handler's http_job done and resumes the connection.
 *   - A connection doesn't migrate while it waits for jobs, so the reactor
 *     that submitted a job is still its owner when the job comes back.
 *   - A handler that ends with jobs still running (client gone, shutdown)
 *     abandons them: they still run to completion, and the handler's task
 *     struct (which their arguments usually point into) is freed after the
 *     last of them, by whichever reactor receives it.
 *   - Internal jobs can use the same path with a completion hook (on_done);
 *     those marked cancellable are skipped if they haven't started yet when
 *     they're abandoned.
 */

static void resume_timed(struct conn* c);          /* src/reactor.c */

enum { JOB_QUEUED, JOB_RUNNING, JOB_CANCELLED };
enum { HJ_IDLE, HJ_RUNNING, HJ_DONE };             /* http_job.state */

/* Memory that abandoned jobs keep alive (a handler's task struct), freed
   once the last of them has finished. Only reactor threads touch it, and
   only the one that receives the jobs (or main, after the reactors stopped). */
struct job_keep {
    int refs;
    void* ptr;
    void (*free_fn)(void*);
};

struct job {
    http_job_fn fn;
    void* arg;
    _Atomic int state;         /* JOB_QUEUED -> JOB_RUNNING (worker), or -> JOB_CANCELLED */
    int64_t queued_ns, started_ns;  /* for the queue-wait histogram (started_ns: worker writes,
                                       the reactor reads after the hand-back) */
    bool cancellable;          /* internal job without side effects: skip if abandoned early */
    struct reactor* r;         /* reactor it reports back to */
    /* reactor thread only: */
    struct conn* c;            /* connection waiting for it; NULL if detached or abandoned */
    http_job* user;            /* the handler's handle, marked done on completion */
    void (*on_done)(struct job*);   /* internal completion hook (connection still waiting) */
    struct job_keep* keep;     /* abandoned: memory to release once it's done */
    struct job* next;          /* pool queue, then the reactor's done queue */
    struct job* cnext;         /* c->jobs */
};

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    struct job *head, *tail;
    int queued;
    bool stopping;
    int nthreads;
    pthread_t* threads;
    _Atomic int busy;          /* workers running a job (for /stats) */
    _Atomic int queued_now;    /* `queued`, readable without the lock (metrics) */
    int warn_at;               /* log when the queue reaches this many jobs (then twice as many) */
} g_pool = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static void job_keep_release(struct job_keep* k) {
    if (k && --k->refs == 0) {
        k->free_fn(k->ptr);
        free(k);
    }
}

/* Hand a finished (or cancelled) job back to its reactor. The wake-up is sent
   under the lock, so a reactor that has closed its queue (and may be gone)
   is never signalled. */
static void job_deliver(struct job* j) {
    struct reactor* r = j->r;
    j->next = NULL;
    pthread_mutex_lock(&r->jq_lock);
    bool was_empty = !r->jq_head;
    if (r->jq_tail) r->jq_tail->next = j;
    else r->jq_head = j;
    r->jq_tail = j;
    if (was_empty && !r->jq_closed) reactor_notify(r, NOTE_JOB);
    pthread_mutex_unlock(&r->jq_lock);
}

static void* pool_worker(void* arg) {
    (void)arg;
    pthread_mutex_lock(&g_pool.mu);
    for (;;) {
        while (!g_pool.head && !g_pool.stopping) pthread_cond_wait(&g_pool.cv, &g_pool.mu);
        if (g_pool.stopping) break;             /* jobs not started yet are dropped */
        struct job* j = g_pool.head;
        g_pool.head = j->next;
        if (!g_pool.head) g_pool.tail = NULL;
        g_pool.queued--;
        atomic_store_explicit(&g_pool.queued_now, g_pool.queued, memory_order_relaxed);
        pthread_mutex_unlock(&g_pool.mu);

        int expect = JOB_QUEUED;
        if (atomic_compare_exchange_strong(&j->state, &expect, JOB_RUNNING)) {
            j->started_ns = now_ns();
            atomic_fetch_add_explicit(&g_pool.busy, 1, memory_order_relaxed);
            j->fn(j->arg);
            atomic_fetch_sub_explicit(&g_pool.busy, 1, memory_order_relaxed);
        }
        job_deliver(j);
        pthread_mutex_lock(&g_pool.mu);
    }
    pthread_mutex_unlock(&g_pool.mu);
    return NULL;
}

/* Start the workers (from main, before the reactors: they inherit its
   signal mask and no CPU pinning). Returns how many started. */
static int pool_start(int n) {
    if (n <= 0) return 0;
    g_pool.threads = calloc((size_t)n, sizeof *g_pool.threads);
    if (!g_pool.threads) return 0;
    for (int i = 0; i < n; ++i) {
        if (pthread_create(&g_pool.threads[i], NULL, pool_worker, NULL) != 0) break;
        g_pool.nthreads++;
    }
    return g_pool.nthreads;
}

/* Queue a job. False if there are no workers (the caller runs it inline). */
static bool pool_submit(struct job* j) {
    pthread_mutex_lock(&g_pool.mu);
    bool ok = g_pool.nthreads > 0 && !g_pool.stopping;
    if (ok) {
        j->next = NULL;
        if (g_pool.tail) g_pool.tail->next = j;
        else g_pool.head = j;
        g_pool.tail = j;
        g_pool.queued++;
        atomic_store_explicit(&g_pool.queued_now, g_pool.queued, memory_order_relaxed);
        j->queued_ns = now_ns();
        pthread_cond_signal(&g_pool.cv);
    }
    int queued = g_pool.queued, warn = 0;
    if (!g_pool.warn_at) g_pool.warn_at = 64;
    if (queued >= g_pool.warn_at) { warn = g_pool.warn_at; g_pool.warn_at *= 2; }
    else if (queued < g_pool.warn_at / 4 && g_pool.warn_at > 64) g_pool.warn_at /= 2;
    pthread_mutex_unlock(&g_pool.mu);
    if (warn)
        log_event(j->r, HTTP_LOG_WARN, "pool-queue", "blocking-job queue reached %d jobs: all %d workers are "
                  "busy (--blocking-threads)", warn, g_pool.nthreads);
    return ok;
}

/* Release a job that came back to a reactor that is gone, or never ran. */
static void job_discard(struct job* j) {
    job_keep_release(j->keep);
    free(j);
}

/* Stop the workers once the reactors have stopped (every job is detached or
   abandoned by then): running jobs finish, queued ones are dropped. */
static void pool_stop(void) {
    pthread_mutex_lock(&g_pool.mu);
    g_pool.stopping = true;
    pthread_cond_broadcast(&g_pool.cv);
    pthread_mutex_unlock(&g_pool.mu);
    for (int i = 0; i < g_pool.nthreads; ++i) pthread_join(g_pool.threads[i], NULL);
    free(g_pool.threads);
    g_pool.threads = NULL;
    g_pool.nthreads = 0;
    while (g_pool.head) {
        struct job* j = g_pool.head;
        g_pool.head = j->next;
        job_discard(j);
    }
    g_pool.tail = NULL;
    g_pool.queued = 0;
}

/* A new job for connection c (reactor thread). With attach, the connection
   waits for it: it's on c->jobs and its completion resumes c. */
static struct job* job_new(struct conn* c, http_job_fn fn, void* arg, bool attach) {
    struct job* j = calloc(1, sizeof *j);
    if (!j) return NULL;
    j->fn = fn;
    j->arg = arg;
    atomic_init(&j->state, JOB_QUEUED);
    j->r = c->r;
    if (attach) {
        j->c = c;
        j->cnext = c->jobs;
        c->jobs = j;
    }
    return j;
}

static void job_unlink(struct conn* c, struct job* j) {
    for (struct job** pp = &c->jobs; *pp; pp = &(*pp)->cnext)
        if (*pp == j) { *pp = j->cnext; break; }
    j->cnext = NULL;
}

/* Stop waiting for one job: it still runs (unless it's cancellable and
   hasn't started), and `keep` is released when it comes back. */
static void job_abandon(struct job* j, struct job_keep* k) {
    j->c = NULL;
    j->user = NULL;
    j->on_done = NULL;
    j->keep = k;
    int expect = JOB_QUEUED;
    if (j->cancellable) atomic_compare_exchange_strong(&j->state, &expect, JOB_CANCELLED);
}

/* The handler is ending: abandon all its jobs. Returns true if they now own
   the task struct (freed after the last of them), false if there were none
   and the caller frees it. */
static bool jobs_abandon(struct conn* c, void* task) {
    int n = 0;
    for (struct job* j = c->jobs; j; j = j->cnext) ++n;
    if (!n) return false;
    struct job_keep* k = malloc(sizeof *k);
    if (k) *k = (struct job_keep){n, task, free};
    /* (without memory for k, the task is leaked rather than freed under the jobs) */
    while (c->jobs) {
        struct job* j = c->jobs;
        c->jobs = j->cnext;
        j->cnext = NULL;
        job_abandon(j, k);
    }
    return true;
}

/* Jobs that came back: complete them and resume whoever waits for them. */
static void jobs_drain(struct reactor* r) {
#ifndef _WIN32
    notify_drain(r->jobfd);
#endif
    pthread_mutex_lock(&r->jq_lock);
    struct job* list = r->jq_head;
    r->jq_head = r->jq_tail = NULL;
    pthread_mutex_unlock(&r->jq_lock);
    while (list) {
        struct job* j = list;
        list = j->next;
        struct conn* c = j->c;
        if (j->started_ns) {                    /* it ran on a worker: how long it queued */
            MADD(r->jobs_finished, 1);
            MADD(r->job_wait_hist[hist_bucket((j->started_ns - j->queued_ns) / 1000)], 1);
        }
        if (!c) { job_discard(j); continue; }   /* detached or abandoned */
        job_unlink(c, j);
        if (j->user) j->user->state = HJ_DONE;
        if (j->on_done) j->on_done(j);
        free(j);
        if (!c->dead && c->r == r) {
            c->woken = true;
            resume_timed(c);
        }
    }
}

/* Main, after the reactors and the pool have stopped: what's left in a done queue. */
static void jobs_discard_all(struct reactor* r) {
    while (r->jq_head) {
        struct job* j = r->jq_head;
        r->jq_head = j->next;
        job_discard(j);
    }
    r->jq_tail = NULL;
}

/* ---- Handler API ---- */

void http_offload(http_ctx* x, http_job* hj, http_job_fn fn, void* arg) {
    struct conn* c = x->c;
    bool attach = hj && c->task;                /* only a handler coroutine can wait */
    struct job* j = job_new(c, fn, arg, attach);
    if (j && attach) {
        j->user = hj;
        hj->state = HJ_RUNNING;
    }
    atomic_fetch_add_explicit(&g_jobs_submitted, 1, memory_order_relaxed);
    if (j && pool_submit(j)) return;
    /* No workers (--blocking-threads=0) or no memory: run it here. */
    if (j) {
        if (attach) job_unlink(c, j);
        free(j);
    }
    fn(arg);
    if (hj) hj->state = HJ_DONE;
}

/* The handler frees the memory holding hj while its job may still be
   running or waiting in the done queue: don't mark it done later. */
static void job_forget_user(struct conn* c, http_job* hj) {
    if (hj->state != HJ_RUNNING) return;
    for (struct job* j = c->jobs; j; j = j->cnext)
        if (j->user == hj) j->user = NULL;
    hj->state = HJ_DONE;
}

bool http_job_done(http_ctx* x, const http_job* j) {
    (void)x;
    return j->state != HJ_RUNNING;
}
