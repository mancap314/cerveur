// example.cpp - using the server from C++.
// Copyright (c) 2026 Manuel Capel. SPDX-License-Identifier: MIT
//
// The server is written in C; this is the only C++ file in the project. It is
// here only to show, and check, that server.h can be used from a C++
// program: CI compiles it with g++ and clang++ on every push, so a change
// that breaks C++ compatibility (e.g. in the coroutine macros, see the
// __cplusplus part of server.h) fails the build. It is not part of the server.
//
// Build (Linux; on Windows add -lws2_32, e.g. from Git Bash with MinGW-w64):
//   gcc -c -O2 -pthread -Illhttp/include -DSERVER_NO_MAIN server.c llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c
//   g++ -std=c++17 -O2 -pthread -Illhttp/include example.cpp server.o api.o http.o llhttp.o -o example
// Run:   ./example 8080     then: curl localhost:8080/hello/you
//                                  curl -N 'localhost:8080/count?n=5'
//                                  curl -H 'X-Token: s3cret' localhost:8080/admin/stats
#include "server.h"

#include <atomic>
#include <string>

// Application state, reached from handlers with http_app(x) instead of globals.
struct app_state {
    std::string greeting;
    std::atomic<long> hellos{0};
};

// Buffered handler: a plain function, or a lambda without captures.
static void hello(http_ctx* x) {
    app_state* app = static_cast<app_state*>(http_app(x));
    app->hellos++;
    http_str name = http_param(x, "name");
    std::string body = app->greeting + ", " + std::string(name.ptr, name.len) + "!\n";
    http_respond(x, 200, "text/plain", body.data(), body.size());
}

// A hook guarding a group of routes: it answers instead of the handler when
// the token is missing. Its configuration comes through http_hooks.arg.
static http_hook_result require_token(http_ctx* x) {
    const char* token = static_cast<const char*>(http_hook_arg(x));
    if (!http_str_eq(http_header_get(x, "x-token"), token)) {
        http_respond(x, 403, "text/plain", "forbidden\n", 10);
        return HTTP_DONE;
    }
    return HTTP_NEXT;
}

// GET /admin/stats: in the group; its route data names the section.
static void admin_stats(http_ctx* x) {
    app_state* app = static_cast<app_state*>(http_app(x));
    http_respondf(x, 200, "text/plain", "%s: %ld greetings\n",
                  static_cast<const char*>(http_route_data(x)), app->hellos.load());
}

// Streaming handler: an STC coroutine. State that must survive a cco_await
// lives in the task struct (it starts with HTTP_TASK), and the body has no
// initialized declarations between cco_async and the awaits (C++ doesn't
// allow jumping over them).
struct count_task { HTTP_TASK; long i, n; http_timer tick; };

static int count(void* p) {
    count_task* t = static_cast<count_task*>(p);
    http_ctx* x = t->x;
    cco_async (t) {
        char buf[32];
        t->n = http_query(x, "n", buf, sizeof buf) ? std::stol(buf) : 3;
        http_start(x, 200, "text/plain");
        for (t->i = 1; t->i <= t->n; ++t->i) {
            cco_await(http_sendf(x, "%ld\n", t->i));
            http_sleep(x, &t->tick, 500);           // one number every half second
        }
        http_end(x);
    }
    return cco_DONE;
}

// WebSocket handler: echo every message back.
struct echo_task { HTTP_TASK; ws_message m; };

static int ws_echo(void* p) {
    echo_task* t = static_cast<echo_task*>(p);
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

// Fields in order: method, pattern, handle, stream, websocket, task_size,
// body_limit, rate_limit, rate_burst, hooks, data, group (C++17 has no
// designated initializers, so routes list them in order).
static const http_hooks token_check = {require_token, nullptr, nullptr, "s3cret", nullptr, 0};
static const http_hooks* const admin_hooks[] = {&token_check, nullptr};

static const http_route admin_routes[] = {
    {"GET", "/stats", admin_stats, nullptr, nullptr, 0, 0, 0, 0, nullptr, const_cast<char*>("greetings")},
    {},
};

static const http_route routes[] = {
    {"GET", "/hello/:name", hello},
    {"GET", "/", [](http_ctx* x) { http_respondf(x, 200, "text/plain", "try /hello/you\n"); }},
    {"GET", "/count", nullptr, count, nullptr, sizeof(count_task)},
    {"GET", "/ws/echo", nullptr, nullptr, ws_echo, sizeof(echo_task)},
    {nullptr, "/admin/", nullptr, nullptr, nullptr, 0, 0, 0, 0, admin_hooks, nullptr, admin_routes},
    {},
};

int main(int argc, char* argv[]) {
    static app_state app;
    app.greeting = "Hello";

    // Settings: defaults, then the command line (--help lists the options).
    http_server_config cfg;
    http_config_init(&cfg);
    int rc = http_config_parse_args(&cfg, argc, argv);
    if (rc >= 0) return rc;                     // --help, --print-config, or a bad option
    cfg.app = &app;
    return http_server_run(&cfg, routes);
}
