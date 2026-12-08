/*
 * bench/router.c - the cost of finding a route, against the number of routes:
 * the route index (what the server uses) and the plain walk through the
 * table (what it used before 0.5, kept as the fallback). SPDX-License-Identifier: MIT
 *
 *   gcc -std=gnu11 -O2 -pthread -Illhttp/include bench/router.c \
 *       llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c -o router [-lws2_32]
 *   ./router
 *
 * Tables like a REST API: for each resource N, "GET /resN" and
 * "GET /resN/:id". The requests ask for every route in turn (half with an
 * id to decode), plus one path in ten that matches nothing (404).
 */
#define SERVER_NO_MAIN
#include "../server.c"

static void bench_handle(http_ctx* x) { (void)x; }

static double bench(http_ctx* x, bool indexed, char (*paths)[32], int npaths, int rounds) {
    struct route_search s;
    int64_t t0 = now_ns();
    long found = 0;
    for (int r = 0; r < rounds; ++r)
        for (int i = 0; i < npaths; ++i) {
            x->path = (http_str){paths[i], strlen(paths[i])};
            x->nparams = 0;
            x->arena_len = 0;
            s.alen = 0;
            s.allow[0] = 0;
            s.path_match = NULL;
            found += (indexed ? find_route_indexed(x, &s) : find_route(x, g_routes, 0, 0, &s)) != NULL;
        }
    int64_t t1 = now_ns();
    if (found == 0) fprintf(stderr, "nothing found?\n");
    return (double)(t1 - t0) / ((double)rounds * npaths);
}

int main(void) {
    static const int sizes[] = {10, 100, 1000};
    http_ctx* x = calloc(1, sizeof *x + (size_t)g_hdr_cap);
    if (!x) return 1;
    x->method = (http_str){"GET", 3};
    printf("%-8s %14s %14s\n", "routes", "index (ns)", "table walk (ns)");
    for (size_t k = 0; k < sizeof sizes / sizeof sizes[0]; ++k) {
        int n = sizes[k];
        http_route* table = calloc((size_t)n + 1, sizeof *table);
        char (*pats)[32] = calloc((size_t)n, 32);
        int npaths = n + n / 10;
        char (*paths)[32] = calloc((size_t)npaths, 32);
        if (!table || !pats || !paths) return 1;
        for (int i = 0; i < n; ++i) {
            snprintf(pats[i], 32, i % 2 ? "/res%d/:id" : "/res%d", i / 2);
            table[i] = (http_route){"GET", pats[i], .handle = bench_handle};
            snprintf(paths[i], 32, i % 2 ? "/res%d/42" : "/res%d", i / 2);
        }
        for (int i = n; i < npaths; ++i) snprintf(paths[i], 32, "/missing%d", i);
        g_routes = table;
        rt_index_build(table);
        if (!g_rt_ready) return 1;
        int rounds = 2000000 / npaths + 1;
        double best_i = 1e9, best_w = 1e9;
        for (int rep = 0; rep < 5; ++rep) {             /* best of 5, alternating */
            double a = bench(x, true, paths, npaths, rounds);
            double b = bench(x, false, paths, npaths, n >= 1000 ? rounds / 10 + 1 : rounds);
            if (a < best_i) best_i = a;
            if (b < best_w) best_w = b;
        }
        printf("%-8d %14.1f %14.1f\n", n, best_i, best_w);
        rt_index_free();
        free(table), free(pats), free(paths);
    }
    free(x);
    return 0;
}
