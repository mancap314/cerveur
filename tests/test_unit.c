/*
 * tests/test_unit.c - the server's own tests in C, through the in-process
 * test client (http_test_*: no sockets, a fake clock).
 * SPDX-License-Identifier: MIT
 *
 *   gcc -std=gnu11 -O1 -Wall -Wextra -pthread -Illhttp/include -DSERVER_NO_MAIN \
 *       server.c tests/test_unit.c llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c \
 *       -o test_unit [-lws2_32]
 *   ./test_unit                  (exit status 1 if a check fails)
 */
#include <pthread.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET tsock;
#define tclose closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
typedef int tsock;
#define tclose close
#endif
#include "../server.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>                    /* _mkdir */
#include <process.h>                   /* _getpid */
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef HTTP_YYJSON
#include "../yyjson/yyjson.h"
#endif

static int g_checks, g_failed;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_failed; \
    fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_STR(s, lit) CHECK(http_str_eq((s), (lit)))
#define SEND_LIT(tc, lit) http_test_send((tc), (lit), sizeof(lit) - 1)

static bool str_has(http_str s, const char* needle) {
    size_t n = strlen(needle);
    for (size_t i = 0; i + n <= s.len; ++i)
        if (memcmp(s.ptr + i, needle, n) == 0) return true;
    return false;
}

/* ---- The application under test ---- */

static void h_hello(http_ctx* x) {
    http_str name = http_param(x, "name");
    http_respondf(x, 200, "text/plain", "hello %.*s", (int)name.len, name.ptr);
}

static void h_echo_body(http_ctx* x) {
    http_str b = http_body(x);
    http_set_header(x, "X-Length", "set");
    http_respond(x, 200, "application/octet-stream", b.ptr, b.len);
}

static void h_whoami(http_ctx* x) {
    http_respondf(x, 200, "text/plain", "%s %s", http_client_ip(x), http_scheme(x));
}

struct lines_task { HTTP_TASK; long i; };
static int s_lines(void* p) {
    struct lines_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        http_start(x, 200, "text/plain");
        for (t->i = 1; t->i <= 3; ++t->i)
            cco_await(http_sendf(x, "line %ld\n", t->i));
        http_end(x);
    }
    return cco_DONE;
}

/* answers after a second on the handler's timer */
struct later_task { HTTP_TASK; http_timer tm; };
static int s_later(void* p) {
    struct later_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        http_sleep(x, &t->tm, 1000);
        http_respond(x, 200, "text/plain", "later", 5);
    }
    return cco_DONE;
}

/* server-sent events, one every 500 ms */
struct ticks_task { HTTP_TASK; http_timer tm; long i; };
static int s_ticks(void* p) {
    struct ticks_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        http_start(x, 200, "text/event-stream");
        for (t->i = 1; t->i <= 3; ++t->i) {
            cco_await(http_sendf(x, "data: %ld\n\n", t->i));
            if (t->i < 3) http_sleep(x, &t->tm, 500);
        }
        http_end(x);
    }
    return cco_DONE;
}

/* streaming upload: counts the body's bytes */
struct count_task { HTTP_TASK; size_t n; };
static int s_count(void* p) {
    struct count_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        for (;;) {
            cco_await(http_body_ready(x));
            if (http_body_done(x)) break;
            t->n += http_body_take(x).len;
        }
        http_respondf(x, 200, "text/plain", "%zu", t->n);
    }
    return cco_DONE;
}

/* a blocking job (runs inline under http_test) */
struct job_task { HTTP_TASK; http_job job; int v; };
static void job_fn(void* arg) { ((struct job_task*)arg)->v = 42; }
static int s_job(void* p) {
    struct job_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        http_blocking(x, &t->job, job_fn, t);
        http_respondf(x, 200, "text/plain", "%d", t->v);
    }
    return cco_DONE;
}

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

/* pub/sub: a feed of a topic, and publishing to it */
struct feed_task { HTTP_TASK; ps_message m; };
static int s_feed(void* p) {
    struct feed_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        if (!ps_subscribe(x, "news")) { http_respond(x, 503, "text/plain", "", 0); cco_return; }
        http_start(x, 200, "text/event-stream");
        cco_await(http_sendf(x, ": ok\n\n"));
        for (;;) {
            cco_await(ps_ready(x));
            t->m = ps_recv(x);
            cco_await(http_sendf(x, "data: %.*s\n\n", (int)t->m.len, t->m.data));
        }
    }
    return cco_DONE;
}
static void h_publish(http_ctx* x) {
    http_str b = http_body(x);
    int n = ps_publish("news", 1, b.ptr, b.len);
    http_respondf(x, 200, "text/plain", "%d", n);
}

static http_hook_result guard_before(http_ctx* x) {
    if (!http_header_get(x, "x-key").ptr) {
        http_respond(x, 403, "text/plain", "no key\n", 7);
        return HTTP_DONE;
    }
    return HTTP_NEXT;
}
static const http_hooks guard = {.before = guard_before};
static const http_hooks* const guard_list[] = {&guard, NULL};

static void h_secret(http_ctx* x) { http_respond(x, 200, "text/plain", "secret", 6); }
static const http_route admin_routes[] = {
    {"GET", "/secret", .handle = h_secret},
    {0},
};

static void h_bad_header(http_ctx* x) {
    http_set_header(x, "X-Evil", "a\r\nSet-Cookie: x=1");
    http_respond(x, 200, "text/plain", "no", 2);
}


/* ---- helpers ---- */
static void h_query(http_ctx* x) {
    char a[64] = "-", s[8] = "-";
    long long n = -1;
    bool has_a = http_query(x, "a b", a, sizeof a);
    bool has_n = http_query_int(x, "n", &n);
    bool fits = http_query(x, "long", s, sizeof s);
    size_t it = 0, count = 0;
    http_str k, v;
    char all[256] = "";
    while (http_query_next(x, &it, &k, &v)) {
        char kb[32], vb[32];
        if (http_url_decode(k, kb, sizeof kb) < 0 || http_url_decode(v, vb, sizeof vb) < 0) continue;
        size_t l = strlen(all);
        snprintf(all + l, sizeof all - l, "%s%s=%s", count++ ? "," : "", kb, vb);
    }
    http_respondf(x, 200, "text/plain", "a=%s n=%lld/%d long=%d all=%s", has_a ? a : "(none)", n, has_n, fits, all);
}
static void h_form(http_ctx* x) {
    char name[32] = "(none)";
    long long age = -1;
    http_form(x, "name", name, sizeof name);
    bool ok = http_form_int(x, "age", &age);
    http_respondf(x, 200, "text/plain", "%s %lld %d", name, age, ok);
}
static void h_cookie(http_ctx* x) {
    http_str sid = http_cookie(x, "sid");
    http_set_cookie(x, "seen", "yes", NULL);
    http_set_cookie(x, "pref", "dark", &(http_cookie_opts){.max_age = 3600, .same_site = HTTP_SAMESITE_STRICT,
                                                            .script_access = true, .path = "/app"});
    bool bad = http_set_cookie(x, "evil", "a;b", NULL);
    http_set_cookie(x, "old", "", &(http_cookie_opts){.max_age = HTTP_COOKIE_EXPIRE});
    http_respondf(x, 200, "text/plain", "%.*s|%d", (int)sid.len, sid.ptr ? sid.ptr : "", bad);
}
static void h_json(http_ctx* x) {
    http_json j;
    http_json_init(&j);
    http_json_object(&j);
    http_json_key(&j, "id");     http_json_int(&j, -42);
    http_json_key(&j, "name");   http_json_string(&j, "a \"b\"\n<script>\xe2\x80\xa8\xff");
    http_json_key(&j, "list");   http_json_array(&j);
    http_json_double(&j, 1.5);   http_json_bool(&j, true); http_json_null(&j); http_json_string(&j, NULL);
    http_json_end(&j);
    http_json_key(&j, "empty");  http_json_object(&j); http_json_end(&j);
    http_json_end(&j);
    http_json_respond(x, 200, &j);
}
static void h_json_bad(http_ctx* x) {
    http_json j;
    http_json_init(&j);
    http_json_object(&j);
    http_json_int(&j, 1);                               /* no key: misuse */
    http_json_end(&j);
    http_json_respond(x, 200, &j);
}
#ifdef HTTP_YYJSON
/* {"a": 1, "b": 2, "name": "..."} -> {"sum": 3, "hello": "..."} */
static void h_sum(http_ctx* x) {
    yyjson_val* root = yyjson_doc_get_root(http_json_body(x));
    if (!yyjson_is_obj(root)) { http_respond(x, 400, "text/plain", "not JSON\n", 9); return; }
    http_json j;
    http_json_init(&j);
    http_json_object(&j);
    http_json_key(&j, "sum");
    http_json_int(&j, yyjson_get_sint(yyjson_obj_get(root, "a")) + yyjson_get_sint(yyjson_obj_get(root, "b")));
    http_json_key(&j, "hello");
    http_json_string(&j, yyjson_get_str(yyjson_obj_get(root, "name")));
    http_json_end(&j);
    http_json_respond(x, 200, &j);
}
#endif
static void h_redirect(http_ctx* x) { http_redirect(x, 303, "/elsewhere"); }
/* X-N as an integer; the q of "b" in X-List; X-List's items with their q */
static void h_hdr(http_ctx* x) {
    long long n = 0;
    bool ok = http_header_int(x, "x-n", &n);
    char out[512];
    int len = snprintf(out, sizeof out, "%d:%lld|%d|", ok, n, http_header_q(x, "x-list", "b"));
    size_t it = 0;
    http_str item;
    int q;
    while (http_list_next(http_header_get(x, "x-list"), &it, &item, &q) && len < 400)
        len += snprintf(out + len, sizeof out - (size_t)len, "[%.*s %d]", (int)item.len, item.ptr, q);
    http_respond(x, 200, "text/plain", out, (size_t)len);
}

static void h_accept(http_ctx* x) {
    http_respondf(x, 200, "text/plain", "%d%d%d", http_accepts(x, "application/json"),
                  http_accepts(x, "text/html"), http_accepts(x, "image/png"));
}

/* ---- Sending more than fits: http_send_all, http_send_from ---- */
static char g_big[300000];             /* filled in main() */
struct big_task { HTTP_TASK; };
static int s_big(void* p) {
    struct big_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        http_start(x, 200, "application/octet-stream");
        cco_await(http_send_all(x, g_big, sizeof g_big));
        cco_await(http_send_all(x, g_big, sizeof g_big));   /* the same buffer again */
        cco_await(http_send_all(x, "end", 3));
        http_end(x);
    }
    return cco_DONE;
}

struct rows_task { HTTP_TASK; long row, last; };
static long next_rows(void* arg, char* buf, size_t cap) {
    struct rows_task* t = arg;
    if (t->row == 50 && t->last < 0) return -1;            /* /rows?abort */
    size_t n = 0;
    while (t->row < (t->last < 0 ? 50 : t->last) && cap - n >= 32)
        n += (size_t)snprintf(buf + n, cap - n, "row %ld\n", ++t->row);
    return (long)n;
}
static int s_rows(void* p) {
    struct rows_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        char v[8];
        t->last = http_query(x, "abort", v, sizeof v) ? -1 : 20000;
        http_start(x, 200, "text/plain");
        cco_await(http_send_from(x, next_rows, t));
        http_end(x);
    }
    return cco_DONE;
}

#ifdef HTTP_DEBUG
/* The bug -DHTTP_DEBUG is for: a local read after an await. In a debug build
   (library and test, -O0) it must come back as the poison pattern. */
struct stale_task { HTTP_TASK; http_timer tm; };
static int s_stale(void* p) {
    struct stale_task* t = p;
    http_ctx* x = t->x;
    volatile unsigned stale;                   /* WRONG on purpose */
    cco_async (t) {
        stale = 12345;
        http_sleep(x, &t->tm, 10);
        http_respondf(x, 200, "text/plain", "%x", stale);
    }
    return cco_DONE;
}
#endif

/* ---- HTTP client: a handler that makes the request in g_clo ---- */
static http_client_options g_clo;
static struct {
    int status;
    char error[160], xtest[64];
    char* body;
    size_t len;
    int pieces;
} g_clr;

struct client_task { HTTP_TASK; http_client* c; };
static int s_client(void* p) {
    struct client_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        t->c = http_client_request(x, &g_clo);
        cco_await(http_client_done(x, t->c));
        g_clr.status = http_client_status(t->c);
        snprintf(g_clr.error, sizeof g_clr.error, "%s", http_client_error(t->c) ? http_client_error(t->c) : "");
        http_str h = http_client_header(t->c, "x-test");
        snprintf(g_clr.xtest, sizeof g_clr.xtest, "%.*s", (int)h.len, h.ptr ? h.ptr : "");
        g_clr.len = 0;
        g_clr.pieces = 0;
        if (!g_clo.stream) {
            http_str b = http_client_body(t->c);
            memcpy(g_clr.body, b.ptr ? b.ptr : "", b.len < 300000 ? b.len : 300000);
            g_clr.len = b.len;
        } else {
            while (!http_client_body_done(t->c)) {
                cco_await(http_client_body_ready(x, t->c));
                http_str b = http_client_body_take(t->c);
                if (b.len && g_clr.len + b.len <= 300000) {
                    memcpy(g_clr.body + g_clr.len, b.ptr, b.len);
                    g_clr.len += b.len;
                    ++g_clr.pieces;
                }
            }
            g_clr.status = http_client_status(t->c);
            snprintf(g_clr.error, sizeof g_clr.error, "%s", http_client_error(t->c) ? http_client_error(t->c) : "");
        }
        http_respond(x, 200, "text/plain", "done", 4);
    cco_finalize:
        http_client_free(t->c);
    }
    return cco_DONE;
}

/* ---- Static files: a directory made in main() ---- */
static http_static_options g_files = {.index = true};
static http_static_options g_files_noindex = {.cache_control = "public, max-age=60"};
static http_static_options g_files_pre = {.index = true, .precompressed = true};

static const http_route routes[] = {
    HTTP_STATIC("/s/", &g_files),
    HTTP_STATIC("/n/", &g_files_noindex),
    HTTP_STATIC("/z/", &g_files_pre),
#ifdef HTTP_DEBUG
    {"GET",  "/stale",       .stream = s_stale,  .task_size = sizeof(struct stale_task)},
#endif
    {"GET",  "/hello/:name", .handle = h_hello},
    {"GET",  "/client",      .stream = s_client, .task_size = sizeof(struct client_task)},
    {"POST", "/echo",        .handle = h_echo_body, .body_limit = 1024},
    {"GET",  "/whoami",      .handle = h_whoami},
    {"GET",  "/lines",       .stream = s_lines,  .task_size = sizeof(struct lines_task)},
    {"GET",  "/later",       .stream = s_later,  .task_size = sizeof(struct later_task)},
    {"GET",  "/ticks",       .stream = s_ticks,  .task_size = sizeof(struct ticks_task)},
    {"POST", "/count",       .stream = s_count,  .task_size = sizeof(struct count_task)},
    {"GET",  "/job",         .stream = s_job,    .task_size = sizeof(struct job_task)},
    {"GET",  "/ws",          .websocket = ws_echo, .task_size = sizeof(struct wsecho_task)},
    {"GET",  "/feed",        .stream = s_feed,   .task_size = sizeof(struct feed_task)},
    {"POST", "/publish",     .handle = h_publish},
    {"GET",  "/bad-header",  .handle = h_bad_header},
    {"GET",  "/q",           .handle = h_query},
    {"POST", "/form",        .handle = h_form},
    {"GET",  "/cookie",      .handle = h_cookie},
    {"GET",  "/json",        .handle = h_json},
    {"GET",  "/json-bad",    .handle = h_json_bad},
    {"GET",  "/redirect",    .handle = h_redirect},
#ifdef HTTP_YYJSON
    {"POST", "/sum",         .handle = h_sum},
#endif
    {"GET",  "/accept",      .handle = h_accept},
    {"GET",  "/hdr",         .handle = h_hdr},
    {"GET",  "/big",         .stream = s_big,    .task_size = sizeof(struct big_task)},
    {"GET",  "/rows",        .stream = s_rows,   .task_size = sizeof(struct rows_task)},
    {.pattern = "/admin/", .group = admin_routes, .hooks = guard_list},
    {0},
};

static http_test* start(void) {
    http_server_config cfg;
    http_config_init(&cfg);
    cfg.error_log = "off";
    cfg.trust_proxy = "10.0.0.0/8";
    http_test* t = http_test_start(&cfg, routes);
    if (!t) { fprintf(stderr, "http_test_start failed\n"); exit(2); }
    return t;
}

/* ---- Tests ---- */

static void test_basics(void) {
    http_test* t = start();
    http_test_response res;
    CHECK(http_test_request(t, "GET", "/hello/world", NULL, NULL, 0, &res) == 200);
    CHECK_STR(res.body, "hello world");
    CHECK_STR(http_test_header(&res, "content-type"), "text/plain");
    CHECK_STR(http_test_header(&res, "CONTENT-LENGTH"), "11");
    CHECK(http_test_header(&res, "x-missing").ptr == NULL);

    CHECK(http_test_request(t, "GET", "/nope", NULL, NULL, 0, &res) == 404);
    CHECK(http_test_request(t, "DELETE", "/hello/x", NULL, NULL, 0, &res) == 405);
    CHECK(http_test_header(&res, "allow").ptr != NULL);

    CHECK(http_test_request(t, "POST", "/echo", "Content-Type: text/plain\r\n", "abc", 3, &res) == 200);
    CHECK_STR(res.body, "abc");
    CHECK_STR(http_test_header(&res, "x-length"), "set");

    /* chunked request body */
    CHECK(http_test_request(t, "POST", "/echo", "Transfer-Encoding: chunked\r\n",
                            "3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n", 20, &res) == 200);
    CHECK_STR(res.body, "abcde");

    char big[2000];
    memset(big, 'a', sizeof big);
    CHECK(http_test_request(t, "POST", "/echo", NULL, big, sizeof big, &res) == 413);

    CHECK(http_test_request(t, "HEAD", "/hello/x", NULL, NULL, 0, &res) == 200);
    CHECK(res.body.len == 0);
    CHECK_STR(http_test_header(&res, "content-length"), "7");
    CHECK(http_test_request(t, "GET", "/hello/again", NULL, NULL, 0, &res) == 200);   /* still in step */
    CHECK_STR(res.body, "hello again");

    /* Expect: 100-continue: the interim response is skipped */
    CHECK(http_test_request(t, "POST", "/echo", "Expect: 100-continue\r\n", "xyz", 3, &res) == 200);
    CHECK_STR(res.body, "xyz");
    http_test_stop(t);
}

static void test_streaming(void) {
    http_test* t = start();
    http_test_response res;
    CHECK(http_test_request(t, "GET", "/lines", NULL, NULL, 0, &res) == 200);
    CHECK_STR(res.body, "line 1\nline 2\nline 3\n");
    CHECK_STR(http_test_header(&res, "transfer-encoding"), "chunked");

    char body[5000];
    memset(body, 'z', sizeof body);
    CHECK(http_test_request(t, "POST", "/count", NULL, body, sizeof body, &res) == 200);
    CHECK_STR(res.body, "5000");

    CHECK(http_test_request(t, "GET", "/job", NULL, NULL, 0, &res) == 200);
    CHECK_STR(res.body, "42");
    http_test_stop(t);
}

static void test_clock(void) {
    http_test* t = start();
    http_test_response res;
    /* a handler sleeping on its timer answers only when the clock moves */
    http_test_conn* c = http_test_connect(t, NULL);
    http_test_send_request(c, "GET", "/later", NULL, NULL, 0);
    CHECK(http_test_next(c, &res) == 0);
    http_test_advance(t, 999);
    CHECK(http_test_next(c, &res) == 0);
    http_test_advance(t, 1);
    CHECK(http_test_next(c, &res) == 1);
    CHECK(res.status == 200);
    CHECK_STR(res.body, "later");

    /* server-sent events: what arrived so far, then the rest */
    http_test_send_request(c, "GET", "/ticks", NULL, NULL, 0);
    CHECK(http_test_next(c, &res) == 0);
    CHECK(res.status == 200);
    CHECK_STR(res.body, "data: 1\n\n");
    http_test_advance(t, 500);
    CHECK(http_test_next(c, &res) == 0);
    CHECK_STR(res.body, "data: 1\n\ndata: 2\n\n");
    http_test_advance(t, 500);
    CHECK(http_test_next(c, &res) == 1);
    CHECK_STR(res.body, "data: 1\n\ndata: 2\n\ndata: 3\n\n");

    /* timeouts: a request head that doesn't finish, an idle keep-alive */
    http_server_config cfg;
    http_config_init(&cfg);
    http_test_conn* slow = http_test_connect(t, NULL);
    SEND_LIT(slow, "GET / HTTP/1.1\r\n");
    http_test_advance(t, cfg.header_timeout_ms - 1);
    CHECK(!http_test_closed(slow));
    http_test_advance(t, 1);
    CHECK(http_test_closed(slow));
    CHECK(!http_test_closed(c));                      /* still within keep-alive */
    http_test_advance(t, cfg.keepalive_ms);
    CHECK(http_test_closed(c));
    http_test_stop(t);
}

static void test_connections(void) {
    http_test* t = start();
    http_test_response res;
    /* pipelining: two requests at once, two responses in order */
    http_test_conn* c = http_test_connect(t, "203.0.113.9");
    http_test_send_request(c, "GET", "/hello/a", NULL, NULL, 0);
    http_test_send_request(c, "GET", "/whoami", NULL, NULL, 0);
    CHECK(http_test_next(c, &res) == 1);
    CHECK_STR(res.body, "hello a");
    CHECK(http_test_next(c, &res) == 1);
    CHECK_STR(res.body, "203.0.113.9 http");
    CHECK(http_test_next(c, &res) == 0);

    /* a trusted proxy: X-Forwarded-For and -Proto count */
    http_test_conn* p = http_test_connect(t, "10.1.2.3");
    http_test_send_request(p, "GET", "/whoami", "X-Forwarded-For: 198.51.100.4\r\nX-Forwarded-Proto: https\r\n", NULL, 0);
    CHECK(http_test_next(p, &res) == 1);
    CHECK_STR(res.body, "198.51.100.4 https");

    /* malformed request: 400, and the connection closes */
    http_test_conn* bad = http_test_connect(t, NULL);
    SEND_LIT(bad, "GET / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n");
    CHECK(http_test_next(bad, &res) == 1);
    CHECK(res.status == 400);
    CHECK(http_test_closed(bad));
    CHECK(http_test_next(bad, &res) == -1);

    /* the client closes mid-request */
    http_test_conn* gone = http_test_connect(t, NULL);
    SEND_LIT(gone, "POST /count HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\nabc");
    http_test_close(gone);
    CHECK(http_test_closed(gone));

    /* hooks: a group's before hook answers instead of the handler */
    CHECK(http_test_request(t, "GET", "/admin/secret", NULL, NULL, 0, &res) == 403);
    CHECK(http_test_request(t, "GET", "/admin/secret", "X-Key: 1\r\n", NULL, 0, &res) == 200);
    CHECK_STR(res.body, "secret");

    /* a header with CR LF from a handler: 500, not a split response */
    CHECK(http_test_request(t, "GET", "/bad-header", NULL, NULL, 0, &res) == 500);
    CHECK(http_test_header(&res, "set-cookie").ptr == NULL);
    http_test_stop(t);
}

static void test_websocket(void) {
    http_test* t = start();
    http_test_response res;
    http_test_conn* c = http_test_connect(t, NULL);
    http_test_send_request(c, "GET", "/ws", "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n", NULL, 0);
    CHECK(http_test_next(c, &res) == 1);
    CHECK(res.status == 101);
    CHECK_STR(http_test_header(&res, "sec-websocket-accept"), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    ws_message m;
    CHECK(http_test_ws_recv(c, &m) == 0);
    http_test_ws_send(c, 1, "hi there", 8);
    CHECK(http_test_ws_recv(c, &m) == 1);
    CHECK(m.opcode == 1 && m.len == 8 && memcmp(m.data, "hi there", 8) == 0);
    char big[70000];
    memset(big, 'b', sizeof big);
    http_test_ws_send(c, 2, big, sizeof big);
    CHECK(http_test_ws_recv(c, &m) == 1);
    CHECK(m.opcode == 2 && m.len == sizeof big);
    http_test_ws_send(c, 8, "\x03\xe8", 2);           /* close, 1000 */
    CHECK(http_test_ws_recv(c, &m) == 1);
    CHECK(m.opcode == 8);
    CHECK(http_test_closed(c));
    http_test_stop(t);
}

static void test_pubsub(void) {
    http_test* t = start();
    http_test_response res;
    http_test_conn* a = http_test_connect(t, NULL);
    http_test_conn* b = http_test_connect(t, NULL);
    http_test_send_request(a, "GET", "/feed", NULL, NULL, 0);
    http_test_send_request(b, "GET", "/feed", NULL, NULL, 0);
    CHECK(http_test_next(a, &res) == 0);
    CHECK_STR(res.body, ": ok\n\n");
    CHECK(http_test_request(t, "POST", "/publish", NULL, "flash", 5, &res) == 200);
    CHECK_STR(res.body, "2");
    CHECK(http_test_next(a, &res) == 0);
    CHECK_STR(res.body, ": ok\n\ndata: flash\n\n");
    CHECK(http_test_next(b, &res) == 0);
    CHECK(str_has(res.body, "data: flash"));
    http_test_close(a);
    CHECK(http_test_request(t, "POST", "/publish", NULL, "again", 5, &res) == 200);
    CHECK_STR(res.body, "1");
    http_test_stop(t);
}

static void test_metrics(void) {
    http_test* t = start();
    http_test_response res;
    for (int i = 0; i < 3; ++i) http_test_request(t, "GET", "/hello/m", NULL, NULL, 0, &res);
    static char buf[1 << 16];
    size_t n = http_metrics_write(buf, sizeof buf);
    http_str m = {buf, n};
    CHECK(n > 0);
    CHECK(str_has(m, "route=\"GET /hello/:name\""));
    http_test_stop(t);
}


static int count_headers(const http_test_response* res, const char* name) {
    int n = 0;
    size_t nl = strlen(name);
    for (size_t i = 0; i + nl + 2 < res->head.len; ++i)
        if ((i == 0 || res->head.ptr[i - 1] == '\n') && strncasecmp(res->head.ptr + i, name, nl) == 0
            && res->head.ptr[i + nl] == ':')
            ++n;
    return n;
}

static void test_helpers(void) {
    http_test* t = start();
    http_test_response res;
    CHECK(http_test_request(t, "GET", "/q?a+b=x%26y&n=-17&long=123456789&a+b=second&&k", NULL, NULL, 0, &res) == 200);
    CHECK_STR(res.body, "a=x&y n=-17/1 long=0 all=a b=x&y,n=-17,long=123456789,a b=second,k=");
    CHECK(http_test_request(t, "GET", "/q?n=12x", NULL, NULL, 0, &res) == 200);
    CHECK_STR(res.body, "a=(none) n=-1/0 long=0 all=n=12x");
    CHECK(http_test_request(t, "GET", "/q?n=99999999999999999999", NULL, NULL, 0, &res) == 200);
    CHECK(str_has(res.body, "n=-1/0"));

    CHECK(http_test_request(t, "POST", "/form", "Content-Type: application/x-www-form-urlencoded; charset=utf-8\r\n",
                            "name=Ada+L%C3%B6&age=36", 23, &res) == 200);
    CHECK_STR(res.body, "Ada L\xc3\xb6 36 1");
    CHECK(http_test_request(t, "POST", "/form", "Content-Type: text/plain\r\n", "name=x&age=1", 12, &res) == 200);
    CHECK_STR(res.body, "(none) -1 0");

    CHECK(http_test_request(t, "GET", "/cookie", "Cookie: a=1; sid=\"abc123\" ; b=2\r\n", NULL, 0, &res) == 200);
    CHECK_STR(res.body, "abc123|0");
    CHECK(count_headers(&res, "set-cookie") == 3);
    CHECK_STR(http_test_header(&res, "set-cookie"), "seen=yes; Path=/; HttpOnly; SameSite=Lax");
    CHECK(str_has(res.head, "pref=dark; Path=/app; Max-Age=3600; SameSite=Strict\r\n"));
    CHECK(str_has(res.head, "old=; Path=/; Max-Age=0; HttpOnly; SameSite=Lax\r\n"));
    /* over HTTPS (a trusted proxy says so): Secure */
    http_test_conn* p = http_test_connect(t, "10.0.0.1");
    http_test_send_request(p, "GET", "/cookie", "X-Forwarded-Proto: https\r\n", NULL, 0);
    CHECK(http_test_next(p, &res) == 1);
    CHECK_STR(http_test_header(&res, "set-cookie"), "seen=yes; Path=/; HttpOnly; Secure; SameSite=Lax");
    CHECK(http_test_request(t, "GET", "/cookie", NULL, NULL, 0, &res) == 200);
    CHECK_STR(res.body, "|0");

    CHECK(http_test_request(t, "GET", "/json", NULL, NULL, 0, &res) == 200);
    CHECK_STR(http_test_header(&res, "content-type"), "application/json");
    CHECK_STR(res.body, "{\"id\":-42,\"name\":\"a \\\"b\\\"\\n\\u003cscript\\u003e\\u2028\\ufffd\","
                        "\"list\":[1.5,true,null,null],\"empty\":{}}");
    CHECK(http_test_request(t, "GET", "/json-bad", NULL, NULL, 0, &res) == 500);

#ifdef HTTP_YYJSON
    static const char doc[] = "{\"a\": 40, \"b\": 2, \"name\": \"<b>\"}";
    CHECK(http_test_request(t, "POST", "/sum", "Content-Type: application/json\r\n", doc, sizeof doc - 1, &res) == 200);
    CHECK_STR(res.body, "{\"sum\":42,\"hello\":\"\\u003cb\\u003e\"}");
    CHECK(http_test_request(t, "POST", "/sum", NULL, "{\"a\": 1,}", 9, &res) == 400);
    CHECK(http_test_request(t, "POST", "/sum", NULL, "[1, 2]", 6, &res) == 400);
#endif
    CHECK(http_test_request(t, "GET", "/redirect", NULL, NULL, 0, &res) == 303);
    CHECK_STR(http_test_header(&res, "location"), "/elsewhere");

    CHECK(http_test_request(t, "GET", "/accept", NULL, NULL, 0, &res) == 200);
    CHECK_STR(res.body, "111");
    CHECK(http_test_request(t, "GET", "/accept", "Accept: application/json, text/*;q=0.5\r\n", NULL, 0, &res) == 200);
    CHECK_STR(res.body, "110");
    CHECK(http_test_request(t, "GET", "/accept", "Accept: */*, text/html;q=0\r\n", NULL, 0, &res) == 200);
    CHECK_STR(res.body, "101");
    CHECK(http_test_request(t, "GET", "/accept", "Accept: text/html;q=1.5, application/json;q=0.5x\r\n", NULL, 0, &res) == 200);
    CHECK_STR(res.body, "000");                       /* malformed q-values refuse */
    CHECK(http_test_request(t, "GET", "/accept", "Accept: text/html;level=\"a,b\";q=0.2\r\n", NULL, 0, &res) == 200);
    CHECK_STR(res.body, "010");                       /* a comma in a quoted parameter */

    /* typed headers and lists */
    static const struct { const char* headers; const char* body; } hdr[] = {
        {NULL, "0:0|-1|"},
        {"X-N: 42\r\n", "1:42|-1|"},
        {"X-N: -7\r\n", "1:-7|-1|"},
        {"X-N: 9223372036854775807\r\n", "1:9223372036854775807|-1|"},
        {"X-N: 9223372036854775808\r\n", "0:0|-1|"},
        {"X-N: 4 2\r\n", "0:0|-1|"},
        {"X-N: +4\r\n", "0:0|-1|"},
        {"X-N: 0x10\r\n", "0:0|-1|"},
        {"X-N:\r\n", "0:0|-1|"},
        {"X-N: 1\r\nX-N: 2\r\n", "1:1|-1|"},
        {"X-List: a, b;q=0.5 , c;x=1;q=0\r\n", "0:0|500|[a 1000][b 500][c 0]"},
        {"X-List: ,, a ,,\t,b\r\n", "0:0|1000|[a 1000][b 1000]"},
        {"X-List: *;q=0.25\r\n", "0:0|250|[* 250]"},
        {"X-List: B;Q=0.125\r\n", "0:0|125|[B 125]"},
        {"X-List: b;q=1.0001, b;q=0.9\r\n", "0:0|900|[b 0][b 900]"},
        {"X-List: b;q=, b;q=.5, b;q=2\r\n", "0:0|0|[b 0][b 0][b 0]"},
        {"X-List: a;p=\"x, y\", b\r\n", "0:0|1000|[a 1000][b 1000]"},
        {"X-List: a;p=\"unended, b\r\n", "0:0|0|[a 1000]"},
        {"X-List: ;q=1, \"q,b\"\r\n", "0:0|0|[\"q,b\" 1000]"},
        {"X-List: a\r\nX-List: b;q=0.3\r\n", "0:0|300|[a 1000]"},
    };
    for (size_t i = 0; i < sizeof hdr / sizeof hdr[0]; ++i) {
        CHECK(http_test_request(t, "GET", "/hdr", hdr[i].headers, NULL, 0, &res) == 200);
        bool ok = http_str_eq(res.body, hdr[i].body);
        if (!ok) fprintf(stderr, "  /hdr %s -> %.*s\n", hdr[i].headers ? hdr[i].headers : "(none)",
                         (int)res.body.len, res.body.ptr);
        CHECK(ok);
    }
    http_test_stop(t);
}

static void test_send_more(void) {
    http_test* t = start();
    http_test_response res;
    CHECK(http_test_request(t, "GET", "/big", NULL, NULL, 0, &res) == 200);
    CHECK(res.body.len == 2 * sizeof g_big + 3);
    CHECK(res.body.len == 2 * sizeof g_big + 3
          && memcmp(res.body.ptr, g_big, sizeof g_big) == 0
          && memcmp(res.body.ptr + sizeof g_big, g_big, sizeof g_big) == 0
          && memcmp(res.body.ptr + 2 * sizeof g_big, "end", 3) == 0);
    CHECK(http_test_request(t, "HEAD", "/big", NULL, NULL, 0, &res) == 200);
    CHECK(res.body.len == 0);

    CHECK(http_test_request(t, "GET", "/rows", NULL, NULL, 0, &res) == 200);
    CHECK(res.body.len > 20 && memcmp(res.body.ptr, "row 1\nrow 2\n", 12) == 0);
    CHECK(res.body.len > 20 && memcmp(res.body.ptr + res.body.len - 10, "row 20000\n", 10) == 0);
    /* aborted: the client never gets a complete response */
    http_test_conn* c = http_test_connect(t, NULL);
    http_test_send_request(c, "GET", "/rows?abort=1", NULL, NULL, 0);
    CHECK(http_test_next(c, &res) == -1);
    CHECK(res.status == 200 && str_has(res.body, "row 50\n") && !str_has(res.body, "row 51"));
    CHECK(http_test_closed(c));
    /* the test's own connection still works */
    CHECK(http_test_request(t, "GET", "/hello/x", NULL, NULL, 0, &res) == 200);
    http_test_stop(t);
}

/* Settings changed while running: what can change applies to the next
   request; the rest is counted as needing a restart. */
static void test_reload(void) {
    http_test* t = start();
    http_test_response res;
    http_server_config cfg;
    http_config_init(&cfg);
    cfg.error_log = "off";
    cfg.trust_proxy = "10.0.0.0/8";
    CHECK(http_server_reload(&cfg) == 0);                   /* nothing changed */

    cfg.rate_limit = 1;                                     /* the rate limit, off at start */
    cfg.rate_burst = 1;
    CHECK(http_server_reload(&cfg) == 0);
    http_test_conn* a = http_test_connect(t, "192.0.2.7");
    http_test_send_request(a, "GET", "/hello/a", NULL, NULL, 0);
    CHECK(http_test_next(a, &res) == 1 && res.status == 200);
    http_test_send_request(a, "GET", "/hello/a", NULL, NULL, 0);
    CHECK(http_test_next(a, &res) == 1 && res.status == 429);

    cfg.rate_limit = 0;                                     /* and off again */
    CHECK(http_server_reload(&cfg) == 0);
    http_test_conn* b = http_test_connect(t, "192.0.2.7");
    http_test_send_request(b, "GET", "/hello/b", NULL, NULL, 0);
    CHECK(http_test_next(b, &res) == 1 && res.status == 200);

    cfg.trust_proxy = NULL;                                 /* X-Forwarded-For no longer trusted */
    CHECK(http_server_reload(&cfg) == 0);
    http_test_conn* p = http_test_connect(t, "10.1.1.1");
    http_test_send_request(p, "GET", "/whoami", "X-Forwarded-For: 203.0.113.9\r\n", NULL, 0);
    CHECK(http_test_next(p, &res) == 1 && str_has(res.body, "10.1.1.1"));

    cfg.port = 9999;                                        /* only after a restart */
    cfg.access_log = "stderr";
    CHECK(http_server_reload(&cfg) == 2);
    cfg.port = 8080;
    cfg.access_log = NULL;
    cfg.keepalive_ms = 1;                                   /* invalid: nothing changes */
    CHECK(http_server_reload(&cfg) == -1);
    CHECK(http_test_request(t, "GET", "/hello/x", NULL, NULL, 0, &res) == 200);
    http_test_stop(t);
}

#ifdef HTTP_DEBUG
static void test_debug(void) {
    http_test* t = start();
    http_test_response res;
    http_test_conn* c = http_test_connect(t, NULL);
    http_test_send_request(c, "GET", "/stale", NULL, NULL, 0);
    CHECK(http_test_next(c, &res) == 0);
    http_test_advance(t, 10);
    CHECK(http_test_next(c, &res) == 1);
    CHECK_STR(res.body, "a5a5a5a5");
    http_test_stop(t);
}
#endif

/* The tree served by /s/ and /n/, under the temporary directory. */
static char g_tmp[512], g_root[600];
static const char* const g_made[] = {   /* created in this order, removed in reverse */
    "", "hello.txt", "index.html", "docs/", "docs/index.html", "nodir/", ".secret", "big.bin",
    "a b.txt", "empty.txt", "data.unknownext", "../outside.txt",
    "hello.txt.gz", "hello.txt.br", "index.html.gz", "gzonly.txt", "gzonly.txt.gz", "orphan.txt.gz",
    "dirvar.txt", "dirvar.txt.br/",
#ifndef _WIN32
    "link_in", "link_out", "link_dir",
#endif
};
static void path_of(char* buf, size_t cap, const char* rel) {
    snprintf(buf, cap, "%s/%s", g_root, rel);
    size_t n = strlen(buf);
    if (n && buf[n - 1] == '/') buf[n - 1] = 0;
}
static void put_file(const char* rel, const void* data, size_t len) {
    char p[800];
    path_of(p, sizeof p, rel);
    FILE* f = fopen(p, "wb");
    if (!f || fwrite(data, 1, len, f) != len) { fprintf(stderr, "can't write %s\n", p); exit(2); }
    fclose(f);
}
static void make_dir(const char* rel) {
    char p[800];
    path_of(p, sizeof p, rel);
#ifdef _WIN32
    _mkdir(p);
#else
    mkdir(p, 0755);
#endif
}
static void files_setup(void) {
    const char* tmp = getenv("TMPDIR");
    if (!tmp) tmp = getenv("TEMP");
    if (!tmp) tmp = "/tmp";
#ifdef _WIN32
    snprintf(g_tmp, sizeof g_tmp, "%s/cerveur_test_%d", tmp, (int)_getpid());
    _mkdir(g_tmp);
#else
    snprintf(g_tmp, sizeof g_tmp, "%s/cerveur_test_%d", tmp, (int)getpid());
    mkdir(g_tmp, 0755);
#endif
    snprintf(g_root, sizeof g_root, "%s/root", g_tmp);
    make_dir("");
    put_file("hello.txt", "hello world\n", 12);
    put_file("index.html", "<h1>home</h1>", 13);
    make_dir("docs/");
    put_file("docs/index.html", "docs", 4);
    make_dir("nodir/");
    put_file(".secret", "secret", 6);
    put_file("big.bin", g_big, sizeof g_big);
    put_file("a b.txt", "space", 5);
    put_file("empty.txt", "", 0);
    put_file("data.unknownext", "?", 1);
    put_file("../outside.txt", "secret", 6);
    put_file("hello.txt.gz", "GZ-hello", 8);         /* (stand-ins: never decoded here) */
    put_file("hello.txt.br", "BR-hello!", 9);
    put_file("index.html.gz", "GZ-index", 8);
    put_file("gzonly.txt", "plain", 5);
    put_file("gzonly.txt.gz", "GZ-only", 7);
    put_file("orphan.txt.gz", "GZ-orphan", 9);       /* no orphan.txt */
    put_file("dirvar.txt", "plain", 5);
    make_dir("dirvar.txt.br/");                      /* a directory, not a variant */
#ifndef _WIN32
    char p[800];
    path_of(p, sizeof p, "link_in");
    if (symlink("hello.txt", p) != 0) perror("symlink");
    path_of(p, sizeof p, "link_out");
    if (symlink("../outside.txt", p) != 0) perror("symlink");
    path_of(p, sizeof p, "link_dir");
    if (symlink("..", p) != 0) perror("symlink");
#endif
    g_files.root = g_files_noindex.root = g_files_pre.root = g_root;
}
static void files_cleanup(void) {
    for (size_t i = sizeof g_made / sizeof g_made[0]; i-- > 0; ) {
        char p[800];
        path_of(p, sizeof p, g_made[i]);
        size_t n = strlen(g_made[i]);
        if (n == 0 || g_made[i][n - 1] == '/') {
#ifdef _WIN32
            _rmdir(p);
#else
            rmdir(p);
#endif
        } else {
            remove(p);
        }
    }
#ifdef _WIN32
    _rmdir(g_tmp);
#else
    rmdir(g_tmp);
#endif
}

static int get_h(http_test* t, const char* method, const char* target, const char* headers,
                 http_test_response* res) {
    return http_test_request(t, method, target, headers, NULL, 0, res);
}

static void test_static(void) {
    http_test* t = start();
    http_test_response res;
    char h[256];

    CHECK(get_h(t, "GET", "/s/hello.txt", NULL, &res) == 200);
    CHECK_STR(res.body, "hello world\n");
    CHECK_STR(http_test_header(&res, "content-type"), "text/plain; charset=utf-8");
    CHECK_STR(http_test_header(&res, "content-length"), "12");
    CHECK(http_test_header(&res, "transfer-encoding").ptr == NULL);
    CHECK_STR(http_test_header(&res, "cache-control"), "no-cache");
    CHECK_STR(http_test_header(&res, "accept-ranges"), "bytes");
    http_str etag = http_test_header(&res, "etag"), lm = http_test_header(&res, "last-modified");
    CHECK(etag.len > 2 && etag.ptr[0] == '"' && lm.len == 29);
    char tag[64] = "", date[64] = "";
    if (etag.len < sizeof tag) memcpy(tag, etag.ptr, etag.len), tag[etag.len] = 0;
    if (lm.len < sizeof date) memcpy(date, lm.ptr, lm.len), date[lm.len] = 0;

    CHECK(get_h(t, "HEAD", "/s/hello.txt", NULL, &res) == 200);
    CHECK(res.body.len == 0);
    CHECK_STR(http_test_header(&res, "content-length"), "12");
    CHECK(get_h(t, "GET", "/s/hello.txt", NULL, &res) == 200);     /* still in step after HEAD */

    /* conditional requests */
    snprintf(h, sizeof h, "If-None-Match: %s\r\n", tag);
    CHECK(get_h(t, "GET", "/s/hello.txt", h, &res) == 304);
    CHECK(res.body.len == 0 && http_test_header(&res, "content-length").ptr == NULL);
    CHECK(http_str_eq(http_test_header(&res, "etag"), tag));
    snprintf(h, sizeof h, "If-None-Match: \"x\", W/%s\r\n", tag);
    CHECK(get_h(t, "GET", "/s/hello.txt", h, &res) == 304);
    CHECK(get_h(t, "GET", "/s/hello.txt", "If-None-Match: *\r\n", &res) == 304);
    CHECK(get_h(t, "GET", "/s/hello.txt", "If-None-Match: \"nope\"\r\n", &res) == 200);
    snprintf(h, sizeof h, "If-Modified-Since: %s\r\n", date);
    CHECK(get_h(t, "GET", "/s/hello.txt", h, &res) == 304);
    CHECK(get_h(t, "GET", "/s/hello.txt", "If-Modified-Since: Thu, 01 Jan 1970 00:00:00 GMT\r\n", &res) == 200);
    CHECK(get_h(t, "GET", "/s/hello.txt", "If-Modified-Since: yesterday\r\n", &res) == 200);
    snprintf(h, sizeof h, "If-None-Match: \"nope\"\r\nIf-Modified-Since: %s\r\n", date);
    CHECK(get_h(t, "GET", "/s/hello.txt", h, &res) == 200);        /* If-None-Match wins */

    /* ranges */
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=0-4\r\n", &res) == 206);
    CHECK_STR(res.body, "hello");
    CHECK_STR(http_test_header(&res, "content-range"), "bytes 0-4/12");
    CHECK_STR(http_test_header(&res, "content-length"), "5");
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=-6\r\n", &res) == 206);
    CHECK_STR(res.body, "world\n");
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=6-\r\n", &res) == 206);
    CHECK_STR(res.body, "world\n");
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=6-1000\r\n", &res) == 206);
    CHECK_STR(http_test_header(&res, "content-range"), "bytes 6-11/12");
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=-100\r\n", &res) == 206);
    CHECK_STR(res.body, "hello world\n");
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=12-\r\n", &res) == 416);
    CHECK_STR(http_test_header(&res, "content-range"), "bytes */12");
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=-0\r\n", &res) == 416);
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=0-1,3-4\r\n", &res) == 200);   /* one range only */
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=5-2\r\n", &res) == 200);       /* invalid: ignored */
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: items=0-1\r\n", &res) == 200);
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=99999999999999999999-\r\n", &res) == 200);
    snprintf(h, sizeof h, "Range: bytes=0-4\r\nIf-Range: %s\r\n", tag);
    CHECK(get_h(t, "GET", "/s/hello.txt", h, &res) == 206);
    snprintf(h, sizeof h, "Range: bytes=0-4\r\nIf-Range: %s\r\n", date);
    CHECK(get_h(t, "GET", "/s/hello.txt", h, &res) == 206);
    CHECK(get_h(t, "GET", "/s/hello.txt", "Range: bytes=0-4\r\nIf-Range: \"old\"\r\n", &res) == 200);
    CHECK(res.body.len == 12);
    CHECK(get_h(t, "HEAD", "/s/hello.txt", "Range: bytes=0-4\r\n", &res) == 206);
    CHECK(res.body.len == 0);

    /* a file bigger than the read buffer, whole and in part */
    CHECK(get_h(t, "GET", "/s/big.bin", NULL, &res) == 200);
    CHECK_STR(http_test_header(&res, "content-type"), "application/octet-stream");
    CHECK(res.body.len == sizeof g_big && memcmp(res.body.ptr, g_big, sizeof g_big) == 0);
    CHECK(get_h(t, "GET", "/s/big.bin", "Range: bytes=100000-299998\r\n", &res) == 206);
    CHECK(res.body.len == 199999 && memcmp(res.body.ptr, g_big + 100000, 199999) == 0);
    CHECK(get_h(t, "GET", "/s/big.bin", "Range: bytes=270000-\r\n", &res) == 206);
    CHECK(res.body.len == 30000 && memcmp(res.body.ptr, g_big + 270000, 30000) == 0);
    CHECK(get_h(t, "GET", "/s/empty.txt", NULL, &res) == 200);
    CHECK(res.body.len == 0);
    CHECK_STR(http_test_header(&res, "content-length"), "0");
    CHECK(get_h(t, "GET", "/s/a%20b.txt", NULL, &res) == 200);
    CHECK_STR(res.body, "space");
    CHECK(get_h(t, "GET", "/s/data.unknownext", NULL, &res) == 200);
    CHECK_STR(http_test_header(&res, "content-type"), "application/octet-stream");

    /* directories */
    CHECK(get_h(t, "GET", "/s/", NULL, &res) == 200);
    CHECK_STR(res.body, "<h1>home</h1>");
    CHECK_STR(http_test_header(&res, "content-type"), "text/html; charset=utf-8");
    CHECK(get_h(t, "GET", "/s/docs", NULL, &res) == 301);
    CHECK_STR(http_test_header(&res, "location"), "/s/docs/");
    CHECK(get_h(t, "GET", "/s/docs?v=1", NULL, &res) == 301);
    CHECK_STR(http_test_header(&res, "location"), "/s/docs/?v=1");
    CHECK(get_h(t, "GET", "/s/docs/", NULL, &res) == 200);
    CHECK_STR(res.body, "docs");
    CHECK(get_h(t, "GET", "/s/nodir/", NULL, &res) == 404);
    CHECK(get_h(t, "GET", "/s/hello.txt/", NULL, &res) == 404);
    CHECK(get_h(t, "GET", "/s/missing.txt", NULL, &res) == 404);
    CHECK(get_h(t, "GET", "/n/", NULL, &res) == 404);                /* no index: no listing */
    CHECK(get_h(t, "GET", "/n/docs/", NULL, &res) == 404);
    CHECK(get_h(t, "GET", "/n/hello.txt", NULL, &res) == 200);
    CHECK_STR(http_test_header(&res, "cache-control"), "public, max-age=60");
    CHECK(get_h(t, "POST", "/s/hello.txt", NULL, &res) == 405);

    /* attempts to leave the root, or to reach what isn't served */
    static const char* const bad[] = {
        "/s/../outside.txt", "/s/..%2foutside.txt", "/s/%2e%2e/outside.txt", "/s/%2E%2E%2Foutside.txt",
        "/s/docs/../../outside.txt", "/s/docs/..%2f..%2foutside.txt", "/s/.secret", "/s/%2esecret",
        "/s/docs/./index.html", "/s//hello.txt", "/s/%2fhello.txt", "/s/docs//index.html",
        "/s/hello.txt%00.png", "/s/hello.txt%00", "/s/%5c..%5coutside.txt", "/s/..%5coutside.txt",
        "/s/C:%5cWindows%5cwin.ini", "/s/c:/windows/win.ini", "/s/hello.txt::$DATA", "/s/hello.txt:x",
        "/s/CON", "/s/nul.txt", "/s/docs/aux", "/s/com1.html", "/s/LPT9", "/s/con%20.txt",
        "/s/COM%C2%B9", "/s/clock$", "/s/hello.txt.", "/s/hello.txt%20", "/s/HELLO~1.TXT",
        "/s/%252e%252e/outside.txt", "/s/hello%0a.txt", "/s/hello*", "/s/hello?.txt%3f",
        "/s/%e2%80%ae.txt.exe", "/s/link_dir/outside.txt", "/s/link_out",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        int st = get_h(t, "GET", bad[i], NULL, &res);
        bool ok = (st == 404 || st == 400) && !str_has(res.body, "secret");
        if (!ok) fprintf(stderr, "  %s -> %d\n", bad[i], st);
        CHECK(ok);
    }
#ifndef _WIN32
    /* a symbolic link inside the root is followed where openat2 exists */
    int st = get_h(t, "GET", "/s/link_in", NULL, &res);
    CHECK(st == 200 || st == 404);
    if (st == 200) CHECK_STR(res.body, "hello world\n");
#endif
    http_test_stop(t);
}

/* Precompressed variants (file.br, file.gz) chosen by Accept-Encoding. */
static void test_static_precompressed(void) {
    http_test* t = start();
    http_test_response res;
    char h[256];

    /* without the option, or without Accept-Encoding: the file itself, no Vary */
    CHECK(get_h(t, "GET", "/s/hello.txt", "Accept-Encoding: gzip, br\r\n", &res) == 200);
    CHECK_STR(res.body, "hello world\n");
    CHECK(http_test_header(&res, "vary").ptr == NULL && http_test_header(&res, "content-encoding").ptr == NULL);
    CHECK(get_h(t, "GET", "/z/hello.txt", NULL, &res) == 200);
    CHECK_STR(res.body, "hello world\n");
    CHECK_STR(http_test_header(&res, "vary"), "Accept-Encoding");
    CHECK(http_test_header(&res, "content-encoding").ptr == NULL);
    char plain_tag[64] = "";
    http_str et = http_test_header(&res, "etag");
    if (et.len < sizeof plain_tag) memcpy(plain_tag, et.ptr, et.len), plain_tag[et.len] = 0;

    /* br preferred at equal q; q-values decide otherwise; q=0 refuses */
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: gzip, deflate, br\r\n", &res) == 200);
    CHECK_STR(res.body, "BR-hello!");
    CHECK_STR(http_test_header(&res, "content-encoding"), "br");
    CHECK_STR(http_test_header(&res, "content-type"), "text/plain; charset=utf-8");
    CHECK_STR(http_test_header(&res, "content-length"), "9");
    CHECK_STR(http_test_header(&res, "vary"), "Accept-Encoding");
    et = http_test_header(&res, "etag");
    CHECK(et.len > 4 && memcmp(et.ptr + et.len - 4, "-br\"", 4) == 0 && !http_str_eq(et, plain_tag));
    char br_tag[64] = "";
    if (et.len < sizeof br_tag) memcpy(br_tag, et.ptr, et.len), br_tag[et.len] = 0;
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: gzip;q=1, br;q=0.5\r\n", &res) == 200);
    CHECK_STR(res.body, "GZ-hello");
    CHECK_STR(http_test_header(&res, "content-encoding"), "gzip");
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: br;q=0, gzip\r\n", &res) == 200);
    CHECK_STR(res.body, "GZ-hello");
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: br;q=0, gzip;q=0\r\n", &res) == 200);
    CHECK_STR(res.body, "hello world\n");
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: *\r\n", &res) == 200);
    CHECK_STR(res.body, "BR-hello!");
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: *, br;q=0\r\n", &res) == 200);
    CHECK_STR(res.body, "GZ-hello");
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: identity\r\n", &res) == 200);
    CHECK_STR(res.body, "hello world\n");
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: GZIP\r\n", &res) == 200);
    CHECK_STR(res.body, "GZ-hello");
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: br;q=junk\r\n", &res) == 200);   /* bad q: refused */
    CHECK_STR(res.body, "hello world\n");
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: gzip;q=0.5\r\nAccept-Encoding: br\r\n", &res) == 200);
    CHECK_STR(res.body, "BR-hello!");                /* (both lines count) */

    /* conditional requests with the variant's own ETag; HEAD; Range: the file itself */
    snprintf(h, sizeof h, "Accept-Encoding: br\r\nIf-None-Match: %s\r\n", br_tag);
    CHECK(get_h(t, "GET", "/z/hello.txt", h, &res) == 304);
    CHECK_STR(http_test_header(&res, "content-encoding"), "br");
    snprintf(h, sizeof h, "Accept-Encoding: gzip\r\nIf-None-Match: %s\r\n", br_tag);
    CHECK(get_h(t, "GET", "/z/hello.txt", h, &res) == 200);
    CHECK_STR(res.body, "GZ-hello");
    CHECK(get_h(t, "HEAD", "/z/hello.txt", "Accept-Encoding: br\r\n", &res) == 200);
    CHECK(res.body.len == 0);
    CHECK_STR(http_test_header(&res, "content-length"), "9");
    CHECK(get_h(t, "GET", "/z/hello.txt", "Accept-Encoding: br\r\nRange: bytes=0-4\r\n", &res) == 206);
    CHECK_STR(res.body, "hello");
    CHECK(http_test_header(&res, "content-encoding").ptr == NULL);
    CHECK_STR(http_test_header(&res, "vary"), "Accept-Encoding");

    /* index.html; a variant of one encoding only; no original; a directory */
    CHECK(get_h(t, "GET", "/z/", "Accept-Encoding: gzip, br\r\n", &res) == 200);
    CHECK_STR(res.body, "GZ-index");
    CHECK_STR(http_test_header(&res, "content-type"), "text/html; charset=utf-8");
    CHECK(get_h(t, "GET", "/z/gzonly.txt", "Accept-Encoding: br, gzip\r\n", &res) == 200);
    CHECK_STR(res.body, "GZ-only");
    CHECK(get_h(t, "GET", "/z/gzonly.txt", "Accept-Encoding: br\r\n", &res) == 200);
    CHECK_STR(res.body, "plain");
    CHECK(get_h(t, "GET", "/z/orphan.txt", "Accept-Encoding: gzip\r\n", &res) == 404);
    CHECK(get_h(t, "GET", "/z/dirvar.txt", "Accept-Encoding: br\r\n", &res) == 200);
    CHECK_STR(res.body, "plain");
    CHECK(http_test_header(&res, "content-encoding").ptr == NULL);
    /* the variant asked for by name: just a file, no Content-Encoding */
    CHECK(get_h(t, "GET", "/z/hello.txt.gz", "Accept-Encoding: gzip\r\n", &res) == 200);
    CHECK_STR(res.body, "GZ-hello");
    CHECK(http_test_header(&res, "content-encoding").ptr == NULL);
    /* no way out of the root through a variant */
    CHECK(get_h(t, "GET", "/z/../outside.txt", "Accept-Encoding: gzip\r\n", &res) == 404);
    http_test_stop(t);
}

/* ---- Hooks that wait (before_async) and route timeouts ---- */
static char g_order[64];                 /* which hooks ran, in order */
static int g_waiter_final, g_who_calls, g_user_key = -1;
static void order_add(char ch) {
    size_t n = strlen(g_order);
    if (n + 1 < sizeof g_order) g_order[n] = ch, g_order[n + 1] = 0;
}
static http_hook_result hk_sync_a(http_ctx* x) { (void)x; order_add('a'); return HTTP_NEXT; }
static http_hook_result hk_sync_b(http_ctx* x) { (void)x; order_add('b'); return HTTP_NEXT; }
static void wait_job(void* arg) { *(long*)arg = 42; }

/* Waits X-Wait-Ms (or for a job with X-Job), then refuses with 401 if X-Deny
   is there, else passes the user on and lets the request go ahead. */
struct waiter_task { HTTP_TASK; http_timer tm; http_job job; long v; };
static int hk_waiter(void* p) {
    struct waiter_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        order_add('W');
        if (http_header_get(x, "x-job").ptr) {
            http_offload(x, &t->job, wait_job, &t->v);
            cco_await(http_job_done(x, &t->job));
        } else {
            long long ms = 0;
            if (http_header_int(x, "x-wait-ms", &ms) && ms > 0) http_sleep(x, &t->tm, ms);
        }
        if (http_header_get(x, "x-deny").ptr) {
            http_respond(x, 401, "text/plain", "denied", 6);
            cco_return;
        }
        http_local_set(x, g_user_key, (void*)(intptr_t)(t->v ? t->v : 7));
    cco_finalize:
        ++g_waiter_final;
    }
    return cco_DONE;
}
/* A mistake: reading the body in a hook. */
struct body_hook_task { HTTP_TASK; };
static int hk_reads_body(void* p) {
    struct body_hook_task* t = p;
    cco_async (t) {
        cco_await(http_body_ready(t->x));
    }
    return cco_DONE;
}
static const http_hooks hs_a = {.before = hk_sync_a};
static const http_hooks hs_b = {.before = hk_sync_b};
static const http_hooks hs_waiter = {.before_async = hk_waiter, .before_task_size = sizeof(struct waiter_task)};
static const http_hooks hs_body = {.before_async = hk_reads_body, .before_task_size = sizeof(struct body_hook_task)};
static const http_hooks* const wait_hooks[] = {&hs_a, &hs_waiter, &hs_b, NULL};
static const http_hooks* const body_hooks[] = {&hs_body, NULL};

static void h_who(http_ctx* x) {
    ++g_who_calls;
    http_respondf(x, 200, "text/plain", "user=%ld", (long)(intptr_t)http_local_get(x, g_user_key));
}
static void h_upload(http_ctx* x) {
    http_str b = http_body(x);
    http_respond(x, 200, "text/plain", b.ptr, b.len);
}
static const http_route timed_group[] = {
    {"GET", "/later", .stream = s_later, .task_size = sizeof(struct later_task)},        /* the group's 200 ms */
    {"GET", "/own", .stream = s_later, .task_size = sizeof(struct later_task), .timeout_ms = 2000},
    {0},
};
static const http_route wait_routes[] = {
    {"GET",  "/w",        .handle = h_who, .hooks = wait_hooks},
    {"POST", "/upload",   .handle = h_upload, .hooks = wait_hooks},
    {"GET",  "/t",        .handle = h_who, .hooks = wait_hooks, .timeout_ms = 100},
    {"GET",  "/body",     .handle = h_who, .hooks = body_hooks},
    {"GET",  "/slow",     .stream = s_later, .task_size = sizeof(struct later_task), .timeout_ms = 300},
    {"GET",  "/fast",     .stream = s_later, .task_size = sizeof(struct later_task), .timeout_ms = 1500},
    {.pattern = "/g/",    .group = timed_group, .timeout_ms = 200},
    {0},
};

static void test_waiting_hooks(void) {
    if (g_user_key < 0) g_user_key = http_local_key();
    http_server_config cfg;
    http_config_init(&cfg);
    cfg.error_log = "off";
    http_test* t = http_test_start(&cfg, wait_routes);
    CHECK(t != NULL);
    if (!t) return;
    http_test_response res;

    /* no wait: the hooks run in order, the value reaches the handler */
    g_order[0] = 0;
    CHECK(http_test_request(t, "GET", "/w", NULL, NULL, 0, &res) == 200);
    CHECK_STR(res.body, "user=7");
    CHECK(strcmp(g_order, "aWb") == 0);
    /* a job */
    CHECK(http_test_request(t, "GET", "/w", "X-Job: 1\r\n", NULL, 0, &res) == 200);
    CHECK_STR(res.body, "user=42");

    /* waiting on a timer: nothing until the clock moves, and `b` only after it */
    http_test_conn* c = http_test_connect(t, NULL);
    g_order[0] = 0;
    http_test_send_request(c, "GET", "/w", "X-Wait-Ms: 500\r\n", NULL, 0);
    CHECK(http_test_next(c, &res) == 0);
    CHECK(strcmp(g_order, "aW") == 0);
    http_test_advance(t, 499);
    CHECK(http_test_next(c, &res) == 0);
    http_test_advance(t, 1);
    CHECK(http_test_next(c, &res) == 1);
    CHECK(res.status == 200);
    CHECK_STR(res.body, "user=7");
    CHECK(strcmp(g_order, "aWb") == 0);
    /* refusing after the wait: the handler and the later hooks don't run */
    int calls = g_who_calls;
    g_order[0] = 0;
    http_test_send_request(c, "GET", "/w", "X-Wait-Ms: 100\r\nX-Deny: 1\r\n", NULL, 0);
    http_test_advance(t, 100);
    CHECK(http_test_next(c, &res) == 1);
    CHECK(res.status == 401);
    CHECK_STR(res.body, "denied");
    CHECK(g_who_calls == calls && strcmp(g_order, "aW") == 0);
    /* the connection is still usable */
    CHECK(http_test_request(t, "GET", "/w", NULL, NULL, 0, &res) == 200);

    /* the client leaves while the hook waits: it is stopped (finalize runs) */
    int finals = g_waiter_final;
    calls = g_who_calls;
    http_test_conn* gone = http_test_connect(t, NULL);
    http_test_send_request(gone, "GET", "/w", "X-Wait-Ms: 10000\r\n", NULL, 0);
    http_test_close(gone);
    http_test_advance(t, 10);
    CHECK(g_waiter_final == finals + 1);
    http_test_advance(t, 10000);
    CHECK(g_waiter_final == finals + 1 && g_who_calls == calls);

    /* Expect: 100-continue only once the hook agreed */
    http_test_conn* up = http_test_connect(t, NULL);
    static const char up_head[] = "POST /upload HTTP/1.1\r\nHost: t\r\nX-Wait-Ms: 100\r\n"
                                  "Expect: 100-continue\r\nContent-Length: 5\r\n\r\n";
    http_test_send(up, up_head, sizeof up_head - 1);
    CHECK(http_test_received(up).len == 0);
    http_test_advance(t, 100);
    CHECK(str_has(http_test_received(up), "100 Continue"));
    http_test_send(up, "hello", 5);
    CHECK(http_test_next(up, &res) == 1);
    CHECK(res.status == 200);
    CHECK_STR(res.body, "hello");
    http_test_conn* no = http_test_connect(t, NULL);
    static const char no_head[] = "POST /upload HTTP/1.1\r\nHost: t\r\nX-Wait-Ms: 100\r\nX-Deny: 1\r\n"
                                  "Expect: 100-continue\r\nContent-Length: 5\r\n\r\n";
    http_test_send(no, no_head, sizeof no_head - 1);
    http_test_advance(t, 100);
    CHECK(http_test_next(no, &res) == 1);
    CHECK(res.status == 401);
    CHECK(!str_has(http_test_received(no), "100 Continue"));

    /* a hook that reads the body: 500 */
    CHECK(http_test_request(t, "GET", "/body", NULL, NULL, 0, &res) == 500);

    /* the route's timeout while a hook waits: 503, the hook stopped */
    finals = g_waiter_final;
    calls = g_who_calls;
    http_test_conn* to = http_test_connect(t, NULL);
    http_test_send_request(to, "GET", "/t", "X-Wait-Ms: 1000\r\n", NULL, 0);
    http_test_advance(t, 99);
    CHECK(http_test_next(to, &res) == 0);
    http_test_advance(t, 1);
    CHECK(http_test_next(to, &res) == 1);
    CHECK(res.status == 503);
    CHECK(str_has(res.body, "took too long"));
    CHECK(g_waiter_final == finals + 1 && g_who_calls == calls);
    /* ... and in time */
    http_test_send_request(to, "GET", "/t", "X-Wait-Ms: 50\r\n", NULL, 0);
    http_test_advance(t, 50);
    CHECK(http_test_next(to, &res) == 1);
    CHECK(res.status == 200);

    /* the route's timeout on a streaming handler (sleeping 1000 ms) */
    http_test_send_request(to, "GET", "/slow", NULL, NULL, 0);
    http_test_advance(t, 300);
    CHECK(http_test_next(to, &res) == 1);
    CHECK(res.status == 503);
    http_test_send_request(to, "GET", "/fast", NULL, NULL, 0);
    http_test_advance(t, 1000);
    CHECK(http_test_next(to, &res) == 1);
    CHECK(res.status == 200);
    /* a group's, and a route in it with its own */
    http_test_send_request(to, "GET", "/g/later", NULL, NULL, 0);
    http_test_advance(t, 200);
    CHECK(http_test_next(to, &res) == 1);
    CHECK(res.status == 503);
    http_test_send_request(to, "GET", "/g/own", NULL, NULL, 0);
    http_test_advance(t, 200);
    CHECK(http_test_next(to, &res) == 0);
    http_test_advance(t, 800);
    CHECK(http_test_next(to, &res) == 1);
    CHECK(res.status == 200);
    /* counted */
    static char m[256 * 1024];
    size_t ml = http_metrics_write(m, sizeof m);
    CHECK(ml < sizeof m && strstr(m, "cerveur_limit_events_total{event=\"route_timeout\"} 3\n"));
    http_test_stop(t);

    /* checked at startup: a waiting hook without its task size, a negative timeout */
    static const http_hooks no_size = {.before_async = hk_waiter};
    static const http_hooks* const no_size_list[] = {&no_size, NULL};
    static const http_route bad1[] = {{"GET", "/", .handle = h_who, .hooks = no_size_list}, {0}};
    static const http_route bad2[] = {{"GET", "/", .handle = h_who, .timeout_ms = -1}, {0}};
    CHECK(http_test_start(&cfg, bad1) == NULL);
    CHECK(http_test_start(&cfg, bad2) == NULL);
}

/* ---- multipart/form-data uploads ---- */
static char g_mp_file[400000];            /* the data of the last part with a filename */
static size_t g_mp_file_len;
static int g_mp_final;
/* Answers one line per part: "name=data" for fields, "name(filename,type)=length"
   for files; the error's status and text on an error. */
struct mp_task { HTTP_TASK; http_multipart* m; http_str d; int ev; bool file; char out[2048]; size_t on; };
static void mp_out(struct mp_task* t, const char* s, size_t n) {
    if (t->on + n < sizeof t->out) memcpy(t->out + t->on, s, n), t->on += n;
}
static int s_mp(void* p) {
    struct mp_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        t->m = http_multipart_begin(x, http_route_data(x));
        if (!t->m) { http_respond(x, 400, "text/plain", "not multipart", 13); cco_return; }
        for (;;) {
            cco_await(http_multipart_ready(x, t->m));
            t->ev = http_multipart_next(t->m, &t->d);
            if (t->ev == HTTP_MP_PART) {
                if (t->on) mp_out(t, "\n", 1);
                http_str n = http_multipart_name(t->m), f = http_multipart_filename(t->m);
                mp_out(t, n.ptr, n.len);
                t->file = f.ptr != NULL;
                if (t->file) {
                    http_str ct = http_multipart_content_type(t->m);
                    mp_out(t, "(", 1);
                    mp_out(t, f.ptr, f.len);
                    mp_out(t, ",", 1);
                    mp_out(t, ct.ptr ? ct.ptr : "-", ct.ptr ? ct.len : 1);
                    mp_out(t, ")", 1);
                    g_mp_file_len = 0;
                }
                mp_out(t, "=", 1);
            } else if (t->ev == HTTP_MP_DATA) {
                if (t->file) {
                    if (g_mp_file_len + t->d.len <= sizeof g_mp_file)
                        memcpy(g_mp_file + g_mp_file_len, t->d.ptr, t->d.len);
                    g_mp_file_len += t->d.len;
                } else {
                    mp_out(t, t->d.ptr, t->d.len);
                }
            } else {
                break;
            }
        }
        if (t->ev == HTTP_MP_ERROR) {
            http_respondf(x, http_multipart_status(t->m), "text/plain", "%s", http_multipart_error(t->m));
        } else {
            if (t->file) {
                char n[32];
                int k = snprintf(n, sizeof n, "%lu", (unsigned long)g_mp_file_len);
                mp_out(t, n, (size_t)k);
            }
            http_respond(x, 200, "text/plain", t->out, t->on);
        }
    cco_finalize:
        ++g_mp_final;
    }
    return cco_DONE;
}
static void h_mp_field(http_ctx* x) {
    char a[16], b[16];
    bool ha = http_multipart_field(x, "a", a, sizeof a), hb = http_multipart_field(x, "b", b, sizeof b);
    http_respondf(x, 200, "text/plain", "%s|%s", ha ? a : "(none)", hb ? b : "(none)");
}
static const http_multipart_options g_mp_small = {.max_parts = 2, .max_header_size = 100, .max_body = 2000};

static size_t mp_body(char* buf, size_t cap, const char* parts) {   /* parts: already formatted */
    return (size_t)snprintf(buf, cap, "%s", parts);
}

static void test_multipart(void) {
    static const http_route mp_routes[] = {
        {"POST", "/up",    .stream = s_mp, .task_size = sizeof(struct mp_task)},
        {"POST", "/small", .stream = s_mp, .task_size = sizeof(struct mp_task), .data = (void*)&g_mp_small},
        {"POST", "/field", .handle = h_mp_field},
        {0},
    };
    http_server_config cfg;
    http_config_init(&cfg);
    cfg.error_log = "off";
    http_test* t = http_test_start(&cfg, mp_routes);
    CHECK(t != NULL);
    if (!t) return;
    http_test_response res;
    static const char ct[] = "Content-Type: multipart/form-data; boundary=XyZ\r\n";
    static const char form[] =
        "--XyZ\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nhello\r\n"
        "--XyZ\r\nContent-Disposition: form-data; name=\"b\"\r\n\r\nline1\r\nline2\r\n--Xy\r\n"
        "--XyZ\r\nContent-Disposition: form-data; name=\"f\"; filename=\"x.txt\"\r\nContent-Type: text/plain\r\n\r\n"
        "file data\r\n--XyZ--\r\nignored epilogue";
    static const char want[] = "a=hello\nb=line1\r\nline2\r\n--Xy\nf(x.txt,text/plain)=9";

    /* whole */
    CHECK(http_test_request(t, "POST", "/up", ct, form, sizeof form - 1, &res) == 200);
    CHECK_STR(res.body, want);
    CHECK(g_mp_file_len == 9 && memcmp(g_mp_file, "file data", 9) == 0);
    /* chunked, a few bytes at a time */
    for (size_t step = 1; step <= 3; ++step) {
        http_test_conn* c = http_test_connect(t, NULL);
        static const char head[] = "POST /up HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n"
                                   "Content-Type: multipart/form-data; boundary=XyZ\r\n\r\n";
        http_test_send(c, head, sizeof head - 1);
        for (size_t i = 0; i < sizeof form - 1; i += step) {
            size_t n = sizeof form - 1 - i < step ? sizeof form - 1 - i : step;
            char chunk[16];
            int k = snprintf(chunk, sizeof chunk, "%lx\r\n", (unsigned long)n);
            http_test_send(c, chunk, (size_t)k);
            http_test_send(c, form + i, n);
            http_test_send(c, "\r\n", 2);
        }
        http_test_send(c, "0\r\n\r\n", 5);
        CHECK(http_test_next(c, &res) == 1);
        CHECK(res.status == 200);
        CHECK_STR(res.body, want);
        http_test_close(c);
    }

    /* a large file full of near-boundaries */
    static char big[350000];
    size_t bl = 0;
    bl += (size_t)snprintf(big + bl, sizeof big - bl, "--XyZ\r\nContent-Disposition: form-data; name=\"up\"; "
                           "filename=\"../../etc/passwd\"\r\n\r\n");
    size_t data_at = bl, dl = 300000;
    for (size_t i = 0; i < dl; ++i) {
        size_t r = i % 1000;
        big[bl + i] = r < 7 ? "\r\n--XyY"[r] : r >= 500 && r < 504 ? "\r\n--"[r - 500] : g_big[i % sizeof g_big];
    }
    bl += dl;
    bl += (size_t)snprintf(big + bl, sizeof big - bl, "\r\n--XyZ--\r\n");
    CHECK(http_test_request(t, "POST", "/up", ct, big, bl, &res) == 200);
    CHECK_STR(res.body, "up(../../etc/passwd,-)=300000");
    CHECK(g_mp_file_len == dl && memcmp(g_mp_file, big + data_at, dl) == 0);

    /* errors and limits */
    static const struct { const char* path; const char* ctype; const char* body; int status; const char* says; } bad[] = {
        {"/up", "Content-Type: text/plain\r\n", "x", 400, "not multipart"},
        {"/up", "Content-Type: multipart/form-data\r\n", "x", 400, "not multipart"},
        {"/up", "Content-Type: multipart/form-data; boundary=\"\"\r\n", "x", 400, "not multipart"},
        {"/up", "Content-Type: multipart/form-data; boundary=a\rb\r\n", "x", 400, NULL},
        {"/up", ct, "--XyZ\r\nContent-Disposition: form-data; name=a\r\n\r\nno end", 400, "before the closing boundary"},
        {"/up", ct, "--XyZ\r\nContent-Disposition: attachment; name=a\r\n\r\nx\r\n--XyZ--", 400, "isn't form-data"},
        {"/up", ct, "--XyZ\r\nContent-Disposition: form-data\r\n\r\nx\r\n--XyZ--", 400, "no Content-Disposition name"},
        {"/up", ct, "--XyZ\r\nContent-Type: multipart/mixed; boundary=q\r\nContent-Disposition: form-data; name=a\r\n\r\n"
                    "--q--\r\n--XyZ--", 400, "itself multipart"},
        {"/up", ct, "--XyZ\r\n Content-Disposition: form-data; name=a\r\n\r\nx\r\n--XyZ--", 400, "folded"},
        {"/up", ct, "--XyZ\r\nContent-Disposition: form-data; name=a\r\nBad Name: 1\r\n\r\nx\r\n--XyZ--", 400, "isn't a token"},
        {"/up", ct, "--XyZX\r\n\r\n", 400, "after the boundary"},
        {"/up", ct, "--XyZ\nContent-Disposition: form-data; name=a\r\n\r\nx\r\n--XyZ--", 400, "something after"},
        {"/small", ct, "--XyZ\r\nContent-Disposition: form-data; name=a\r\n\r\n1\r\n--XyZ\r\nContent-Disposition: form-data; "
                       "name=b\r\n\r\n2\r\n--XyZ\r\nContent-Disposition: form-data; name=c\r\n\r\n3\r\n--XyZ--", 413, "too many parts"},
        {"/small", ct, "--XyZ\r\nContent-Disposition: form-data; name=a; filename=\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                       "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"\r\n\r\nx\r\n--XyZ--", 400, "too large"},
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        int st = http_test_request(t, "POST", bad[i].path, bad[i].ctype, bad[i].body, strlen(bad[i].body), &res);
        bool ok = st == bad[i].status && (!bad[i].says || str_has(res.body, bad[i].says));
        if (!ok) fprintf(stderr, "  multipart case %d -> %d %.*s\n", (int)i, st, (int)res.body.len, res.body.ptr);
        CHECK(ok);
    }
    /* max_body: 2000 bytes on /small */
    static char over[3000];
    size_t ol = (size_t)snprintf(over, sizeof over, "--XyZ\r\nContent-Disposition: form-data; name=a\r\n\r\n");
    memset(over + ol, 'x', 2500);
    ol += 2500;
    ol += (size_t)snprintf(over + ol, sizeof over - ol, "\r\n--XyZ--");
    CHECK(http_test_request(t, "POST", "/small", ct, over, ol, &res) == 413);

    /* the client stops in the middle: the handler is stopped */
    int finals = g_mp_final;
    http_test_conn* c = http_test_connect(t, NULL);
    static const char part_head[] = "POST /up HTTP/1.1\r\nHost: t\r\nContent-Length: 1000\r\n"
                                    "Content-Type: multipart/form-data; boundary=XyZ\r\n\r\n"
                                    "--XyZ\r\nContent-Disposition: form-data; name=a\r\n\r\nsome";
    http_test_send(c, part_head, sizeof part_head - 1);
    CHECK(http_test_next(c, &res) == 0);
    http_test_close(c);
    http_test_advance(t, 10);
    CHECK(g_mp_final == finals + 1);

    /* buffered handlers: one field */
    CHECK(http_test_request(t, "POST", "/field", ct, form, sizeof form - 1, &res) == 200);
    CHECK_STR(res.body, "hello|(none)");                  /* (b doesn't fit in 16 bytes) */
    CHECK(http_test_request(t, "POST", "/field", "Content-Type: text/plain\r\n", "a=1", 3, &res) == 200);
    CHECK_STR(res.body, "(none)|(none)");
    char small_form[256];
    size_t sl = mp_body(small_form, sizeof small_form,
                        "--XyZ\r\nContent-Disposition: form-data; name=b\r\n\r\nshort\r\n"
                        "--XyZ\r\nContent-Disposition: form-data; name=a\r\n\r\n\r\n--XyZ--");
    CHECK(http_test_request(t, "POST", "/field", ct, small_form, sl, &res) == 200);
    CHECK_STR(res.body, "|short");                        /* an empty field */
    http_test_stop(t);
}

/* ---- the router (the route index, and its fallback) ---- */
static void h_rt(http_ctx* x) {
    static const char* const names[] = {"p", "id", "org", "rest", "a0", "a69"};
    char out[256];
    size_t n = (size_t)snprintf(out, sizeof out, "%s", (const char*)http_route_data(x));
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
        http_str v = http_param(x, names[i]);
        if (v.ptr) n += (size_t)snprintf(out + n, sizeof out - n, " %s=%.*s", names[i], (int)v.len, v.ptr);
    }
    http_respond(x, 200, "text/plain", out, n);
}
static void test_router(void) {
    static const http_route org_routes[] = {
        {"GET", "/x",      .handle = h_rt, .data = "org-x"},
        {NULL,  "/*rest",  .handle = h_rt, .data = "org-rest"},
        {0},
    };
    static http_route routes[80];
    static char pats[70][8];
    int n = 0;
    routes[n++] = (http_route){"GET", "/files/*p", .handle = h_rt, .data = "files-rest"};
    routes[n++] = (http_route){"GET", "/files", .handle = h_rt, .data = "files"};
    routes[n++] = (http_route){"POST", "/u/:id", .handle = h_rt, .data = "u-post"};
    routes[n++] = (http_route){"PUT", "/u/:id", .handle = h_rt, .data = "u-put"};
    routes[n++] = (http_route){.pattern = "/g/:org/", .group = org_routes};
    routes[n++] = (http_route){"GET", "/", .handle = h_rt, .data = "root"};
    for (int i = 0; i < 70; ++i) {          /* a one-segment path has the shape of all 70 */
        snprintf(pats[i], sizeof pats[i], "/:a%d", i);
        routes[n++] = (http_route){i == 69 ? "DELETE" : "GET", pats[i], .handle = h_rt, .data = "a"};
    }
    routes[n] = (http_route){0};
    http_server_config cfg;
    http_config_init(&cfg);
    cfg.error_log = "off";
    http_test* t = http_test_start(&cfg, routes);
    CHECK(t != NULL);
    if (!t) return;
    http_test_response res;
    static const struct { const char* method; const char* path; int status; const char* body; } cases[] = {
        {"GET",    "/files",        200, "files"},
        {"GET",    "/files/",       200, "files-rest p="},
        {"GET",    "/files/a/b%20", 200, "files-rest p=a/b "},
        {"GET",    "/filesx",       200, "a a0=filesx"},         /* (one segment: the 70) */
        {"GET",    "/u/7",          405, NULL},
        {"POST",   "/u/7",          200, "u-post id=7"},
        {"PUT",    "/u/%37",        200, "u-put id=7"},
        {"POST",   "/u/%zz",        200, "u-post id=%zz"},       /* (an invalid escape stays as it is) */
        {"POST",   "/u/",           404, NULL},                  /* a parameter isn't empty */
        {"GET",    "/g/acme/x",     200, "org-x org=acme"},
        {"POST",   "/g/acme/x",     200, "org-rest org=acme rest=x"},
        {"GET",    "/g/acme/",      200, "org-rest org=acme rest="},
        {"GET",    "/g/acme",       404, NULL},
        {"GET",    "/",             200, "root"},
        {"HEAD",   "/",             200, ""},
        {"DELETE", "/zzz",          200, "a a69=zzz"},           /* past 64 candidates: the fallback */
        {"POST",   "/zzz",          405, NULL},
        {"GET",    "/a/b/c",        404, NULL},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        int st = http_test_request(t, cases[i].method, cases[i].path, NULL, NULL, 0, &res);
        bool ok = st == cases[i].status && (!cases[i].body || http_str_eq(res.body, cases[i].body));
        if (!ok) fprintf(stderr, "  router case %d: %s %s -> %d %.*s\n", (int)i, cases[i].method, cases[i].path,
                         st, (int)res.body.len, res.body.ptr);
        CHECK(ok);
    }
    CHECK(http_test_request(t, "DELETE", "/u/7", NULL, NULL, 0, &res) == 405);
    CHECK_STR(http_test_header(&res, "allow"), "POST, PUT");
    CHECK(http_test_request(t, "POST", "/zzz", NULL, NULL, 0, &res) == 405);
    CHECK_STR(http_test_header(&res, "allow"), "GET, DELETE");
    http_test_stop(t);
}

/* ---- buffer sizes: the smallest allowed, and streams that wait (their buffer shrinks) ---- */
static char g_bulk[30000];
struct bulk_task { HTTP_TASK; };
static int s_bulk(void* p) {                    /* one send of HTTP_SEND_MAX bytes */
    struct bulk_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        memset(g_bulk, 'q', sizeof g_bulk);
        http_start(x, 200, "text/plain");
        static char big[HTTP_SEND_MAX];
        memset(big, 'z', sizeof big);
        cco_await(http_send(x, big, sizeof big));
        http_end(x);
    }
    return cco_DONE;
}
struct sse2_task { HTTP_TASK; http_timer tm; int i; };
static int s_sse2(void* p) {                    /* an event, a wait, a 20 KB event, a wait, an event */
    struct sse2_task* t = p;
    http_ctx* x = t->x;
    cco_async (t) {
        http_start(x, 200, "text/event-stream");
        cco_await(http_send(x, "data: one\n\n", 11));
        http_sleep(x, &t->tm, 100);
        cco_await(http_send(x, "data: ", 6));
        cco_await(http_send(x, g_bulk, 20000));
        cco_await(http_send(x, "\n\n", 2));
        http_sleep(x, &t->tm, 100);
        cco_await(http_sendf(x, "data: %s\n\n", "three"));
        http_end(x);
    }
    return cco_DONE;
}
static void test_buffers(void) {
    static const http_route routes[] = {
        {"GET", "/h",    .handle = h_hello},
        {"GET", "/bulk", .stream = s_bulk, .task_size = sizeof(struct bulk_task)},
        {"GET", "/sse",  .stream = s_sse2, .task_size = sizeof(struct sse2_task)},
        {"GET", "/ws",   .websocket = ws_echo, .task_size = sizeof(struct wsecho_task)},
        {0},
    };
    http_server_config cfg;
    http_config_init(&cfg);
    cfg.error_log = "off";
    cfg.in_buffer_size = 4096;
    cfg.out_buffer_size = 8192;
    cfg.header_buffer_size = 2048;
    http_test* t = http_test_start(&cfg, routes);
    CHECK(t != NULL);
    if (!t) return;
    http_test_response res;
    CHECK(http_test_request(t, "GET", "/h", NULL, NULL, 0, &res) == 200);
    char hdr[3100];
    snprintf(hdr, sizeof hdr, "X-Long: %02990d\r\n", 7);
    CHECK(http_test_request(t, "GET", "/h", hdr, NULL, 0, &res) == 431);     /* past 2 KB */
    CHECK(http_test_request(t, "GET", "/bulk", NULL, NULL, 0, &res) == 200);
    CHECK(res.body.len == HTTP_SEND_MAX && res.body.ptr[0] == 'z' && res.body.ptr[HTTP_SEND_MAX - 1] == 'z');

    http_test_conn* c = http_test_connect(t, NULL);
    http_test_send_request(c, "GET", "/sse", NULL, NULL, 0);
    CHECK(http_test_next(c, &res) == 0);
    http_test_advance(t, 150);
    http_test_advance(t, 150);
    CHECK(http_test_next(c, &res) == 1);
    CHECK(res.status == 200 && res.body.len == 11 + 6 + 20000 + 2 + 13);
    CHECK(res.body.len > 20000 && memcmp(res.body.ptr + 17, g_bulk, 20000) == 0);
    CHECK(res.body.len > 13 && memcmp(res.body.ptr + res.body.len - 13, "data: three\n\n", 13) == 0);
    http_test_close(c);

    c = http_test_connect(t, NULL);
    http_test_send_request(c, "GET", "/ws", "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                           "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n", NULL, 0);
    CHECK(http_test_next(c, &res) == 1 && res.status == 101);
    ws_message m;
    static const size_t sizes[] = {5, 3000, 10000, 70000, 7};
    static char msg[70000];
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
        memset(msg, 'a' + (int)i, sizes[i]);
        http_test_ws_send(c, 2, msg, sizes[i]);
        CHECK(http_test_ws_recv(c, &m) == 1);
        CHECK(m.opcode == 2 && m.len == sizes[i] && m.data[0] == 'a' + (int)i && m.data[m.len - 1] == 'a' + (int)i);
        http_test_advance(t, 10);                   /* (it waits: the buffer shrinks) */
    }
    http_test_close(c);
    http_test_stop(t);

    /* out of range */
    http_config_init(&cfg);
    cfg.error_log = "off";
    cfg.out_buffer_size = 4096;
    CHECK(http_test_start(&cfg, routes) == NULL);
}

/* ---- trace context (W3C traceparent) ---- */
static void h_trace(http_ctx* x) {
    http_respondf(x, 200, "text/plain", "%s %s %s", http_trace_id(x), http_span_id(x), http_request_id(x));
}
static bool hex_only(const char* s, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    return s[n] == ' ' || s[n] == 0;
}
static void test_trace(void) {
    static const http_hooks reqid = HTTP_REQUEST_ID_TRACE_HOOKS;
    static const http_hooks* const hooks[] = {&reqid, NULL};
    static const http_route routes[] = {
        {"GET", "/t", .handle = h_trace, .hooks = hooks},
        {"GET", "/plain", .handle = h_hello},
        {0},
    };
    http_server_config cfg;
    http_config_init(&cfg);
    cfg.error_log = "off";
    cfg.trust_proxy = "10.0.0.0/8";
    http_test* t = http_test_start(&cfg, routes);
    CHECK(t != NULL);
    if (!t) return;
    static const char tid[] = "4bf92f3577b34da6a3ce929d0e0e4736", pid[] = "00f067aa0ba902b7";
    static const struct { const char* value; bool kept; } cases[] = {
        {"00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", true},
        {"00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00", true},
        {"01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-later-fields", true},   /* a later version */
        {"01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", true},
        {"01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01x", false},
        {"00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-", false},              /* 00: exactly 55 */
        {"ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", false},
        {"00-4BF92F3577B34DA6A3CE929D0E0E4736-00f067aa0ba902b7-01", false},               /* uppercase */
        {"00-00000000000000000000000000000000-00f067aa0ba902b7-01", false},
        {"00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01", false},
        {"00-4bf92f3577b34da6a3ce929d0e0e473-600f067aa0ba902b7-01", false},              /* a '-' moved */
        {"00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-0g", false},
        {"0-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", false},
        {"00_4bf92f3577b34da6a3ce929d0e0e4736_00f067aa0ba902b7_01", false},
        {"", false},
    };
    http_test_response res;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        http_test_conn* c = http_test_connect(t, "10.1.2.3");
        char hdr[200];
        snprintf(hdr, sizeof hdr, "traceparent: %s\r\n", cases[i].value);
        http_test_send_request(c, "GET", "/t", hdr, NULL, 0);
        CHECK(http_test_next(c, &res) == 1);
        const char* b = res.body.ptr;
        bool ok = res.status == 200 && res.body.len == 32 + 1 + 16 + 1 + 32 && hex_only(b, 32) && hex_only(b + 33, 16)
                  && (memcmp(b, tid, 32) == 0) == cases[i].kept && memcmp(b + 33, pid, 16) != 0
                  && memcmp(b + 50, b, 32) == 0
                  && http_str_eq(http_test_header(&res, "x-request-id"), "") == false
                  && memcmp(http_test_header(&res, "x-request-id").ptr, b, 32) == 0;
        if (!ok) fprintf(stderr, "  trace case %d: %s -> %.*s\n", (int)i, cases[i].value, (int)res.body.len, b);
        CHECK(ok);
        http_test_close(c);
    }
    /* not from a trusted proxy: ignored */
    http_test_conn* c = http_test_connect(t, "192.0.2.7");
    http_test_send_request(c, "GET", "/t", "traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01\r\n",
                           NULL, 0);
    CHECK(http_test_next(c, &res) == 1);
    CHECK(res.body.len > 32 && memcmp(res.body.ptr, tid, 32) != 0 && hex_only(res.body.ptr, 32));
    http_test_close(c);
    /* two traceparent headers: neither */
    c = http_test_connect(t, "10.1.2.3");
    http_test_send_request(c, "GET", "/t", "traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01\r\n"
                           "traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01\r\n", NULL, 0);
    CHECK(http_test_next(c, &res) == 1);
    CHECK(res.body.len > 32 && memcmp(res.body.ptr, tid, 32) != 0);
    http_test_close(c);
    /* two requests without one: two traces */
    char first[33];
    CHECK(http_test_request(t, "GET", "/t", NULL, NULL, 0, &res) == 200 && res.body.len > 32);
    memcpy(first, res.body.ptr, 32);
    CHECK(http_test_request(t, "GET", "/t", NULL, NULL, 0, &res) == 200 && res.body.len > 32);
    CHECK(memcmp(first, res.body.ptr, 32) != 0);
    /* a route without the hook: no X-Request-Id */
    CHECK(http_test_request(t, "GET", "/plain", NULL, NULL, 0, &res) == 200);
    CHECK(http_test_header(&res, "x-request-id").ptr == NULL);
    http_test_stop(t);
}

/* ---- HTTP client against a canned server (a thread with real sockets) ---- */

static tsock g_up_lfd;
static int g_up_port;
static char g_up_last[4096];          /* the last request head (and body) the server got */
static pthread_mutex_t g_up_mu = PTHREAD_MUTEX_INITIALIZER;   /* (sockets order it, but TSan can't see that) */
static char g_up_big[200000];

/* The last request, copied for the test thread. */
static const char* up_last(void) {
    static char copy[sizeof g_up_last];
    pthread_mutex_lock(&g_up_mu);
    memcpy(copy, g_up_last, sizeof copy);
    pthread_mutex_unlock(&g_up_mu);
    return copy;
}

static bool up_send(tsock s, const char* d, size_t n) {
    while (n) {
        int w = (int)send(s, d, (int)n, 0);
        if (w <= 0) return false;
        d += w;
        n -= (size_t)w;
    }
    return true;
}
#define UP_LIT(s, lit) up_send((s), (lit), sizeof(lit) - 1)

static void* up_conn(void* arg) {
    tsock s = (tsock)(intptr_t)arg;
    char buf[65536];
    size_t have = 0;
    int nreq = 0;
    for (;;) {
        char* end;
        while (!(end = (have ? strstr(buf, "\r\n\r\n") : NULL))) {
            if (have >= sizeof buf - 1) goto out;
            int n = (int)recv(s, buf + have, (int)(sizeof buf - 1 - have), 0);
            if (n <= 0) goto out;
            have += (size_t)n;
            buf[have] = 0;
        }
        size_t hl = (size_t)(end - buf) + 4, bl = 0;
        const char* cl = strstr(buf, "Content-Length: ");
        if (cl && cl < end) bl = (size_t)strtoul(cl + 16, NULL, 10);
        while (have < hl + bl) {
            int n = (int)recv(s, buf + have, (int)(sizeof buf - 1 - have), 0);
            if (n <= 0) goto out;
            have += (size_t)n;
            buf[have] = 0;
        }
        char last[sizeof g_up_last];
        snprintf(last, sizeof last, "%.*s", (int)(hl + bl), buf);
        pthread_mutex_lock(&g_up_mu);
        memcpy(g_up_last, last, sizeof last);
        pthread_mutex_unlock(&g_up_mu);
        ++nreq;
        char path[256] = "";
        sscanf(buf, "%*s %255s", path);
        bool head = strncmp(buf, "HEAD ", 5) == 0;
        memmove(buf, buf + hl + bl, have - hl - bl);
        have -= hl + bl;
        buf[have] = 0;
        char out[512];
        if (!strcmp(path, "/hello") || !strcmp(path, "/hello?a=1")) {
            snprintf(out, sizeof out, "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Test: req%d\r\n\r\n%s",
                     nreq, head ? "" : "hello");
            if (!up_send(s, out, strlen(out))) goto out;
        } else if (!strcmp(path, "/head")) {
            if (!UP_LIT(s, "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n")) goto out;
        } else if (!strcmp(path, "/echo")) {
            snprintf(out, sizeof out, "HTTP/1.1 201 Created\r\nContent-Length: %lu\r\n\r\n", (unsigned long)bl);
            if (!up_send(s, out, strlen(out)) || !up_send(s, last + hl, bl)) goto out;
        } else if (!strcmp(path, "/chunked")) {
            if (!UP_LIT(s, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n")) goto out;
            if (!UP_LIT(s, "4\r\ndefg\r\n0\r\nX-Trailer: t\r\n\r\n")) goto out;
        } else if (!strcmp(path, "/early")) {
            if (!UP_LIT(s, "HTTP/1.1 103 Early Hints\r\nLink: </a.css>\r\n\r\n"
                           "HTTP/1.1 200 OK\r\nX-Test: final\r\nContent-Length: 2\r\n\r\nok")) goto out;
        } else if (!strcmp(path, "/early-length")) {     /* a 1xx has no body, even with a length */
            if (!UP_LIT(s, "HTTP/1.1 102 Processing\r\nContent-Length: 4\r\n\r\n"
                           "HTTP/1.1 200 OK\r\nX-Test: final\r\nContent-Length: 2\r\n\r\nok")) goto out;
        } else if (!strcmp(path, "/close")) {
            UP_LIT(s, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nuntil the end");
            goto out;
        } else if (!strcmp(path, "/short")) {
            UP_LIT(s, "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc");
            goto out;
        } else if (!strcmp(path, "/big")) {
            if (!UP_LIT(s, "HTTP/1.1 200 OK\r\nContent-Length: 200000\r\n\r\n")) goto out;
            if (!up_send(s, g_up_big, sizeof g_up_big)) goto out;
        } else if (!strcmp(path, "/bad")) {
            UP_LIT(s, "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello!");
            goto out;
        } else if (!strcmp(path, "/hugehead")) {
            if (!UP_LIT(s, "HTTP/1.1 200 OK\r\nX-Big: ")) goto out;
            static char xs[512];
            memset(xs, 'x', sizeof xs);
            for (int i = 0; i < 40; ++i)
                if (!up_send(s, xs, sizeof xs)) goto out;
            UP_LIT(s, "\r\nContent-Length: 0\r\n\r\n");
            goto out;
        } else if (!strcmp(path, "/slow")) {
            char tmp[16];
            recv(s, tmp, sizeof tmp, 0);              /* until the client gives up */
            goto out;
        } else if (!strcmp(path, "/garbage")) {
            UP_LIT(s, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokEXTRA");
        } else {
            if (!UP_LIT(s, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")) goto out;
        }
    }
out:
    tclose(s);
    return NULL;
}

static void* up_accept(void* arg) {
    (void)arg;
    for (;;) {
        tsock s = accept(g_up_lfd, NULL, NULL);
#ifdef _WIN32
        if (s == INVALID_SOCKET) break;
#else
        if (s < 0) break;
#endif
        pthread_t th;
        if (pthread_create(&th, NULL, up_conn, (void*)(intptr_t)s) == 0) pthread_detach(th);
        else tclose(s);
    }
    return NULL;
}

static bool up_start(void) {
#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
#endif
    for (size_t i = 0; i < sizeof g_up_big; ++i) g_up_big[i] = (char)('a' + i % 26);
    g_up_lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    if (bind(g_up_lfd, (struct sockaddr*)&a, sizeof a) != 0 || listen(g_up_lfd, 64) != 0 ||
        getsockname(g_up_lfd, (struct sockaddr*)&a, &al) != 0) return false;
    g_up_port = ntohs(a.sin_port);
    pthread_t th;
    if (pthread_create(&th, NULL, up_accept, NULL) != 0) return false;
    pthread_detach(th);
    return true;
}

static int client_run(http_test* t, http_client_options o, const char* path) {
    static char url[300];
    if (path) {
        snprintf(url, sizeof url, "http://127.0.0.1:%d%s", g_up_port, path);
        o.url = url;
    }
    g_clo = o;
    g_clr.status = -1;
    g_clr.error[0] = g_clr.xtest[0] = 0;
    g_clr.len = 0;
    http_test_response res;
    CHECK(http_test_request(t, "GET", "/client", NULL, NULL, 0, &res) == 200);
    if (getenv("CLDBG")) fprintf(stderr, "  %s -> %d [%s]\n", path ? path : o.url, g_clr.status, g_clr.error);
    return g_clr.status;
}
#define BODY_IS(lit) (g_clr.len == sizeof(lit) - 1 && memcmp(g_clr.body, (lit), g_clr.len) == 0)

static void test_client(void) {
    if (!up_start()) { CHECK(!"canned server"); return; }
    g_clr.body = malloc(300000);
    http_test* t = start();

    CHECK(client_run(t, (http_client_options){0}, "/hello") == 200);
    CHECK(BODY_IS("hello"));
    CHECK(!strcmp(g_clr.xtest, "req1"));
    char host[64];
    snprintf(host, sizeof host, "Host: 127.0.0.1:%d\r\n", g_up_port);
    const char* last = up_last();
    CHECK(strstr(last, "GET /hello HTTP/1.1\r\n") == last && strstr(last, host));
    {   /* traceparent: 00-<32 hex>-<16 hex>-<2 hex> */
        const char* tp = strstr(last, "traceparent: 00-");
        CHECK(tp && strlen(tp) > 71 && tp[48] == '-' && tp[65] == '-' && !strncmp(tp + 66, "00\r\n", 4));
    }
    /* the same connection again, from the pool */
    CHECK(client_run(t, (http_client_options){0}, "/hello?a=1") == 200);
    CHECK(!strcmp(g_clr.xtest, "req2"));
    CHECK(client_run(t, (http_client_options){.method = "HEAD"}, "/head") == 200);
    CHECK(g_clr.len == 0 && !g_clr.error[0]);
    CHECK(client_run(t, (http_client_options){0}, "/hello") == 200);   /* in step after HEAD */
    CHECK(BODY_IS("hello"));

    CHECK(client_run(t, (http_client_options){.method = "POST", .headers = "Content-Type: text/plain\r\nX-A: 1\r\n",
                                              .body = "posted", .body_len = 6}, "/echo") == 201);
    CHECK(BODY_IS("posted"));
    last = up_last();
    CHECK(strstr(last, "POST /echo HTTP/1.1\r\n") && strstr(last, "X-A: 1\r\n")
          && strstr(last, "Content-Length: 6\r\n"));
    CHECK(client_run(t, (http_client_options){.method = "POST"}, "/echo") == 201);   /* empty body */
    CHECK(strstr(up_last(), "Content-Length: 0\r\n") != NULL);
    CHECK(client_run(t, (http_client_options){0}, "/chunked") == 200);
    CHECK(BODY_IS("abcdefg"));
    CHECK(client_run(t, (http_client_options){0}, "/early") == 200);
    CHECK(BODY_IS("ok") && !strcmp(g_clr.xtest, "final"));
    CHECK(client_run(t, (http_client_options){0}, "/early-length") == 200);
    CHECK(BODY_IS("ok") && !strcmp(g_clr.xtest, "final"));
    CHECK(client_run(t, (http_client_options){0}, "/close") == 200);
    CHECK(BODY_IS("until the end"));
    CHECK(client_run(t, (http_client_options){0}, "/missing") == 404);
    CHECK(client_run(t, (http_client_options){0}, "/garbage") == 200);   /* extra bytes: not reused */
    CHECK(BODY_IS("ok"));
    CHECK(client_run(t, (http_client_options){0}, "/hello") == 200);
    CHECK(client_run(t, (http_client_options){0}, "/big") == 200);
    CHECK(g_clr.len == 200000 && g_clr.body[199999] == (char)('a' + 199999 % 26));

    /* streamed */
    CHECK(client_run(t, (http_client_options){.stream = true}, "/big") == 200);
    CHECK(g_clr.len == 200000 && g_clr.pieces >= 4 && g_clr.body[123456] == (char)('a' + 123456 % 26));
    CHECK(client_run(t, (http_client_options){.stream = true}, "/chunked") == 200);
    CHECK(BODY_IS("abcdefg"));
    CHECK(client_run(t, (http_client_options){.stream = true}, "/short") == 0);
    CHECK(strstr(g_clr.error, "closed") != NULL);

    /* failures */
    CHECK(client_run(t, (http_client_options){.max_body = 1000}, "/big") == 0);
    CHECK(strstr(g_clr.error, "max_body") != NULL);
    CHECK(client_run(t, (http_client_options){0}, "/short") == 0);
    CHECK(strstr(g_clr.error, "closed before the end") != NULL);
    CHECK(client_run(t, (http_client_options){0}, "/bad") == 0);
    CHECK(client_run(t, (http_client_options){0}, "/hugehead") == 0);
    CHECK(strstr(g_clr.error, "too large") != NULL);
    CHECK(client_run(t, (http_client_options){.timeout_ms = 300}, "/slow") == 0);
    CHECK(strstr(g_clr.error, "timed out") != NULL);
    CHECK(client_run(t, (http_client_options){.url = "http://127.0.0.1:1/"}, NULL) == 0);
    CHECK(g_clr.error[0] != 0);
    static const char* const bad_urls[] = {
        "https://example.com/", "ftp://x/", "http://", "http:///x", "http://user:pw@127.0.0.1/",
        "http://127.0.0.1:0/", "http://127.0.0.1:65536/", "http://127.0.0.1:8a/", "http://a b/",
        "http://127.0.0.1/a b", "http://127.0.0.1/a\r\nX: y", "http://[::1/", "http://[zz]/", "http://[]:80/", NULL,
    };
    for (size_t i = 0; i < sizeof bad_urls / sizeof bad_urls[0]; ++i) {
        CHECK(client_run(t, (http_client_options){.url = bad_urls[i]}, NULL) == 0);
        CHECK(g_clr.error[0] != 0);
    }
    static const char* const bad_headers[] = {
        "X-A: 1", "X-A: 1\r\nX-B: 2", "Host: other\r\n", "content-length: 5\r\n", "Transfer-Encoding: chunked\r\n",
        "Connection: close\r\n", "X A: 1\r\n", ": 1\r\n", "X-A: 1\nX-B: 2\r\n", "X-A: \x01\r\n", "NoColon\r\n",
    };
    for (size_t i = 0; i < sizeof bad_headers / sizeof bad_headers[0]; ++i)
        CHECK(client_run(t, (http_client_options){.headers = bad_headers[i]}, "/hello") == 0);
    CHECK(client_run(t, (http_client_options){.method = "GE T"}, "/hello") == 0);
    CHECK(client_run(t, (http_client_options){.method = "GET\r\n"}, "/hello") == 0);
    CHECK(client_run(t, (http_client_options){0}, "/hello") == 200);   /* still fine */
    http_test_stop(t);
    free(g_clr.body);
}

int main(void) {
    for (size_t i = 0; i < sizeof g_big; ++i) g_big[i] = (char)('a' + (i * 7 + i / 251) % 26);
    files_setup();
    struct { const char* name; void (*fn)(void); } tests[] = {
        {"basics", test_basics}, {"streaming", test_streaming}, {"clock", test_clock},
        {"connections", test_connections}, {"websocket", test_websocket}, {"pubsub", test_pubsub},
        {"metrics", test_metrics}, {"helpers", test_helpers}, {"send_more", test_send_more},
        {"static", test_static}, {"precompressed", test_static_precompressed}, {"reload", test_reload},
        {"waiting_hooks", test_waiting_hooks}, {"multipart", test_multipart}, {"router", test_router}, {"buffers", test_buffers}, {"trace", test_trace},
        {"client", test_client},
#ifdef HTTP_DEBUG
        {"debug", test_debug},
#endif
    };
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; ++i) {
        int before = g_failed;
        tests[i].fn();
        printf("%s %s\n", g_failed == before ? "ok  " : "FAIL", tests[i].name);
    }
    files_cleanup();
    printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
