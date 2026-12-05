/*
 * src/upgrade.c - Linux: listening sockets that come from elsewhere, for
 * restarts and upgrades without refusing a connection.
 *
 *   - systemd socket activation (LISTEN_FDS): the sockets systemd opened.
 *   - --handoff=PATH: a running server listens on a Unix socket at PATH. A
 *     new one started with the same option connects to it, receives its
 *     listening sockets (SCM_RIGHTS), starts serving on them, and says so;
 *     the old one then stops accepting, drains for --drain-ms (answering
 *     with Connection: close) and exits. Connections waiting in the kernel's
 *     queues are never lost: both processes hold the same sockets.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
#ifndef _WIN32
#include <sys/un.h>

#define INHERIT_MAX 1024
static int  g_inherit[INHERIT_MAX];    /* listening sockets from systemd or the old process */
static int  g_ninherit;
static bool g_listen_shared;           /* one socket for every reactor (EPOLLEXCLUSIVE) */
static const char* g_inherit_from;     /* for the startup line */
static int  g_handoff_conn = -1;       /* new process: the old one, waiting for "ready" */
static int  g_handoff_lfd = -1;        /* our own handoff listener */
static pthread_t g_handoff_thread, g_main_thread;
static bool g_handoff_started;
static _Atomic bool g_handed_off;      /* old process: the new one took over */

/* A listening TCP socket we can use: non-blocking, closed on exec. */
static bool inherit_check(int fd) {
    int v = 0;
    socklen_t l = sizeof v;
    if (getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &v, &l) != 0 || !v) return false;
    int fl = fcntl(fd, F_GETFL);
    return fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

/* LISTEN_PID / LISTEN_FDS (sd_listen_fds(3)): sockets from fd 3 on. */
static bool inherit_systemd(void) {
    const char* pid = getenv("LISTEN_PID");
    const char* fds = getenv("LISTEN_FDS");
    char* end;
    if (!pid || !fds || strtoll(pid, &end, 10) != (long long)getpid() || *end) return true;
    long count = strtol(fds, &end, 10);
    if (*end || count < 1 || count > INHERIT_MAX) {
        fprintf(stderr, "socket activation: LISTEN_FDS=%s: expected 1 to %d sockets\n", fds, INHERIT_MAX);
        return false;
    }
    int n = (int)count;
    for (int i = 0; i < n; ++i) {
        if (!inherit_check(3 + i)) {
            fprintf(stderr, "socket activation: descriptor %d isn't a listening socket\n", 3 + i);
            return false;
        }
        g_inherit[i] = 3 + i;
    }
    g_ninherit = n;
    g_inherit_from = "systemd socket activation";
    unsetenv("LISTEN_PID");
    unsetenv("LISTEN_FDS");
    unsetenv("LISTEN_FDNAMES");
    return true;
}

static bool handoff_addr(const char* path, struct sockaddr_un* a) {
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a->sun_path) {
        fprintf(stderr, "--handoff=%s: path too long (at most %zu bytes)\n", path, sizeof a->sun_path - 1);
        return false;
    }
    memcpy(a->sun_path, path, strlen(path));
    return true;
}

/* New process: take the listeners of a server already running at path, if
   there is one. */
static bool handoff_receive(const char* path) {
    struct sockaddr_un a;
    if (!handoff_addr(path, &a)) return false;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) { perror("--handoff: socket"); return false; }
    if (connect(s, (struct sockaddr*)&a, sizeof a) != 0) {    /* nobody there: a fresh start */
        close(s);
        return true;
    }
    struct timeval tv = {10, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char cmsgbuf[CMSG_SPACE(sizeof(int) * INHERIT_MAX)];
    char tag[16] = {0};
    struct iovec io = {tag, sizeof tag};
    struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = cmsgbuf, .msg_controllen = sizeof cmsgbuf};
    if (write(s, "H", 1) != 1 || recvmsg(s, &m, MSG_CMSG_CLOEXEC) <= 0 || memcmp(tag, "cerveur-fds", 11) != 0) {
        fprintf(stderr, "--handoff=%s: the running server didn't hand its sockets over\n", path);
        close(s);
        return false;
    }
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        int n = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        memcpy(g_inherit + g_ninherit, CMSG_DATA(c), sizeof(int) * (size_t)n);
        g_ninherit += n;
    }
    for (int i = 0; i < g_ninherit; ++i)
        if (!inherit_check(g_inherit[i])) {
            fprintf(stderr, "--handoff=%s: received something that isn't a listening socket\n", path);
            close(s);
            return false;
        }
    if (g_ninherit == 0) {
        fprintf(stderr, "--handoff=%s: no sockets received\n", path);
        close(s);
        return false;
    }
    g_inherit_from = "handed over by the running server";
    g_handoff_conn = s;
    return true;
}

/* Before the reactors are set up: where the listeners come from. */
static bool upgrade_inherit(const http_server_config* cfg) {
    if (!inherit_systemd()) return false;
    if (!g_ninherit && cfg->handoff && !handoff_receive(cfg->handoff)) return false;
    return true;
}

/* Reactor id's listener, from the inherited ones: one each, or one shared. */
static sock_t listen_inherited(int id) {
    if (g_ninherit == 1) {
        g_listen_shared = g_nreactors > 1;
        return id == 0 ? g_inherit[0] : fcntl(g_inherit[0], F_DUPFD_CLOEXEC, 3);
    }
    return id < g_ninherit ? g_inherit[id] : BAD_SOCK;
}

/* Old process: answer a new one. Hands every reactor's listener over, then
   waits for it to say it's serving; then asks main to shut down. */
static void* handoff_run(void* arg) {
    (void)arg;
    for (;;) {
        int c = accept(g_handoff_lfd, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            break;                                      /* shut down (upgrade_stop) */
        }
        struct timeval tv = {60, 0};                    /* for the new process to start */
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        char h = 0, ready = 0;
        if (read(c, &h, 1) == 1 && h == 'H') {
            int fds[INHERIT_MAX], n = 0;
            for (int i = 0; i < g_nreactors && n < INHERIT_MAX; ++i)
                if (g_reactors[i].lfd != BAD_SOCK) fds[n++] = g_reactors[i].lfd;
            char cmsgbuf[CMSG_SPACE(sizeof(int) * INHERIT_MAX)];
            memset(cmsgbuf, 0, sizeof cmsgbuf);
            struct iovec io = {(void*)"cerveur-fds", 11};
            struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = cmsgbuf,
                               .msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)n)};
            struct cmsghdr* cm = CMSG_FIRSTHDR(&m);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)n);
            memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)n);
            if (n > 0 && sendmsg(c, &m, MSG_NOSIGNAL) > 0 && read(c, &ready, 1) == 1 && ready == 'R') {
                close(c);
                atomic_store(&g_handed_off, true);
                /* main waits for SIGTERM in sigwait(): this asks it to drain and exit */
                pthread_kill(g_main_thread, SIGTERM);  // NOLINT(bugprone-bad-signal-to-kill-thread,cert-pos44-c)
                return NULL;
            }
        }
        close(c);                                       /* the new one failed: keep serving */
    }
    return NULL;
}

/* Listen at path for the next upgrade (replacing a socket file left there:
   the old process, if any, already handed over through its connection). */
static bool handoff_listen(const char* path) {
    struct sockaddr_un a;
    if (!handoff_addr(path, &a)) return false;
    g_handoff_lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (g_handoff_lfd < 0) { perror("--handoff: socket"); return false; }
    unlink(path);
    mode_t old = umask(077);                            /* only our user may take the sockets */
    int rc = bind(g_handoff_lfd, (struct sockaddr*)&a, sizeof a);
    umask(old);
    if (rc != 0 || listen(g_handoff_lfd, 4) != 0) {
        fprintf(stderr, "--handoff=%s: %s\n", path, strerror(errno));
        return false;
    }
    return true;
}

/* Once serving: tell the old process (it starts draining), and take questions
   from the next one. */
static bool upgrade_start(void) {
    g_main_thread = pthread_self();
    if (g_handoff_conn >= 0) {
        if (write(g_handoff_conn, "R", 1) != 1) { /* it's gone: nothing to tell */ }
        close(g_handoff_conn);
        g_handoff_conn = -1;
    }
    if (g_handoff_lfd >= 0) {
        if (pthread_create(&g_handoff_thread, NULL, handoff_run, NULL) != 0) {
            perror("--handoff: pthread_create");
            return false;
        }
        g_handoff_started = true;
    }
    return true;
}

static void upgrade_stop(void) {
    if (g_handoff_lfd < 0) return;
    shutdown(g_handoff_lfd, SHUT_RDWR);                 /* accept() returns */
    if (g_handoff_started) pthread_join(g_handoff_thread, NULL);
    close(g_handoff_lfd);
    g_handoff_lfd = -1;
    g_handoff_started = false;
}

#else  /* Windows: none of this */
static int g_ninherit;
static _Atomic bool g_handed_off;
static bool upgrade_inherit(const http_server_config* cfg) { (void)cfg; return true; }
static bool handoff_listen(const char* path) { (void)path; return true; }
static bool upgrade_start(void) { return true; }
static void upgrade_stop(void) {}
#endif
