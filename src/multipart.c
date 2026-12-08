/*
 * src/multipart.c - multipart/form-data request bodies (RFC 7578, RFC 2046),
 * read as a stream: each part's headers, then its data in pieces, so a
 * large upload never sits in memory.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 *
 * The body is seen as "\r\n" + body, so every boundary line, the first one
 * included, is the delimiter "\r\n--" + boundary. The parser keeps no copy of
 * the data: a piece is a span of the body chunk being parsed, or, when bytes
 * held back because they might have begun a delimiter turn out not to, the
 * start of the delimiter itself (they are exactly its first k bytes). A
 * boundary has no CR, so a delimiter can only begin at a CR: after a
 * mismatch, matching restarts at the next CR. Only part headers are copied
 * (into a buffer of max_header_size bytes).
 */

#define MP_BOUNDARY_MAX 70
#define MP_HEADERS_MAX 16

enum {
    MP_PREAMBLE,        /* before the first delimiter: ignored */
    MP_AFTER,           /* just after a delimiter: "--", or padding and CRLF */
    MP_AFTER_PAD,       /* ... padding (spaces, tabs) seen */
    MP_AFTER_LF,        /* ... CR seen */
    MP_CLOSE,           /* ... one '-' seen */
    MP_HEADERS,         /* a part's headers, up to the empty line */
    MP_DATA,            /* a part's data, up to the next delimiter */
    MP_EPILOGUE,        /* after the closing delimiter: ignored (END given) */
    MP_FAILED,          /* an error was given */
};

struct http_multipart {
    char delim[4 + MP_BOUNDARY_MAX];    /* "\r\n--" boundary */
    size_t dlen;
    int max_parts;
    size_t hdr_cap;
    uint64_t max_body;

    int state;
    size_t k;                   /* bytes of delim matched at the end of the input so far */
    int nparts;
    uint64_t total;             /* body bytes taken */

    const char* in;             /* the body chunk being parsed */
    size_t in_len, in_off;
    bool in_end;                /* the body ended */

    int ev;                     /* the event ready (has_ev), and its data */
    http_str data;
    bool has_ev;
    const char* err;
    int status;

    /* the current part's headers: hdr[0 .. hdr_len), lines parsed into h[] */
    size_t hdr_len;
    int nh;
    struct { uint16_t no, nl, vo, vl; } h[MP_HEADERS_MAX];
    http_str name, filename, ctype;
    char hdr[];
};

static bool mp_bchar(unsigned char ch) {        /* RFC 2046 bchars (space: not last) */
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
           || (ch && strchr("'()+_,-./:=? ", ch));
}

static bool mp_ieq(http_str s, const char* lit) {
    size_t n = strlen(lit);
    return s.len == n && strncasecmp(s.ptr, lit, n) == 0;
}

/* A parameter value at p (token or quoted string, as sent: without the
   quotes, escapes left in); *end past it. */
static http_str mp_param_value(const char* p, const char* e, const char** end) {
    if (p < e && *p == '"') {
        const char* q = ++p;
        while (q < e && *q != '"') q += (*q == '\\' && q + 1 < e) ? 2 : 1;
        *end = q < e ? q + 1 : e;
        return (http_str){p, (size_t)(q - p)};
    }
    const char* q = p;
    while (q < e && *q != ';' && *q != ' ' && *q != '\t') ++q;
    *end = q;
    return (http_str){p, (size_t)(q - p)};
}

/* The boundary of a Content-Type "multipart/form-data; boundary=..." (into
   out, 1-70 bchars, not ending with a space); false if it isn't one. */
static bool mp_boundary(http_str ct, char* out, size_t* len) {
    static const char mf[] = "multipart/form-data";
    if (ct.len < sizeof mf - 1 || strncasecmp(ct.ptr, mf, sizeof mf - 1) != 0) return false;
    const char* p = ct.ptr + sizeof mf - 1;
    const char* e = ct.ptr + ct.len;
    while (p < e) {
        while (p < e && (*p == ' ' || *p == '\t')) ++p;
        if (p == e) break;
        if (*p != ';') return false;
        ++p;
        while (p < e && (*p == ' ' || *p == '\t')) ++p;
        const char* eq = p;
        while (eq < e && *eq != '=' && *eq != ';') ++eq;
        if (eq == e || *eq != '=') return false;
        http_str pname = {p, (size_t)(eq - p)};
        http_str v = mp_param_value(eq + 1, e, &p);
        if (!mp_ieq(pname, "boundary")) continue;
        if (v.len < 1 || v.len > MP_BOUNDARY_MAX || v.ptr[v.len - 1] == ' ') return false;
        for (size_t i = 0; i < v.len; ++i)
            if (!mp_bchar((unsigned char)v.ptr[i])) return false;
        memcpy(out, v.ptr, v.len);
        *len = v.len;
        return true;
    }
    return false;
}

static void mp_fail(struct http_multipart* m, int status, const char* why) {
    m->state = MP_FAILED;
    m->ev = HTTP_MP_ERROR;
    m->status = status;
    m->err = why;
    m->data = (http_str){NULL, 0};
}

/* Parse the headers in hdr[0 .. hdr_len) (lines ending in CRLF, then CRLF). */
static bool mp_parse_headers(struct http_multipart* m) {
    m->nh = 0;
    m->name = m->filename = m->ctype = (http_str){NULL, 0};
    const char* p = m->hdr;
    const char* end = m->hdr + m->hdr_len - 2;          /* (the last CRLF) */
    bool disposition = false;
    while (p < end) {
        const char* eol = p;
        while (eol + 1 < end + 2 && !(eol[0] == '\r' && eol[1] == '\n')) ++eol;
        if (*p == ' ' || *p == '\t') { mp_fail(m, 400, "a part header is folded"); return false; }
        const char* colon = memchr(p, ':', (size_t)(eol - p));
        if (!colon || colon == p) { mp_fail(m, 400, "a part header has no name"); return false; }
        if (!cl_token(p, (size_t)(colon - p))) { mp_fail(m, 400, "a part header's name isn't a token"); return false; }
        const char* v = colon + 1;
        const char* ve = eol;
        while (v < ve && (*v == ' ' || *v == '\t')) ++v;
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) --ve;
        for (const char* q = v; q < ve; ++q)
            if (((unsigned char)*q < 0x20 && *q != '\t') || *q == 0x7F) {
                mp_fail(m, 400, "a part header has a control character");
                return false;
            }
        if (m->nh == MP_HEADERS_MAX) { mp_fail(m, 400, "a part has too many headers"); return false; }
        m->h[m->nh].no = (uint16_t)(p - m->hdr);
        m->h[m->nh].nl = (uint16_t)(colon - p);
        m->h[m->nh].vo = (uint16_t)(v - m->hdr);
        m->h[m->nh].vl = (uint16_t)(ve - v);
        ++m->nh;
        http_str hn = {p, (size_t)(colon - p)}, hv = {v, (size_t)(ve - v)};
        if (mp_ieq(hn, "content-disposition") && !disposition) {
            disposition = true;
            static const char fd[] = "form-data";
            const char* a = hv.ptr;
            const char* e = hv.ptr + hv.len;
            if (hv.len < sizeof fd - 1 || strncasecmp(a, fd, sizeof fd - 1) != 0
                || (hv.len > sizeof fd - 1 && a[sizeof fd - 1] != ';' && a[sizeof fd - 1] != ' ')) {
                mp_fail(m, 400, "a part's Content-Disposition isn't form-data");
                return false;
            }
            a += sizeof fd - 1;
            while (a < e) {
                while (a < e && (*a == ' ' || *a == '\t' || *a == ';')) ++a;
                const char* eq = a;
                while (eq < e && *eq != '=' && *eq != ';') ++eq;
                if (eq == e || *eq != '=') { a = eq; continue; }
                http_str pn = {a, (size_t)(eq - a)};
                while (pn.len && (pn.ptr[pn.len - 1] == ' ' || pn.ptr[pn.len - 1] == '\t')) --pn.len;
                const char* vs = eq + 1;
                while (vs < e && (*vs == ' ' || *vs == '\t')) ++vs;
                http_str pv = mp_param_value(vs, e, &a);
                if (mp_ieq(pn, "name") && !m->name.ptr) m->name = pv;
                else if (mp_ieq(pn, "filename") && !m->filename.ptr) m->filename = pv;
            }
        } else if (mp_ieq(hn, "content-type") && !m->ctype.ptr) {
            m->ctype = hv;
            if (hv.len >= 10 && strncasecmp(hv.ptr, "multipart/", 10) == 0) {
                mp_fail(m, 400, "a part is itself multipart");
                return false;
            }
        }
        p = eol + 2;
    }
    if (!m->name.ptr) { mp_fail(m, 400, "a part has no Content-Disposition name"); return false; }
    return true;
}

/* Parse from in[in_off ..] until there is an event (true: m->ev, m->data) or
   the input is used up (false). */
static bool mp_step(struct http_multipart* m) {
    const char* in = m->in;
    size_t n = m->in_len;
    for (;;) {
        if (m->state == MP_FAILED) return true;
        if (m->state == MP_EPILOGUE) {
            m->in_off = n;
            m->ev = HTTP_MP_END;
            m->data = (http_str){NULL, 0};
            return true;
        }
        if (m->in_off >= n) {
            if (!m->in_end) return false;
            mp_fail(m, 400, "the body ended before the closing boundary");
            return true;
        }
        size_t off = m->in_off;
        unsigned char ch = (unsigned char)in[off];
        switch (m->state) {
        case MP_AFTER:
            m->in_off = off + 1;
            if (ch == '-') m->state = MP_CLOSE;
            else if (ch == ' ' || ch == '\t') m->state = MP_AFTER_PAD;
            else if (ch == '\r') m->state = MP_AFTER_LF;
            else { mp_fail(m, 400, "a boundary line has something after the boundary"); return true; }
            continue;
        case MP_AFTER_PAD:
            m->in_off = off + 1;
            if (ch == '\r') m->state = MP_AFTER_LF;
            else if (ch != ' ' && ch != '\t') { mp_fail(m, 400, "a boundary line has something after the boundary"); return true; }
            continue;
        case MP_AFTER_LF:
            m->in_off = off + 1;
            if (ch != '\n') { mp_fail(m, 400, "a boundary line doesn't end with CRLF"); return true; }
            m->state = MP_HEADERS;
            m->hdr_len = 0;
            continue;
        case MP_CLOSE:
            m->in_off = off + 1;
            if (ch != '-') { mp_fail(m, 400, "a boundary line has something after the boundary"); return true; }
            m->state = MP_EPILOGUE;
            continue;
        case MP_HEADERS: {
            size_t old = m->hdr_len, take = n - off;
            if (take > m->hdr_cap - old) take = m->hdr_cap - old;
            memcpy(m->hdr + old, in + off, take);
            m->hdr_len = old + take;
            size_t endh = 0;                    /* past the empty line, if it's here */
            if (m->hdr_len >= 2 && m->hdr[0] == '\r' && m->hdr[1] == '\n') endh = 2;   /* no headers */
            else
                for (size_t i = old > 3 ? old - 3 : 0; i + 4 <= m->hdr_len; ++i)
                    if (memcmp(m->hdr + i, "\r\n\r\n", 4) == 0) { endh = i + 4; break; }
            if (!endh) {
                if (m->hdr_len == m->hdr_cap) { mp_fail(m, 400, "a part's headers are too large"); return true; }
                m->in_off = n;
                continue;
            }
            m->in_off = off + (endh - old);     /* (what was copied past it is data) */
            m->hdr_len = endh;
            if (!mp_parse_headers(m)) return true;
            if (++m->nparts > m->max_parts) { mp_fail(m, 413, "too many parts"); return true; }
            m->state = MP_DATA;
            m->ev = HTTP_MP_PART;
            m->data = (http_str){NULL, 0};
            return true;
        }
        default: {                              /* MP_PREAMBLE, MP_DATA: look for the delimiter */
            bool data = m->state == MP_DATA;
            if (m->k > 0) {                     /* continue a match begun in earlier input */
                size_t held = m->k, j = m->dlen - held;
                if (j > n - off) j = n - off;
                if (memcmp(in + off, m->delim + held, j) == 0) {
                    m->in_off = off + j;
                    m->k = held + j;
                    if (m->k == m->dlen) { m->k = 0; m->state = MP_AFTER; }
                    continue;
                }
                m->k = 0;                       /* not one: what was held is data */
                if (data) {
                    m->ev = HTTP_MP_DATA;
                    m->data = (http_str){m->delim, held};
                    return true;
                }
                continue;
            }
            const char* p = memchr(in + off, '\r', n - off);
            while (p) {
                size_t at = (size_t)(p - in), j = m->dlen;
                if (j > n - at) j = n - at;
                if (memcmp(p, m->delim, j) == 0) {
                    if (j == m->dlen) {         /* a whole delimiter */
                        m->in_off = at + j;
                        m->state = MP_AFTER;
                    } else {                    /* the start of one, at the end */
                        m->in_off = n;
                        m->k = j;
                    }
                    if (data && at > off) {
                        m->ev = HTTP_MP_DATA;
                        m->data = (http_str){in + off, at - off};
                        return true;
                    }
                    break;
                }
                p = at + 1 < n ? memchr(p + 1, '\r', n - at - 1) : NULL;
            }
            if (p) continue;
            m->in_off = n;
            if (data) {
                m->ev = HTTP_MP_DATA;
                m->data = (http_str){in + off, n - off};
                return true;
            }
            continue;
        }
        }
    }
}

/* A parser for a body with this Content-Type (NULL: not multipart/form-data
   with a valid boundary, or out of memory). */
static struct http_multipart* mp_new(http_str ctype, const http_multipart_options* o) {
    char b[MP_BOUNDARY_MAX];
    size_t blen;
    if (!mp_boundary(ctype, b, &blen)) return NULL;
    size_t cap = o && o->max_header_size ? o->max_header_size : 8192;
    if (cap < 64) cap = 64;
    if (cap > 65535) cap = 65535;               /* (header offsets are 16-bit) */
    struct http_multipart* m = calloc(1, sizeof *m + cap);
    if (!m) return NULL;
    m->delim[0] = '\r', m->delim[1] = '\n', m->delim[2] = '-', m->delim[3] = '-';   /* (bytes, no NUL) */
    memcpy(m->delim + 4, b, blen);
    m->dlen = 4 + blen;
    m->hdr_cap = cap;
    m->max_parts = o && o->max_parts > 0 ? o->max_parts : 100;
    m->max_body = o && o->max_body ? o->max_body : (uint64_t)64 << 20;
    m->state = MP_PREAMBLE;
    m->k = 2;                                   /* the "\r\n" before the body */
    return m;
}

/* ---- The API ---- */

http_multipart* http_multipart_begin(http_ctx* x, const http_multipart_options* o) {
    if (x->multipart) return x->multipart;
    if (x->body_mode != BODY_STREAM) return NULL;           /* (streaming handlers only) */
    x->multipart = mp_new(http_header_get(x, "content-type"), o);
    return x->multipart;
}

bool http_multipart_ready(http_ctx* x, http_multipart* m) {
    if (!m || m->has_ev) return true;
    for (;;) {
        if (mp_step(m)) { m->has_ev = true; return true; }
        if (!http_body_ready(x)) return false;              /* (it asked for more) */
        if (http_body_done(x)) { m->in_end = true; m->in = NULL; m->in_len = m->in_off = 0; continue; }
        http_str c = http_body_take(x);
        m->total += c.len;
        if (m->total > m->max_body) {
            mp_fail(m, 413, "the body is larger than max_body");
            m->has_ev = true;
            return true;
        }
        m->in = c.ptr;
        m->in_len = c.len;
        m->in_off = 0;
    }
}

int http_multipart_next(http_multipart* m, http_str* data) {
    if (data) *data = (http_str){NULL, 0};
    if (!m) return HTTP_MP_ERROR;
    if (!m->has_ev) return m->state == MP_FAILED ? HTTP_MP_ERROR : HTTP_MP_DATA;   /* (not ready: nothing) */
    if (data) *data = m->data;
    int ev = m->ev;
    if (ev != HTTP_MP_END && ev != HTTP_MP_ERROR) m->has_ev = false;   /* (the end stays) */
    return ev;
}

http_str http_multipart_name(const http_multipart* m) { return m ? m->name : (http_str){NULL, 0}; }
http_str http_multipart_filename(const http_multipart* m) { return m ? m->filename : (http_str){NULL, 0}; }
http_str http_multipart_content_type(const http_multipart* m) { return m ? m->ctype : (http_str){NULL, 0}; }
http_str http_multipart_header(const http_multipart* m, const char* name) {
    size_t n = strlen(name);
    for (int i = 0; m && i < m->nh; ++i)
        if (m->h[i].nl == n && strncasecmp(m->hdr + m->h[i].no, name, n) == 0)
            return (http_str){m->hdr + m->h[i].vo, m->h[i].vl};
    return (http_str){NULL, 0};
}
const char* http_multipart_error(const http_multipart* m) {
    return !m ? "not a multipart/form-data request" : m->state == MP_FAILED ? m->err : NULL;
}
int http_multipart_status(const http_multipart* m) {
    return !m ? 400 : m->state == MP_FAILED ? m->status : 0;
}

/* Buffered handlers: one field of a multipart/form-data body, whole. */
bool http_multipart_field(const http_ctx* x, const char* name, char* buf, size_t cap) {
    if (cap == 0) return false;
    struct http_multipart* m = mp_new(http_header_get(x, "content-type"), NULL);
    if (!m) return false;
    http_str b = http_body(x);
    m->in = b.ptr ? b.ptr : "";
    m->in_len = b.len;
    m->in_end = true;
    bool in_field = false, found = false, fits = true;
    size_t len = 0;
    while (mp_step(m)) {
        if (m->ev == HTTP_MP_END || m->ev == HTTP_MP_ERROR) break;
        if (m->ev == HTTP_MP_PART) {
            if (found) break;                   /* (the first part with that name) */
            in_field = http_str_eq(m->name, name);
            found = in_field;
        } else if (in_field) {
            if (len + m->data.len >= cap) fits = false;
            else memcpy(buf + len, m->data.ptr, m->data.len);
            len += m->data.len;
        }
    }
    bool ok = found && fits && m->state != MP_FAILED;
    free(m);
    if (ok) buf[len] = 0;
    return ok;
}
