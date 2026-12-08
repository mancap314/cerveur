/*
 * fuzz_router.c - the route index (find_route_indexed in src/http.c) against
 * the plain table walk it replaces (find_route), on random route tables and
 * paths. SPDX-License-Identifier: MIT
 *
 * Input: bytes that build a valid route table (nested groups, literal,
 * ":param" and "*rest" segments, methods), then bytes that build paths. Each
 * path is routed with several methods by both, from the same state, and they
 * must agree on everything: the route, the groups, the parameters and the
 * arena, the first route the path matched, and the Allow list. Some inputs
 * start with an almost full arena, so that decoding a parameter fails.
 */
#define FUZZ_NAME "fuzz_router"
#include "fuzz.h"

struct fz_in { const uint8_t* p; size_t n; };
static unsigned fz_byte(struct fz_in* in) {
    if (!in->n) return 0;
    --in->n;
    return *in->p++;
}

#define FZ_MAX_ROUTES 96
static http_route fz_tab[FZ_MAX_ROUTES + 32];   /* all the tables, each ended by {0} */
static int fz_ntab;
static char fz_pat[FZ_MAX_ROUTES + 32][48];
static int fz_nroutes;

static void fz_handle(http_ctx* x) { (void)x; }

static const char* const fz_lits[] = {"", "a", "b", "ab", "a%41", "users", "x.y"};
static const char* const fz_methods[] = {NULL, "GET", "POST", "DELETE", "HEAD"};

/* A pattern of up to 3 segments into out ("/" if none); groups end with '/'. */
static void fz_pattern(struct fz_in* in, char* out, bool group) {
    size_t len = 0;
    unsigned nseg = fz_byte(in) % 4;
    for (unsigned i = 0; i < nseg; ++i) {
        unsigned k = fz_byte(in) % 10;
        const char* seg = k < 7 ? fz_lits[k] : k == 7 ? ":p" : k == 8 ? ":q" : "*w";
        if (seg[0] == '*' && (group || i + 1 < nseg)) seg = ":r";   /* '*' only last, never in a group */
        len += (size_t)snprintf(out + len, 48 - len, "/%s", seg);
    }
    if (group || !nseg) out[len++] = '/';
    out[len] = 0;
}

/* A table of up to 8 entries, at fz_tab[start], with groups up to MAX_GROUP_DEPTH deep. */
static const http_route* fz_table(struct fz_in* in, int depth) {
    unsigned n = 1 + fz_byte(in) % 8;
    int start = fz_ntab;
    static const http_route empty[1];
    int room = (int)(sizeof fz_tab / sizeof fz_tab[0]) - start - 1;
    if (room <= 0) return empty;                /* (out of room: an empty group) */
    if ((int)n > room) n = (unsigned)room;
    fz_ntab += (int)n + 1;
    for (unsigned i = 0; i < n; ++i) {
        http_route* rt = &fz_tab[start + (int)i];
        unsigned k = fz_byte(in);
        bool group = (k & 7) == 0 && depth < MAX_GROUP_DEPTH && fz_nroutes < FZ_MAX_ROUTES;
        char* pat = fz_pat[start + (int)i];
        fz_pattern(in, pat, group);
        memset(rt, 0, sizeof *rt);
        rt->pattern = pat;
        if (group) {
            rt->group = fz_table(in, depth + 1);
        } else {
            rt->method = fz_methods[(k >> 3) % 5];
            rt->handle = fz_handle;
            ++fz_nroutes;
        }
    }
    memset(&fz_tab[start + (int)n], 0, sizeof fz_tab[0]);
    return &fz_tab[start];
}

/* A path: segments like the patterns' (and values for their parameters), or raw bytes. */
static size_t fz_path(struct fz_in* in, char* out, size_t cap) {
    unsigned k = fz_byte(in);
    size_t len = 0;
    if (k & 0x80) {                             /* raw */
        unsigned n = fz_byte(in) % 24;
        for (unsigned i = 0; i < n && in->n && len < cap; ++i) out[len++] = (char)fz_byte(in);
        return len;
    }
    static const char* const segs[] = {"", "a", "b", "ab", "a%41", "users", "x.y", "42", "%zz", "%2F", "w%00"};
    unsigned nseg = k % 9;
    for (unsigned i = 0; i < nseg && len + 8 < cap; ++i)
        len += (size_t)snprintf(out + len, cap - len, "/%s", segs[fz_byte(in) % 11]);
    if (!nseg || (k & 0x40)) out[len++] = '/';
    return len;
}

static http_ctx* fz_x1;
static http_ctx* fz_x2;

static void fz_compare(const char* path, size_t plen, const char* method, int arena0) {
    http_ctx* xs[2] = {fz_x1, fz_x2};
    struct route_search s[2];
    const http_route* r[2];
    for (int i = 0; i < 2; ++i) {
        http_ctx* x = xs[i];
        x->path = (http_str){path, plen};
        x->method = (http_str){method, strlen(method)};
        x->is_head = strcmp(method, "HEAD") == 0;
        x->nparams = 0;
        x->arena_len = arena0;
        x->nchain = -1;
        s[i].allow[0] = 0;
        s[i].alen = 0;
        s[i].path_match = NULL;
        s[i].path_depth = 0;
        r[i] = i == 0 ? find_route(x, g_routes, 0, 0, &s[i]) : find_route_indexed(x, &s[i]);
    }
    #define FZ_SAME(c) do { if (!(c)) { fprintf(stderr, "router mismatch (%s) for %s %.*s\n", #c, \
                                       method, (int)plen, path); abort(); } } while (0)
    FZ_SAME(r[0] == r[1]);
    FZ_SAME(fz_x1->nparams == fz_x2->nparams);
    FZ_SAME(fz_x1->arena_len == fz_x2->arena_len);
    FZ_SAME(memcmp(fz_x1->arena + arena0, fz_x2->arena + arena0, (size_t)(fz_x1->arena_len - arena0)) == 0);
    for (int i = 0; i < fz_x1->nparams; ++i) {
        FZ_SAME(fz_x1->params[i].name.ptr == fz_x2->params[i].name.ptr);
        FZ_SAME(fz_x1->params[i].name.len == fz_x2->params[i].name.len);
        FZ_SAME(fz_x1->params[i].value.len == fz_x2->params[i].value.len);
        FZ_SAME(fz_x1->params[i].value.ptr - fz_x1->arena == fz_x2->params[i].value.ptr - fz_x2->arena);
        FZ_SAME(memcmp(fz_x1->params[i].value.ptr, fz_x2->params[i].value.ptr, fz_x1->params[i].value.len) == 0);
    }
    if (r[0]) {
        FZ_SAME(fz_x1->nchain == fz_x2->nchain);
        FZ_SAME(memcmp(fz_x1->chain, fz_x2->chain, (size_t)fz_x1->nchain * sizeof fz_x1->chain[0]) == 0);
    }
    FZ_SAME(s[0].path_match == s[1].path_match);
    if (s[0].path_match) {
        FZ_SAME(s[0].path_depth == s[1].path_depth);
        FZ_SAME(memcmp(s[0].path_chain, s[1].path_chain, (size_t)s[0].path_depth * sizeof s[0].path_chain[0]) == 0);
    }
    FZ_SAME(s[0].alen == s[1].alen && strcmp(s[0].allow, s[1].allow) == 0);
    #undef FZ_SAME
}

static const char* const fz_rmethods[] = {"GET", "HEAD", "POST", "OPTIONS", "DELETE"};

static void fz_all_methods(const char* path, size_t plen, int arena0) {
    for (size_t m = 0; m < sizeof fz_rmethods / sizeof fz_rmethods[0]; ++m)
        fz_compare(path, plen, fz_rmethods[m], arena0);
}

/* Paths made from the table's own patterns (so that most of them match
   something): each route's whole pattern with its parameters filled in (a
   value that doesn't decode, now and then) and its wildcard expanded, also
   with a '/' added and with its last character cut. */
static void fz_derive(const http_route* table, const char* prefix, size_t plen, int arena0, unsigned* salt) {
    for (const http_route* rt = table; rt->pattern; ++rt) {
        char path[512];
        size_t len = plen;
        memcpy(path, prefix, plen);
        for (const char* p = rt->pattern; *p && len < 400; ) {
            if (*p == ':' || *p == '*') {
                bool rest = *p == '*';
                while (*p && *p != '/') ++p;
                static const char* const vals[] = {"42", "a", "%41b", "%zz", "x.y"};
                const char* v = rest ? (*salt & 1 ? "a/b" : "") : vals[*salt % 5];
                ++*salt;
                len += (size_t)snprintf(path + len, sizeof path - len, "%s", v);
            } else {
                path[len++] = *p++;
            }
        }
        if (rt->group) {
            fz_derive(rt->group, path, len - 1, arena0, salt);    /* (without its last '/') */
            continue;
        }
        fz_all_methods(path, len, arena0);
        path[len] = '/';
        fz_all_methods(path, len + 1, arena0);
        if (len) fz_all_methods(path, len - 1, arena0);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fz_init_common();
    if (!fz_x1) {
        fz_x1 = calloc(1, sizeof *fz_x1 + (size_t)g_hdr_cap);
        fz_x2 = calloc(1, sizeof *fz_x2 + (size_t)g_hdr_cap);
        if (!fz_x1 || !fz_x2) abort();
    }
    struct fz_in in = {data, size};
    unsigned flags = fz_byte(&in);
    fz_ntab = 0;
    fz_nroutes = 0;
    const http_route* table = fz_table(&in, 0);
    /* paths with the shape of over RT_CAND_MAX routes: the fallback */
    static http_route big[73];
    if (flags & 1) {
        memset(big, 0, sizeof big);
        big[0] = (http_route){.pattern = "/", .group = table};
        for (int i = 1; i <= 71; ++i)
            big[i] = (http_route){fz_methods[(unsigned)i % 5], i % 3 ? "/:p" : "/*w", .handle = fz_handle};
        table = big;
    }
    g_routes = table;
    rt_index_build(table);
    int arena0 = flags & 2 ? g_hdr_cap - 6 : 0;
    unsigned salt = flags >> 2;
    fz_derive(table, "", 0, arena0, &salt);
    char path[256];
    for (int i = 0; i < 16 && in.n; ++i) {
        size_t plen = fz_path(&in, path, sizeof path - 1);
        fz_all_methods(path, plen, arena0);
    }
    return 0;
}

static const fz_seed fuzz_seeds[] FZ_UNUSED = {
    FZ_SEED("\x00\x07\x08\x00\x09\x01\x01\x10\x01\x07\x18\x02\x01\x07\x20\x01\x08\x00\x01\x01\x02\x01\x01"
            "\x01\x02\x01\x07\x02\x01\x08\x41\x00"),
    FZ_SEED("\x02\x05\x00\x02\x08\x01\x03\x01\x07\x09\x03\x02\x05\x08\x0a\x01\x09\x13\x00\x02\x02\x08\x81\x04/a/b"),
    FZ_SEED("\x00\x03\x08\x01\x05\x00\x00\x02\x01\x00\x00\x08\x01\x05\x01\x02\x05\x09\x02\x05\x07"),
};
static const fz_seed fuzz_dict[] FZ_UNUSED = {
    FZ_SEED("/"), FZ_SEED("//"), FZ_SEED("/a/"), FZ_SEED("%2F"), FZ_SEED("\x08"), FZ_SEED("\x80"),
};

#include "fuzz_main.h"
