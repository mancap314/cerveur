/*
 * fuzz_limits.c - the per-address table (src/limits.c): connection counts and
 * rate limiting under arbitrary addresses, scopes, clocks and limits.
 * SPDX-License-Identifier: MIT
 *
 * Input: a header byte (the per-address connection limit), then a list of
 * operations of 4 bytes each: an opcode, an address index (addresses come
 * from a small pool, so they collide in the table and get replaced), and a
 * time step. Checked: a count never goes negative or above the limit; a
 * slot handed out still belongs to its address; once every connection is
 * released, no entry holds any; the rate limiter never allows more than
 * burst + elapsed * rate requests.
 */
#define FUZZ_NAME "fuzz_limits"
#include "fuzz.h"

#define FZ_ADDRS 64
#define FZ_HELD  256

static void fz_addr(int i, ipaddr* a) {
    memset(a, 0, sizeof *a);
    if (i & 1) {                                /* IPv4, mapped */
        a->b[10] = a->b[11] = 0xFF;
        a->b[12] = 10; a->b[13] = (uint8_t)(i >> 4); a->b[14] = (uint8_t)i; a->b[15] = 1;
    } else {                                    /* IPv6: some share their /64 */
        a->b[0] = 0x20; a->b[1] = 0x01; a->b[7] = (uint8_t)(i >> 3);
        a->b[15] = (uint8_t)i;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fz_init_common();
    if (!g_ipt && !ipt_init()) abort();
    for (int i = 0; i < IPT_STRIPES; ++i)       /* a fresh table for each input */
        memset(g_ipt[i].e, 0, sizeof g_ipt[i].e);
    if (size < 1) return 0;
    g_cfg.max_connections_per_ip = 1 + data[0] % 8;
    g_cfg.ipv6_prefix = 64;
    ++data, --size;

    struct { int idx, addr; } held[FZ_HELD];
    int nheld = 0;
    long allowed[FZ_ADDRS] = {0};
    int64_t first_ms[FZ_ADDRS];
    for (int i = 0; i < FZ_ADDRS; ++i) first_ms[i] = -1;
    fz_reactor.now = 1000000;
    int slot_cache[2][FZ_ADDRS];                /* as connections keep them (ipt_rate's cache) */
    for (int i = 0; i < FZ_ADDRS; ++i) slot_cache[0][i] = slot_cache[1][i] = -1;
    static struct rl_cache rlc[FZ_ADDRS];       /* rate_server_wide's per-connection cache */
    memset(rlc, 0, sizeof rlc);
    g_cfg.rate_limit = 10;
    g_cfg.rate_burst = 5;
    rate_init();
    long allowed_sw[FZ_ADDRS] = {0};
    int64_t first_sw[FZ_ADDRS];
    for (int i = 0; i < FZ_ADDRS; ++i) first_sw[i] = -1;

    for (; size >= 4; data += 4, size -= 4) {
        int op = data[0] % 5, ai = data[1] % FZ_ADDRS;
        fz_reactor.now += data[2] * (data[3] & 1 ? 100 : 1);
        fz_reactor.now_ns = fz_reactor.now * 1000000;   /* (the rate limiter's clock) */
        ipaddr a;
        fz_addr(ai, &a);
        switch (op) {
        case 0: {                               /* a connection opens */
            int idx = ipt_conn_acquire(&fz_reactor, &a);
            if (idx >= 0) {
                struct ipt_entry* e = &g_ipt[idx / IPT_WAYS].e[idx % IPT_WAYS];
                ipaddr k;
                ip_group(&a, &k);
                if (memcmp(&e->key, &k, sizeof k) != 0 || e->scope != 0) abort();
                if (e->conns < 1 || e->conns > g_cfg.max_connections_per_ip) abort();
                if (nheld < FZ_HELD) held[nheld++] = (typeof(held[0])){idx, ai};
                else ipt_conn_release(idx);
            }
            break;
        }
        case 1:                                 /* a connection closes */
            if (nheld) {
                int k = data[3] % nheld;
                ipt_conn_release(held[k].idx);
                if (g_ipt[held[k].idx / IPT_WAYS].e[held[k].idx % IPT_WAYS].conns < 0) abort();
                held[k] = held[--nheld];
            }
            break;
        case 4:                                 /* a request, server-wide limit (10/s, burst 5) */
            if (rate_server_wide(&fz_reactor, &rlc[ai], &a, data[3] & 2) == 0 && ai % 2 == 1) {
                if (first_sw[ai] < 0) first_sw[ai] = fz_reactor.now;
                long budget = 5 + (fz_reactor.now - first_sw[ai]) * 10 / 1000 + 1;
                if (++allowed_sw[ai] > budget) abort();
            }
            break;
        default: {                              /* a request, rate limited at 10/s, burst 5 */
            if (ipt_rate(&fz_reactor, &a, 1 + (op == 3), 10, 5, &slot_cache[op == 3][ai]) == 0 && op == 2 && ai % 2 == 1) {
                /* IPv4 addresses don't share a key: count what each was allowed */
                if (first_ms[ai] < 0) first_ms[ai] = fz_reactor.now;
                long budget = 5 + (fz_reactor.now - first_ms[ai]) * 10 / 1000 + 1;
                if (++allowed[ai] > budget) abort();
            }
            break;
        }
        }
    }
    while (nheld) ipt_conn_release(held[--nheld].idx);
    for (int i = 0; i < IPT_STRIPES; ++i)
        for (int w = 0; w < IPT_WAYS; ++w)
            if (g_ipt[i].e[w].conns != 0) abort();
    return 0;
}

static const fz_seed fuzz_seeds[] FZ_UNUSED = {
    FZ_SEED("\x03" "\x00\x01\x00\x00" "\x00\x01\x00\x00" "\x00\x01\x00\x00" "\x00\x01\x00\x00" "\x01\x00\x00\x00"),
    FZ_SEED("\x00" "\x02\x05\x00\x00" "\x02\x05\x00\x00" "\x02\x05\x00\x00" "\x02\x05\x00\x00" "\x02\x05\x00\x00"
            "\x02\x05\x00\x00" "\x02\x05\x64\x01" "\x02\x05\x00\x00"),
    FZ_SEED("\x07" "\x00\x02\x01\x00" "\x00\x04\x01\x00" "\x03\x02\x10\x00" "\x01\x00\x00\x01" "\x00\x02\x00\x00"),
};
static const fz_seed fuzz_dict[] FZ_UNUSED = {
    FZ_SEED("\x00"), FZ_SEED("\x01"), FZ_SEED("\x02"), FZ_SEED("\x03"), FZ_SEED("\xff\x01"),
};
#include "fuzz_main.h"
