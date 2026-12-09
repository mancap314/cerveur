/*
 * src/demo.c - the demo application's routes (left out of library builds).
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
#ifndef SERVER_NO_MAIN                 /* the demo routes: left out of the library build */
/* ======================================================================== */
/* Demo application                                                         */
/* ======================================================================== */

/* Minimal JSON string escaping for echoing user input back. */
static void json_escape(http_str s, char* out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; i < s.len && j + 7 < cap; ++i) {
        unsigned char ch = (unsigned char)s.ptr[i];
        if (ch == '"' || ch == '\\') { out[j++] = '\\'; out[j++] = (char)ch; }
        else if (ch < 0x20) j += (size_t)snprintf(out + j, cap - j, "\\u%04x", ch);
        else out[j++] = (char)ch;
    }
    out[j] = '\0';
}

#define APP_FNV_OFFSET 0xcbf29ce484222325ULL
#define APP_FNV_PRIME  0x100000001b3ULL
static uint64_t fnv1a(uint64_t h, const char* p, size_t n) {
    for (size_t i = 0; i < n; ++i) h = (h ^ (unsigned char)p[i]) * APP_FNV_PRIME;
    return h;
}

/* GET / */
static void h_hello(http_ctx* x) {
    http_respond(x, 200, "text/plain", "Hello from STC coroutines!\n", 27);
}

/* GET /users/:id?verbose=1 - path parameter + query string -> JSON */
static void h_user(http_ctx* x) {
    char id[256], verbose[8] = "";
    json_escape(http_param(x, "id"), id, sizeof id);
    http_query(x, "verbose", verbose, sizeof verbose);
    http_str ua = http_header_get(x, "user-agent");
    char agent[256] = "";
    if (ua.ptr) json_escape(ua, agent, sizeof agent);
    if (strcmp(verbose, "1") == 0) {
        http_str m = http_method(x), p = http_path(x);
        char path[512];
        json_escape(p, path, sizeof path);
        http_respondf(x, 200, "application/json",
                      "{\"id\":\"%s\",\"method\":\"%.*s\",\"path\":\"%s\",\"user_agent\":\"%s\",\"reactor\":%d}\n",
                      id, (int)m.len, m.ptr, path, agent, x->c->r->id);
    }
else
        http_respondf(x, 200, "application/json", "{\"id\":\"%s\"}\n", id);
}

/* GET /static/<anything> - trailing wildcard parameter */
static void h_static(http_ctx* x) {
    http_str p = http_param(x, "path");
    http_respondf(x, 200, "text/plain", "you asked for static file '%.*s'\n", (int)p.len, p.ptr);
}

/* POST /upload - buffered body (limit 1 MiB): size and checksum */
static void h_upload(http_ctx* x) {
    http_str b = http_body(x);
    http_respondf(x, 200, "application/json", "{\"bytes\":%zu,\"fnv1a\":\"%016llx\"}\n",
                  b.len, (unsigned long long)fnv1a(APP_FNV_OFFSET, b.ptr, b.len));
}

/* POST /count - streaming consumer: same result as /upload, but for bodies of
   any size in constant memory. */
struct count_task { HTTP_TASK; uint64_t bytes, hash; };
static int s_count(void* p) {
    struct count_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        t->hash = APP_FNV_OFFSET;
        for (;;) {
            cco_await(http_body_ready(x));
            if (http_body_done(x)) break;
            http_str s = http_body_take(x);
            t->bytes += s.len;
            t->hash = fnv1a(t->hash, s.ptr, s.len);
        }
        http_respondf(x, 200, "application/json", "{\"bytes\":%llu,\"fnv1a\":\"%016llx\"}\n",
                      (unsigned long long)t->bytes, (unsigned long long)t->hash);
    }
    return cco_DONE;
}

/* POST /parts - multipart/form-data read as a stream: for each part its name,
   filename, size and checksum, in constant memory whatever the file sizes. */
struct parts_task { HTTP_TASK; http_multipart* m; http_json j; uint64_t bytes, hash; bool open; };
static void parts_close(struct parts_task* t) {
    if (!t->open) return;
    http_json_key(&t->j, "bytes"); http_json_int(&t->j, (long long)t->bytes);
    char h[17];
    snprintf(h, sizeof h, "%016llx", (unsigned long long)t->hash);
    http_json_key(&t->j, "fnv1a"); http_json_string(&t->j, h);
    http_json_end(&t->j);
    t->open = false;
}
static int s_parts(void* p) {
    struct parts_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        t->m = http_multipart_begin(x, NULL);
        if (!t->m) {
            static const char msg[] = "expected multipart/form-data with a boundary\n";
            http_respond(x, 400, "text/plain", msg, sizeof msg - 1);
            cco_return;
        }
        http_json_init(&t->j);
        http_json_array(&t->j);
        for (;;) {
            cco_await(http_multipart_ready(x, t->m));
            http_str d;
            int ev = http_multipart_next(t->m, &d);
            if (ev == HTTP_MP_PART) {
                parts_close(t);
                http_json_object(&t->j);
                http_str n = http_multipart_name(t->m), f = http_multipart_filename(t->m);
                http_json_key(&t->j, "name"); http_json_stringn(&t->j, n.ptr, n.len);
                http_json_key(&t->j, "filename");
                if (f.ptr) http_json_stringn(&t->j, f.ptr, f.len); else http_json_null(&t->j);
                t->bytes = 0, t->hash = APP_FNV_OFFSET, t->open = true;
            } else if (ev == HTTP_MP_DATA) {
                t->bytes += d.len;
                t->hash = fnv1a(t->hash, d.ptr, d.len);
            } else if (ev == HTTP_MP_END) {
                parts_close(t);
                http_json_end(&t->j);
                http_json_respond(x, 200, &t->j);
                break;
            } else {
                http_respondf(x, http_multipart_status(t->m), "text/plain", "%s\n", http_multipart_error(t->m));
                break;
            }
        }
    cco_finalize:
        http_json_free(&t->j);
    }
    return cco_DONE;
}

/* GET /stream?n=N - streaming generator: N lines, chunked, paced by the client. */
struct numbers_task { HTTP_TASK; long i, n; };
static int s_numbers(void* p) {
    struct numbers_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        char buf[32];
        t->n = http_query(x, "n", buf, sizeof buf) ? strtol(buf, NULL, 10) : 10;
        http_start(x, 200, "text/plain");
        for (t->i = 1; t->i <= t->n; ++t->i)
            cco_await(http_sendf(x, "line %ld\n", t->i));
        http_end(x);
    }
    return cco_DONE;
}

/* POST /echo - full-duplex streaming: each body chunk is sent straight back.
   Memory use is constant, and a client that reads slowly stalls the upload. */
struct echo_task { HTTP_TASK; http_str chunk; };
static int s_echo(void* p) {
    struct echo_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        http_str ct = http_header_get(x, "content-type");
        char ctype[128] = "application/octet-stream";
        if (ct.ptr && ct.len < sizeof ctype) snprintf(ctype, sizeof ctype, "%.*s", (int)ct.len, ct.ptr);
        http_start(x, 200, ctype);
        for (;;) {
            cco_await(http_body_ready(x));
            if (http_body_done(x)) break;
            t->chunk = http_body_take(x);
            cco_await(http_send(x, t->chunk.ptr, t->chunk.len));
        }
        http_end(x);
    }
    return cco_DONE;
}

/* GET /events?n=5&ms=1000 - server-sent events paced by a handler timer. */
struct events_task { HTTP_TASK; http_timer tick; long i, n, ms; };
static int s_events(void* p) {
    struct events_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        char buf[32];
        t->n = http_query(x, "n", buf, sizeof buf) ? strtol(buf, NULL, 10) : 5;
        t->ms = http_query(x, "ms", buf, sizeof buf) ? strtol(buf, NULL, 10) : 1000;
        http_set_header(x, "Cache-Control", "no-cache");
        http_start(x, 200, "text/event-stream");
        for (t->i = 1; t->i <= t->n; ++t->i) {
            cco_await(http_sendf(x, "id: %ld\ndata: tick %ld\n\n", t->i, t->i));
            if (t->i < t->n)
                http_sleep(x, &t->tick, t->ms);
        }
        http_end(x);
    }
    return cco_DONE;
}

/* GET /blocking?ms=200 - a blocking call (here a sleep standing in for a
   database query) run on the worker pool: the reactor keeps serving other
   connections meanwhile. What the job uses and produces lives in the task. */
struct blocking_task { HTTP_TASK; http_job job; long ms; long thread_ok; };
static void slow_lookup(void* arg) {
    struct blocking_task* t = arg;
    sleep_ms(t->ms);
    t->thread_ok = tls_reactor == NULL;     /* ran on a worker, not on a reactor */
}
static int s_blocking(void* p) {
    struct blocking_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        char buf[32];
        t->ms = http_query(x, "ms", buf, sizeof buf) ? strtol(buf, NULL, 10) : 200;
        if (t->ms < 0 || t->ms > 10000) t->ms = 200;
        http_blocking(x, &t->job, slow_lookup, t);
        http_respondf(x, 200, "text/plain", "slept %ld ms on a %s thread\n",
                      t->ms, t->thread_ok ? "worker" : "reactor");
    }
    return cco_DONE;
}

/* WebSocket /ws/echo - every message is sent back as-is (text or binary). */
struct wsecho_task { HTTP_TASK; ws_message m; };
static int ws_echo(void* p) {
    struct wsecho_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        for (;;) {
            cco_await(ws_recv_ready(x));
            if (ws_closed(x)) break;
            t->m = ws_recv(x);
            cco_await(ws_send(x, t->m.opcode, t->m.data, t->m.len));
        }
    }
    return cco_DONE;
}

/* WebSocket /ws/clock - pushes a tick every second while also answering
   messages: waits on a message OR a timer at the same time. "stop" closes. */
struct clock_task { HTTP_TASK; http_timer tick; long n; ws_message m; };
static int ws_clock(void* p) {
    struct clock_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        http_timer_start(x, &t->tick, 1000);
        for (;;) {
            cco_await(ws_recv_ready(x) || http_timer_done(x, &t->tick));
            if (ws_closed(x)) break;
            if (ws_has_message(x)) {
                t->m = ws_recv(x);
                if (t->m.len == 4 && memcmp(t->m.data, "stop", 4) == 0) {
                    ws_close(x, 1000, "bye");
                    break;
                }
                cco_await(ws_sendf(x, "you said: %.*s", (int)t->m.len, t->m.data));
            }
            if (http_timer_expired(x, &t->tick)) {
                cco_await(ws_sendf(x, "tick %ld", ++t->n));
                http_timer_start(x, &t->tick, 1000);
            }
        }
    }
    return cco_DONE;
}

/* ---- Chat rooms: pub/sub between connections on any thread ---- */

static void room_topic(http_ctx* x, char* buf, size_t cap) {
    http_str room = http_param(x, "room");
    snprintf(buf, cap, "room:%.*s", (int)room.len, room.ptr);
}

/* WebSocket /ws/chat/:room - every message is published to the room, and
   everything published to the room is forwarded to this client. Waits for
   its own client and for room traffic at the same time. */
struct chat_task { HTTP_TASK; char topic[80]; ws_message m; ps_message pm; unsigned lost; };
static int ws_chat(void* p) {
    struct chat_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        room_topic(x, t->topic, sizeof t->topic);
        if (!ps_subscribe(x, t->topic)) { ws_close(x, 1011, "subscribe failed"); cco_return; }
        ps_publish(t->topic, WS_TEXT, "* someone joined", 16);
        for (;;) {
            cco_await(ws_recv_ready(x) || ps_ready(x));
            if (ws_closed(x)) break;
            if (ws_has_message(x)) {
                t->m = ws_recv(x);
                ps_publish(t->topic, t->m.opcode, t->m.data, t->m.len);  /* to everyone, us included */
            }
            while (ps_ready(x)) {
                t->pm = ps_recv(x);
                cco_await(ws_send(x, t->pm.opcode, t->pm.data, t->pm.len));
            }
            t->lost = ps_lagged(x);             /* in the task: it's used across the await */
            if (t->lost) cco_await(ws_sendf(x, "* %u messages skipped (you fell behind)", t->lost));
        }
        cco_finalize:
        if (t->topic[0]) ps_publish(t->topic, WS_TEXT, "* someone left", 14);
    }
    return cco_DONE;
}

/* GET /rooms/:room/events - the same room as server-sent events. */
struct feed_task { HTTP_TASK; char topic[80]; ps_message pm; };
static int s_room_feed(void* p) {
    struct feed_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        room_topic(x, t->topic, sizeof t->topic);
        if (!ps_subscribe(x, t->topic)) { http_respond(x, 503, "text/plain", "busy\n", 5); cco_return; }
        http_set_header(x, "Cache-Control", "no-cache");
        http_start(x, 200, "text/event-stream");
        cco_await(http_sendf(x, ": subscribed to %s\n\n", t->topic));
        for (;;) {                              /* ends when the client disconnects */
            cco_await(ps_ready(x));
            t->pm = ps_recv(x);
            cco_await(http_sendf(x, "data: %.*s\n\n", (int)(t->pm.len > 900 ? 900 : t->pm.len), t->pm.data));
        }
    }
    return cco_DONE;
}

/* POST /rooms/:room - publish the request body to the room from plain HTTP. */
static void h_room_post(http_ctx* x) {
    char topic[80];
    room_topic(x, topic, sizeof topic);
    http_str b = http_body(x);
    int n = ps_publish(topic, WS_TEXT, b.ptr, b.len);
    http_respondf(x, 200, "application/json", "{\"delivered\":%d}\n", n);
}

/* GET /chat - browser chat page (open it in two tabs). */
static void h_chat_page(http_ctx* x) {
    static const char page[] =
        "<!doctype html><meta charset=utf-8><title>Chat</title>"
        "<body style='font-family:system-ui;max-width:40em;margin:2em auto'>"
        "<h3>Room <input id=room value=lobby size=10> <button id=join>Join</button></h3>"
        "<pre id=log style='height:20em;overflow:auto;background:#f4f4f4;padding:.5em'></pre>"
        "<input id=msg size=40 placeholder='say something'> <button id=send>Send</button>"
        "<p style='color:#666'>Also try: <code>curl -d hello localhost:PORT/rooms/lobby</code></p><script>"
        "const $=id=>document.getElementById(id),log=t=>{$('log').textContent+=t+'\\n';$('log').scrollTop=1e9};let ws;"
        "function join(){if(ws)ws.close();$('log').textContent='';"
        "ws=new WebSocket((location.protocol==='https:'?'wss://':'ws://')+location.host+'/ws/chat/'+encodeURIComponent($('room').value));"
        "ws.onopen=()=>log('[joined '+$('room').value+']');ws.onmessage=e=>log(e.data);ws.onclose=e=>log('[closed '+e.code+']');}"
        "$('join').onclick=join;$('send').onclick=()=>{ws.send($('msg').value);$('msg').value='';};"
        "$('msg').onkeydown=e=>{if(e.key==='Enter')$('send').click()};join();"
        "</script>";
    http_respond(x, 200, "text/html; charset=utf-8", page, sizeof page - 1);
}

/* GET /ws-test - a small browser page for trying the WebSocket endpoints. */
static void h_ws_test(http_ctx* x) {
    static const char page[] =
        "<!doctype html><meta charset=utf-8><title>WebSocket test</title>"
        "<body style='font-family:system-ui;max-width:40em;margin:2em auto'>"
        "<h3>/ws/clock</h3><p>Ticks every second. Type a message, or <b>stop</b> to close.</p>"
        "<input id=msg size=30> <button id=send>Send</button><pre id=log></pre><script>"
        "const log=t=>document.getElementById('log').textContent+=t+'\\n';"
        "const ws=new WebSocket((location.protocol==='https:'?'wss://':'ws://')+location.host+'/ws/clock');"
        "ws.onopen=()=>log('connected');ws.onmessage=e=>log('< '+e.data);"
        "ws.onclose=e=>log('closed '+e.code+' '+e.reason);"
        "document.getElementById('send').onclick=()=>{const m=document.getElementById('msg');ws.send(m.value);log('> '+m.value);m.value='';};"
        "</script>";
    http_respond(x, 200, "text/html; charset=utf-8", page, sizeof page - 1);
}

/* GET /whoami - what the server believes about this request (useful behind a proxy). */
static void h_whoami(http_ctx* x) {
    char peer[INET6_ADDRSTRLEN], host[256] = "";
    ip_to_str(&x->c->peer, peer, sizeof peer);
    http_str h = http_header_get(x, "host");
    if (h.ptr) json_escape(h, host, sizeof host);
    http_respondf(x, 200, "application/json",
        "{\"client_ip\":\"%s\",\"scheme\":\"%s\",\"peer\":\"%s\",\"peer_trusted\":%s,\"host\":\"%s\",\"http\":\"%d.%d\"}\n",
        http_client_ip(x), http_scheme(x), peer, ip_trusted(&x->c->peer) ? "true" : "false",
        host, x->version_major, x->version_minor);
}

/* GET /stats */
static void h_stats(http_ctx* x) {
    char buf[4096];
    int n = format_stats(buf, sizeof buf, x->c->r);
    if (n > (int)sizeof buf - 1) n = (int)sizeof buf - 1;   /* truncated */
    http_respond(x, 200, "text/plain", buf, (size_t)n);
}

/* GET /big?kb=N - a buffered response of N KB (default 1024): for testing
   clients that read slowly (response_min_rate). */
static void h_big(http_ctx* x) {
    char buf[32];
    long kb = http_query(x, "kb", buf, sizeof buf) ? strtol(buf, NULL, 10) : 1024;
    if (kb < 1 || kb > 256L * 1024) kb = 1024;
    char* body = malloc((size_t)kb * 1024);
    if (!body) { http_respond(x, 503, "text/plain", "no memory\n", 10); return; }
    memset(body, 'x', (size_t)kb * 1024);
    http_respond(x, 200, "application/octet-stream", body, (size_t)kb * 1024);   /* copies it */
    free(body);
}

/* GET /headers?n=N - sets N custom headers: past what fits, the response
   becomes a 500 rather than going out without some of them. */
static void h_headers(http_ctx* x) {
    char buf[32], name[32];
    long n = http_query(x, "n", buf, sizeof buf) ? strtol(buf, NULL, 10) : 10;
    for (long i = 0; i < n && i < 10000; ++i) {
        snprintf(name, sizeof name, "X-Demo-%ld", i);
        http_set_header(x, name, "a value long enough to fill the header buffer fast");
    }
    http_respondf(x, 200, "text/plain", "%ld headers\n", n);
}

/* GET /set-header?name=N&value=V&ctype=T - a response header (and content
   type) taken from the query, as a careless handler would: values with CR or
   LF (%0d%0a) must not split the response (test_http.py). */
static void h_set_header(http_ctx* x) {
    char name[64], value[256], ctype[64];
    if (!http_query(x, "name", name, sizeof name)) strcpy(name, "X-Echo");
    if (http_query(x, "value", value, sizeof value)) http_set_header(x, name, value);
    http_respond(x, 200, http_query(x, "ctype", ctype, sizeof ctype) ? ctype : "text/plain", "ok\n", 3);
}

/* GET /sandbox-probe - tries something the server itself never does once
   started (opening a socket): --seccomp refuses it (CI checks both ways). */
static void h_sandbox_probe(http_ctx* x) {
    sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    int err = s == BAD_SOCK ? errno : 0;
    if (s != BAD_SOCK) sock_close(s);
    if (err) http_respondf(x, 200, "text/plain", "socket: refused (errno %d)\n", err);
    else http_respondf(x, 200, "text/plain", "socket: ok\n");
}

/* GET /client-probe[?host=localhost] - fetches this server's own "/" with the
   HTTP client, at 127.0.0.1 (or "localhost", to go through a name lookup) and
   the port this connection came in on. Only this server: never a URL from the
   request. --seccomp refuses the connection, --seccomp=client allows it (CI
   checks both). */
/* The port this request came in on: the demo calls itself with it. */
static int demo_own_port(http_ctx* x) {
    struct sockaddr_storage la;
    socklen_t lal = sizeof la;
    if (getsockname(x->c->fd, (struct sockaddr*)&la, &lal) != 0) return 0;
    return la.ss_family == AF_INET6 ? ntohs(((struct sockaddr_in6*)&la)->sin6_port)
                                    : ntohs(((struct sockaddr_in*)&la)->sin_port);
}

struct probe_task { HTTP_TASK; http_client* c; };
static int s_client_probe(void* p) {
    struct probe_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        {
            int port = demo_own_port(x);
            char host[16], url[64];
            if (http_query(x, "host", host, sizeof host) && strcmp(host, "localhost") == 0)
                snprintf(url, sizeof url, "http://localhost:%d/", port);
            else
                snprintf(url, sizeof url, "http://127.0.0.1:%d/", port);
            t->c = http_client_request(x, &(http_client_options){.url = url, .timeout_ms = 5000});
        }
        cco_await(http_client_done(x, t->c));
        if (http_client_status(t->c) == 200)
            http_respondf(x, 200, "text/plain", "client: ok (%d bytes)\n", (int)http_client_body(t->c).len);
        else
            http_respondf(x, 200, "text/plain", "client: failed (%s)\n",
                          http_client_error(t->c) ? http_client_error(t->c) : "no error given");
    cco_finalize:
        http_client_free(t->c);
    }
    return cco_DONE;
}

/* GET /work - burns WORK_US of CPU to simulate an expensive request. */
static void h_work(http_ctx* x) {
    int64_t end = now_ns() + (int64_t)WORK_US * 1000;
    unsigned long v = 0;
    while (now_ns() < end) v = v * 6364136223846793005UL + 1442695040888963407UL;
    http_respondf(x, 200, "text/plain", "worked %dus on reactor%d (%lx)\n", WORK_US, x->c->r->id, v & 0xff);
}

/* ---- Hooks: an API group with request IDs, CORS, security headers and a
        bearer-token check; trace hooks that show the order they run in;
        `after` hooks that count how requests end ---- */

struct demo_app { const char* name; };
static struct demo_app g_demo_app = {"cerveur demo"};
static int g_user_key = -1;                /* http_local_key(): the user the auth hook found */

/* Counted per level ("server", "api"): how requests ended. */
static const char* const demo_outcomes[] = {"ok", "rejected", "timeout", "client_gone", "too_slow", "limit", "shutdown"};
#define DEMO_NOUT 7
static _Atomic long g_demo_after[2][DEMO_NOUT];
static _Atomic int g_demo_last_status;
static _Atomic long g_demo_last_in, g_demo_last_out;

static void demo_count(http_ctx* x, const http_request_info* info) {
    int level = strcmp((const char*)http_hook_arg(x), "server") == 0 ? 0 : 1;
    for (int i = 0; i < DEMO_NOUT; ++i)
        if (strcmp(info->outcome, demo_outcomes[i]) == 0) atomic_fetch_add(&g_demo_after[level][i], 1);
    if (level == 1) {
        atomic_store(&g_demo_last_status, info->status);
        atomic_store(&g_demo_last_in, (long)info->bytes_in);
        atomic_store(&g_demo_last_out, (long)info->bytes_out);
    }
}
/* Each level adds a header, so the response shows the order hooks ran in. */
static http_hook_result demo_trace_before(http_ctx* x) {
    http_set_header(x, "X-Before", (const char*)http_hook_arg(x));
    return HTTP_NEXT;
}
static void demo_trace_head(http_ctx* x, int status) {
    (void)status;
    http_set_header(x, "X-Head", (const char*)http_hook_arg(x));
}
static http_hook_result demo_auth(http_ctx* x) {
    if (!http_str_eq(http_header_get(x, "authorization"), "Bearer demo")) {
        static const char msg[] = "{\"error\":\"unauthorized\"}\n";
        http_set_header(x, "WWW-Authenticate", "Bearer");
        http_respond(x, 401, "application/json", msg, sizeof msg - 1);
        return HTTP_DONE;                       /* the handler (and the upload) never run */
    }
    http_local_set(x, g_user_key, (void*)"demo-user");
    return HTTP_NEXT;
}
/* ---- A hook that waits (before_async): GET /account asks an auth service
        whether the token is good, with the HTTP client, before the handler
        runs. The "service" is this server's own GET /auth/check. ---- */

/* GET /auth/check - stands in for an auth service: 200 for "Bearer demo". */
static void h_auth_check(http_ctx* x) {
    if (http_str_eq(http_header_get(x, "authorization"), "Bearer demo"))
        http_respond(x, 200, "text/plain", "demo-user", 9);
    else
        http_respond(x, 401, "text/plain", "no", 2);
}
struct session_task { HTTP_TASK; http_client* c; };
static int demo_session(void* p) {
    struct session_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        {
            char url[64], hdr[300];
            http_str token = http_header_get(x, "authorization");
            snprintf(url, sizeof url, "http://127.0.0.1:%d/auth/check", demo_own_port(x));
            /* (a header value can't hold CR or LF: llhttp refuses them) */
            if (token.ptr && token.len < 256) snprintf(hdr, sizeof hdr, "Authorization: %.*s\r\n", (int)token.len, token.ptr);
            else hdr[0] = 0;
            t->c = http_client_request(x, &(http_client_options){.url = url, .headers = hdr, .timeout_ms = 2000});
        }
        cco_await(http_client_done(x, t->c));
        if (http_client_status(t->c) == 200) {
            http_local_set(x, g_user_key, (void*)"demo-user");      /* the request goes on */
        } else if (http_client_status(t->c) == 401) {
            static const char msg[] = "{\"error\":\"unauthorized\"}\n";
            http_set_header(x, "WWW-Authenticate", "Bearer");
            http_respond(x, 401, "application/json", msg, sizeof msg - 1);
        } else {
            static const char msg[] = "{\"error\":\"auth service unavailable\"}\n";
            http_respond(x, 502, "application/json", msg, sizeof msg - 1);
        }
    cco_finalize:
        http_client_free(t->c);
    }
    return cco_DONE;
}
static const http_hooks hk_session = {.before_async = demo_session, .before_task_size = sizeof(struct session_task)};
static const http_hooks* const session_hooks[] = {&hk_session, NULL};
/* GET /account - only once the session hook agreed. */
static void h_account(http_ctx* x) {
    const char* user = http_local_get(x, g_user_key);
    http_respondf(x, 200, "application/json", "{\"user\":\"%s\"}\n", user ? user : "");
}

/* JSON errors under /api/, the built-in text elsewhere. */
static void demo_error_page(http_ctx* x, int status) {
    http_str p = http_path(x);
    if (p.len >= 5 && memcmp(p.ptr, "/api/", 5) == 0)
        http_respondf(x, status, "application/json", "{\"error\":%d}\n", status);
}

/* GET /api/me - what the hooks and the configuration give a handler. */
static void h_api_me(http_ctx* x) {
    const struct demo_app* app = http_app(x);
    const char* user = http_local_get(x, g_user_key);
    const char* data = http_route_data(x);
    http_respondf(x, 200, "application/json",
                  "{\"user\":\"%s\",\"app\":\"%s\",\"route_data\":\"%s\",\"request_id\":\"%s\"}\n",
                  user ? user : "", app ? app->name : "", data ? data : "", http_request_id(x));
}
/* GET /api/v2/ping - a route in a nested group: its data is its group's. */
static void h_api_ping(http_ctx* x) {
    const char* data = http_route_data(x);
    http_respondf(x, 200, "application/json", "{\"pong\":true,\"route_data\":\"%s\"}\n", data ? data : "");
}
/* GET /hooks-stats - the counts kept by the `after` hooks. */
static void h_hooks_stats(http_ctx* x) {
    char buf[1024];
    size_t n = 0;
    /* (append while there is room; snprintf returns what it would have written) */
#define HS_APPEND(...) do { if (n < sizeof buf) { int k_ = snprintf(buf + n, sizeof buf - n, __VA_ARGS__); \
                                                if (k_ > 0) n += (size_t)k_; } } while (0)
    for (int level = 0; level < 2; ++level) {
        HS_APPEND("%s", level ? "api" : "server");
        for (int i = 0; i < DEMO_NOUT; ++i)
            HS_APPEND(" %s=%ld", demo_outcomes[i], atomic_load(&g_demo_after[level][i]));
        HS_APPEND("\n");
    }
    HS_APPEND("last status=%d in=%ld out=%ld\n", atomic_load(&g_demo_last_status),
              atomic_load(&g_demo_last_in), atomic_load(&g_demo_last_out));
#undef HS_APPEND
    if (n >= sizeof buf) n = sizeof buf - 1;
    http_respond(x, 200, "text/plain", buf, n);
}

static const char* const demo_origins[] = {"https://app.example", NULL};
static const http_cors_options demo_cors = {.origins = demo_origins, .headers = "Authorization, Content-Type",
                                            .max_age = 600};
static const http_security_options demo_security = {.hsts_max_age = 31536000,
                                                    .content_security_policy = "default-src 'none'"};
static const http_hooks hk_request_id = HTTP_REQUEST_ID_HOOKS;
static const http_hooks hk_cors = HTTP_CORS_HOOKS(&demo_cors);
static const http_hooks hk_security = HTTP_SECURITY_HEADERS_HOOKS(&demo_security);
static const http_hooks hk_auth = {.before = demo_auth};
static const http_hooks hk_trace_server = {demo_trace_before, demo_trace_head, demo_count, "server", NULL, 0};
static const http_hooks hk_trace_api = {demo_trace_before, demo_trace_head, demo_count, "api", NULL, 0};
static const http_hooks hk_trace_v2 = {demo_trace_before, demo_trace_head, NULL, "v2", NULL, 0};
static const http_hooks hk_trace_route = {demo_trace_before, demo_trace_head, NULL, "route", NULL, 0};
/* Order matters: CORS answers preflights before the token check refuses them. */
static const http_hooks* const api_hooks[] = {&hk_request_id, &hk_cors, &hk_security, &hk_trace_api, &hk_auth, NULL};
static const http_hooks* const v2_hooks[] = {&hk_trace_v2, NULL};
static const http_hooks* const route_hooks[] = {&hk_trace_route, NULL};
static const http_hooks* const server_hooks[] = {&hk_trace_server, NULL};

static const http_route api_v2_routes[] = {
    {"GET",  "/ping",         .handle = h_api_ping, .hooks = route_hooks},
    {0},
};
static const http_route api_routes[] = {
    {"GET",  "/me",           .handle = h_api_me, .hooks = route_hooks, .data = "me-route"},
    {"POST", "/upload",       .handle = h_upload, .body_limit = 1u << 20},
    {"POST", "/count",        .stream = s_count,  .task_size = sizeof(struct count_task)},
    {"GET",  "/events",       .stream = s_events, .task_size = sizeof(struct events_task)},
    {.pattern = "/v2/",       .group = api_v2_routes, .hooks = v2_hooks, .data = "v2-group"},
    {0},
};

/* GET /many/rN and /many/rN/:id (N = 0..49): 100 generated routes, for the
   performance gate's routing scenario (it asks for the last one). */
static char g_many_pat[100][16];
static http_route g_many[101];
static void demo_many_init(void) {
    for (int i = 0; i < 100; ++i) {
        snprintf(g_many_pat[i], sizeof g_many_pat[i], i % 2 ? "/r%d/:id" : "/r%d", i / 2);
        g_many[i] = (http_route){"GET", g_many_pat[i], .handle = h_hello};
    }
}

static const http_route app_routes[] = {
    {"GET",  "/",             .handle = h_hello},
    {"GET",  "/users/:id",    .handle = h_user},
    {"GET",  "/static/*path", .handle = h_static},
    {"POST", "/upload",       .handle = h_upload, .body_limit = 1u << 20},
    {"POST", "/count",        .stream = s_count,   .task_size = sizeof(struct count_task)},
    {"POST", "/echo",         .stream = s_echo,    .task_size = sizeof(struct echo_task)},
    {"GET",  "/stream",       .stream = s_numbers, .task_size = sizeof(struct numbers_task)},
    {"GET",  "/events",       .stream = s_events,  .task_size = sizeof(struct events_task)},
    {"GET",  "/blocking",     .stream = s_blocking, .task_size = sizeof(struct blocking_task)},
    {"GET",  "/ws/echo",      .websocket = ws_echo,  .task_size = sizeof(struct wsecho_task)},
    {"GET",  "/ws/clock",     .websocket = ws_clock, .task_size = sizeof(struct clock_task)},
    {"GET",  "/ws-test",      .handle = h_ws_test},
    {"GET",  "/ws/chat/:room",       .websocket = ws_chat, .task_size = sizeof(struct chat_task)},
    {"GET",  "/rooms/:room/events",  .stream = s_room_feed, .task_size = sizeof(struct feed_task)},
    {"POST", "/rooms/:room",         .handle = h_room_post, .body_limit = (size_t)64 * 1024},
    {"GET",  "/chat",                .handle = h_chat_page},
    {"GET",  "/whoami",       .handle = h_whoami},
    {"GET",  "/stats",        .handle = h_stats},
    {"GET",  "/work",         .handle = h_work},
    {"GET",  "/big",          .handle = h_big},
    {"GET",  "/headers",      .handle = h_headers},
    {"GET",  "/set-header",   .handle = h_set_header},
    {"GET",  "/sandbox-probe", .handle = h_sandbox_probe},
    {"GET",  "/client-probe",  .stream = s_client_probe, .task_size = sizeof(struct probe_task)},
    {"GET",  "/auth/check",   .handle = h_auth_check},
    {"GET",  "/account",      .handle = h_account, .hooks = session_hooks, .timeout_ms = 5000},
    /* its own rate limit (2 per second, bursts of 3), on top of --rate-limit */
    {"GET",  "/limited",      .handle = h_hello, .rate_limit = 2, .rate_burst = 3},
    {"GET",  "/hooks-stats",  .handle = h_hooks_stats},
    {.pattern = "/api/",      .group = api_routes, .hooks = api_hooks, .data = "api-group"},
    /* last, so the perf gate's routes are matched as before */
    {"POST", "/parts",        .stream = s_parts,   .task_size = sizeof(struct parts_task)},
    {.pattern = "/many/",     .group = g_many},
    {0},
};

/* For testing the checks of route tables at startup (DEMO_BAD_ROUTES=1). */
static const http_route bad_group[] = {{"GET", "/x", .handle = h_hello}, {0}};
static const http_route bad_routes[] = {
    {"GET",  "users/:id",     .handle = h_hello},                    /* no leading '/' */
    {"GET",  "/a",            .handle = h_hello, .stream = s_count}, /* two handlers */
    {"GET",  "/a",            .handle = h_hello},                    /* (and twice) */
    {"GET",  "/files/*p/x",   .handle = h_hello},                    /* '*' not last */
    {.pattern = "/grp",       .group = bad_group},                   /* no trailing '/' */
    {"GET",  "/s",            .stream = s_count},                    /* no task_size */
    {0},
};

/* The demo: the command line, plus the hooks configuration. DEMO_SERVER_HOOKS=1
   adds server-wide trace hooks (left out by default, so the benchmarks and
   the performance gate measure the plain request path). */
static int demo_main(int argc, char* argv[]) {
    http_server_config cfg;
    http_config_init(&cfg);
    int rc = http_config_parse_args(&cfg, argc, argv);
    if (rc >= 0) return rc;
    g_user_key = http_local_key();
    cfg.app = &g_demo_app;
    cfg.error_page = demo_error_page;
    const char* env = getenv("DEMO_SERVER_HOOKS");
    if (env && *env == '1') cfg.hooks = server_hooks;
    /* DEMO_BUILTIN_HOOKS=1: the built-in hooks on every route (to measure their cost) */
    static const http_hooks* const builtin_hooks[] = {&hk_request_id, &hk_cors, &hk_security, NULL};
    env = getenv("DEMO_BUILTIN_HOOKS");
    if (env && *env == '1') cfg.hooks = builtin_hooks;
    demo_many_init();
    env = getenv("DEMO_BAD_ROUTES");
    return http_server_run(&cfg, env && *env == '1' ? bad_routes : app_routes);
}
#endif /* SERVER_NO_MAIN */
