/*
 * fuzz_log.c - escaping of untrusted bytes for the logs (lo_esc in src/log.c).
 * SPDX-License-Identifier: MIT
 *
 * Input: a control byte (JSON or text, and the length limit), then the bytes
 * a client controls (a path, a user agent). Checked, for any input: the
 * result is one line (no raw control characters), quotes and backslashes are
 * always escaped, it is valid UTF-8, it respects the length limit, and in
 * JSON mode it decodes as a JSON string body (every escape is a valid one).
 */
#define FUZZ_NAME "fuzz_log"
#include "fuzz.h"

static void fz_check_output(const char* s, size_t n, bool json) {
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7F) abort();             /* a raw control character */
        if (c == '"') abort();                           /* an unescaped quote */
        if (c == '\\') {
            if (i + 1 >= n) abort();
            char e = s[i + 1];
            if (e == '"' || e == '\\') { i += 2; continue; }
            if (json && e == 'u') {
                if (i + 6 > n) abort();
                for (int k = 2; k < 6; ++k) if (!strchr("0123456789abcdef", s[i + k])) abort();
                i += 6;
                continue;
            }
            if (!json && e == 'x') {
                if (i + 4 > n || !strchr("0123456789abcdef", s[i + 2]) || !strchr("0123456789abcdef", s[i + 3])) abort();
                i += 4;
                continue;
            }
            abort();                                     /* an escape the reader won't understand */
        }
        if (c >= 0x80) {
            int len = utf8_seq((const unsigned char*)s + i, n - i);
            if (len < 2) abort();                        /* invalid UTF-8 got through */
            i += (size_t)len;
            continue;
        }
        ++i;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 1) return 0;
    bool json = data[0] & 1;
    size_t max = 8 + (data[0] >> 1) * 8;                 /* 8 .. 1024 */
    ++data, --size;
    char buf[2048];
    log_out o = {buf, 0, sizeof buf};
    lo_lit(&o, "X");                                     /* something before, as in a line */
    lo_esc(&o, (const char*)data, size, max, json);
    if (o.n - 1 > max) abort();                          /* past the limit */
    fz_check_output(buf + 1, o.n - 1, json);
    if (size >= 16) {                                    /* ip_text agrees with ip_to_str */
        ipaddr a;
        memcpy(a.b, data, 16);
        if (data[0] & 1) { memset(a.b, 0, 10); a.b[10] = a.b[11] = 0xFF; }   /* an IPv4 one */
        char t1[INET6_ADDRSTRLEN], t2[INET6_ADDRSTRLEN];
        size_t n1 = ip_text(&a, t1);
        ip_to_str(&a, t2, sizeof t2);
        if (n1 != strlen(t1) || strcmp(t1, t2) != 0) abort();
    }
    return 0;
}

static const fz_seed fuzz_seeds[] FZ_UNUSED = {
    FZ_SEED("\x01" "/users/42?q=a\"b\\c"),
    FZ_SEED("\x00" "Mozilla/5.0 \t \x01\x7f\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80"),
    FZ_SEED("\x03" "\xc3\x28\xa0\xa1\xe2\x28\xa1\xf0\x28\x8c\xbc\xed\xa0\x80\xc0\xaf"),
    FZ_SEED("\x02" "\n{\"fake\":\"log line\"}\n"),
};
static const fz_seed fuzz_dict[] FZ_UNUSED = {
    FZ_SEED("\""), FZ_SEED("\\"), FZ_SEED("\n"), FZ_SEED("\r"), FZ_SEED("\x00"), FZ_SEED("\xc3\xa9"),
    FZ_SEED("\xf0\x9f\x98\x80"), FZ_SEED("\xed\xa0\x80"), FZ_SEED("\xff"),
};
#include "fuzz_main.h"
