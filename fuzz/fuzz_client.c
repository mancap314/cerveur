/*
 * fuzz_client.c - the HTTP client (src/client.c): response parsing, and the
 * checks on the url and the extra request headers.
 * SPDX-License-Identifier: MIT
 *
 * Input: a flags byte, then a url and request headers (each ended by a 0x00
 * byte), then the server's bytes, given to the parser in pieces whose sizes
 * the flags byte varies. Besides crashes, it checks:
 *   - headers found lie inside the bytes received, the status is 200-999
 *     once a response is complete, and a body never exceeds its limit;
 *   - an accepted url has a plain host, a port in range and no spaces or
 *     control characters in its target;
 *   - accepted request headers are CRLF-ended lines without controls.
 */
#define FUZZ_NAME "fuzz_client"
#include "fuzz.h"

static size_t fz_field(const uint8_t** d, size_t* n, char* out, size_t cap) {
    size_t i = 0;
    while (i < *n && (*d)[i]) ++i;
    size_t k = i < cap - 1 ? i : cap - 1;
    memcpy(out, *d, k);
    out[k] = 0;
    if (i < *n) ++i;
    *d += i;
    *n -= i;
    return k;
}

static void check_url(const char* url) {
    char host[256];
    int port = 0;
    http_str target;
    if (cl_parse_url(url, host, sizeof host, &port, &target)) return;
    if (!host[0] || port < 1 || port > 65535) abort();
    for (const char* q = host; *q; ++q)
        if (!isalnum((unsigned char)*q) && !strchr(".-_:", *q)) abort();
    for (size_t i = 0; i < target.len; ++i)
        if ((unsigned char)target.ptr[i] <= 0x20 || target.ptr[i] == 0x7F) abort();
}

static void check_headers(const char* h) {
    if (cl_check_headers(h)) return;
    size_t n = strlen(h);
    if (n && (n < 2 || memcmp(h + n - 2, "\r\n", 2) != 0)) abort();
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)h[i];
        if (ch == '\n' && (i == 0 || h[i - 1] != '\r')) abort();
        if (ch == '\r' && h[i + 1] != '\n') abort();
        if ((ch < 0x20 && ch != '\t' && ch != '\r' && ch != '\n') || ch == 0x7F) abort();
    }
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fz_init_common();
    if (size < 1) return 0;
    uint8_t flags = data[0];
    ++data;
    --size;
    char url[512], hdrs[1024];
    fz_field(&data, &size, url, sizeof url);
    fz_field(&data, &size, hdrs, sizeof hdrs);
    check_url(url);
    check_headers(hdrs);

    struct http_client* c = calloc(1, sizeof *c);
    if (!c) abort();
    c->fd = BAD_SOCK;
    c->head = malloc(CL_HEAD_MAX);
    if (!c->head) abort();
    c->is_head = flags & 1;
    c->stream = flags & 2;
    c->max_body = flags & 4 ? 64 : 1 << 20;
    cl_parser_init(c);
    size_t piece = (size_t)(flags >> 3) + 1;          /* 1..32 bytes at a time */
    int r = 0;
    for (size_t off = 0; off < size && r >= 0; off += piece) {
        size_t n = size - off < piece ? size - off : piece;
        r = cl_receive(c, (const char*)data + off, n);
        if (c->stream && c->body_len > CL_PIECE_MAX) abort();
        if (c->stream && c->head_done) c->body_len = 0;   /* (the handler took the piece) */
        if (r == 1) break;
    }
    if (r == 0) r = cl_eof(c);
    if (c->head_len > CL_HEAD_MAX || c->nhdr > CL_HEADERS_MAX) abort();
    if (c->head_done || r == 1) {
        for (int i = 0; i < c->nhdr; ++i)
            if ((size_t)c->hdr[i].no + c->hdr[i].nl > c->head_len || (size_t)c->hdr[i].vo + c->hdr[i].vl > c->head_len)
                abort();
        (void)http_client_header(c, "content-type");
    }
    if (r == 1 && !c->error) {
        if (c->status < 200 || c->status > 999) abort();
        if (!c->stream && c->body_len > c->max_body) abort();
        if (c->is_head && c->body_len) abort();
    }
    free(c->head);
    free(c->body);
    free(c);
    return 0;
}

static const fz_seed fuzz_seeds[] FZ_UNUSED = {
    FZ_SEED("\x08http://127.0.0.1:8080/a?b=1\0X-A: 1\r\n\0HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Test: y\r\n\r\nhello"),
    FZ_SEED("\x10http://example.com/\0\0HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n"),
    FZ_SEED("\x02http://[::1]:99/x\0\0HTTP/1.1 103 Early Hints\r\nLink: </a>\r\n\r\nHTTP/1.1 200 OK\r\n\r\nto the end"),
    FZ_SEED("\x01http://h/\0\0HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n"),
    FZ_SEED("\x04http://h/\0\0HTTP/1.1 200 OK\r\nContent-Length: 70\r\n\r\n0123456789012345678901234567890123456789012345678901234567890123456789"),
    FZ_SEED("\x00https://h/\0Host: x\r\n\0HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\nHTTP/1.1 200 OK\r\n"),
    FZ_SEED("\x00http://u@h:0/\0X A: 1\0HTTP/1.0 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello!"),
    FZ_SEED("\x18http://h:65535/a b\0X-A: 1\nX-B: 2\r\n\0HTTP/1.1 304 Not Modified\r\nETag: \"x\"\r\n\r\n"),
    /* (found while writing it: status 000, trailers after a chunked body, "[]" as the host) */
    FZ_SEED("\x08http://h/\0\0HTTP/1.1 000 OK\r\nContent-Length: 5\r\n\r\nhello"),
    FZ_SEED("\x10http://h/\0\0HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\nked\r\n\r\n3\r\n"),
    FZ_SEED("\x02http://[]:99/x\0\0HTTP/1.1 200 OK\r\n\r\n"),
    /* (found by CI: llhttp reads a body for a 1xx other than 100 and 101) */
    FZ_SEED("\x11http://h/\0\0HTTP/1.1 119 X\r\nContent-Length: 06\r\n\r\n0\r.h\0\0"
            "HTTP/1.1 200 OK\r\nContent-Length: 06\r\n\r\n"),
};
static const fz_seed fuzz_dict[] FZ_UNUSED = {
    FZ_SEED("HTTP/1.1 "), FZ_SEED("HTTP/1.0 "), FZ_SEED("\r\n"), FZ_SEED("\r\n\r\n"), FZ_SEED("Content-Length: "),
    FZ_SEED("Transfer-Encoding: chunked"), FZ_SEED("Connection: close"), FZ_SEED("100 Continue"),
    FZ_SEED("0\r\n\r\n"), FZ_SEED("http://"), FZ_SEED("["), FZ_SEED("]:"), FZ_SEED("@"), FZ_SEED("#"),
};

#include "fuzz_main.h"
