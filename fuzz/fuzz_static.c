/*
 * fuzz_static.c - static files (src/static.c): the path check, Range,
 * If-None-Match, HTTP dates and content types.
 * SPDX-License-Identifier: MIT
 *
 * Input: fields separated by 0x00 bytes: a path below the root (as the
 * router hands it over, decoded), a Range header, an If-None-Match header, a
 * date, and bytes for a file size and a timestamp. Besides crashes, it checks:
 *   - a path static_path_ok() accepts has none of the shapes it must refuse,
 *     checked again here independently: empty, "." or ".." segments, hidden
 *     names, a leading "/", backslashes, colons, NUL and other controls;
 *   - a range it returns lies inside the file;
 *   - a date formats and parses back to itself.
 */
#define FUZZ_NAME "fuzz_static"
#include "fuzz.h"

static char* fz_cstr(const uint8_t* p, size_t n) {
    char* s = malloc(n + 1);
    if (!s) abort();
    memcpy(s, p, n);
    s[n] = 0;
    return s;
}

static void check_path(const char* p, size_t n) {
    if (!static_path_ok(p, n)) return;
    if (n > STATIC_PATH_MAX || (n && p[0] == '/')) abort();
    size_t s = 0;
    for (size_t i = 0; i <= n; ++i) {
        if (i < n && p[i] != '/') {
            unsigned char ch = (unsigned char)p[i];
            if (ch < 0x20 || ch == 0x7F || ch == '\\' || ch == ':') abort();
            continue;
        }
        size_t len = i - s;
        if (i == n && len == 0) break;                 /* a trailing "/" (or the root) */
        if (len == 0) abort();                          /* "//" */
        if (p[s] == '.') abort();                       /* ".", "..", hidden */
        s = i + 1;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    fz_init_common();
    http_str f[5] = {{0}};
    size_t nf = 0, start = 0;
    for (size_t i = 0; i <= size && nf < 5; ++i)
        if (i == size || data[i] == 0) { f[nf++] = (http_str){(const char*)data + start, i - start}; start = i + 1; }
    for (; nf < 5; ++nf) f[nf] = (http_str){"", 0};
    /* (the fields can't hold a NUL: also the path with NULs, as %00 decodes) */
    check_path(f[0].ptr, f[0].len);
    check_path((const char*)data, size);

    uint64_t fsize = 0;
    int64_t t = 0;
    for (size_t i = 0; i < f[4].len && i < 8; ++i) fsize = fsize << 8 | (uint8_t)f[4].ptr[i];
    for (size_t i = 8; i < f[4].len && i < 16; ++i) t = (int64_t)((uint64_t)t << 8 | (uint8_t)f[4].ptr[i]);
    if (f[4].len <= 2) fsize = f[4].len ? (uint8_t)f[4].ptr[0] : 12;   /* small sizes are interesting */

    uint64_t a = 0, b = 0;
    int r = range_parse(f[1], fsize, &a, &b);
    if (r == 1 && !(a <= b && b < fsize)) abort();

    char* tag = fz_cstr((const uint8_t*)f[2].ptr, f[2].len);
    (void)etag_matches(f[2], "\"5f3a-c\"");
    (void)etag_matches(f[2], tag);
    (void)http_content_type(tag);
    free(tag);

    char out[30];
    int64_t d = http_date_parse(f[3]);
    if (d >= 0) {
        http_date_format(d, out);
        if (strlen(out) != 29 || http_date_parse((http_str){out, 29}) != d) abort();
    }
    http_date_format(t, out);
    int64_t back = http_date_parse((http_str){out, strlen(out)});
    int64_t clamped = t < -62167219200 ? -62167219200 : t > 253402300799 ? 253402300799 : t;
    if (strlen(out) != 29 || back != clamped) abort();
    return 0;
}

static const fz_seed fuzz_seeds[] FZ_UNUSED = {
    FZ_SEED("css/site.css\0bytes=0-99\0\"5f3a-c\", W/\"x\"\0Sun, 06 Nov 1994 08:49:37 GMT\0\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x5f\x00\x00\x00"),
    FZ_SEED("docs/\0bytes=-5\0*\0Thu, 01 Jan 1970 00:00:00 GMT\0\x0c"),
    FZ_SEED("../etc/passwd\0bytes=5-\0W/\"5f3a-c\"\0Fri, 31 Dec 9999 23:59:59 GMT\0"),
    FZ_SEED("a/.git/config\0bytes=0-1,3-4\0\"\0Mon, 29 Feb 2000 12:00:00 GMT\0\x01"),
    FZ_SEED("CON.txt\0bytes=99999999999999999999-\0,,,\0Tue, 30 Feb 2001 25:61:61 GMT\0\xff\xff\xff\xff\xff\xff\xff\xff\x80\x00\x00\x00\x00\x00\x00\x00"),
    FZ_SEED("x\\..\\y\0BYTES = 1-2 \0 \"a\" , \"b\"\0Sun, 06 Nov 1994 08:49:37 UTC\0"),
    FZ_SEED("PROGRA~1/file.\0bytes=-0\0W/\0\0"),
    FZ_SEED("../etd\0b5-\0W/\"5f3a-c\"\0Fri, 31 Dec 9999 23:59:60 GMT\0"),   /* (found by CI: past the last date) */
};
static const fz_seed fuzz_dict[] FZ_UNUSED = {
    FZ_SEED("/"), FZ_SEED(".."), FZ_SEED("."), FZ_SEED("\\"), FZ_SEED(":"), FZ_SEED("~1"),
    FZ_SEED("CON"), FZ_SEED("COM\xc2\xb9"), FZ_SEED("LPT1"), FZ_SEED("CLOCK$"), FZ_SEED("CONOUT$"),
    FZ_SEED("bytes="), FZ_SEED("-"), FZ_SEED(","), FZ_SEED("W/"), FZ_SEED("\""), FZ_SEED("*"),
    FZ_SEED(" GMT"), FZ_SEED("Feb"), FZ_SEED(", "), FZ_SEED("index.html"),
};

#include "fuzz_main.h"
