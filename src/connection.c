/*
 * src/connection.c - the connection coroutine: one request after another on a connection.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
/* ======================================================================== */
/* Connection coroutine                                                     */
/* ======================================================================== */

/* After waking from a wait in a handler phase: did the peer go away?
   EPOLLRDHUP is reported once, then dropped from the interest set. */
static bool peer_gone(struct conn* c, bool request_complete) {
    if (c->ready & (EPOLLERR | EPOLLHUP)) return true;
    if (c->ready & EPOLLRDHUP) {
        c->rdhup = true;
        return request_complete;    /* nothing more should come: the client left */
    }
    return false;
}

/* Resume a handler task. With -DHTTP_DEBUG, 16 KB of stack below this point
   are filled with 0xA5 bytes, and the handler's frame is placed inside them,
   at a different depth on each resume: a local read after a cco_await holds
   0xA5A5A5A5 (or is a pointer that crashes) instead of the value it had
   before, which otherwise often still happens to be there and hides the bug.
   Locals kept in registers aren't covered: -O0 catches the most. */
#ifdef HTTP_DEBUG
__attribute__((noinline)) static void stack_poison(void) {
    volatile unsigned char area[16 * 1024];
    for (size_t i = 0; i < sizeof area; ++i) area[i] = 0xA5;
}
__attribute__((noinline)) static int task_resume_debug(struct conn* c) {
    static unsigned turn;
    stack_poison();
    volatile char* gap = __builtin_alloca(256 + 64 * (turn++ % 8));   /* (after: deeper) */
    gap[0] = 0;
    int r = c->task_fn(c->task);
    (void)gap[0];                               /* (no tail call: the gap stays) */
    return r;
}
#define task_resume(c) task_resume_debug(c)
#else
#define task_resume(c) ((c)->task_fn((c)->task))
#endif

/* Should the WebSocket loop read frames? Only while the message slot is free. */
static bool ws_reading(const http_ctx* x) {
    return !x->ws_msg_ready && !x->ws_msg_held && !x->ws_close_received && !x->ws_failed;
}

/* Read more request body: fill(), counting what arrives for body_min_rate. */
static int fill_body(struct conn* c) {
    int n = fill(c);
    if (n > 0) c->x->body_rx += (uint64_t)n;
    return n;
}

/* Start a handler's (or a waiting hook's) task. */
static bool task_start(struct conn* c, http_stream_fn fn, size_t size) {
    c->task = calloc(1, size);
    if (!c->task) return false;
    c->task->x = c->x;
    c->task_fn = fn;
    return true;
}

/* Stop a handler that hasn't finished (runs its cco_finalize) and free it. */
static void task_end(struct conn* c) {
    if (!c->task) return;
    if (!cco_is_done(c->task)) {
        cco_stop(c->task);
        task_resume(c);
    }
    /* Jobs still running may point into the task struct: they free it
       after the last of them finishes. */
    if (!jobs_abandon(c, c->task)) free(c->task);
    c->task = NULL;
    ps_release(c);              /* subscriptions end with the handler */
}

/* The route's timeout_ms (or its innermost group's): the response must start
   by x->until. Only worked out when a hook or handler first waits, so that
   requests that don't pay nothing for it. */
static int64_t route_until(http_ctx* x) {
    if (!x->until_known) {
        x->until_known = true;
        int ms = !g_route_timeouts ? 0 : x->route ? x->route->timeout_ms : 0;
        for (int i = x->nchain - 1; g_route_timeouts && !ms && i >= 0; --i) ms = x->chain[i]->timeout_ms;
        x->until = ms > 0 ? x->head_at + ms : 0;
    }
    return x->until;
}
/* Has it passed without a response? Then 503 (the caller stops the task). */
static bool route_timed_out(http_ctx* x) {
    if (x->head_sent || !route_until(x) || x->c->r->now < x->until) return false;
    x->route_timeout = true;
    LIMSTAT(x->c->r, LIM_ROUTE_TIMEOUT);
    return true;
}
/* About to wait: wake up when it passes. */
static void route_timer_arm(http_ctx* x) {
    if (!x->head_sent && route_until(x)) timer_arm(x->c, x->until);
}

/* The `before` hooks, when some of them wait (before_async): runs them from
   x->hook_i on, a waiting one like a streaming handler, without the body (not
   read yet: no 100 Continue before they agree). HS_WAIT: wait for an event
   (interest set), then call again; HS_DONE: x->hook_done, x->hook_fail or
   neither (go on); HS_CLOSE: close the connection. Kept out of conn_run,
   whose every request pays for its size. */
enum { HS_DONE, HS_WAIT, HS_CLOSE };
__attribute__((noinline)) static int hooks_step(struct conn* c) {
    http_ctx* x = c->x;
    for (; x->hook_i < x->nhooks; ++x->hook_i) {
        const http_hooks* h = x->hooks[x->hook_i];
        if (!c->task) {                         /* this hook set's turn */
            if (hook_before(x, h) == HTTP_DONE) { x->hook_done = true; return HS_DONE; }
            if (!h->before_async) continue;
            if (!task_start(c, h->before_async, h->before_task_size)) {
                log_event(c->r, HTTP_LOG_ERROR, "oom-task", "out of memory for a hook's task: 500");
                x->hook_fail = 500;
                return HS_DONE;
            }
        }
        for (;;) {
            x->want_body = x->want_write = false;
            x->hook_arg = h->arg;
            int done = task_resume(c) == cco_DONE;
            x->hook_arg = NULL;
            if (done) break;
            if (x->want_body) {
                log_event(c->r, HTTP_LOG_ERROR, "hook-body", "a before_async hook tried to read "
                          "the request body (not read before the handler): 500");
                x->hook_fail = 500;
                break;
            }
            int fr = flush(c);
            if (fr < 0) return HS_CLOSE;
            if (route_timed_out(x)) { x->hook_fail = 503; break; }
            if (fr == 1 && c->heap_idx < 0 && !ps_listening(c) && !c->jobs && !x->until)
                return HS_CLOSE;                /* waits on nothing */
            route_timer_arm(x);
            set_interest(c, (fr ? 0 : EPOLLOUT) | (c->rdhup ? 0 : EPOLLRDHUP));
            return HS_WAIT;
        }
        x->hook_arg = h->arg;                   /* (its finalize, if stopped) */
        task_end(c);
        x->hook_arg = NULL;
        if (x->hook_fail) return HS_DONE;
        if (x->head_sent) {                     /* it answered */
            if (!x->ended) http_end(x);
            x->hook_done = true;
            return HS_DONE;
        }
    }
    return HS_DONE;
}

/* One loop iteration per request:
     1. read the request head (header timeout applies)
     2. route it
     3. run the handler: buffered (read body, call once), streaming (resume
        the handler coroutine, doing I/O on its behalf in between), or
        WebSocket (upgrade, then the same for frames)
     4. flush the response
     5. drain any unread request body so the connection can be reused
     6. keep-alive: next request; otherwise close
   It refers to its reactor only through c->r, so it keeps working unchanged
   after being migrated to another thread. */
static int conn_run(struct conn* c) {
    http_ctx* x = c->x;                         /* re-read on every resume */
    cco_async (c) {
        /* ---- 0. PROXY protocol header, if configured: only trusted peers,
               and it must arrive within the header timeout ---- */
        if (g_cfg.proxy_protocol) {
            if (!ip_trusted(&c->peer)) cco_return;
            set_phase_head(c, true);
            for (;;) {
                int pr = proxy_header_parse(c);
                if (pr > 0) break;
                if (pr < 0 || c->eof) cco_return;
                cco_await(c->ready || c->timed_out);
                if (c->timed_out) cco_return;
                c->ready = 0;
                if (fill(c) < 0) c->eof = true;
            }
            /* Now we know the client: count it against max_connections_per_ip
               (a trusted address, e.g. a health check, isn't counted). */
            if (!ip_trusted(&c->client)) {
                int idx = ipt_conn_acquire(c->r, &c->client);
                if (idx == IPT_REFUSED) { c->reset = true; cco_return; }
                c->ipt = idx;
            }
        }

        for (;;) {
            /* ---- 1. Request head: must arrive within the header timeout
                   (between requests, idle time counts against keepalive) ---- */
            set_interest(c, EPOLLIN);
            set_phase_head(c, true);
            while (!(x && x->head_done)) {
                if (c->in_off < c->in_len) {
                    if (!x && !(x = c->x = ctx_acquire(c))) {
                        log_event(c->r, HTTP_LOG_ERROR, "oom-ctx", "out of memory for a request context: connection closed");
                        cco_return;
                    }
                    if (feed(c) < 0) break;             /* malformed: x->err set */
                    continue;
                }
                if (c->eof) cco_return;
                cco_await(c->ready || c->timed_out);
                if (c->timed_out) cco_return;
                c->ready = 0;
                if (fill(c) < 0) c->eof = true;
            }
            atomic_fetch_add_explicit(&c->r->requests, 1, memory_order_relaxed);
            set_phase_head(c, false);           /* from now on: idle timeout */
            MADD(c->r->head_hist[hist_bucket((c->r->now_ns - x->start_ns) / 1000)], 1);
            x->head_at = c->r->now;
            if (g_cfg.max_requests_per_connection && ++c->nreq >= g_cfg.max_requests_per_connection) {
                x->close = true;                /* the last one: Connection: close */
                LIMSTAT(c->r, LIM_MAX_REQUESTS);
            }

            /* ---- 2. Route (rate limits: server-wide first, so 404s count too),
                   then the `before` hooks: they may answer instead of the
                   handler, before the body is read (no 100 Continue until
                   they all agree). ---- */
            hooks_begin(x);
            if (!x->err && g_cfg.rate_limit) rate_limit_server(x);
            if (!x->err) dispatch(x);
            if (!x->err && x->route && x->route->rate_limit) rate_limit_check(x, x->route);
            hooks_route(x);
            if (x->nhooks && (!x->err || (x->err == 405 && x->preflight))) {
                if (!x->hooks_wait) {                   /* none waits: just call them */
                    for (int i = 0; i < x->nhooks; ++i)
                        if (hook_before(x, x->hooks[i]) == HTTP_DONE) { x->hook_done = true; break; }
                } else {
                    for (;;) {                          /* (hooks_step keeps its place in x) */
                        int hs = hooks_step(c);
                        if (hs == HS_CLOSE) cco_return;
                        if (hs == HS_DONE) break;
                        cco_await(c->ready || c->timed_out || c->woken);
                        if (c->timed_out) cco_return;
                        /* (a request without a body is all here: the client
                           closing now has left) */
                        if (peer_gone(c, x->msg_done || (!x->chunked && x->content_length <= 0))) cco_return;
                        c->ready = 0;
                        c->woken = false;
                    }
                }
                if (x->hook_fail) {
                    x->err = x->hook_fail;
                } else if (x->hook_done) {
                    x->err = 0;
                    x->body_mode = BODY_DISCARD;
                    if (!x->head_sent) { x->err = 500; x->close = true; }   /* it said done but didn't respond */
                }
            }
            if (!x->err && !x->hook_done) send_continue(x);

            /* ---- 3. Handle ---- */
            if (x->err) {
                respond_error(x);
            } else if (x->hook_done) {
                /* answered by a hook */
            } else if (x->body_mode == BODY_BUFFER) {
                /* Read the whole body (bounded by body_limit), then call once. */
                while (!x->msg_done && !x->err) {
                    if (c->in_off < c->in_len || c->paused) { feed(c); continue; }
                    if (c->eof) cco_return;
                    int fr = flush(c);                  /* e.g. a queued 100 Continue */
                    if (fr < 0) cco_return;
                    set_interest(c, fr ? EPOLLIN : EPOLLIN | EPOLLOUT);
                    x->wait_from = c->r->now;
                    cco_await(c->ready || c->timed_out);
                    if (c->timed_out) cco_return;
                    x->body_wait_ms += c->r->now - x->wait_from;
                    c->ready = 0;
                    int n = fill_body(c);
                    if (n < 0) c->eof = true;
                    else if (n > 0) {
                        touch(c);
                        if ((x->err = body_too_slow(x))) x->close = true;
                    }
                }
                if (x->err) {
                    respond_error(x);
                } else {
                    x->route->handle(x);
                    if (!x->head_sent) { x->err = 500; respond_error(x); }
                }
            } else if (x->route->stream) {
                /* Streaming: resume the handler; whenever it waits, do the I/O
                   it's waiting for (parse more body, or flush output). Timers
                   wake it through c->woken. */
                if (!task_start(c, x->route->stream, x->route->task_size)) {
                    log_event(c->r, HTTP_LOG_ERROR, "oom-task", "out of memory for a handler's task: 500");
                    x->err = 500;
                    respond_error(x);
                    goto flush_response;
                }
                for (;;) {
                    x->want_body = x->want_write = false;
                    if (task_resume(c) == cco_DONE) break;
                    if (x->sse_keepalive_due) {         /* idle SSE stream: send a comment */
                        x->sse_keepalive_due = false;   /* (only between fully sent events) */
                        if (x->out_off == x->out_len && x->ext_off == x->ext_len)
                            http_send(x, ": keepalive\n\n", 13);
                    }
                    c->progress = false;
                    /* Flush, unless the handler only waits for body bytes that
                       are already here: parse them first, so that what it sends
                       next joins this output in one write (an echo of a 64 KB
                       body took 6 writes, now 2 or 3). */
                    bool more_input = x->want_body && !x->want_write && x->chunk.len == 0 && !x->msg_done
                                      && (c->in_off < c->in_len || c->paused);
                    int fr = more_input ? 1 : flush(c);
                    if (fr < 0) cco_return;
                    if (x->want_body && x->chunk.len == 0 && !x->msg_done) {
                        if (c->in_off < c->in_len || c->paused) {
                            int before = c->in_len - c->in_off;
                            if (feed(c) < 0) break;     /* malformed body: x->err set */
                            /* progress only if input was consumed or something
                               changed; a no-op parse must fall through to recv */
                            if (c->in_len - c->in_off != before || x->chunk.len || x->msg_done
                                || (!c->eof && fill_body(c) != 0))
                                c->progress = true;
                        } else if (c->eof) {
                            cco_return;                 /* body truncated by the client */
                        } else {
                            int n = fill_body(c);
                            if (n != 0) c->progress = true;
                            if (n < 0) c->eof = true;
                        }
                        if (c->progress && (x->err = body_too_slow(x))) {
                            x->close = true;            /* 408, or cut off if already answering */
                            break;
                        }
                    }
                    if (route_timed_out(x)) { x->err = 503; break; }
                    if (c->progress) { touch(c); continue; }
                    if (more_input && (fr = flush(c)) < 0) cco_return;   /* about to wait: send first */
                    if (!x->want_body && fr == 1 && c->heap_idx < 0 && !ps_listening(c) && !c->jobs)
                        cco_return;                     /* waits on nothing */
                    route_timer_arm(x);
                    set_interest(c, (x->want_body ? EPOLLIN : 0) | (fr ? 0 : EPOLLOUT)
                                    | (c->rdhup ? 0 : EPOLLRDHUP));
                    x->wait_from = c->r->now;
                    if (x->sse && fr == 1) out_stream_shrink(x);
                    cco_await(c->ready || c->timed_out || c->woken);
                    if (c->timed_out) cco_return;
                    if (x->want_body) x->body_wait_ms += c->r->now - x->wait_from;
                    if (peer_gone(c, x->msg_done)) cco_return;
                    c->ready = 0;
                    c->woken = false;
                }
                task_end(c);
                if (x->err) respond_error(x);
                else if (!x->head_sent) { x->err = 500; respond_error(x); }
                else if (!x->ended) http_end(x);
            } else {
                /* WebSocket: upgrade, then run the handler, reading frames
                   whenever the message slot is free (that's the backpressure),
                   answering pings and running the close handshake. */
                int st = ws_handshake(x);
                if (st) { x->err = st; x->close = true; respond_error(x); goto flush_response; }
                if (!task_start(c, x->route->websocket, x->route->task_size)) {
                    log_event(c->r, HTTP_LOG_ERROR, "oom-task", "out of memory for a handler's task: 500");
                    cco_return;
                }
                for (;;) {
                    x->want_ws = x->want_write = false;
                    if (task_resume(c) == cco_DONE) break;
                    if (x->ws_failed || (x->ws_close_received && x->ws_close_sent)) break;
                    c->progress = false;
                    ws_queue_control(x);
                    int fr = flush(c);
                    if (fr < 0) cco_return;
                    if (ws_reading(x)) {
                        int before = c->in_len - c->in_off;
                        ws_parse(c);
                        if (c->in_len - c->in_off != before || x->ws_msg_ready || ws_closed(x)) {
                            c->progress = true;
                        } else if (c->eof) {
                            x->ws_failed = true;        /* dropped without a close frame */
                            x->ws_close_code = 1006;
                            c->progress = true;
                        } else {
                            int n = fill(c);
                            if (n != 0) c->progress = true;
                            if (n < 0) c->eof = true;
                        }
                    }
                    if (c->progress) { touch(c); continue; }
                    if (!ws_reading(x) && fr == 1 && c->heap_idx < 0 && !ps_listening(c) && !c->jobs
                        && !x->ws_pong_pending && !x->ws_close_pending) cco_return;  /* waits on nothing */
                    set_interest(c, (ws_reading(x) ? EPOLLIN : 0) | (fr ? 0 : EPOLLOUT)
                                    | (c->rdhup || ws_reading(x) ? 0 : EPOLLRDHUP));
                    if (fr == 1) out_stream_shrink(x);
                    cco_await(c->ready || c->timed_out || c->woken);
                    if (c->timed_out) cco_return;
                    /* locals don't survive the await, so re-derive from state */
                    if (peer_gone(c, true) && !ws_reading(x)) cco_return;
                    c->ready = 0;
                    c->woken = false;
                }
                task_end(c);
                /* Say goodbye (unless the peer vanished), then close the TCP connection. */
                if (!(c->eof && !x->ws_close_received)) ws_request_close(x, 1000, NULL, 0);
                for (;;) {
                    ws_queue_control(x);
                    int fr = flush(c);
                    if (fr < 0) cco_return;
                    if (fr == 1 && !x->ws_close_pending && !x->ws_pong_pending) break;
                    set_interest(c, EPOLLOUT);
                    cco_await(c->ready || c->timed_out);
                    if (c->timed_out) cco_return;
                    c->ready = 0;
                }
                x->close = true;
            }

            /* ---- 4. Flush the response. Progress doesn't push the deadline
                   back here: when it expires, conn_still_wanted() checks how
                   fast the client actually reads (response_min_rate). ---- */
            flush_response:
            for (;;) {
                int fr = flush(c);
                if (fr < 0) cco_return;
                if (fr == 1) break;
                set_interest(c, EPOLLOUT);
                cco_await(c->ready || c->timed_out);
                if (c->timed_out) cco_return;
                c->ready = 0;
            }
            request_done(c, x, OUT_NORMAL);     /* metrics, access log, `after` hooks */
            if (x->until) {                     /* (its wake-up isn't wanted any more) */
                heap_remove(c->r, c);
                c->woken = false;
            }
            set_interest(c, EPOLLIN);

            /* ---- 5. Drain an unread body so the connection stays usable. If
                   we rejected an Expect: 100-continue request, the client never
                   sends it, so close instead. ---- */
            if (!x->msg_done && !x->close && !(x->expect_continue && !x->sent_continue)) {
                x->body_mode = BODY_DISCARD;
                x->chunk = (http_str){NULL, 0};
                while (!x->msg_done && !x->close) {
                    if (c->in_off < c->in_len || c->paused) { if (feed(c) < 0) break; continue; }
                    if (c->eof) cco_return;
                    cco_await(c->ready || c->timed_out);
                    if (c->timed_out) cco_return;
                    c->ready = 0;
                    int n = fill(c);
                    if (n < 0) c->eof = true;
                    else if (n > 0) touch(c);
                }
            }

            /* ---- 6. Keep-alive or close ---- */
            /* Input may still be arriving: an unread request body, or WebSocket
               frames when we closed first (e.g. 1009) and the peer hasn't sent
               its close frame yet. */
            c->linger = x->ws ? !x->ws_close_received : !x->msg_done;
            if (x->msg_done && x->keep_alive && !x->close) {
                ctx_release(c);
                x = NULL;
                c->served = true;       /* idle time now counts against --keepalive */
                continue;
            }
            ctx_release(c);
            x = NULL;

            /* Lingering close: if the client may still be sending (e.g. we
               answered 413 mid-upload), closing now would make the kernel
               reset the connection and the client might never read our
               response. Stop sending, discard input for up to linger_ms
               (bounded by LINGER_MAX bytes), then close. */
            if (c->linger && !c->eof) {
                if (c->mem) mem_shutdown(c);
                else shutdown(c->fd, SHUT_WR);
                timer_arm(c, c->r->now + g_cfg.linger_ms);
                set_interest(c, EPOLLIN);
                c->lingered = 0;
                for (;;) {
                    c->in_off = c->in_len;                  /* discard what's buffered */
                    if (!in_busy(c)) c->in_off = c->in_len = 0;
                    int n = fill(c);
                    if (n > 0) {
                        c->lingered += (size_t)n;
                        if (c->lingered > LINGER_MAX) break;
                        continue;
                    }
                    if (n < 0) break;
                    cco_await(c->ready || c->timed_out || c->woken);
                    if (c->timed_out || c->woken) break;
                    c->ready = 0;
                }
            }
            cco_return;
        }

        cco_finalize:                   /* runs on normal exit, cco_return, or cco_stop */
        task_end(c);                    /* interrupted mid-handler: let it clean up */
        if (c->x && !c->x->after_done) request_done(c, c->x, early_outcome(c));
        if (c->x && c->x->ws && !c->x->ws_close_sent && !c->eof && !out_busy(c)
            && c->x->out_off == c->x->out_len && c->x->ext_off == c->x->ext_len) {
            /* Shutdown or timeout: tell the peer we're going away (best effort;
               only when no frame is half-sent, or this would corrupt it). */
            static const uint8_t going_away[] = {0x88, 2, 1001 >> 8, 1001 & 0xFF};
            if (c->mem) mem_write(c, going_away, sizeof going_away);
            else if (sock_send(c->fd, going_away, sizeof going_away) < 0) { /* peer gone */ }
        }
        heap_remove(c->r, c);
        dlink_remove(&c->link);
        MADD(c->r->closed, 1);
        ipt_conn_release(c->ipt);
        c->ipt = IPT_UNTRACKED;
        if (c->mem) mem_closed(c);
        else {
            if (c->reset) sock_set_reset(c->fd);
            sock_close_polled(c->r->ep, c->fd);
        }
        if (!io_busy(c)) conn_free_buffers(c);  /* else once its operations complete */
        atomic_fetch_sub_explicit(&c->r->active, 1, memory_order_relaxed);
    }
    return cco_DONE;
}
