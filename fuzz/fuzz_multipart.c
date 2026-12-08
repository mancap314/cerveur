/*
 * fuzz_multipart.c - multipart/form-data bodies (src/multipart.c).
 * SPDX-License-Identifier: MIT
 *
 * Input: a flags byte, a boundary (ended by a 0x00 byte), then the body. The
 * body is parsed twice: whole, and in pieces of 1-64 bytes (the flags choose).
 * Besides crashes, it checks:
 *   - both give the same parts (name, filename, content type), the same data
 *     for each, and end the same way (the same error, or the end);
 *   - no part's data contains the delimiter, and every piece of data lies in
 *     the input or is the start of the delimiter (held-back bytes);
 *   - the limits hold: parts, header size.
 */
#define FUZZ_NAME "fuzz_multipart"
#include "fuzz.h"

typedef struct { char* p; size_t len, cap; } fz_buf;
static void fb_add(fz_buf* b, const void* p, size_t n) {
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 1024;
        while (cap < b->len + n) cap *= 2;
        char* q = realloc(b->p, cap);
        if (!q) abort();
        b->p = q;
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->len, p, n);
    b->len += n;
}

/* Run the parser over body, in pieces of `piece` bytes (0: whole), writing
   what it gives into the trace. */
static void run(http_str ctype, const http_multipart_options* o, const uint8_t* body, size_t size,
                size_t piece, fz_buf* trace) {
    struct http_multipart* m = mp_new(ctype, o);
    if (!m) { fb_add(trace, "no parser", 9); return; }
    size_t off = 0;
    fz_buf part = {0};
    bool in_part = false;
    for (;;) {
        if (!mp_step(m)) {
            if (off >= size) { m->in_end = true; m->in = NULL; m->in_len = m->in_off = 0; continue; }
            size_t n = piece && size - off > piece ? piece : size - off;
            m->in = (const char*)body + off;
            m->in_len = n;
            m->in_off = 0;
            off += n;
            continue;
        }
        if (m->ev == HTTP_MP_DATA) {
            const char* d = m->data.ptr;
            bool in_input = d >= (const char*)body && d + m->data.len <= (const char*)body + size;
            bool held = d == m->delim && m->data.len < m->dlen;
            if (!m->data.len || !(in_input || held)) abort();
            if (!in_part) abort();
            fb_add(&part, d, m->data.len);
            continue;
        }
        if (in_part) {                           /* a part ended: its data, whole */
            for (size_t i = 0; i + m->dlen <= part.len; ++i)
                if (memcmp(part.p + i, m->delim, m->dlen) == 0) abort();
            fb_add(trace, "D", 1);
            fb_add(trace, part.p, part.len);
            fb_add(trace, "\n", 1);
            part.len = 0;
        }
        if (m->ev == HTTP_MP_PART) {
            if (m->nparts > m->max_parts || m->hdr_len > m->hdr_cap || !m->name.ptr) abort();
            const char* h0 = m->hdr;
            const char* h1 = m->hdr + m->hdr_len;
            http_str f[3] = {m->name, m->filename, m->ctype};
            for (int i = 0; i < 3; ++i) {
                if (f[i].ptr && (f[i].ptr < h0 || f[i].ptr + f[i].len > h1)) abort();
                fb_add(trace, "P", 1);
                fb_add(trace, f[i].ptr ? f[i].ptr : "-", f[i].ptr ? f[i].len : 1);
            }
            fb_add(trace, "\n", 1);
            in_part = true;
            continue;
        }
        if (m->ev == HTTP_MP_END) fb_add(trace, "END", 3);
        else {
            fb_add(trace, "ERR ", 4);
            fb_add(trace, m->err, strlen(m->err));
            if (m->status != 400 && m->status != 413) abort();
        }
        break;
    }
    free(part.p);
    free(m);
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fz_init_common();
    if (size < 1) return 0;
    uint8_t flags = data[0];
    ++data;
    --size;
    size_t i = 0;
    while (i < size && data[i]) ++i;
    if (i > 100) return 0;
    char ctype[160];
    int cl = snprintf(ctype, sizeof ctype, "multipart/form-data; boundary=%.*s", (int)i, (const char*)data);
    if (cl < 0 || (size_t)cl >= sizeof ctype) return 0;
    const uint8_t* body = data + (i < size ? i + 1 : i);
    size_t blen = size - (size_t)(body - data);
    http_multipart_options o = {.max_parts = flags & 1 ? 3 : 0, .max_header_size = flags & 2 ? 64 : 0};
    fz_buf whole = {0}, pieces = {0};
    run((http_str){ctype, (size_t)cl}, &o, body, blen, 0, &whole);
    run((http_str){ctype, (size_t)cl}, &o, body, blen, (size_t)(flags >> 2) + 1, &pieces);
    if (whole.len != pieces.len || (whole.len && memcmp(whole.p, pieces.p, whole.len) != 0)) abort();
    free(whole.p);
    free(pieces.p);
    return 0;
}

static const fz_seed fuzz_seeds[] FZ_UNUSED = {
    FZ_SEED("\x04XyZ\0--XyZ\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nhello\r\n--XyZ\r\n"
            "Content-Disposition: form-data; name=\"f\"; filename=\"x.txt\"\r\nContent-Type: text/plain\r\n\r\n"
            "line1\r\nline2\r\n--Xy\r\n--XyZ--\r\nepilogue"),
    FZ_SEED("\x00b\0preamble\r\n--b  \r\ncontent-disposition: FORM-DATA; NAME=x\r\n\r\n\r\n\r\n--b--"),
    FZ_SEED("\x01b\0--b\r\nContent-Disposition: form-data; name=a\r\n\r\n1\r\n--b\r\nContent-Disposition: form-data; name=b\r\n\r\n2\r\n"
            "--b\r\nContent-Disposition: form-data; name=c\r\n\r\n3\r\n--b\r\nContent-Disposition: form-data; name=d\r\n\r\n4\r\n--b--"),
    FZ_SEED("\x02----WebKitFormBoundary7MA4YWxkTrZu0gW\0------WebKitFormBoundary7MA4YWxkTrZu0gW\r\n"
            "Content-Disposition: form-data; name=\"file\"; filename=\"a\\\"b.bin\"\r\nContent-Type: application/octet-stream\r\n\r\n"
            "\r\r\n\r\n-\r\n--\r\n------WebKitFormBoundary7MA4YWxkTrZu0g\r\n------WebKitFormBoundary7MA4YWxkTrZu0gW--\r\n"),
    FZ_SEED("\x08q\0--q\r\nContent-Type: multipart/mixed; boundary=z\r\nContent-Disposition: form-data; name=n\r\n\r\n--z--\r\n--q--"),
    FZ_SEED("\x10q\0--q\r\n Folded: x\r\n\r\n\r\n--q--"),
    FZ_SEED("\x0cq\0--qX\r\n\r\n"),
};
static const fz_seed fuzz_dict[] FZ_UNUSED = {
    FZ_SEED("\r\n"), FZ_SEED("\r\n\r\n"), FZ_SEED("--"), FZ_SEED("Content-Disposition: form-data; name="),
    FZ_SEED("; filename="), FZ_SEED("Content-Type: "), FZ_SEED("multipart/"), FZ_SEED("\""), FZ_SEED("\\\""),
};

#include "fuzz_main.h"
