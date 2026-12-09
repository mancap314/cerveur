/*
 * src/log.c - access and error logs: per-reactor buffers, one writer thread.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
/* ======================================================================== */
/* Logging                                                                  */
/* ======================================================================== */
/*
 * A reactor never waits for a log write:
 *   - Each reactor formats its lines into its own buffer (one per channel:
 *     access, error). When the buffer is full, or LOG_FLUSH_MS after its
 *     first line, the reactor hands it to the writer thread and continues in
 *     its spare buffer.
 *   - If the writer hasn't given the spare back yet (the disk is slow), new
 *     lines are dropped and counted (log_dropped), never waited for.
 *   - The writer thread writes handed-over buffers to the channel's file (or
 *     to http_server_config.log_sink) and returns them as spares.
 *   - Strings taken from requests are escaped (quotes, backslashes, control
 *     characters, invalid UTF-8) and truncated, so a request can't forge
 *     lines or make one huge.
 *   - Error messages are rate-limited per reactor and per message: at most
 *     LOG_RL_MAX a second, then one line saying how many were suppressed.
 * Threads other than reactors (startup, the admin listener) write directly.
 */
enum { LOG_ACCESS, LOG_ERROR, LOG_NCHAN };
#define LOG_BUF       ((size_t)64 * 1024)
#define LOG_LINE_MAX  ((size_t)8192)       /* room reserved for one line */
#define LOG_FLUSH_MS  100
#define LOG_RL_MAX    10           /* same message, per reactor, per second */

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_mutex_t fmu;           /* f[]: written by the writer and by any thread logging off
                                      the reactors, replaced by the writer on reopen */
    FILE* f[LOG_NCHAN];            /* NULL: channel off (or the sink is used) */
    bool own[LOG_NCHAN];           /* opened by us: closed and reopened */
    bool on[LOG_NCHAN];            /* f[ch] set (read without the lock; fixed while running) */
    const char* path[LOG_NCHAN];
    bool pending, reopen, stopping, started;
    pthread_t thread;
    _Atomic uint64_t dropped;
} g_log = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .fmu = PTHREAD_MUTEX_INITIALIZER};

static const char* const log_level_names[] = {"error", "warn", "info", "debug"};

static bool log_on(int chan) { return g_log.on[chan] || (g_cfg.log_sink && g_log.started); }

/* ---- Writer thread ---- */

static void log_emit(int chan, const char* p, size_t n);
static void alog_write_records(const char* p, size_t n);

/* Write handed-over bytes: error-log lines as they are, access-log records
   formatted first (writer thread, or main once the writer has stopped). */
static void log_write_out(int chan, const char* p, size_t n) {
    if (chan == LOG_ACCESS) alog_write_records(p, n);
    else log_emit(chan, p, n);
}

static void log_emit(int chan, const char* p, size_t n) {
    if (!n) return;
    if (g_cfg.log_sink) { g_cfg.log_sink(chan == LOG_ACCESS ? HTTP_LOG_ACCESS : HTTP_LOG_ERRORS, p, n); return; }
    pthread_mutex_lock(&g_log.fmu);
    FILE* f = g_log.f[chan];
    if (f) {
        fwrite(p, 1, n, f);
        fflush(f);
    }
    pthread_mutex_unlock(&g_log.fmu);
}

#ifndef _WIN32
/* Give the log files to the user the server is about to become (--user). */
static void log_chown(uid_t uid, gid_t gid) {
    for (int ch = 0; ch < LOG_NCHAN; ++ch)
        if (g_log.own[ch] && fchown(fileno(g_log.f[ch]), uid, gid) != 0) perror(g_log.path[ch]);
}
#endif

/* Open a log file for appending. A new one is readable by its owner and
   group only (0640, less with the umask): access logs hold client addresses
   and paths. */
#ifndef _WIN32
#include <fcntl.h>
#endif
static FILE* log_fopen(const char* path) {
#ifdef _WIN32
    return fopen(path, "a");
#else
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0640);
    if (fd < 0) return NULL;
    FILE* f = fdopen(fd, "a");
    if (!f) close(fd);
    return f;
#endif
}

static void log_reopen_files(void) {
    for (int ch = 0; ch < LOG_NCHAN; ++ch) {
        if (!g_log.own[ch]) continue;
        FILE* f = log_fopen(g_log.path[ch]);
        if (!f) continue;                       /* keep writing to the old one */
        pthread_mutex_lock(&g_log.fmu);
        FILE* old = g_log.f[ch];
        g_log.f[ch] = f;
        pthread_mutex_unlock(&g_log.fmu);
        fclose(old);
    }
}

/* Take every handed-over buffer, write it, give it back as a spare. */
static void log_drain_reactors(void) {
    for (int i = 0; i < g_nreactors; ++i) {
        for (int ch = 0; ch < LOG_NCHAN; ++ch) {
            struct logbuf* lb = &g_reactors[i].log[ch];
            char* full = lb->full;
            size_t n = lb->full_len;
            if (!full) continue;
            lb->full = NULL;
            pthread_mutex_unlock(&g_log.mu);
            log_write_out(ch, full, n);
            pthread_mutex_lock(&g_log.mu);
            lb->spare = full;
        }
    }
}

static void* log_thread(void* arg) {
    (void)arg;
    pthread_mutex_lock(&g_log.mu);
    for (;;) {
        while (!g_log.pending && !g_log.reopen && !g_log.stopping)
            pthread_cond_wait(&g_log.cv, &g_log.mu);
        if (g_log.reopen) {
            g_log.reopen = false;
            log_reopen_files();
        }
        g_log.pending = false;
        log_drain_reactors();
        if (g_log.stopping) break;
    }
    pthread_mutex_unlock(&g_log.mu);
    return NULL;
}

/* Open the outputs and start the writer (after the reactors are allocated,
   before they run). "stderr", "off" (or NULL), or a file path. */
static bool log_open_channel(int ch, const char* where) {
    g_log.f[ch] = NULL;
    g_log.own[ch] = false;
    if (!where || strcmp(where, "off") == 0) return true;
    if (strcmp(where, "stderr") == 0) { g_log.f[ch] = stderr; return true; }
    if (strcmp(where, "stdout") == 0) { g_log.f[ch] = stdout; return true; }
    g_log.f[ch] = log_fopen(where);
    if (!g_log.f[ch]) { perror(where); return false; }
    g_log.own[ch] = true;
    g_log.path[ch] = where;
    return true;
}

static bool log_start(void) {
    g_log.pending = g_log.reopen = g_log.stopping = false;     /* (started again: http_test) */
    if (!log_open_channel(LOG_ACCESS, g_cfg.access_log) || !log_open_channel(LOG_ERROR, g_cfg.error_log))
        return false;
    if (g_cfg.log_sink) {                       /* the sink replaces files (both channels on) */
        for (int ch = 0; ch < LOG_NCHAN; ++ch) {
            if (g_log.own[ch]) fclose(g_log.f[ch]);
            g_log.own[ch] = false;
        }
    }
    for (int i = 0; i < g_nreactors; ++i)
        for (int ch = 0; ch < LOG_NCHAN; ++ch) {
            struct logbuf* lb = &g_reactors[i].log[ch];
            lb->cur = malloc(LOG_BUF);
            lb->spare = malloc(LOG_BUF);
            if (!lb->cur || !lb->spare) return false;
        }
    for (int ch = 0; ch < LOG_NCHAN; ++ch) g_log.on[ch] = g_log.f[ch] && !g_cfg.log_sink;
    if (pthread_create(&g_log.thread, NULL, log_thread, NULL) != 0) return false;
    g_log.started = true;
    return true;
}

/* After the reactors stopped: write what's left, stop the writer. */
static void log_stop(void) {
    if (!g_log.started) return;
    pthread_mutex_lock(&g_log.mu);
    g_log.stopping = true;                      /* it writes what was handed over, then exits */
    pthread_cond_signal(&g_log.cv);
    pthread_mutex_unlock(&g_log.mu);
    pthread_join(g_log.thread, NULL);
    for (int i = 0; i < g_nreactors; ++i)       /* the writer is gone: the rest directly */
        for (int ch = 0; ch < LOG_NCHAN; ++ch) {
            struct logbuf* lb = &g_reactors[i].log[ch];
            if (lb->cur && lb->len) log_write_out(ch, lb->cur, lb->len);
            free(lb->cur);
            free(lb->spare);
            *lb = (struct logbuf){0};
        }
    for (int ch = 0; ch < LOG_NCHAN; ++ch) {
        if (g_log.own[ch]) fclose(g_log.f[ch]);
        g_log.f[ch] = NULL;
        g_log.own[ch] = false;
        g_log.on[ch] = false;
    }
    g_log.started = false;
}


int http_log_reopen(void) {
    pthread_mutex_lock(&g_log.mu);
    g_log.reopen = true;
    pthread_cond_signal(&g_log.cv);
    pthread_mutex_unlock(&g_log.mu);
    return 0;
}

/* ---- Reactor side ---- */

/* Hand the current buffer to the writer, if it has given the spare back. */
static void log_flush(struct reactor* r, int ch) {
    struct logbuf* lb = &r->log[ch];
    if (!lb->len) return;
    pthread_mutex_lock(&g_log.mu);
    if (!lb->full && lb->spare) {
        lb->full = lb->cur;
        lb->full_len = lb->len;
        lb->cur = lb->spare;
        lb->spare = NULL;
        lb->len = 0;
        g_log.pending = true;
        pthread_cond_signal(&g_log.cv);
    }
    pthread_mutex_unlock(&g_log.mu);
}

/* Every reactor loop: hand over buffers that waited LOG_FLUSH_MS (one
   comparison while nothing is due). */
static void log_tick(struct reactor* r) {
    if (__builtin_expect(r->now < r->log_due, 1)) return;
    r->log_due = INT64_MAX;
    for (int ch = 0; ch < LOG_NCHAN; ++ch) {
        if (!r->log[ch].len) continue;
        if (r->now - r->log[ch].since >= LOG_FLUSH_MS) log_flush(r, ch);
        if (r->log[ch].len && r->log[ch].since + LOG_FLUSH_MS < r->log_due)   /* (not handed over) */
            r->log_due = r->now + LOG_FLUSH_MS;
    }
}
static int64_t log_wake_at(const struct reactor* r) { return r->log_due; }

/* Room for one line, or NULL (dropped and counted). */
static char* log_reserve(struct reactor* r, int ch) {
    struct logbuf* lb = &r->log[ch];
    if (!lb->cur) return NULL;
    if (LOG_BUF - lb->len < LOG_LINE_MAX) {
        log_flush(r, ch);
        if (LOG_BUF - lb->len < LOG_LINE_MAX) {
            atomic_fetch_add_explicit(&g_log.dropped, 1, memory_order_relaxed);
            return NULL;
        }
    }
    if (!lb->len) {
        lb->since = r->now;
        if (r->now + LOG_FLUSH_MS < r->log_due) r->log_due = r->now + LOG_FLUSH_MS;
    }
    return lb->cur + lb->len;
}
static void log_commit(struct reactor* r, int ch, size_t n) { r->log[ch].len += n; }

/* ---- Formatting ---- */

typedef struct { char* p; size_t n, cap; } log_out;

static inline void lo_put(log_out* o, const char* s, size_t n) {
    if (n > o->cap - o->n) n = o->cap - o->n;
    memcpy(o->p + o->n, s, n);
    o->n += n;
}
/* A literal: a copy of known size, which the compiler turns into a few moves. */
#define lo_lit(o, lit) do { log_out* o_ = (o);                                  \
        if (o_->cap - o_->n >= sizeof lit - 1) {                                \
            memcpy(o_->p + o_->n, lit, sizeof lit - 1); o_->n += sizeof lit - 1; \
        } } while (0)
static void lo_str(log_out* o, const char* s) { lo_put(o, s, strlen(s)); }
/* Two digits at a time. */
static const char lo_digits[] =
    "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";
static void lo_uint(log_out* o, uint64_t v) {
    int n = 1;                                  /* digits: written straight into the line */
    for (uint64_t t = v; t >= 10; t /= 10) ++n;
    if (o->cap - o->n < (size_t)n) return;
    char* end = o->p + o->n + n;
    o->n += (size_t)n;
    while (v >= 100) {
        unsigned d = (unsigned)(v % 100) * 2;
        v /= 100;
        *--end = lo_digits[d + 1];
        *--end = lo_digits[d];
    }
    if (v >= 10) { *--end = lo_digits[v * 2 + 1]; *--end = lo_digits[v * 2]; }
    else *--end = (char)('0' + v);
}
static void lo_int(log_out* o, int64_t v) {
    if (v < 0) { lo_lit(o, "-"); v = -v; }
    lo_uint(o, (uint64_t)v);
}

/* Length of the valid UTF-8 sequence at s (n bytes left), or 0. */
static int utf8_seq(const unsigned char* s, size_t n) {
    unsigned c = s[0];
    int len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
    if (!len || (size_t)len > n) return 0;
    for (int i = 1; i < len; ++i) if ((s[i] & 0xC0) != 0x80) return 0;
    uint32_t cp = len == 1 ? c : len == 2 ? (c & 0x1F) : len == 3 ? (c & 0x0F) : (c & 0x07);
    for (int i = 1; i < len; ++i) cp = cp << 6 | (s[i] & 0x3F);
    if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF))
        || (cp >= 0xD800 && cp <= 0xDFFF))
        return 0;                               /* overlong, out of range, surrogate */
    return len;
}

/* Untrusted bytes, escaped for the log format (JSON string content, or text
   with \xHH for anything not printable) and cut to at most `max` bytes of
   output (with "..." when cut). */
static void lo_esc(log_out* o, const char* s, size_t n, size_t max, bool json) {
    static const char hex[] = "0123456789abcdef";
    size_t limit = o->n + max;
    if (limit > o->cap) limit = o->cap;
    const unsigned char* p = (const unsigned char*)s;
    for (size_t i = 0; i < n; ) {
        size_t run = i;                         /* plain printable ASCII: copied in one go */
        while (run < n && p[run] >= 0x20 && p[run] < 0x7F && p[run] != '"' && p[run] != '\\') ++run;
        if (run > i) {
            size_t k = run - i;
            if (o->n + k + 3 > limit) {         /* cut: as much as fits, then "..." */
                k = limit > o->n + 3 ? limit - o->n - 3 : 0;
                lo_put(o, s + i, k);
                goto cut;
            }
            lo_put(o, s + i, k);
            i = run;
            if (i == n) break;
        }
        char e[8];
        size_t en;
        int seq = utf8_seq(p + i, n - i);
        unsigned c = p[i];
        if (seq > 1) {                          /* valid multi-byte character: as is */
            if (o->n + (size_t)seq + 3 > limit) goto cut;
            lo_put(o, (const char*)p + i, (size_t)seq);
            i += (size_t)seq;
            continue;
        }
        if (c == '"' || c == '\\') { e[0] = '\\'; e[1] = (char)c; en = 2; }
        else if (c >= 0x20 && c < 0x7F) { e[0] = (char)c; en = 1; }
        else if (json && seq == 1) {            /* control character */
            memcpy(e, "\\u00", 4); e[4] = hex[c >> 4]; e[5] = hex[c & 15]; en = 6;   /* NOLINT(bugprone-not-null-terminated-result): e has a length */
        } else if (json) {                      /* invalid UTF-8 byte */
            memcpy(e, "\\ufffd", 6); en = 6;     /* NOLINT(bugprone-not-null-terminated-result) */
        } else {
            e[0] = '\\'; e[1] = 'x'; e[2] = hex[c >> 4]; e[3] = hex[c & 15]; en = 4;
        }
        if (o->n + en + 3 > limit) goto cut;
        lo_put(o, e, en);
        ++i;
    }
    return;
cut:
    lo_lit(o, "...");
}

/* Wall-clock time from the reactor's cached clock: "2026-12-04T16:57:02.123Z". */
/* The wall clock in ms, from the reactor's cached clock. */
static int64_t reactor_wall_ms(struct reactor* r) {
    cached_date(r);                             /* refreshes wall_base_ms once a second */
    return r->wall_base_ms + (r->now - r->mono_base_ms);
}

static void lo_ts_ms(log_out* o, int64_t wall_ms, struct iso_cache* ic) {
    time_t sec = (time_t)(wall_ms / 1000);
    if (!ic || ic->sec != sec) {                /* (else the same second as the last line) */
        static struct iso_cache scratch;
        struct iso_cache* c = ic ? ic : &scratch;
        struct tm tm;
        gmtime_r(&sec, &tm);
        strftime(c->s, sizeof c->s, "%Y-%m-%dT%H:%M:%S", &tm);
        c->sec = sec;
        ic = c;
    }
    lo_put(o, ic->s, 19);
    int ms = (int)(wall_ms % 1000);
    char frac[5] = {'.', (char)('0' + ms / 100), (char)('0' + ms / 10 % 10), (char)('0' + ms % 10), 'Z'};
    lo_put(o, frac, sizeof frac);
}

/* "2026-12-04T16:57:02.123Z": a reactor's time, or the clock's off the reactors. */
static void lo_ts(log_out* o, struct reactor* r) {
    if (r) {
        lo_ts_ms(o, reactor_wall_ms(r), &r->iso);
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    lo_ts_ms(o, (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000, NULL);
}

/* ---- Error log ---- */

/* May a message with this key be logged now? Rate-limited per reactor and
   key; *suppressed is how many were dropped in the window before. */
static bool log_allow(struct reactor* r, const void* key, int* suppressed) {
    *suppressed = 0;
    if (!r) return true;
    int64_t sec = r->now / 1000;
    struct log_rl* slot = NULL;
    for (int i = 0; i < LOG_RL_SLOTS; ++i) {
        struct log_rl* s = &r->log_rl[i];
        if (s->key == key) { slot = s; break; }
        if (!slot || s->sec < slot->sec) slot = s;      /* else: the oldest */
    }
    if (slot->key != key) *slot = (struct log_rl){.key = key, .sec = sec};
    if (slot->sec != sec) {
        *suppressed = slot->suppressed;
        slot->sec = sec;
        slot->count = 0;
        slot->suppressed = 0;
    }
    if (slot->count >= LOG_RL_MAX) { slot->suppressed++; return false; }
    slot->count++;
    return true;
}

/* An error-log line. `key` identifies the message for rate limiting (its
   format string will do). x may be NULL; r is NULL off the reactors. */
static void log_vevent(struct reactor* r, http_ctx* x, int level, const void* key, const char* fmt, va_list ap) {
    if (level > g_cfg.log_level || !log_on(LOG_ERROR)) return;
    int suppressed;
    if (!log_allow(r, key, &suppressed)) return;
    char msg[1024];
    int mn = fmt_v(msg, sizeof msg, fmt, ap);
    if (mn < 0) return;
    if (mn >= (int)sizeof msg) mn = sizeof msg - 1;
    char line[LOG_LINE_MAX];
    log_out o = {r ? NULL : line, 0, LOG_LINE_MAX - 1};
    if (r && !(o.p = log_reserve(r, LOG_ERROR))) return;
    bool json = g_cfg.log_format == HTTP_LOG_JSON;
    if (json) {
        lo_lit(&o, "{\"ts\":\""); lo_ts(&o, r);
        lo_lit(&o, "\",\"level\":\""); lo_str(&o, log_level_names[level]);
        lo_lit(&o, "\",\"reactor\":"); lo_int(&o, r ? r->id : -1);
        if (x && x->request_id[0]) { lo_lit(&o, ",\"req_id\":\""); lo_str(&o, x->request_id); lo_lit(&o, "\""); }
        if (x && x->c) { lo_lit(&o, ",\"conn\":"); lo_uint(&o, x->c->id); }
        lo_lit(&o, ",\"msg\":\""); lo_esc(&o, msg, (size_t)mn, 2048, true); lo_lit(&o, "\"");
        if (suppressed) { lo_lit(&o, ",\"suppressed_before\":"); lo_int(&o, suppressed); }
        lo_lit(&o, "}\n");
    } else {
        lo_ts(&o, r); lo_lit(&o, " "); lo_str(&o, log_level_names[level]);
        lo_lit(&o, " ["); lo_int(&o, r ? r->id : -1); lo_lit(&o, "] ");
        if (x && x->request_id[0]) { lo_str(&o, x->request_id); lo_lit(&o, " "); }
        lo_esc(&o, msg, (size_t)mn, 2048, false);
        if (suppressed) { lo_lit(&o, " ("); lo_int(&o, suppressed); lo_lit(&o, " similar messages suppressed before)"); }
        lo_lit(&o, "\n");
    }
    if (r) log_commit(r, LOG_ERROR, o.n);
    else log_write_out(LOG_ERROR, line, o.n);
}

static void log_event(struct reactor* r, int level, const void* key, const char* fmt, ...) HTTP_PRINTF(4, 5);
static void log_event(struct reactor* r, int level, const void* key, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_vevent(r, NULL, level, key, fmt, ap);
    va_end(ap);
}

void http_log(http_ctx* x, int level, const char* fmt, ...) {
    if (level < HTTP_LOG_ERROR) level = HTTP_LOG_ERROR;
    if (level > HTTP_LOG_DEBUG) level = HTTP_LOG_DEBUG;
    va_list ap;
    va_start(ap, fmt);
    log_vevent(x ? x->c->r : NULL, x, level, fmt, fmt, ap);
    va_end(ap);
}

/* A limit was hit: count it, and log it (rate-limited like every message). */
static const struct { int level; const char* msg; } lim_log[LIM_N] = {
    [LIM_ACCEPT_FULL]      = {HTTP_LOG_WARN,  "max_connections reached: new connections wait in the backlog"},
    [LIM_ACCEPT_ERROR]     = {HTTP_LOG_ERROR, "accepting failed (out of file descriptors or memory): retrying in 100 ms"},
    [LIM_PER_IP]           = {HTTP_LOG_INFO,  "connection refused: max_connections_per_ip"},
    [LIM_MAX_REQUESTS]     = {HTTP_LOG_DEBUG, "connection closed after max_requests_per_connection"},
    [LIM_SLOW_BODY]        = {HTTP_LOG_INFO,  "request body below body_min_rate: 408"},
    [LIM_BODY_TIMEOUT]     = {HTTP_LOG_INFO,  "request body took longer than body_timeout_ms: 408"},
    [LIM_SLOW_RESPONSE]    = {HTTP_LOG_INFO,  "client read the response below response_min_rate: reset"},
    [LIM_BODY_MEMORY]      = {HTTP_LOG_WARN,  "max_buffered_total reached: 503"},
    [LIM_RATE]             = {HTTP_LOG_DEBUG, "rate limit: 429"},
    [LIM_TABLE_FULL]       = {HTTP_LOG_WARN,  "per-address table full: an address is not limited"},
    [LIM_HEADERS_OVERFLOW] = {HTTP_LOG_ERROR, "response headers didn't fit (4 KB): 500 instead"},
    [LIM_ROUTE_TIMEOUT]    = {HTTP_LOG_WARN,  "a route's timeout_ms passed before its response started: 503"},
};
static void lim_note(struct reactor* r, int k) {
    atomic_store_explicit(&r->lim[k], atomic_load_explicit(&r->lim[k], memory_order_relaxed) + 1,
                          memory_order_relaxed);
    if (lim_log[k].level <= g_cfg.log_level && g_log.started)
        log_event(r, lim_log[k].level, &lim_log[k], "%s", lim_log[k].msg);
}

/* ---- Access log ---- */

/* An access-log entry as the reactor stores it: the numbers, then the raw
   strings (cut to their limits). The writer thread turns it into a line
   (alog_format), so escaping, timestamps and number formatting cost the
   request path nothing. Records are 8-byte aligned in the buffer. */
struct alog_rec {
    uint32_t size;             /* the whole record, rounded up to 8 */
    uint16_t status, reactor;
    uint8_t outcome, migrated, method, reqid_len;   /* method: llhttp's code; 255: none */
    uint16_t path_len, ua_len, trace_len;   /* trace_len: 32, or 0 if none was worked out */
    ipaddr client;             /* formatted by the writer */
    uint64_t conn, bytes_in, bytes_out;
    int64_t wall_ms, dur_us;
    /* then path, ua, request ID, trace ID */
};

/* Copy a short string inline (most are), a long one with memcpy. */
static inline char* rec_put(char* p, const char* s, size_t n) {
    if (n <= 32) { for (size_t i = 0; i < n; ++i) p[i] = s[i]; }
    else memcpy(p, s, n);
    return p + n;
}

static void log_access(struct conn* c, http_ctx* x, int outcome, int64_t dur_us) {
    struct reactor* r = c->r;
    if (outcome == OUT_OK && g_cfg.access_log_sample > 1
        && r->log_sample++ % (unsigned)g_cfg.access_log_sample) return;
    struct alog_rec* rec = (struct alog_rec*)log_reserve(r, LOG_ACCESS);
    if (!rec) return;
    http_str path = g_cfg.log_query ? x->target : x->path;
    http_str ua = x->ua_hdr ? x->headers[x->ua_hdr - 1].value : (http_str){"", 0};
    size_t pl = path.len < 1024 ? path.len : 1024, ul = ua.len < 256 ? ua.len : 256;
    size_t rl = x->request_id[0] ? strlen(x->request_id) : 0;
    rec->status = (uint16_t)x->status;
    rec->reactor = (uint16_t)r->id;
    rec->outcome = (uint8_t)outcome;
    rec->migrated = c->nmig != x->mig_start;
    rec->method = x->method.len ? (uint8_t)llhttp_get_method(&c->parser) : 255;
    rec->reqid_len = (uint8_t)rl;
    rec->path_len = (uint16_t)pl;
    rec->ua_len = (uint16_t)ul;
    if (!x->trace_known && x->nheaders && ip_trusted(&c->peer) && http_header_get(x, "traceparent").ptr)
        trace_make(x);                          /* (a trusted proxy's trace: logged even if unused) */
    rec->trace_len = x->trace_known ? 32 : 0;
    rec->client = c->client_trusted ? *client_addr(x) : c->client;
    rec->conn = c->id;
    rec->bytes_in = c->rx_total - x->rx_start;
    rec->bytes_out = c->tx_total - x->tx_start;
    rec->wall_ms = reactor_wall_ms(r);
    rec->dur_us = dur_us;
    char* p = rec_put((char*)(rec + 1), path.ptr, pl);
    p = rec_put(p, ua.ptr, ul);
    if (rl) p = rec_put(p, x->request_id, rl);
    if (x->trace_known) p = rec_put(p, x->trace_id, 32);
    size_t size = ((size_t)(p - (char*)rec) + 7) & ~(size_t)7;
    rec->size = (uint32_t)size;
    log_commit(r, LOG_ACCESS, size);
}

static void alog_format(log_out* o, const struct alog_rec* rec, struct iso_cache* ic);

/* An address as text (INET6_ADDRSTRLEN bytes of room): IPv4 by hand, which
   is several times cheaper than inet_ntop; IPv6 through ip_to_str. Returns
   the length. (fuzz_log checks it against ip_to_str.) */
static size_t ip_text(const ipaddr* a, char* out) {
    if (!ip_is_v4(a)) {
        ip_to_str(a, out, INET6_ADDRSTRLEN);
        return strlen(out);
    }
    char* q = out;
    for (int i = 12; i < 16; ++i) {
        unsigned b = a->b[i];
        if (b >= 100) { *q++ = (char)('0' + b / 100); b %= 100; *q++ = (char)('0' + b / 10); }
        else if (b >= 10) *q++ = (char)('0' + b / 10);
        *q++ = (char)('0' + b % 10);
        if (i < 15) *q++ = '.';
    }
    *q = 0;
    return (size_t)(q - out);
}

/* The writer thread: the records of a handed-over buffer, as lines. */
static void alog_write_records(const char* p, size_t n) {
    static char out[LOG_BUF + LOG_LINE_MAX];    /* (one writer at a time) */
    static struct iso_cache ic;
    log_out o = {out, 0, sizeof out};
    for (size_t at = 0; at + sizeof(struct alog_rec) <= n; ) {
        const struct alog_rec* rec = (const struct alog_rec*)(p + at);
        if (rec->size < sizeof *rec || rec->size > n - at) break;   /* (can't happen) */
        alog_format(&o, rec, &ic);
        at += rec->size;
        if (o.n > LOG_BUF) { log_emit(LOG_ACCESS, out, o.n); o.n = 0; }
    }
    log_emit(LOG_ACCESS, out, o.n);
}

/* The writer thread: one record as a line. */
static void alog_format(log_out* o, const struct alog_rec* rec, struct iso_cache* ic) {
    const char* path = (const char*)(rec + 1);
    const char* ua = path + rec->path_len;
    const char* reqid = ua + rec->ua_len;
    const char* trace = reqid + rec->reqid_len;
    const char* outcome = rec->outcome < NOUTCOMES ? outcome_names[rec->outcome] : "?";
    const char* method = rec->method == 255 ? "" : llhttp_method_name((llhttp_method_t)rec->method);
    size_t method_len = strlen(method);
    /* The client's address as text: the same as the last line's (usually),
       IPv4 by hand, IPv6 through inet_ntop. (One writer at a time.) */
    static ipaddr last;
    static char client[INET6_ADDRSTRLEN];
    static size_t client_len;
    if (!client_len || memcmp(&last, &rec->client, sizeof last) != 0) {
        last = rec->client;
        client_len = ip_text(&last, client);
    }
    if (g_cfg.log_format == HTTP_LOG_JSON) {
        lo_lit(o, "{\"ts\":\""); lo_ts_ms(o, rec->wall_ms, ic);
        lo_lit(o, "\",\"reactor\":"); lo_uint(o, rec->reactor);
        lo_lit(o, ",\"conn\":"); lo_uint(o, rec->conn);
        if (rec->reqid_len) { lo_lit(o, ",\"req_id\":\""); lo_put(o, reqid, rec->reqid_len); lo_lit(o, "\""); }
        if (rec->trace_len) { lo_lit(o, ",\"trace_id\":\""); lo_put(o, trace, rec->trace_len); lo_lit(o, "\""); }
        lo_lit(o, ",\"client\":\""); lo_put(o, client, client_len);
        lo_lit(o, "\",\"method\":\""); lo_esc(o, method, method_len, 32, true);
        lo_lit(o, "\",\"path\":\""); lo_esc(o, path, rec->path_len, 1024, true);
        lo_lit(o, "\",\"status\":"); lo_uint(o, rec->status);
        lo_lit(o, ",\"bytes_in\":"); lo_uint(o, rec->bytes_in);
        lo_lit(o, ",\"bytes_out\":"); lo_uint(o, rec->bytes_out);
        lo_lit(o, ",\"dur_us\":"); lo_int(o, rec->dur_us);
        lo_lit(o, ",\"outcome\":\""); lo_str(o, outcome);
        lo_lit(o, "\",\"ua\":\""); lo_esc(o, ua, rec->ua_len, 256, true);
        lo_lit(o, "\",\"migrated\":"); lo_str(o, rec->migrated ? "true" : "false");
        lo_lit(o, "}\n");
    } else {                                    /* close to the common log format */
        lo_put(o, client, client_len); lo_lit(o, " - - ["); lo_ts_ms(o, rec->wall_ms, ic); lo_lit(o, "] \"");
        lo_esc(o, method, method_len, 32, false); lo_lit(o, " ");
        lo_esc(o, path, rec->path_len, 1024, false); lo_lit(o, "\" ");
        lo_uint(o, rec->status); lo_lit(o, " "); lo_uint(o, rec->bytes_out); lo_lit(o, " ");
        lo_int(o, rec->dur_us); lo_lit(o, "us \""); lo_esc(o, ua, rec->ua_len, 256, false); lo_lit(o, "\" ");
        if (rec->reqid_len) lo_put(o, reqid, rec->reqid_len); else lo_lit(o, "-");
        lo_lit(o, " "); lo_str(o, outcome);
        if (rec->trace_len) { lo_lit(o, " trace="); lo_put(o, trace, rec->trace_len); }
        lo_lit(o, "\n");
    }
}
