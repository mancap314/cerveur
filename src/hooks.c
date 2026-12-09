/*
 * src/hooks.c - hooks (middleware) around handlers, application state,
 * per-request slots, and the checks of route tables at startup.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
/* ======================================================================== */
/* Hooks                                                                    */
/* ======================================================================== */
/*
 * A request's hooks are collected once into x->hooks: the server's when its
 * head arrives (so `after` sees every request, 404s included), then the
 * matched route's groups' and its own. Without any configured, nhooks stays
 * 0 and every call below returns at once.
 */

static void hooks_add(http_ctx* x, const http_hooks* const* list) {
    for (; list && *list; ++list) {
        if (x->nhooks < MAX_HOOKS) x->hooks[x->nhooks++] = *list;   /* (checked at startup) */
        if ((*list)->before_async) x->hooks_wait = true;
    }
}

/* The request's head arrived (or was refused): it counts from now on. */
static void hooks_begin(http_ctx* x) {
    x->hooks_begun = true;
    hooks_add(x, g_cfg.hooks);
}

/* Add the hooks of the matched route (or the preflight's) and its groups. */
static void hooks_route(http_ctx* x) {
    const http_route* rt = x->route ? x->route : x->preflight;
    if (!rt) return;
    for (int i = 0; i < x->nchain; ++i) hooks_add(x, x->chain[i]->hooks);
    hooks_add(x, rt->hooks);
}

/* Run one hook set's `before` (its before_async, if any, is run by the
   connection loop, src/connection.c); HTTP_DONE if it responded. */
static http_hook_result hook_before(http_ctx* x, const http_hooks* h) {
    if (!h->before) return HTTP_NEXT;
    x->hook_arg = h->arg;
    http_hook_result r = h->before(x);
    x->hook_arg = NULL;
    return r;
}

/* The response head is about to be written. */
static void hooks_head(http_ctx* x, int status) {
    if (!x->nhooks || x->in_head_hooks || x->head_sent) return;
    x->in_head_hooks = true;                    /* (a hook that responds doesn't recurse) */
    const void* running = x->hook_arg;          /* (a hook responding: its arg, kept) */
    for (int i = 0; i < x->nhooks; ++i) {
        const http_hooks* h = x->hooks[i];
        if (!h->on_response_head) continue;
        x->hook_arg = h->arg;
        h->on_response_head(x, status);
    }
    x->hook_arg = running;
    x->in_head_hooks = false;
}

/* The request is over (request_done, src/metrics.c): run the `after`
   hooks, innermost first. */
static void hooks_after(struct conn* c, http_ctx* x, const char* outcome, int64_t dur_us) {
    if (!x->nhooks || !g_after_hooks) return;
    http_request_info info = {
        .status = x->status,
        .bytes_in = c->rx_total - x->rx_start,
        .bytes_out = c->tx_total - x->tx_start,
        .duration_us = dur_us,
        .outcome = outcome,
    };
    for (int i = x->nhooks - 1; i >= 0; --i) {
        const http_hooks* h = x->hooks[i];
        if (!h->after) continue;
        x->hook_arg = h->arg;
        h->after(x, &info);
    }
    x->hook_arg = NULL;
}

/* How a request that didn't finish normally ended (cco_finalize). */
static int early_outcome(const struct conn* c) {
    if (c->r->stopping) return OUT_SHUTDOWN;
    if (c->too_slow) return OUT_TOO_SLOW;
    if (c->timed_out) return OUT_TIMEOUT;
    if (c->reset) return OUT_LIMIT;
    return OUT_CLIENT_GONE;
}

/* ---- Application state, route data, per-request slots ---- */

void* http_app(const http_ctx* x) { (void)x; return g_cfg.app; }

void* http_route_data(const http_ctx* x) {
    if (x->route && x->route->data) return x->route->data;
    for (int i = x->nchain - 1; i >= 0; --i)
        if (x->chain[i]->data) return x->chain[i]->data;
    return NULL;
}

const void* http_hook_arg(const http_ctx* x) { return x->hook_arg; }

static _Atomic int g_nlocals;

int http_local_key(void) {
    int k = atomic_fetch_add(&g_nlocals, 1);
    return k < HTTP_LOCALS ? k : -1;
}
void http_local_set(http_ctx* x, int key, void* value) {
    if (key < 0 || key >= HTTP_LOCALS) return;
    x->locals[key] = value;
    x->locals_set |= (uint8_t)(1u << key);
}
void* http_local_get(const http_ctx* x, int key) {
    return key >= 0 && key < HTTP_LOCALS && (x->locals_set >> key & 1) ? x->locals[key] : NULL;
}

/* ======================================================================== */
/* Route tables: checked at startup                                         */
/* ======================================================================== */

static int count_hooks(const http_hooks* const* list) {
    int n = 0;
    for (; list && *list; ++list) ++n;
    return n;
}

static bool hooks_have_after(const http_hooks* const* list) {
    for (; list && *list; ++list)
        if ((*list)->after) return true;
    return false;
}

/* Hook sets that wait need room for their task. */
static bool hooks_check(const http_hooks* const* list) {
    for (; list && *list; ++list)
        if ((*list)->before_async && (*list)->before_task_size < sizeof(struct http_task)) return false;
    return true;
}

/* Check a route table (recursively): every mistake is reported, so a bad
   table stops the server at startup rather than misrouting requests. Also
   notes whether any `after` hook exists. `where` names the enclosing groups,
   for the messages. */
static bool routes_check(const http_route* table, int depth, int nhooks, const char* where) {
    bool ok = true;
    for (const http_route* rt = table; rt->pattern; ++rt) {
        const char* pat = rt->pattern;
        int handlers = !!rt->handle + !!rt->stream + !!rt->websocket;
        #define ROUTE_ERR(...) do { fprintf(stderr, "route %s%s: ", where, pat); \
                                    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); ok = false; } while (0)
        if (pat[0] != '/') ROUTE_ERR("the pattern must start with '/'");
        for (const char* p = pat; *p; ++p) {
            if (*p != ':' && *p != '*') continue;
            if (p == pat || p[-1] != '/') ROUTE_ERR("':' and '*' must start a path segment");
            if (!p[1] || p[1] == '/') ROUTE_ERR("a parameter needs a name");
            if (*p == '*' && (strchr(p, '/') || rt->group)) ROUTE_ERR("'*' only in the last segment of a route");
        }
        int n = nhooks + count_hooks(rt->hooks);
        if (n > MAX_HOOKS) ROUTE_ERR("more than %d hook sets apply here", MAX_HOOKS);
        if (!hooks_check(rt->hooks)) ROUTE_ERR("a hook set with before_async needs before_task_size "
                                               "(at least the HTTP_TASK fields)");
        if (rt->timeout_ms < 0) ROUTE_ERR("timeout_ms can't be negative");
        if (rt->timeout_ms > 0) g_route_timeouts = true;
        if (hooks_have_after(rt->hooks)) g_after_hooks = true;
        if (rt->group) {
            if (handlers || rt->method) ROUTE_ERR("a group has no method or handler of its own");
            if (pat[strlen(pat) - 1] != '/') ROUTE_ERR("a group's pattern must end with '/'");
            if (depth + 1 > MAX_GROUP_DEPTH) ROUTE_ERR("groups nest at most %d deep", MAX_GROUP_DEPTH);
            else {
                char inner[256];            /* where + the pattern without its '/' (for messages) */
                size_t a = strlen(where), b = strlen(pat) - 1;
                if (a > 127) a = 127;
                if (b > 127) b = 127;
                memcpy(inner, where, a);
                memcpy(inner + a, pat, b);
                inner[a + b] = 0;
                if (!routes_check(rt->group, depth + 1, n, inner)) ok = false;
            }
        } else {
            if (handlers != 1) ROUTE_ERR("needs exactly one of handle, stream, websocket");
            if ((rt->stream || rt->websocket) && rt->task_size < sizeof(struct http_task))
                ROUTE_ERR("task_size must be at least the HTTP_TASK fields (sizeof its task struct)");
        }
        for (const http_route* prev = table; prev < rt; ++prev)
            if (strcmp(prev->pattern, pat) == 0 && !!prev->group == !!rt->group
                && (prev->method == rt->method || (prev->method && rt->method && strcmp(prev->method, rt->method) == 0)))
                ROUTE_ERR("appears twice in the same table");
        #undef ROUTE_ERR
    }
    return ok;
}
