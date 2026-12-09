/*
 * src/static.c - static files: HTTP_STATIC routes (http_static_serve).
 *
 * The request path is decoded once (by the router, into the "path"
 * parameter) and checked by static_path_ok(); the file is then opened
 * beneath the root directory on the worker pool, and read there in pieces
 * that the handler sends.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#endif

#define STATIC_PATH_MAX 1024           /* longest path below the root */
#define STATIC_SEG_MAX  255            /* longest name in it */
#define STATIC_BUF_MAX  ((size_t)256 * 1024)   /* read buffer, for files at least this big */

/* ======================================================================== */
/* Paths                                                                    */
/* ======================================================================== */

/* A name Windows maps to a device whatever the directory or extension:
   CON, PRN, AUX, NUL, CLOCK$, CONIN$, CONOUT$, COM0-9 and LPT0-9 (also with
   superscript digits), "CON.txt", "con  .log". */
static bool static_is_device(const char* s, size_t n) {
    size_t b = 0;
    while (b < n && s[b] != '.') ++b;                   /* the base name ... */
    while (b > 0 && s[b - 1] == ' ') --b;               /* ... without trailing spaces */
    char u[8];
    if (b < 3 || b > 7) return false;
    for (size_t i = 0; i < b; ++i) u[i] = (char)((s[i] >= 'a' && s[i] <= 'z') ? s[i] - 32 : s[i]);
    if (b == 3) return !memcmp(u, "CON", 3) || !memcmp(u, "PRN", 3) || !memcmp(u, "AUX", 3)
                       || !memcmp(u, "NUL", 3);
    if (!memcmp(u, "COM", 3) || !memcmp(u, "LPT", 3)) {
        if (b == 4) return u[3] >= '0' && u[3] <= '9';
        if (b == 5) return (unsigned char)u[3] == 0xC2 &&       /* ¹ ² ³ */
                           ((unsigned char)u[4] == 0xB9 || (unsigned char)u[4] == 0xB2 ||
                            (unsigned char)u[4] == 0xB3);
        return false;
    }
    return (b == 6 && !memcmp(u, "CLOCK$", 6)) || (b == 6 && !memcmp(u, "CONIN$", 6))
           || (b == 7 && !memcmp(u, "CONOUT$", 7));
}

/* Is this path below the root (already percent-decoded, without a leading
   "/") one we may look up? "" is the root itself; a trailing "/" asks for a
   directory. Refused: empty segments, "." and ".." and every other name
   starting with "." (hidden files), names ending in "." or " " (Windows drops
   them), "~" followed by a digit (8.3 short names, which reach long names by
   another spelling), device names, control characters, and \ : * ? " < > |
   (separators, drive letters and streams, wildcards). The same rules on every
   platform, so a site behaves the same wherever it runs. */
static bool static_path_ok(const char* p, size_t n) {
    if (n > STATIC_PATH_MAX) return false;
    size_t i = 0;
    while (i < n) {
        size_t s = i;
        while (i < n && p[i] != '/') {
            unsigned char ch = (unsigned char)p[i];
            if (ch < 0x20 || ch == 0x7F || strchr("\\:*?\"<>|", ch)) return false;
            if (ch == '~' && i + 1 < n && p[i + 1] >= '0' && p[i + 1] <= '9') return false;
            ++i;
        }
        size_t len = i - s;
        if (len == 0 || len > STATIC_SEG_MAX) return false;  /* "//", a leading "/" */
        if (p[s] == '.' || p[i - 1] == '.' || p[i - 1] == ' ') return false;
        if (static_is_device(p + s, len)) return false;
        if (i < n) ++i;                                      /* the "/" (a last one: a directory) */
    }
    return true;
}

/* ======================================================================== */
/* Content types, dates, validators, ranges                                 */
/* ======================================================================== */

const char* http_content_type(const char* name) {
    static const struct { const char* ext; const char* type; } types[] = {
        {"html", "text/html; charset=utf-8"}, {"htm", "text/html; charset=utf-8"},
        {"css", "text/css; charset=utf-8"}, {"js", "text/javascript; charset=utf-8"},
        {"mjs", "text/javascript; charset=utf-8"}, {"json", "application/json"},
        {"map", "application/json"}, {"txt", "text/plain; charset=utf-8"},
        {"md", "text/markdown; charset=utf-8"}, {"csv", "text/csv; charset=utf-8"},
        {"xml", "application/xml"}, {"svg", "image/svg+xml"}, {"png", "image/png"},
        {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"gif", "image/gif"},
        {"webp", "image/webp"}, {"avif", "image/avif"}, {"ico", "image/x-icon"},
        {"woff", "font/woff"}, {"woff2", "font/woff2"}, {"ttf", "font/ttf"}, {"otf", "font/otf"},
        {"pdf", "application/pdf"}, {"wasm", "application/wasm"}, {"mp4", "video/mp4"},
        {"webm", "video/webm"}, {"mp3", "audio/mpeg"}, {"ogg", "audio/ogg"}, {"wav", "audio/wav"},
        {"zip", "application/zip"}, {"gz", "application/gzip"},
        {"webmanifest", "application/manifest+json"},
    };
    const char* dot = NULL;
    for (const char* p = name; *p; ++p) {
        if (*p == '/') dot = NULL;
        else if (*p == '.') dot = p;
    }
    if (dot)
        for (size_t i = 0; i < sizeof types / sizeof types[0]; ++i)
            if (strcasecmp(dot + 1, types[i].ext) == 0) return types[i].type;
    return "application/octet-stream";
}

/* Days since 1970-01-01 and back (proleptic Gregorian; H. Hinnant's algorithms). */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
static void civil_from_days(int64_t z, int64_t* y, unsigned* m, unsigned* d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int64_t)yoe + era * 400 + (*m <= 2);
}

static const char k_wday[] = "ThuFriSatSunMonTueWed";     /* from 1970-01-01, a Thursday */
static const char k_month[] = "JanFebMarAprMayJunJulAugSepOctNovDec";

/* An IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT"), whatever the locale: 29
   characters and a NUL. Years outside 0..9999 are clamped. */
static void http_date_format(int64_t t, char out[30]) {
    if (t < -62167219200) t = -62167219200;             /* 0000-01-01 */
    if (t > 253402300799) t = 253402300799;             /* 9999-12-31 23:59:59 */
    int64_t days = t >= 0 ? t / 86400 : -((-t + 86399) / 86400);
    int64_t secs = t - days * 86400, y;
    unsigned m, d;
    civil_from_days(days, &y, &m, &d);
    size_t w = (size_t)(((days % 7) + 7) % 7);
    /* By hand: every field has a fixed width, and no locale gets a say. */
    memcpy(out, k_wday + (size_t)3 * w, 3);
    out[3] = ',';
    out[4] = ' ';
    out[7] = ' ';
    out[5] = (char)('0' + d / 10);
    out[6] = (char)('0' + d % 10);
    memcpy(out + 8, k_month + (size_t)3 * (m - 1), 3);
    out[11] = ' ';
    for (int i = 15, v = (int)y; i >= 12; --i, v /= 10) out[i] = (char)('0' + v % 10);
    int hms[3] = {(int)(secs / 3600), (int)(secs / 60 % 60), (int)(secs % 60)};
    for (int k = 0; k < 3; ++k) {
        out[16 + 3 * k] = k ? ':' : ' ';
        out[17 + 3 * k] = (char)('0' + hms[k] / 10);
        out[18 + 3 * k] = (char)('0' + hms[k] % 10);
    }
    memcpy(out + 25, " GMT", 5);                        /* (with the NUL) */
}

/* Parse an IMF-fixdate; -1 if it isn't one. (The obsolete RFC 850 and asctime
   formats aren't accepted: a date we can't read only costs a full response.) */
static int64_t http_date_parse(http_str s) {
    const char* p = s.ptr;
    if (s.len != 29 || p[3] != ',' || p[4] != ' ' || p[7] != ' ' || p[11] != ' ' || p[16] != ' '
        || p[19] != ':' || p[22] != ':' || p[25] != ' ' || memcmp(p + 26, "GMT", 3) != 0) return -1;
    int v[6];
    static const int at[6] = {5, 12, 17, 20, 23, 0}, len[6] = {2, 4, 2, 2, 2, 0};
    for (int k = 0; k < 5; ++k) {
        v[k] = 0;
        for (int i = 0; i < len[k]; ++i) {
            char ch = p[at[k] + i];
            if (ch < '0' || ch > '9') return -1;
            v[k] = v[k] * 10 + (ch - '0');
        }
    }
    int mon = -1;
    for (int i = 0; i < 12; ++i)
        if (memcmp(p + 8, k_month + (size_t)3 * (size_t)i, 3) == 0) mon = i + 1;
    if (mon < 0 || v[0] < 1 || v[0] > 31 || v[2] > 23 || v[3] > 59 || v[4] > 60) return -1;
    int64_t t = days_from_civil(v[1], (unsigned)mon, (unsigned)v[0]) * 86400 + (int64_t)v[2] * 3600
                + (int64_t)v[3] * 60 + v[4];
    return t > 253402300799 ? -1 : t;                   /* (a leap second past 9999-12-31) */
}

/* If-None-Match against our entity tag (weak comparison: W/ ignored), or "*". */
static bool etag_matches(http_str h, const char* etag) {
    size_t el = strlen(etag), i = 0;
    while (i < h.len) {
        while (i < h.len && (h.ptr[i] == ' ' || h.ptr[i] == '\t' || h.ptr[i] == ',')) ++i;
        if (i == h.len) break;
        if (h.ptr[i] == '*') return true;
        if (h.len - i >= 2 && h.ptr[i] == 'W' && h.ptr[i + 1] == '/') i += 2;
        if (i < h.len && h.ptr[i] == '"') {
            size_t s = i++;
            while (i < h.len && h.ptr[i] != '"') ++i;
            if (i == h.len) return false;               /* unterminated */
            ++i;
            if (i - s == el && memcmp(h.ptr + s, etag, el) == 0) return true;
        } else {
            while (i < h.len && h.ptr[i] != ',') ++i;   /* not an entity tag: skip it */
        }
    }
    return false;
}

static bool range_num(const char* p, const char* e, uint64_t* out) {
    if (p == e) return false;
    uint64_t v = 0;
    for (; p < e; ++p) {
        if (*p < '0' || *p > '9' || v > (UINT64_MAX - 9) / 10) return false;
        v = v * 10 + (uint64_t)(*p - '0');
    }
    *out = v;
    return true;
}

/* A Range header for a file of `size` bytes: 1 with the bytes [*from, *to]
   to send, -1 if unsatisfiable (416), 0 to ignore it and send the whole
   file (not "bytes", malformed, or several ranges: we serve one). */
static int range_parse(http_str h, uint64_t size, uint64_t* from, uint64_t* to) {
    const char* p = h.ptr;
    const char* e = h.ptr + h.len;
    if (h.len < 6 || strncasecmp(p, "bytes=", 6) != 0) return 0;
    p += 6;
    while (p < e && (*p == ' ' || *p == '\t')) ++p;
    while (e > p && (e[-1] == ' ' || e[-1] == '\t')) --e;
    const char* dash = memchr(p, '-', (size_t)(e - p));
    if (!dash || memchr(p, ',', (size_t)(e - p))) return 0;
    uint64_t a, b;
    if (dash == p) {                                    /* "-n": the last n bytes */
        if (!range_num(dash + 1, e, &b)) return 0;
        if (b == 0 || size == 0) return -1;
        *from = b >= size ? 0 : size - b;
        *to = size - 1;
        return 1;
    }
    if (!range_num(p, dash, &a)) return 0;
    if (dash + 1 == e) b = UINT64_MAX;                  /* "a-": to the end */
    else if (!range_num(dash + 1, e, &b) || b < a) return 0;
    if (a >= size) return -1;
    *from = a;
    *to = b >= size ? size - 1 : b;
    return 1;
}

/* ======================================================================== */
/* Files beneath a root (on the worker pool)                                */
/* ======================================================================== */

enum { ST_OK, ST_NOT_FOUND, ST_REDIRECT, ST_ERROR };

#ifdef _WIN32
typedef HANDLE sfile;

static wchar_t* static_wide(const char* s, size_t extra) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t* w = malloc(((size_t)n + extra) * sizeof *w);
    if (w && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) != n) {
        free(w);
        w = NULL;
    }
    return w;
}

/* The final path of an open handle (\\?\C:\...), allocated. */
static wchar_t* static_final(HANDLE h) {
    DWORD n = GetFinalPathNameByHandleW(h, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n) return NULL;
    wchar_t* w = malloc(((size_t)n + 1) * sizeof *w);
    if (w && GetFinalPathNameByHandleW(h, w, n + 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS) == 0) {
        free(w);
        w = NULL;
    }
    return w;
}

/* Open rel beneath root: the file's final path (links and junctions
   followed) must still be inside the root's. */
static int sfile_open(const char* root, const char* rel, sfile* out, bool* is_dir, uint64_t* size,
                      int64_t* mtime, uint64_t* version) {
    int rc = ST_NOT_FOUND;
    wchar_t *wroot = static_wide(root, 0), *rfinal = NULL, *wrel = NULL, *full = NULL, *ffinal = NULL;
    HANDLE rh = INVALID_HANDLE_VALUE, h = INVALID_HANDLE_VALUE;
    if (!wroot || !(wrel = static_wide(rel, 0))) goto done;
    rh = CreateFileW(wroot, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (rh == INVALID_HANDLE_VALUE || !(rfinal = static_final(rh))) { rc = ST_ERROR; goto done; }
    size_t rl = wcslen(rfinal), ll = wcslen(wrel);
    while (rl > 0 && rfinal[rl - 1] == L'\\') rfinal[--rl] = 0;   /* (a drive's root: C:\) */
    if (!(full = malloc((rl + ll + 2) * sizeof *full))) { rc = ST_ERROR; goto done; }
    memcpy(full, rfinal, rl * sizeof *full);
    full[rl] = L'\\';
    for (size_t i = 0; i <= ll; ++i) full[rl + 1 + i] = wrel[i] == L'/' ? L'\\' : wrel[i];
    h = CreateFileW(full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) goto done;
    if (!(ffinal = static_final(h))) { rc = ST_ERROR; goto done; }
    size_t fl = wcslen(ffinal);
    if (fl < rl || _wcsnicmp(ffinal, rfinal, rl) != 0 || (fl > rl && ffinal[rl] != L'\\'))
        goto done;                                      /* outside the root */
    BY_HANDLE_FILE_INFORMATION fi;
    if (!GetFileInformationByHandle(h, &fi)) { rc = ST_ERROR; goto done; }
    if (fi.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_DEVICE))
        goto done;
    *is_dir = (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!*is_dir && GetFileType(h) != FILE_TYPE_DISK) goto done;
    *size = (uint64_t)fi.nFileSizeHigh << 32 | fi.nFileSizeLow;
    uint64_t ft = (uint64_t)fi.ftLastWriteTime.dwHighDateTime << 32 | fi.ftLastWriteTime.dwLowDateTime;
    *version = ft;                                      /* 100 ns since 1601 */
    *mtime = (int64_t)(ft / 10000000) - 11644473600LL;
    *out = h;
    h = INVALID_HANDLE_VALUE;
    rc = ST_OK;
done:
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (rh != INVALID_HANDLE_VALUE) CloseHandle(rh);
    free(wroot); free(rfinal); free(wrel); free(full); free(ffinal);
    return rc;
}

static long sfile_read(sfile f, uint64_t off, char* buf, size_t n) {
    OVERLAPPED ov = {0};
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    if (!ReadFile(f, buf, (DWORD)n, &got, &ov)) return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    return (long)got;
}
static void sfile_close(sfile f) { CloseHandle(f); }

#else
typedef int sfile;

#ifndef SYS_openat2
#define SYS_openat2 437                /* (the same number on every architecture) */
#endif
struct static_open_how { uint64_t flags, mode, resolve; };
#define STATIC_RESOLVE_NO_MAGICLINKS 0x02
#define STATIC_RESOLVE_BENEATH       0x08

/* Without openat2 (before Linux 5.6): one component at a time, refusing every
   symbolic link. */
static int static_walk(int rootfd, const char* rel, int flags) {
    int fd = openat(rootfd, ".", O_RDONLY | O_CLOEXEC | O_DIRECTORY);
    char seg[STATIC_SEG_MAX + 1];
    for (const char* p = rel; fd >= 0 && *p; ) {
        size_t n = 0;
        while (p[n] && p[n] != '/') ++n;
        if (n > STATIC_SEG_MAX) { close(fd); errno = ENAMETOOLONG; return -1; }
        memcpy(seg, p, n);
        seg[n] = 0;
        p += n;
        bool last = !*p || !p[1];                      /* (a trailing "/" ends it too) */
        if (*p) ++p;
        int next = openat(fd, seg, (last ? flags : O_RDONLY | O_DIRECTORY | O_CLOEXEC) | O_NOFOLLOW);
        close(fd);
        fd = next;
        if (last) break;
    }
    return fd;
}

/* Open rel beneath root: openat2 refuses any path, symbolic link or ".."
   that would leave it. O_NONBLOCK: a FIFO there must not block a worker
   (regular files ignore it). */
static int sfile_open(const char* root, const char* rel, sfile* out, bool* is_dir, uint64_t* size,
                      int64_t* mtime, uint64_t* version) {
    int rootfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rootfd < 0) return ST_ERROR;
    int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY;
    struct static_open_how how = {(uint64_t)flags, 0, STATIC_RESOLVE_BENEATH | STATIC_RESOLVE_NO_MAGICLINKS};
    int fd = (int)syscall(SYS_openat2, rootfd, *rel ? rel : ".", &how, sizeof how);
    if (fd < 0 && (errno == ENOSYS || errno == EPERM))  /* old kernel, or a filter without it */
        fd = static_walk(rootfd, rel, flags);
    close(rootfd);
    if (fd < 0) return errno == EMFILE || errno == ENFILE || errno == ENOMEM ? ST_ERROR : ST_NOT_FOUND;
    struct stat st;
    if (fstat(fd, &st) != 0 || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
        close(fd);
        return ST_NOT_FOUND;
    }
    *is_dir = S_ISDIR(st.st_mode);
    *size = (uint64_t)st.st_size;
    *mtime = (int64_t)st.st_mtim.tv_sec;
    *version = (uint64_t)st.st_mtim.tv_sec * 1000000000u + (uint64_t)st.st_mtim.tv_nsec;
    *out = fd;
    return ST_OK;
}

static long sfile_read(sfile f, uint64_t off, char* buf, size_t n) {
    for (;;) {
        ssize_t r = pread(f, buf, n, (off_t)off);
        if (r >= 0 || errno != EINTR) return (long)r;
    }
}
static void sfile_close(sfile f) { close(f); }
#endif

/* ======================================================================== */
/* The handler                                                              */
/* ======================================================================== */

struct static_task {
    HTTP_TASK;
    http_job job;
    /* Who closes the file and frees the buffer: 0 nobody is reading, 1 a job
       is, 2 the handler has ended. Whichever side comes second releases them
       (a job may outlive its handler: see http_offload). */
    _Atomic int inflight;
    bool has_file, head, dir_slash;
    bool want_br, want_gz, gz_first;   /* precompressed variants to look for, in this order */
    char enc;                          /* the one found: 'b' (.br), 'g' (.gz), or 0 */
    sfile f;
    const http_static_options* o;
    int result;                        /* the open job's: ST_* */
    uint64_t size, version, off, end;  /* the file; the bytes [off, end) still to send */
    int64_t mtime;
    char* buf;                         /* read buffer (allocated by the open job) ... */
    size_t buf_cap, buf_len;           /* ... its size, and the bytes in it ... */
    uint64_t buf_off;                  /* ... which are the file's from this offset */
    size_t piece;                      /* being sent: buf + (off - buf_off), this long */
    long nread;
    char rel[STATIC_PATH_MAX + 16];    /* (room for "index.html") */
    char etag[48], lastmod[32], range[80];
};
_Static_assert(sizeof(struct static_task) <= HTTP_STATIC_TASK_SIZE, "HTTP_STATIC_TASK_SIZE");

static void static_release(struct static_task* t) {
    if (t->has_file) sfile_close(t->f);
    t->has_file = false;
    free(t->buf);
    t->buf = NULL;
}
static void static_job_end(struct static_task* t) {
    if (atomic_exchange(&t->inflight, 0) == 2) static_release(t);
}

/* Precompressed: replace the open file with file.br or file.gz, if the
   client takes that encoding and the variant is a regular file beneath the
   root (the original exists: a client without the encoding sees the same
   files). */
static void static_variant(struct static_task* t) {
    static const char ext[2][4] = {".br", ".gz"};
    size_t n = strlen(t->rel);
    char v[sizeof t->rel + 4];
    for (int k = 0; k < 2; ++k) {
        int e = t->gz_first ? 1 - k : k;
        if (!(e == 0 ? t->want_br : t->want_gz)) continue;
        memcpy(v, t->rel, n);
        memcpy(v + n, ext[e], 4);
        sfile f;
        bool dir = false;
        uint64_t size, version;
        int64_t mtime;
        if (sfile_open(t->o->root, v, &f, &dir, &size, &mtime, &version) != ST_OK) continue;
        if (dir) {
            sfile_close(f);
            continue;
        }
        sfile_close(t->f);
        t->f = f;
        t->size = size;
        t->version = version;
        t->mtime = mtime;
        t->enc = e == 0 ? 'b' : 'g';
        return;
    }
}

/* Worker: open the file (or the directory's index.html), and read its
   beginning: for most files that is the whole of it, in this one job. */
static void static_open_job(void* arg) {
    struct static_task* t = arg;
    bool dir = false;
    t->result = sfile_open(t->o->root, t->rel, &t->f, &dir, &t->size, &t->mtime, &t->version);
    if (t->result == ST_OK && dir) {
        sfile_close(t->f);
        size_t n = strlen(t->rel);
        if (!t->o->index) t->result = ST_NOT_FOUND;
        else if (n && !t->dir_slash) t->result = ST_REDIRECT;
        else {
            memcpy(t->rel + n, "index.html", 11);
            t->result = sfile_open(t->o->root, t->rel, &t->f, &dir, &t->size, &t->mtime, &t->version);
            if (t->result == ST_OK && dir) {
                sfile_close(t->f);
                t->result = ST_NOT_FOUND;
            }
        }
    }
    if (t->result == ST_OK && (t->want_br || t->want_gz)) static_variant(t);
    if (t->result == ST_OK) {
        t->has_file = true;
        t->buf_cap = t->size < 4096 ? 4096 : t->size > STATIC_BUF_MAX ? STATIC_BUF_MAX : (size_t)t->size;
        t->buf = malloc(t->buf_cap);
        if (!t->buf) t->result = ST_ERROR;
        else if (!t->head && t->size) {
            long n = sfile_read(t->f, 0, t->buf, t->buf_cap < t->size ? t->buf_cap : (size_t)t->size);
            t->buf_len = n > 0 ? (size_t)n : 0;
        }
    }
    static_job_end(t);
}

static void static_read_job(void* arg) {
    struct static_task* t = arg;
    uint64_t want = t->end - t->off;
    t->nread = sfile_read(t->f, t->off, t->buf, want < t->buf_cap ? (size_t)want : t->buf_cap);
    static_job_end(t);
}

/* Directory without its "/": redirect there, keeping the query. */
static void static_redirect(http_ctx* x) {
    char loc[4096];             /* (a Location header longer than xhdr couldn't be sent) */
    size_t n = 0;
    http_str p = http_path(x);
    if (p.len + 2 + x->query.len >= sizeof loc) {
        http_respond(x, 404, "text/plain", "not found\n", 10);
        return;
    }
    memcpy(loc, p.ptr, p.len);
    n = p.len;
    loc[n++] = '/';
    if (x->query.len) {
        loc[n++] = '?';
        memcpy(loc + n, x->query.ptr, x->query.len);
        n += x->query.len;
    }
    loc[n] = 0;
    http_redirect(x, 301, loc);
}

int http_static_serve(void* task) {
    struct static_task* t = task;
    http_ctx* x = t->x;
    cco_async (t) {
        t->o = http_route_data(x);
        http_str p = http_param(x, "path");
        if (!t->o || !t->o->root || !static_path_ok(p.ptr, p.len)) {
            http_respond(x, 404, "text/plain", "not found\n", 10);
            cco_return;
        }
        memcpy(t->rel, p.ptr, p.len);
        t->rel[p.len] = 0;
        t->dir_slash = p.len == 0 || p.ptr[p.len - 1] == '/';
        t->head = http_str_eq(http_method(x), "HEAD");
        t->enc = 0;
        t->want_br = t->want_gz = false;
        if (t->o->precompressed && !http_header_get(x, "range").ptr) {   /* (ranges: of the file itself) */
            int qb = http_header_q(x, "accept-encoding", "br"), qg = http_header_q(x, "accept-encoding", "gzip");
            t->want_br = qb > 0;
            t->want_gz = qg > 0;
            t->gz_first = qg > qb;
        }
        atomic_store(&t->inflight, 1);
        http_offload(x, &t->job, static_open_job, t);
        cco_await(http_job_done(x, &t->job));

        if (t->result != ST_OK) {
            if (t->result == ST_REDIRECT) static_redirect(x);
            else if (t->result == ST_ERROR) http_respond(x, 500, "text/plain", "internal server error\n", 22);
            else http_respond(x, 404, "text/plain", "not found\n", 10);
            cco_return;
        }

        /* Validators, then the conditions on them (RFC 9110 13.2.2). */
        snprintf(t->etag, sizeof t->etag, "\"%llx-%llx%s\"", (unsigned long long)t->version,
                 (unsigned long long)t->size, t->enc == 'b' ? "-br" : t->enc == 'g' ? "-gz" : "");
        http_date_format(t->mtime, t->lastmod);
        const char* cc = t->o->cache_control ? t->o->cache_control : "no-cache";
        http_set_header(x, "ETag", t->etag);
        http_set_header(x, "Last-Modified", t->lastmod);
        if (*cc) http_set_header(x, "Cache-Control", cc);
        if (t->o->precompressed) http_set_header(x, "Vary", "Accept-Encoding");
        if (t->enc) http_set_header(x, "Content-Encoding", t->enc == 'b' ? "br" : "gzip");
        http_str inm = http_header_get(x, "if-none-match");
        http_str ims = http_header_get(x, "if-modified-since");
        int64_t since;
        if (inm.ptr ? etag_matches(inm, t->etag)
                    : ims.ptr && (since = http_date_parse(ims)) >= 0 && t->mtime <= since) {
            http_respond(x, 304, NULL, NULL, 0);
            cco_return;
        }

        /* One range, if it applies (If-Range: the same strong ETag or date). */
        int status = 200;
        t->off = 0;
        t->end = t->size;
        http_str rh = http_header_get(x, "range");
        http_str ifr = http_header_get(x, "if-range");
        if (rh.ptr && (!ifr.ptr || (ifr.len == strlen(t->etag) && memcmp(ifr.ptr, t->etag, ifr.len) == 0)
                       || http_str_eq(ifr, t->lastmod))) {
            uint64_t a, b;
            int r = range_parse(rh, t->size, &a, &b);
            if (r < 0) {
                snprintf(t->range, sizeof t->range, "bytes */%llu", (unsigned long long)t->size);
                http_set_header(x, "Content-Range", t->range);
                http_respond(x, 416, "text/plain", "range not satisfiable\n", 22);
                cco_return;
            }
            if (r > 0) {
                status = 206;
                t->off = a;
                t->end = b + 1;
                snprintf(t->range, sizeof t->range, "bytes %llu-%llu/%llu", (unsigned long long)a,
                         (unsigned long long)b, (unsigned long long)t->size);
                http_set_header(x, "Content-Range", t->range);
            }
        }
        http_set_header(x, "Accept-Ranges", "bytes");
        http_start_length(x, status, http_content_type(t->rel), t->end - t->off);
        if (t->head) t->end = t->off;

        while (t->off < t->end) {
            if (t->off < t->buf_off || t->off >= t->buf_off + t->buf_len) {     /* not in buf */
                atomic_store(&t->inflight, 1);
                http_offload(x, &t->job, static_read_job, t);
                cco_await(http_job_done(x, &t->job));
                if (t->nread <= 0) break;           /* an error, or the file shrank: the */
                t->buf_off = t->off;                /* response ends short and the */
                t->buf_len = (size_t)t->nread;      /* connection closes */
            }
            t->piece = (size_t)((t->buf_off + t->buf_len < t->end ? t->buf_off + t->buf_len : t->end) - t->off);
            cco_await(http_send_all(x, t->buf + (t->off - t->buf_off), t->piece));
            t->off += t->piece;
        }
        http_end(x);
        cco_finalize:
        if (atomic_exchange(&t->inflight, 2) == 0) static_release(t);
    }
    return cco_DONE;
}
