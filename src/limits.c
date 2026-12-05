/*
 * src/limits.c - limits against resource exhaustion: connections and request
 * rates per client address, minimum transfer rates.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
/* ======================================================================== */
/* Per-address table                                                        */
/* ======================================================================== */
/*
 * One table shared by every reactor counts each client address's open
 * connections (max_connections_per_ip) and holds its rate-limit state
 * (rate_limit, and each route's own limit, in separate entries).
 *
 *   - Fixed size (IPT_STRIPES x IPT_WAYS entries, about 3 MB), allocated only
 *     if a per-address limit is configured. It never grows, so a flood of
 *     addresses can't make it use more memory.
 *   - Split into stripes, each with its own lock, so reactors rarely contend.
 *     The locks are spin locks: what they guard takes a few dozen
 *     instructions. Connection counts change only on accept and close; the
 *     rate limit takes one lock per request, and only when it's turned on.
 *   - An address has a fixed set of IPT_PROBES slots in its stripe. A new one
 *     takes a free slot, or replaces the least recently used entry that holds
 *     nothing (no connections, rate state back to neutral). If every slot is
 *     busy the address isn't tracked and is let through: counted as
 *     address_table_full, while max_connections still bounds the total.
 *   - IPv6 addresses are grouped by ipv6_prefix (/64 by default): one client
 *     usually owns a whole /64.
 */
#define IPT_STRIPES 256
#define IPT_WAYS    256
#define IPT_PROBES  8

struct ipt_entry {
    ipaddr key;
    uint16_t scope;            /* 0: connections and the server-wide rate; n: route n - 1 */
    bool used;
    int conns;                 /* open connections from this address */
    int64_t tat_us;            /* GCRA "theoretical arrival time" of the next request */
    int64_t last_ms;           /* last use, to pick which entry to replace */
    uint32_t gen;              /* bumped each time the slot gets a new owner (rl_cache) */
};
struct ipt_stripe {
    atomic_flag lock;
    struct ipt_entry e[IPT_WAYS];
};

static void ipt_lock(struct ipt_stripe* st) {
    while (atomic_flag_test_and_set_explicit(&st->lock, memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
}
static void ipt_unlock(struct ipt_stripe* st) { atomic_flag_clear_explicit(&st->lock, memory_order_release); }
static struct ipt_stripe* g_ipt;   /* NULL: no per-address limit configured */

/* Routes with their own rate limit (in any group), numbered for the table:
   route i counts under scope i + 1. */
#define MAX_RATE_ROUTES 1024
static const http_route* g_rate_routes[MAX_RATE_ROUTES];
static int g_nrate_routes;

static void rate_routes_collect(const http_route* table) {
    for (const http_route* rt = table; rt && rt->pattern; ++rt) {
        if (rt->group) rate_routes_collect(rt->group);
        else if (rt->rate_limit > 0 && g_nrate_routes < MAX_RATE_ROUTES) g_rate_routes[g_nrate_routes++] = rt;
    }
}

static int rate_route_scope(const http_route* rt) {
    for (int i = 0; i < g_nrate_routes; ++i)
        if (g_rate_routes[i] == rt) return i + 1;
    return 0;
}

static bool ipt_needed(const http_route* routes) {
    g_nrate_routes = 0;
    rate_routes_collect(routes);
    return g_cfg.max_connections_per_ip > 0 || g_cfg.rate_limit > 0 || g_nrate_routes > 0;
}

static bool ipt_init(void) {
    g_ipt = calloc(IPT_STRIPES, sizeof *g_ipt);
    if (!g_ipt) return false;
    for (int i = 0; i < IPT_STRIPES; ++i) atomic_flag_clear(&g_ipt[i].lock);
    return true;
}

static void ipt_free(void) {
    if (!g_ipt) return;
    free(g_ipt);
    g_ipt = NULL;
}

/* The key an address is counted under: IPv6 cut to its prefix. */
static void ip_group(const ipaddr* a, ipaddr* out) {
    *out = *a;
    if (ip_is_v4(a) || g_cfg.ipv6_prefix >= 128) return;
    int full = g_cfg.ipv6_prefix / 8, rest = g_cfg.ipv6_prefix % 8;
    if (rest) out->b[full++] &= (uint8_t)(0xFF << (8 - rest));
    memset(out->b + full, 0, (size_t)(16 - full));
}

/* The key as two 64-bit words (cheaper to hash and compare than 16 bytes). */
static void ipt_words(const ipaddr* k, uint64_t w[2]) { memcpy(w, k->b, 16); }

static uint32_t ipt_hash(const ipaddr* k, int scope) {
    uint64_t w[2];
    ipt_words(k, w);
    uint64_t h = (w[0] ^ (w[1] * 0x9E3779B97F4A7C15u) ^ (uint64_t)scope) * 0xFF51AFD7ED558CCDu;
    return (uint32_t)(h >> 32) ^ (uint32_t)h;
}

/* The entry for (k, scope) in its stripe (locked by the caller), claiming a
   slot for a new one. NULL if all of its slots are busy. Entries are replaced
   but never emptied, and a new key takes the first empty slot of its probe
   sequence, so the search can stop at the first empty one. */
static struct ipt_entry* ipt_slot(struct ipt_stripe* st, uint32_t h, const ipaddr* k, int scope,
                                  int64_t now_ms) {
    struct ipt_entry* victim = NULL;
    int start = (int)((h >> 8) % IPT_WAYS);
    uint64_t kw[2], ew[2];
    ipt_words(k, kw);
    for (int i = 0; i < IPT_PROBES; ++i) {
        struct ipt_entry* e = &st->e[(start + i) % IPT_WAYS];
        if (!e->used) { victim = e; break; }
        ipt_words(&e->key, ew);
        if (e->scope == scope && ew[0] == kw[0] && ew[1] == kw[1]) {
            e->last_ms = now_ms;
            return e;
        }
        if (e->conns == 0 && e->tat_us <= now_ms * 1000 && (!victim || e->last_ms < victim->last_ms))
            victim = e;                         /* holds nothing: may be replaced */
    }
    if (!victim) return NULL;
    uint32_t gen = victim->gen + 1;
    *victim = (struct ipt_entry){.key = *k, .scope = (uint16_t)scope, .used = true, .last_ms = now_ms,
                                 .gen = gen};
    return victim;
}

enum { IPT_UNTRACKED = -1, IPT_REFUSED = -2 };

/* Count a new connection from `a`. Returns its slot (for ipt_conn_release),
   IPT_UNTRACKED, or IPT_REFUSED if the address is at its limit. */
static int ipt_conn_acquire(struct reactor* r, const ipaddr* a) {
    if (!g_ipt || g_cfg.max_connections_per_ip <= 0) return IPT_UNTRACKED;
    ipaddr k;
    ip_group(a, &k);
    uint32_t h = ipt_hash(&k, 0);
    struct ipt_stripe* st = &g_ipt[h % IPT_STRIPES];
    ipt_lock(st);
    struct ipt_entry* e = ipt_slot(st, h, &k, 0, r->now);
    int idx = IPT_UNTRACKED;
    if (e && e->conns >= g_cfg.max_connections_per_ip) {
        idx = IPT_REFUSED;
    } else if (e) {
        e->conns++;
        idx = (int)(st - g_ipt) * IPT_WAYS + (int)(e - st->e);
    }
    ipt_unlock(st);
    if (!e) LIMSTAT(r, LIM_TABLE_FULL);
    else if (idx == IPT_REFUSED) LIMSTAT(r, LIM_PER_IP);
    return idx;
}

/* A counted connection closed (any thread). An entry with connections is
   never replaced, so the slot is still the address's. */
static void ipt_conn_release(int idx) {
    if (idx < 0 || !g_ipt) return;
    struct ipt_stripe* st = &g_ipt[idx / IPT_WAYS];
    ipt_lock(st);
    st->e[idx % IPT_WAYS].conns--;
    ipt_unlock(st);
}

/* GCRA: one more request from `a` in `scope`, allowed at `rate` per second
   with bursts of `burst`. Returns 0 if allowed, else the ms until it would be. */
/* `cache` (or NULL) remembers the slot between calls for the same address
   and scope (a connection's requests): it is checked, not trusted, since the
   slot may have been given to another address meanwhile. */
static int64_t ipt_rate(struct reactor* r, const ipaddr* a, int scope, int rate, int burst, int* cache) {
    if (!g_ipt || rate <= 0) return 0;
    if (burst < 1) burst = 1;
    ipaddr k;
    ip_group(a, &k);
    int64_t now_us = r->now_ns / 1000, T = 1000000 / rate, wait_us = 0;   /* (us: a ms clock would let
                                                  only `burst` requests through per ms) */
    if (T < 1) T = 1;
    struct ipt_stripe* st;
    struct ipt_entry* e = NULL;
    if (cache && *cache >= 0) {                 /* the slot this connection used last */
        st = &g_ipt[*cache / IPT_WAYS];
        ipt_lock(st);
        struct ipt_entry* c = &st->e[*cache % IPT_WAYS];
        uint64_t kw[2], ew[2];
        ipt_words(&k, kw);
        ipt_words(&c->key, ew);
        if (c->used && c->scope == scope && kw[0] == ew[0] && kw[1] == ew[1]) {
            e = c;
            e->last_ms = r->now;
        } else {
            ipt_unlock(st);
        }
    }
    if (!e) {
        uint32_t h = ipt_hash(&k, scope);
        st = &g_ipt[h % IPT_STRIPES];
        ipt_lock(st);
        e = ipt_slot(st, h, &k, scope, r->now);
        if (cache) *cache = e ? (int)(st - g_ipt) * IPT_WAYS + (int)(e - st->e) : -1;
    }
    if (e) {
        int64_t tat = (e->tat_us > now_us ? e->tat_us : now_us) + T;
        if (tat - now_us <= T * burst) e->tat_us = tat;
        else wait_us = tat - now_us - T * burst;
    }
    ipt_unlock(st);
    if (!e) LIMSTAT(r, LIM_TABLE_FULL);
    return wait_us ? (wait_us + 999) / 1000 : 0;
}

/* ======================================================================== */
/* Per-request checks                                                       */
/* ======================================================================== */

/* The server-wide limit's interval and burst window, in us (http_server_run):
   no division per request. */
static int64_t g_rate_T, g_rate_TB;

static void rate_init(void) {
    g_rate_T = g_cfg.rate_limit > 0 ? 1000000 / g_cfg.rate_limit : 0;
    if (g_rate_T < 1) g_rate_T = 1;
    g_rate_TB = g_rate_T * (g_cfg.rate_burst < 1 ? 1 : g_cfg.rate_burst);
}

/* One request against an entry (stripe locked): 0 if allowed (and counted),
   else the us until it would be. */
static inline int64_t gcra_step(struct reactor* r, struct ipt_entry* e) {
    int64_t now_us = r->now_ns / 1000;
    int64_t tat = (e->tat_us > now_us ? e->tat_us : now_us) + g_rate_T;
    e->last_ms = r->now;
    if (tat - now_us <= g_rate_TB) { e->tat_us = tat; return 0; }
    return tat - now_us - g_rate_TB;
}

/* The server-wide rate limit for one request from `a`, with the connection's
   cache: for the same address as last time (nearly always), a comparison, a
   spin lock and a few operations. Returns 0, or the ms to wait. */
static int64_t rate_server_wide(struct reactor* r, struct rl_cache* rc, const ipaddr* a, bool own) {
    if (!g_ipt) return 0;
    if (!(own && rc->own && rc->e)) {           /* (the connection's own address: it never changes) */
        uint64_t aw[2], ew[2];
        ipt_words(a, aw);
        ipt_words(&rc->raw, ew);
        if (!rc->e || aw[0] != ew[0] || aw[1] != ew[1]) {   /* a new address: group it once */
            rc->raw = *a;
            ip_group(a, &rc->key);
            rc->e = NULL;
        }
        rc->own = own;
    }
    struct ipt_entry* e = rc->e;
    struct ipt_stripe* st = rc->st;
    if (e) {
        ipt_lock(st);
        if (e->gen != rc->gen) {                /* given to another address meanwhile */
            ipt_unlock(st);
            e = NULL;
        }
    }
    if (!e) {
        uint32_t h = ipt_hash(&rc->key, 0);
        st = &g_ipt[h % IPT_STRIPES];
        ipt_lock(st);
        e = ipt_slot(st, h, &rc->key, 0, r->now);
        rc->e = e;
        rc->st = st;
        if (!e) {
            ipt_unlock(st);
            LIMSTAT(r, LIM_TABLE_FULL);
            return 0;
        }
        rc->gen = e->gen;
    }
    int64_t wait_us = gcra_step(r, e);
    ipt_unlock(st);
    return wait_us ? (wait_us + 999) / 1000 : 0;
}

static void rate_limit_check(http_ctx* x, const http_route* route);

/* The server-wide limit, inline in the connection loop: the usual case (the
   connection's own client, its entry cached and still its own, under the
   limit) without a call. Anything else goes through rate_limit_check(). */
static inline void rate_limit_server(http_ctx* x) {
    struct conn* c = x->c;
    struct ipt_entry* e = c->rl.e;
    if (__builtin_expect(e && c->rl.own && !c->client_trusted, 1)) {
        struct ipt_stripe* st = c->rl.st;
        ipt_lock(st);
        if (e->gen == c->rl.gen && gcra_step(c->r, e) == 0) {
            ipt_unlock(st);
            c->rl_rejects = 0;
            return;
        }
        ipt_unlock(st);                         /* (refused or replaced: the general path) */
    }
    rate_limit_check(x, NULL);
}

/* Rate limits, server-wide (route == NULL, before routing, so 404s count too)
   or a route's own. Over the limit: 429 with Retry-After, without reading the
   body; after 10 in a row the connection is closed. */
static void rate_limit_check(http_ctx* x, const http_route* route) {
    struct conn* c = x->c;
    int64_t wait = route
        ? ipt_rate(c->r, client_addr(x), rate_route_scope(route), route->rate_limit,
                   route->rate_burst ? route->rate_burst : g_cfg.rate_burst, NULL)
        : rate_server_wide(c->r, &c->rl, c->client_trusted ? client_addr(x) : &c->client,
                           !c->client_trusted);
    if (__builtin_expect(!wait, 1)) {
        if (c->rl_rejects) c->rl_rejects = 0;
        return;
    }
    LIMSTAT(c->r, LIM_RATE);
    x->err = 429;
    char secs[24];
    fmt_to(secs, sizeof secs, "%d", (int)((wait + 999) / 1000));
    http_set_header(x, "Retry-After", secs);
    x->body_mode = BODY_DISCARD;
    if (x->content_length > 0 || x->chunked) x->close = true;    /* not worth reading */
    if (++c->rl_rejects >= 10) x->close = true;
}

/* Request body bytes arrived: 0, or 408 if the body comes in too slowly.
   The rate counts only the time spent waiting for the client, so a streaming
   handler that consumes slowly doesn't count against it. */
static int body_too_slow(http_ctx* x) {
    struct reactor* r = x->c->r;
    if (g_cfg.body_timeout_ms && x->body_mode == BODY_BUFFER
        && r->now - x->head_at > g_cfg.body_timeout_ms) {
        LIMSTAT(r, LIM_BODY_TIMEOUT);
        return 408;
    }
    if (g_cfg.body_min_rate && x->body_wait_ms > g_cfg.min_rate_grace_ms
        && x->body_rx * 1000 < (uint64_t)g_cfg.body_min_rate * (uint64_t)x->body_wait_ms) {
        LIMSTAT(r, LIM_SLOW_BODY);
        return 408;
    }
    return 0;
}

/* A response is being sent and the connection's deadline expired: keep it?
   Measured on bytes the peer acknowledged (sent minus what the kernel still
   holds), over the window since the last check. */
static bool response_still_moving(struct reactor* r, struct conn* c, http_ctx* x) {
    int kq = sock_outq(c->fd, c->tx_total);
    if (kq < 0) kq = 0;
    int64_t acked = (int64_t)(c->tx_total - (uint64_t)kq);
    int64_t moved = acked - (int64_t)c->rate_acked, window = r->now - c->rate_at;
    if (moved < 0) moved = 0;
    if (moved) c->rate_acked = (uint64_t)acked;
    c->rate_at = r->now;
    /* Cut off with a reset: a graceful close would leave the kernel delivering
       what it still holds (megabytes) at the client's pace, keeping the
       connection alive after all. */
    if (!moved && r->now - c->last_tx >= g_cfg.idle_timeout_ms) {
        c->reset = true;                                    /* client stopped reading */
        return false;
    }
    if (g_cfg.response_min_rate && window > 0 && r->now - x->resp_at >= g_cfg.min_rate_grace_ms
        && moved * 1000 < (int64_t)g_cfg.response_min_rate * window) {
        LIMSTAT(r, LIM_SLOW_RESPONSE);
        c->reset = c->too_slow = true;
        return false;
    }
    return true;
}
