/*
 * src/sandbox.c - Linux hardening: drop root after binding (--user, --group),
 *                 no new privileges, and an optional seccomp filter that
 *                 allows only the system calls the running server makes.
 *
 * Part of server.c, which includes the files in src/ in order; not compiled
 * on its own. SPDX-License-Identifier: MIT
 */
#ifndef _WIN32
#include <grp.h>
#include <pwd.h>
#include <stddef.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

/* After every listener and log file is open and before any thread starts:
   become `user` (and `group`, else the user's own group) for good. Needs to
   start as root. Also sets no_new_privs, which the threads inherit: nothing
   the server runs can gain privileges again (setuid programs, file
   capabilities). */
static bool drop_privileges(const char* user, const char* group) {
    if (!user) return true;
    if (geteuid() != 0) {
        fprintf(stderr, "--user=%s: the server must start as root to change user (it runs as uid %d)\n",
                user, (int)geteuid());
        return false;
    }
    struct passwd* pw = getpwnam(user);
    if (!pw) { fprintf(stderr, "--user=%s: no such user\n", user); return false; }
    uid_t uid = pw->pw_uid;
    gid_t gid = pw->pw_gid;
    if (group) {
        struct group* gr = getgrnam(group);
        if (!gr) { fprintf(stderr, "--group=%s: no such group\n", group); return false; }
        gid = gr->gr_gid;
    }
    if (uid == 0) { fprintf(stderr, "--user=%s: that is root\n", user); return false; }
    /* Log files opened as root stay usable; give them to the user so that it
       can reopen them on SIGHUP (the directory must let it create new ones). */
    log_chown(uid, gid);
    if (setgroups(0, NULL) != 0 || setgid(gid) != 0 || setuid(uid) != 0) {
        perror("dropping privileges (setgroups/setgid/setuid)");
        return false;
    }
    if (setuid(0) == 0 || seteuid(0) == 0) {          /* (it must be for good) */
        fprintf(stderr, "dropping privileges: root could be regained\n");
        return false;
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) { perror("prctl(PR_SET_NO_NEW_PRIVS)"); return false; }
    return true;
}

/* The system calls a running server makes: the event loop and sockets, the
   threads' locks and sleeps, memory, time, signals, and opening log files
   again on SIGHUP, and reading static files (HTTP_STATIC). Not allowed, among others: creating processes or threads,
   executing programs, opening sockets or connections, ptrace, mount, and
   anything about other users or the kernel. --seccomp=client adds outgoing
   connections (seccomp_client, below); handlers that need more can't use
   --seccomp. */
static const int seccomp_allowed[] = {
#define A(name) SYS_##name,
    /* I/O on sockets, files and the event loop */
    A(read) A(write) A(readv) A(writev) A(close) A(lseek) A(fstat) A(newfstatat)
    A(fcntl) A(ioctl) A(openat) A(fsync) A(fdatasync) A(pread64)
    A(epoll_pwait) A(epoll_ctl)
    A(accept) A(accept4) A(recvfrom) A(recvmsg) A(sendto) A(sendmsg) A(sendmmsg) A(shutdown)
    A(setsockopt) A(getsockopt) A(getsockname) A(getpeername)
    A(pselect6) A(ppoll)
    /* threads: locks, sleeps, CPU placement */
    A(futex) A(sched_yield) A(sched_getaffinity) A(sched_setaffinity) A(nanosleep)
    A(clock_nanosleep) A(set_robust_list) A(madvise)
    /* memory */
    A(mmap) A(munmap) A(mprotect) A(mremap) A(brk)
    /* time and identity */
    A(clock_gettime) A(clock_getres) A(gettimeofday) A(getpid) A(gettid) A(getuid) A(geteuid)
    A(getrandom) A(prlimit64) A(getrusage) A(sysinfo) A(uname)
    /* signals, and the ends of threads and of the process */
    A(rt_sigaction) A(rt_sigprocmask) A(rt_sigreturn) A(rt_sigtimedwait) A(sigaltstack) A(tgkill)
    A(restart_syscall) A(exit) A(exit_group)
#ifdef SYS_epoll_wait                 /* (not on aarch64: epoll_pwait only) */
    A(epoll_wait)
#endif
#ifdef SYS_statx
    A(statx)
#endif
#ifdef SYS_openat2                    /* static files: opened beneath their root */
    A(openat2)
#endif
#ifdef SYS_rseq
    A(rseq)
#endif
#ifdef SYS_epoll_pwait2
    A(epoll_pwait2)
#endif
#ifdef SYS_select
    A(select)
#endif
#ifdef SYS_poll
    A(poll)
#endif
#ifdef SYS_open
    A(open)
#endif
#ifdef SYS_fstatat64
    A(fstatat64)
#endif
#ifdef SYS_futex_waitv
    A(futex_waitv)
#endif
#undef A
};

/* --seccomp=client: also outgoing connections (the HTTP client, and the
   name lookups it makes). */
static const int seccomp_client[] = {SYS_socket, SYS_connect, SYS_bind};

#if defined(__x86_64__)
#define SECCOMP_ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define SECCOMP_ARCH AUDIT_ARCH_AARCH64
#endif

/* Install the filter on every thread of the process (all started by now).
   mode: HTTP_SECCOMP_ON (a call not in the list fails with EPERM) or
   HTTP_SECCOMP_LOG (allowed, but logged by the kernel: to find out what a
   handler needs, in the audit log or dmesg). */
static bool seccomp_install(int mode) {
    if (mode == HTTP_SECCOMP_OFF) return true;
    bool client = mode == HTTP_SECCOMP_CLIENT;
#ifndef SECCOMP_ARCH
    fprintf(stderr, "--seccomp: not available on this CPU architecture\n");
    return false;
#else
    enum { NA = (int)(sizeof seccomp_allowed / sizeof seccomp_allowed[0]),
           NC = (int)(sizeof seccomp_client / sizeof seccomp_client[0]) };
    int nrs[NA + NC], N = 0;
    for (int i = 0; i < NA; ++i) nrs[N++] = seccomp_allowed[i];
    for (int i = 0; client && i < NC; ++i) nrs[N++] = seccomp_client[i];
    struct sock_filter f[NA + NC + 8];
    int k = 0;
    /* the architecture must be the one the numbers are for */
    f[k++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
    f[k++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SECCOMP_ARCH, 1, 0);
    f[k++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    f[k++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#if defined(__x86_64__)
    /* x32 system calls (bit 30) on x86-64: never */
    f[k++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, (unsigned char)N, 0);
#endif
    for (int i = 0; i < N; ++i)      /* allowed: jump to the ALLOW after the list */
        f[k++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (unsigned)nrs[i],
                                              (unsigned char)(N - i), 0);
    f[k++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, mode == HTTP_SECCOMP_LOG ? SECCOMP_RET_LOG
                                                           : SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA));
    f[k++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    struct sock_fprog prog = {(unsigned short)k, f};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) { perror("prctl(PR_SET_NO_NEW_PRIVS)"); return false; }
    long rc = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog);
    if (rc != 0) {
        if (rc > 0) fprintf(stderr, "--seccomp: thread %ld could not take the filter\n", rc);
        else perror("--seccomp (seccomp(SECCOMP_SET_MODE_FILTER))");
        return false;
    }
    return true;
#endif
}

#else  /* Windows: none of this exists (config_check refuses the settings) */
static bool drop_privileges(const char* user, const char* group) { (void)user; (void)group; return true; }
static bool seccomp_install(int mode) { (void)mode; return true; }
#endif
