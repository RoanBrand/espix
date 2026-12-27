/*
 * testapp linuxabi <dir>: raw system calls, their arguments, results and structures compared with
 * Linux's literal values (asm-generic, rv32), never with a header's: the kernel's side of the ABI.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

long syscall(long number, ...);

static int s_ok, s_bad;

static void want(const char *what, long got, long expect)
{
    if (got == expect) {
        s_ok++;
        return;
    }
    s_bad++;
    printf("linuxabi: FAIL %s: %ld, Linux's is %ld\n", what, got, expect);
}

/* A call's result as the kernel gave it: -errno. */
#define SYS(...) ({ const long r_ = syscall(__VA_ARGS__); (r_ == -1) ? -(long)errno : r_; })

static uint32_t u32(const void *p, int off)
{
    uint32_t v;
    memcpy(&v, (const char *)p + off, sizeof(v));
    return v;
}

static uint16_t u16(const void *p, int off)
{
    uint16_t v;
    memcpy(&v, (const char *)p + off, sizeof(v));
    return v;
}

static uint64_t u64(const void *p, int off)
{
    uint64_t v;
    memcpy(&v, (const char *)p + off, sizeof(v));
    return v;
}

static void files(const char *dir)
{
    char path[128], other[128], buf[512] __attribute__((aligned(8)));
    snprintf(path, sizeof(path), "%s/lxabi", dir);
    snprintf(other, sizeof(other), "%s/lxabi-d", dir);
    (void)syscall(35, -100, path, 0);
    (void)syscall(35, -100, other, 0x200);

    want("an unknown call is ENOSYS", SYS(4000), -38);
    want("openat of nothing is ENOENT", SYS(56, -100, "/no/such", 0), -2);
    memset(buf, 'a', 300);
    buf[0] = '/';
    buf[300] = '\0';
    want("a long name is ENAMETOOLONG", SYS(56, -100, buf, 0), -36);

    /* O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC */
    const int fd = (int)SYS(56, -100, path, 0x2 | 0x40 | 0x80 | 0x80000, 0644);
    want("openat creates", fd > 2, 1);
    want("O_EXCL refuses a second", SYS(56, -100, path, 0x2 | 0x40 | 0x80, 0644), -17);
    want("O_CLOEXEC is FD_CLOEXEC", SYS(25, fd, 1), 1);
    want("write", SYS(64, fd, "0123456789", 10), 10);
    uint64_t pos = 99;
    want("llseek takes the high word first", SYS(62, fd, 0, 4, &pos, 0), 0);
    want("and stores where it is", (long)pos, 4);
    want("and of a device's name", SYS(56, -100, "/dev/null", 0x1 | 0x40 | 0x80, 0644), -17);
    const int nul = (int)SYS(56, -100, "/dev/null", 0);
    want("a device opened to read is not written", SYS(64, nul, "x", 1), -9);
    close(nul);
    want("O_DIRECTORY on a file is ENOTDIR", SYS(56, -100, path, 0x10000), -20);
    const int ap = (int)SYS(56, -100, path, 0x1 | 0x400);
    want("F_GETFL gives O_WRONLY | O_APPEND back", SYS(25, ap, 3) & 0x403, 0x401);
    want("F_DUPFD_CLOEXEC is 1030", SYS(25, ap, 1030, 20), 20);
    want("dup3 onto itself is EINVAL", SYS(24, ap, ap, 0), -22);
    (void)syscall(57, 20);
    (void)syscall(57, ap);

    want("statx", SYS(291, -100, path, 0, 0x7ff, buf), 0);
    want("stx_mask at 0", (long)(u32(buf, 0) & 0x7ff), 0x7ff);
    want("stx_mode at 28", u16(buf, 28), 0100644);
    want("stx_size at 40", (long)u64(buf, 40), 10);
    want("stx_mtime at 112, from 1970", u64(buf, 112) < 0x100000000ull, 1);
    want("statx of a descriptor, AT_EMPTY_PATH", SYS(291, fd, "", 0x1000, 0x7ff, buf), 0);
    want("and its size", (long)u64(buf, 40), 10);
    (void)syscall(57, fd);

    want("mkdirat", SYS(34, -100, other, 0755), 0);
    snprintf(buf, sizeof(buf), "%s/f", other);
    want("renameat2", SYS(276, -100, path, -100, buf, 0), 0);
    want("a full directory is ENOTEMPTY", SYS(35, -100, other, 0x200), -39);
    const int plain = (int)SYS(56, -100, other, 0);
    want("a directory opens without O_DIRECTORY", plain >= 0 && SYS(61, plain, buf, sizeof(buf)) > 0, 1);
    want("its read is EISDIR", SYS(63, plain, buf, 1), -21);
    close(plain);
    want("to write it is EISDIR", SYS(56, -100, other, 0x2), -21);
    want("and to create it", SYS(56, -100, other, 0x40, 0644), -21);
    const int d = (int)SYS(56, -100, other, 0x10000);
    const long n = SYS(61, d, buf, sizeof(buf));
    int found = 0;
    for (long at = 0; at < n; at += u16(buf, (int)at + 16)) {
        if (strcmp(buf + at + 19, "f") == 0) {
            found = 1;
            want("d_type at 18 is DT_REG", buf[at + 18], 8);
            want("d_reclen is whole 8s", u16(buf, (int)at + 16) % 8, 0);
        }
    }
    want("getdents64 names at 19", found, 1);
    want("unlinkat from a descriptor", SYS(35, d, "f", 0), 0);
    (void)syscall(57, d);
    want("unlinkat with AT_REMOVEDIR", SYS(35, -100, other, 0x200), 0);
}

static void clocks(void)
{
    int64_t mono[2] = { 0 }, boot[2] = { 0 };
    want("CLOCK_MONOTONIC is 1", SYS(403, 1, mono), 0);
    want("CLOCK_BOOTTIME is 7", SYS(403, 7, boot), 0);
    want("and they agree", (long)(boot[0] - mono[0]) <= 1, 1);
    int64_t cpu[2] = { 0 }, own[2] = { 0 };
    want("CLOCK_THREAD_CPUTIME_ID is 3", SYS(403, 3, own), 0);
    want("CLOCK_PROCESS_CPUTIME_ID is 2", SYS(403, 2, cpu), 0);
    want("and holds the thread's", cpu[0] * 1000000000 + cpu[1] >= own[0] * 1000000000 + own[1] && own[0] * 1000000000 + own[1] > 0, 1);
    want("no clock 99", SYS(403, 99, mono), -22);
    const int64_t bad[2] = { 0, 2000000000 };
    want("a sleep of 2e9 ns is EINVAL", SYS(407, 0, 0, bad, NULL), -22);
    const int64_t past[2] = { 0, 0 };
    want("TIMER_ABSTIME is 1", SYS(407, 1, 1, past, NULL), 0);
}

static volatile int s_sig, s_code, s_pid_ok;
static volatile uint64_t s_inside;

static void on_signal(int sig, int32_t *info, void *uc)
{
    (void)uc;
    s_sig    = sig;
    s_code   = info[2];
    s_pid_ok = info[0] == sig;
    uint64_t m = 0;
    (void)syscall(135, 0, NULL, &m, 8);
    s_inside = m;
}

static void signals(void)
{
    const struct {
        uint32_t handler, flags;
        uint64_t mask;
    } act = { (uint32_t)(uintptr_t)on_signal, 0x4, 1ull << 11 }, none = { 0 };      /* SA_SIGINFO; SIGUSR2 too */
    want("rt_sigaction of SIGUSR1, 10", SYS(134, 10, &act, NULL, 8), 0);
    want("a sigset of 4 bytes is EINVAL", SYS(134, 10, &act, NULL, 4), -22);
    want("SIGKILL cannot be caught", SYS(134, 9, &act, NULL, 8), -22);
    want("nor SIGSTOP, 19", SYS(134, 19, &act, NULL, 8), -22);
    want("tkill to itself", SYS(130, SYS(178), 10), 0);
    want("the handler's number", s_sig, 10);
    want("si_signo at 0", s_pid_ok, 1);
    want("si_code at 8 is SI_TKILL", s_code, -6);
    want("a mask's bit is the signal less one", (long)(s_inside & ((1u << 9) | (1u << 11))), (1 << 9) | (1 << 11));
    (void)syscall(134, 10, &none, NULL, 8);

    uint64_t set = 1ull << 9, old = 0, pend = 0;
    want("SIG_BLOCK is 0", SYS(135, 0, &set, &old, 8), 0);
    want("kill", SYS(129, SYS(172), 10), 0);
    want("rt_sigpending", SYS(136, &pend, 8), 0);
    want("and the bit", (long)(pend & (1u << 9)), 1 << 9);
    const struct {
        uint32_t handler, flags;
        uint64_t mask;
    } ign = { 1 };
    (void)syscall(134, 10, &ign, NULL, 8);      /* before it is let through */
    want("SIG_SETMASK is 2", SYS(135, 2, &old, NULL, 8), 0);
    (void)syscall(134, 10, &none, NULL, 8);
}

static void sockets(void)
{
    want("a family there is not is EAFNOSUPPORT", SYS(198, 45, 1, 0), -97);
    want("setsockopt of a file is ENOTSOCK", SYS(208, 1, 1, 2, "\1\0\0\0", 4), -88);
    /* SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC */
    const int s = (int)SYS(198, 2, 1 | 0x800 | 0x80000, 0);
    want("socket", s > 2, 1);
    want("SOCK_NONBLOCK is O_NONBLOCK", SYS(25, s, 3) & 0x800, 0x800);
    want("SOCK_CLOEXEC is FD_CLOEXEC", SYS(25, s, 1), 1);
    int one = 1, v = 0;
    uint32_t len = 4;
    want("SOL_SOCKET, SO_REUSEADDR", SYS(208, s, 1, 2, &one, 4), 0);
    want("SO_KEEPALIVE", SYS(208, s, 1, 9, &one, 4), 0);
    want("TCP_KEEPIDLE is 4", SYS(208, s, 6, 4, &one, 4), 0);
    want("SO_TYPE", SYS(209, s, 1, 3, &v, &len), 0);
    want("is SOCK_STREAM", v, 1);
    want("an unknown option is ENOPROTOOPT", SYS(208, s, 1, 250, &one, 4), -92);
    const int64_t tv[2] = { 3, 500000 };
    int64_t back[2] = { 0 };
    len = 16;
    want("SO_RCVTIMEO is 66", SYS(208, s, 1, 66, tv, 16), 0);
    want("and reads back", SYS(209, s, 1, 66, back, &len), 0);
    want("its seconds", (long)back[0], 3);
    want("its microseconds", (long)back[1], 500000);

    /* sockaddr_in: a 16-bit family, the port, the address; named with a whole sockaddr_storage's length. */
    uint8_t a[128] = { 2, 0, 0, 0, 127, 0, 0, 1 };
    want("bind to 127.0.0.1", SYS(200, s, a, sizeof(a)), 0);
    len = sizeof(a);
    memset(a, 0xff, sizeof(a));
    want("getsockname", SYS(204, s, a, &len), 0);
    want("its length", (long)len, 16);
    want("sa_family at 0, 16 bits", u16(a, 0), 2);
    want("a port was given", a[2] != 0 || a[3] != 0, 1);
    const int t = (int)SYS(198, 2, 1, 0);
    want("a port in use is EADDRINUSE", SYS(200, t, a, 16), -98);
    want("nothing listens there: ECONNREFUSED", SYS(203, t, a, 16), -111);
    const int u = (int)SYS(198, 2, 1, 0);
    want("getpeername unconnected is ENOTCONN", SYS(205, u, a, &len), -107);
    want("recvfrom unconnected is ENOTCONN", SYS(207, u, a, 4, 0, NULL, NULL), -107);
    want("and read", SYS(63, u, a, 4), -107);

    int p[2];
    want("pipe2", SYS(59, p, 0x800 | 0x80000), 0);
    want("an empty pipe is EAGAIN", SYS(63, p[0], &v, 4), -11);
    struct {
        int   fd;
        short events, revents;
    } f[3] = { { p[1], 0x4, 0 }, { p[0], 0x1, 0 }, { 31, 0x1, 0 } };
    const int64_t now[2] = { 0, 0 };
    want("ppoll", SYS(414, f, 3, now, NULL, 8), 2);
    want("POLLOUT is 4", f[0].revents, 0x4);
    want("nothing to read yet", f[1].revents, 0);
    want("POLLNVAL is 0x20", f[2].revents, 0x20);
    (void)syscall(64, p[1], "x", 1);
    (void)syscall(57, p[1]);
    want("ppoll again", SYS(414, &f[1], 1, now, NULL, 8), 1);
    want("POLLIN is 1", f[1].revents & 0x1, 1);
    (void)syscall(63, p[0], &v, 1);
    want("and once it is empty", SYS(414, &f[1], 1, now, NULL, 8), 1);
    want("POLLHUP is 0x10", f[1].revents & 0x10, 0x10);
    (void)syscall(57, p[0]);
    (void)syscall(57, s);
    (void)syscall(57, t);
    (void)syscall(57, u);
}

static void others(void)
{
    uint8_t b[128];
    memset(b, 0xff, sizeof(b));
    const long r = SYS(29, 0, 0x5401, b);       /* TCGETS: ENOTTY when stdin is no terminal */
    if (r == 0) {
        want("c_lflag has ISIG, ICANON and ECHO", (long)(u32(b, 12) & 0xb), 0xb);
        want("c_cflag has CS8", (long)(u32(b, 8) & 0x30), 0x30);
        want("c_cc[VINTR] is ^C", b[17 + 0], 3);
        want("c_cc[VEOF] is ^D", b[17 + 4], 4);
        want("struct termios is 36 bytes", b[36], 0xff);
    } else {
        want("no terminal is ENOTTY", r, -25);
    }
    const struct {
        const void *base;
        uint32_t len;
    } iov[2] = { { "linux", 5 }, { "abi", 3 } };
    int32_t fds[2] = { -1, -1 };
    want("pipe2", SYS(59, fds, 0), 0);
    const long wrote = SYS(66, fds[1], iov, 2);
    want("writev", wrote, 8);
    if (wrote != 8) {
        (void)syscall(64, fds[1], "        ", 8);      /* the read below has something to end on */
    }
    uint32_t in[4] = { 1u << (fds[0] % 32) }, none[4] = { 0 };
    const int64_t now[2] = { 0, 0 };
    want("pselect6 of a pipe with bytes", SYS(413, fds[0] + 1, in, none, NULL, now, NULL), 1);
    want("read", SYS(63, fds[0], b, 16), 8);
    want("both parts, in order", memcmp(b, "linuxabi", 8), 0);
    want("pselect6 of an empty one", SYS(413, fds[0] + 1, in, none, NULL, now, NULL), 0);
    want("leaves no bit set", (long)in[0], 0);
    (void)syscall(57, fds[0]);
    (void)syscall(57, fds[1]);
    want("statfs64", SYS(43, "/", 88, b), 0);
    want("f_blocks at 8, f_bfree at 16", u64(b, 8) >= u64(b, 16) && u64(b, 8) > 0, 1);
    want("times", SYS(153, b) > 0, 1);
    uint32_t cpu = 9;
    want("getcpu", SYS(168, &cpu, NULL, NULL), 0);
    want("a core", cpu < 2, 1);
    want("sysinfo", SYS(179, b), 0);
    want("mem_unit at 52", (long)u32(b, 52), 1);
    want("totalram at 16 and freeram at 20", u32(b, 16) > u32(b, 20) && u32(b, 20) > 0, 1);
    want("PR_GET_NAME", SYS(167, 16, b), 0);
    want("the program's name", memcmp(b, "testapp", 8), 0);
    want("PR_SET_NAME", SYS(167, 15, "a name of twenty-one."), 0);
    want("and its first 15", SYS(167, 16, b) == 0 && memcmp(b, "a name of twent", 16) == 0, 1);
    want("PR_SET_NAME back", SYS(167, 15, "testapp"), 0);
    want("prctl of an option there is not", SYS(167, 0x7fff, 0), -22);
    want("SCHED_RR has priorities", SYS(125, 2) > SYS(126, 2), 1);
    want("SCHED_OTHER has none", SYS(125, 0), 0);
    int32_t it[4] = { 0, 0, 0, 0 };
    want("getitimer", SYS(102, 0, it), 0);
    want("waitid without a child is ECHILD", SYS(95, 0, 0, b, 4, NULL), -10);
#if ESPIX_UMODE_APP
    uint32_t word = 5;
    const int64_t soon[2] = { 0, 10000000 };
    want("FUTEX_WAIT on another value is EAGAIN", SYS(422, &word, 128, 4, NULL), -11);
    want("and past its time ETIMEDOUT", SYS(422, &word, 128, 5, soon), -110);
    want("set_tid_address gives the tid", SYS(96, NULL), SYS(178));
    want("FUTEX_REQUEUE with nobody waiting", SYS(422, &word, 128 | 3, 1, 1, &cpu), 0);
    struct {
        uint32_t sp, flags, size;
    } alt = { 0 };
    want("sigaltstack", SYS(132, NULL, &alt), 0);
    want("SS_DISABLE is 2", (long)alt.flags, 2);
    want("tkill of no thread is ESRCH", SYS(130, 0x7fffff, 0), -3);
    const long pid = SYS(220, 17, 0, NULL, 0, NULL);        /* fork: SIGCHLD alone */
    if (pid == 0) {
        (void)syscall(94, 7);
    }
    want("clone forks", pid > 0, 1);
    want("waitid with WNOWAIT", SYS(95, 1, pid, b, 4 | 0x1000000, NULL), 0);
    want("leaves the status for waitid", SYS(95, 1, pid, b, 4, NULL), 0);
    want("si_signo is SIGCHLD, 17", (long)u32(b, 0), 17);
    want("si_code is CLD_EXITED", (long)u32(b, 8), 1);
    want("si_pid at 12", (long)u32(b, 12), pid);
    want("si_status at 20", (long)u32(b, 20), 7);
#endif
}

int cmd_linuxabi(const char *dir)
{
    files(dir);
    clocks();
    signals();
    sockets();
    others();
    printf("linuxabi: %d as on Linux, %d not\n", s_ok, s_bad);
    return s_bad != 0;
}
