/*
 * Unix sockets: testapp unixsock <dir>, an empty directory. Nothing here is espix's, so Linux can be asked what the answers are:
 *
 *   cc -pthread -DUNIXSOCK_MAIN -o unixsock tests/app/unixsock.c && mkdir /tmp/u && ./unixsock /tmp/u
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>

#include "peer.h"

#ifndef POLLRDHUP
#define POLLRDHUP 0x2000
#endif

/* True when `call` failed with `want`. */
#define FAILS(want, call) (errno = 0, (long)(call) == -1 && errno == (want))
#define SA(a)             ((struct sockaddr *)(a))

static struct sockaddr_un s_to;
static socklen_t          s_len;

/* The address of a path, or of an abstract name when it starts with '@'; for the call it is written in. */
static struct sockaddr *at(const char *name)
{
    memset(&s_to, 0, sizeof(s_to));
    s_to.sun_family = AF_UNIX;
    strcpy(s_to.sun_path, name);
    s_len = offsetof(struct sockaddr_un, sun_path) + strlen(name) + (name[0] != '@');
    if (name[0] == '@') {
        s_to.sun_path[0] = '\0';
    }
    return SA(&s_to);
}

static int bound(int type, const char *name)
{
    const int fd = socket(AF_UNIX, type, 0);
    return (fd >= 0 && bind(fd, at(name), s_len) == 0) ? fd : -1;
}

static int serving(const char *name, int backlog)
{
    const int fd = bound(SOCK_STREAM, name);
    return (fd >= 0 && listen(fd, backlog) == 0) ? fd : -1;
}

static int joined(int type, const char *name)
{
    const int fd = socket(AF_UNIX, type, 0);
    return (fd >= 0 && connect(fd, at(name), s_len) == 0) ? fd : -1;
}

static bool gets(int fd, const char *want)
{
    char buf[64];
    const ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    return n == (ssize_t)strlen(want) && memcmp(buf, want, strlen(want)) == 0;
}

static bool puts_to(int fd, const char *text)
{
    return send(fd, text, strlen(text), MSG_NOSIGNAL) == (ssize_t)strlen(text);
}

static short polls(int fd, short events, int ms)
{
    struct pollfd p = { .fd = fd, .events = events };
    return (poll(&p, 1, ms) >= 0) ? p.revents : -1;
}

static int option(int fd, int name)
{
    int v = -1;
    socklen_t len = sizeof(v);
    return (getsockopt(fd, SOL_SOCKET, name, &v, &len) == 0 && len == sizeof(v)) ? v : -1;
}

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void both(int fd[2])
{
    close(fd[0]);
    close(fd[1]);
}

/* A thread that does one thing to a socket after a while. */
static struct {
    int  fd, ms;
    char what;
} s_later;

static void *later(void *arg)
{
    (void)arg;
    char buf[4096];
    usleep((useconds_t)s_later.ms * 1000);
    switch (s_later.what) {
    case 'w': puts_to(s_later.fd, "late"); break;
    case 'c': close(s_later.fd); break;
    case 'j': s_later.fd = joined(SOCK_STREAM, "srv"); break;
    case 'd': while (recv(s_later.fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) { } break;
    }
    return NULL;
}

static pthread_t after(int ms, char what, int fd)
{
    pthread_t t;
    s_later.fd   = fd;
    s_later.ms   = ms;
    s_later.what = what;
    pthread_create(&t, NULL, later, NULL);
    return t;
}

static void on_alarm(int sig)
{
    (void)sig;
}

static void alarm_ms(int ms)
{
    const struct itimerval t = { .it_value = { 0, ms * 1000 } };
    setitimer(ITIMER_REAL, &t, NULL);
}

static void streams(void)
{
    char buf[64];
    int fd[2], n = 0;

    check("socketpair() joins two, and bytes go both ways",
          socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0 && puts_to(fd[0], "ab") && gets(fd[1], "ab") && puts_to(fd[1], "c") && gets(fd[0], "c"));
    check("two writes are one read, and one write two reads",
          puts_to(fd[0], "one") && puts_to(fd[0], "two") && read(fd[1], buf, 4) == 4 && memcmp(buf, "onet", 4) == 0 && gets(fd[1], "wo"));
    check("a peek leaves it there, across writes",
          puts_to(fd[0], "pe") && puts_to(fd[0], "ek") && recv(fd[1], buf, 64, MSG_PEEK) == 4 && recv(fd[1], buf, 3, MSG_PEEK) == 3
              && memcmp(buf, "pee", 3) == 0 && gets(fd[1], "peek"));
    check("FIONREAD counts what is unread", puts_to(fd[0], "123") && puts_to(fd[0], "45") && ioctl(fd[1], FIONREAD, &n) == 0 && n == 5
                                                && gets(fd[1], "12345") && ioctl(fd[1], FIONREAD, &n) == 0 && n == 0);
    check("nothing to read is EAGAIN for one that may not wait", FAILS(EAGAIN, recv(fd[1], buf, 1, MSG_DONTWAIT)));
    check("fstat() says a socket, and lseek() is ESPIPE",
          ({ struct stat st; fstat(fd[0], &st) == 0 && S_ISSOCK(st.st_mode); }) && FAILS(ESPIPE, lseek(fd[0], 0, SEEK_CUR)));

    struct timeval tv = { .tv_usec = 100000 };
    long t = now_ms();
    check("SO_RCVTIMEO ends a wait with EAGAIN", setsockopt(fd[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0
                                                     && FAILS(EAGAIN, read(fd[1], buf, 1)) && now_ms() - t >= 95 && now_ms() - t < 400);
    pthread_t th = after(60, 'w', fd[0]);
    tv.tv_usec = 0;
    check("a read waits for bytes", setsockopt(fd[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 && read(fd[1], buf, 64) == 4);
    pthread_join(th, NULL);
    th = after(60, 'w', fd[0]);
    check("MSG_WAITALL for all of them", puts_to(fd[0], "xy") && recv(fd[1], buf, 6, MSG_WAITALL) == 6 && memcmp(buf, "xylate", 6) == 0);
    pthread_join(th, NULL);

    check("a duplicate keeps it open", ({ const int d = dup(fd[0]); close(fd[0]); fd[0] = d; puts_to(fd[0], "dup"); }) && gets(fd[1], "dup"));
    check("shutdown() ends one way: the end after what was sent, EPIPE for a write, and the other way goes on",
          puts_to(fd[0], "end") && shutdown(fd[0], SHUT_WR) == 0 && gets(fd[1], "end") && read(fd[1], buf, 1) == 0
              && FAILS(EPIPE, send(fd[0], "x", 1, MSG_NOSIGNAL)) && puts_to(fd[1], "back") && gets(fd[0], "back"));
    both(fd);

    check("close() is the end for the other, and EPIPE", socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0 && puts_to(fd[0], "last")
              && close(fd[0]) == 0 && gets(fd[1], "last") && read(fd[1], buf, 1) == 0 && FAILS(EPIPE, send(fd[1], "x", 1, MSG_NOSIGNAL)));
    close(fd[1]);
    check("closed with something unread, it is ECONNRESET, once",
          socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0 && puts_to(fd[1], "lost") && close(fd[0]) == 0 && FAILS(ECONNRESET, read(fd[1], buf, 1))
              && read(fd[1], buf, 1) == 0);
    close(fd[1]);
    check("SO_ERROR has it too, and clears it", socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0 && puts_to(fd[1], "lost") && close(fd[0]) == 0
              && option(fd[1], SO_ERROR) == ECONNRESET && option(fd[1], SO_ERROR) == 0 && read(fd[1], buf, 1) == 0);
    close(fd[1]);
}

static void flow(void)
{
    static char big[8192];
    int fd[2];
    long put = 0, got = 0;
    ssize_t n;

    check("SOCK_NONBLOCK and SOCK_CLOEXEC are set", socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fd) == 0
              && (fcntl(fd[0], F_GETFL) & (O_NONBLOCK | O_ACCMODE)) == (O_NONBLOCK | O_RDWR) && fcntl(fd[1], F_GETFD) == FD_CLOEXEC);
    while ((n = write(fd[0], big, sizeof(big))) > 0) {
        put += n;
    }
    check("a full one is EAGAIN and not writable", n == -1 && errno == EAGAIN && put >= 16384 && polls(fd[0], POLLOUT, 0) == 0);
    pthread_t th = after(60, 'd', fd[1]);
    check("poll() sees room when it is read", polls(fd[0], POLLOUT, 2000) == POLLOUT);
    pthread_join(th, NULL);
    while ((n = read(fd[1], big, sizeof(big))) > 0) {
        got += n;
    }
    check("and all of it can be read", n == -1 && errno == EAGAIN && polls(fd[1], POLLIN, 0) == 0 && got < put);
    both(fd);
}

static void messages(void)
{
    static const int types[] = { SOCK_DGRAM, SOCK_SEQPACKET };
    static const char *const names[] = { "SOCK_DGRAM", "SOCK_SEQPACKET" };
    static char big[3000], back[4000];
    char buf[64], a[4], b[64], what[80];
    int fd[2];

    for (int i = 0; i < 2; i++) {
        const bool seq = types[i] == SOCK_SEQPACKET;
#define IS(text) (snprintf(what, sizeof(what), "%s: %s", names[i], text), what)
        check(IS("messages stay apart"), socketpair(AF_UNIX, types[i], 0, fd) == 0 && puts_to(fd[0], "one") && puts_to(fd[0], "three")
                                             && gets(fd[1], "one") && gets(fd[1], "three"));
        check(IS("the rest of a long one is dropped"), puts_to(fd[0], "longer") && read(fd[1], buf, 2) == 2 && puts_to(fd[0], "next") && gets(fd[1], "next"));
        check(IS("MSG_TRUNC gives its length"), puts_to(fd[0], "longer") && recv(fd[1], buf, 2, MSG_TRUNC) == 6);
        check(IS("a peek, then the message"), puts_to(fd[0], "peek") && recv(fd[1], buf, 2, MSG_PEEK) == 2 && gets(fd[1], "peek"));

        struct iovec v[2] = { { a, sizeof(a) }, { b, 3 } };
        struct msghdr m = { .msg_iov = v, .msg_iovlen = 2 };
        check(IS("recvmsg() fills its pieces, and says a message was cut"),
              puts_to(fd[0], "12345678") && recvmsg(fd[1], &m, 0) == 7 && memcmp(a, "1234", 4) == 0 && memcmp(b, "567", 3) == 0
                  && m.msg_flags == MSG_TRUNC && m.msg_controllen == 0);
        struct iovec w[2] = { { big, 1000 }, { big + 1000, 2000 } };
        memset(big, 'p', sizeof(big));
        check(IS("writev() sends one message, however long"), writev(fd[0], w, 2) == 3000 && read(fd[1], back, sizeof(back)) == 3000);
        struct iovec r[2] = { { back, 2000 }, { back + 2000, 2000 } };
        check(IS("readv() takes one"), writev(fd[0], w, 2) == 3000 && puts_to(fd[0], "z") && readv(fd[1], r, 2) == 3000 && gets(fd[1], "z"));
        check(IS("an empty message is one"), send(fd[0], "", 0, 0) == 0 && polls(fd[1], POLLIN, 0) == POLLIN && read(fd[1], buf, 8) == 0
                                                 && polls(fd[1], POLLIN, 0) == 0);
        close(fd[0]);
        check(IS("when the other has closed"), seq ? read(fd[1], buf, 1) == 0 && FAILS(EPIPE, send(fd[1], "x", 1, MSG_NOSIGNAL))
                                                   : FAILS(EAGAIN, recv(fd[1], buf, 1, MSG_DONTWAIT)) && FAILS(ECONNREFUSED, send(fd[1], "x", 1, 0)));
        close(fd[1]);
#undef IS
    }
    check("more than a message may hold is EMSGSIZE", ({
        const size_t huge = 8 * 1024 * 1024;
        char *const p = malloc(1);
        const bool ok = socketpair(AF_UNIX, SOCK_DGRAM, 0, fd) == 0 && FAILS(EMSGSIZE, send(fd[0], p, huge, 0));
        free(p);
        ok;
    }));
    both(fd);
}

static void names(void)
{
    struct sockaddr_un a;
    socklen_t len = sizeof(a);
    struct stat st;
    char buf[16];
    int x, c;

    umask(022);
    const int l = bound(SOCK_STREAM, "srv");
    check("bind() makes a file that is a socket, by the umask", l >= 0 && lstat("srv", &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0755
                                                                    && st.st_size == 0);
    check("which open() refuses with ENXIO", FAILS(ENXIO, open("srv", O_RDWR)));
    x = socket(AF_UNIX, SOCK_STREAM, 0);
    check("its name is taken: EADDRINUSE", FAILS(EADDRINUSE, bind(x, at("srv"), s_len)));
    check("a second name for a socket is EINVAL", FAILS(EINVAL, bind(l, at("other"), s_len)) && FAILS(ENOENT, lstat("other", &st)));
    check("getsockname() gives it back", getsockname(l, SA(&a), &len) == 0 && len == offsetof(struct sockaddr_un, sun_path) + 4
                                             && a.sun_family == AF_UNIX && strcmp(a.sun_path, "srv") == 0);
    len = 4;
    check("cut to the room there is, with its whole length", (memset(&a, 'x', sizeof(a)), getsockname(l, SA(&a), &len)) == 0 && len == 6
                                                                 && memcmp(a.sun_path, "srx", 3) == 0);
    len = sizeof(a);
    check("a socket without a name has a family alone", getsockname(x, SA(&a), &len) == 0 && len == 2 && a.sun_family == AF_UNIX);
    check("getpeername() without a peer is ENOTCONN", (len = sizeof(a), FAILS(ENOTCONN, getpeername(x, SA(&a), &len))));

    check("connect() before listen() is ECONNREFUSED", FAILS(ECONNREFUSED, connect(x, at("srv"), s_len)));
    check("to no file, ENOENT; to a file, ECONNREFUSED",
          FAILS(ENOENT, connect(x, at("gone"), s_len)) && (c = open("file", O_CREAT | O_WRONLY, 0644)) >= 0 && close(c) == 0
              && FAILS(ECONNREFUSED, connect(x, at("file"), s_len)));
    check("to one of another type, EPROTOTYPE", (c = socket(AF_UNIX, SOCK_DGRAM, 0)) >= 0 && FAILS(EPROTOTYPE, connect(c, at("srv"), s_len)));
    check("accept() before listen() is EINVAL, and of datagrams EOPNOTSUPP", FAILS(EINVAL, accept(l, NULL, NULL)) && FAILS(EOPNOTSUPP, accept(c, NULL, NULL)));
    check("listen() without a name is EINVAL, and for datagrams EOPNOTSUPP", FAILS(EINVAL, listen(x, 1)) && FAILS(EOPNOTSUPP, listen(c, 1)));
    close(c);

    check("a connection is there before it is accepted, and so is what it sends", listen(l, 4) == 0 && option(l, SO_ACCEPTCONN) == 1
              && connect(x, at("srv"), s_len) == 0 && puts_to(x, "early") && polls(l, POLLIN, 0) == POLLIN);
    len = sizeof(a);
    c = accept(l, SA(&a), &len);
    check("accept() gives it, from a client with no name", c >= 0 && len == 2 && a.sun_family == AF_UNIX && gets(c, "early") && polls(l, POLLIN, 0) == 0);
    len = sizeof(a);
    check("its own name is the listener's", getsockname(c, SA(&a), &len) == 0 && strcmp(a.sun_path, "srv") == 0
                                                && (len = sizeof(a), getpeername(x, SA(&a), &len)) == 0 && strcmp(a.sun_path, "srv") == 0);
    check("connect() twice is EISCONN", FAILS(EISCONN, connect(x, at("srv"), s_len)));
    check("an address for a stream is EISCONN, or EOPNOTSUPP when it has none",
          FAILS(EISCONN, sendto(x, "a", 1, 0, at("srv"), s_len)) && FAILS(EOPNOTSUPP, sendto(l, "a", 1, 0, at("srv"), s_len)));
    check("send() on no connection is ENOTCONN, and a read EINVAL",
          ({ const int y = socket(AF_UNIX, SOCK_STREAM, 0); const bool ok = FAILS(ENOTCONN, send(y, "a", 1, 0)) && FAILS(EINVAL, read(y, buf, 1)); close(y); ok; }));

    check("a renamed socket is the same one", rename("srv", "moved") == 0 && FAILS(ENOENT, connect(socket(AF_UNIX, SOCK_STREAM, 0), at("srv"), s_len))
              && ({ const int y = joined(SOCK_STREAM, "moved"); const int z = accept(l, NULL, NULL); const bool ok = y >= 0 && z >= 0; close(y); close(z); ok; }));
    check("and through a link", symlink("moved", "link") == 0 && ({ const int y = joined(SOCK_STREAM, "link"); close(accept(l, NULL, NULL)); close(y); y >= 0; })
                                    && FAILS(EADDRINUSE, bind(socket(AF_UNIX, SOCK_STREAM, 0), at("link"), s_len)));
    check("without write permission it is EACCES", getuid() == 0 || (chmod("moved", 0) == 0 && FAILS(EACCES, connect(socket(AF_UNIX, SOCK_STREAM, 0), at("moved"), s_len))
              && lstat("moved", &st) == 0 && S_ISSOCK(st.st_mode) && chmod("moved", 0755) == 0));
    check("removed, what is connected goes on", unlink("moved") == 0 && FAILS(ENOENT, connect(socket(AF_UNIX, SOCK_STREAM, 0), at("moved"), s_len))
              && puts_to(c, "still") && gets(x, "still"));
    close(c);
    close(x);
    close(l);

    check("a closed listener's file stays, and refuses", ({ const int y = serving("stale", 1); close(y); y >= 0; }) && lstat("stale", &st) == 0
              && FAILS(ECONNREFUSED, connect(socket(AF_UNIX, SOCK_STREAM, 0), at("stale"), s_len)));
    check("a connection it had not accepted is reset", ({
        const int y = serving("srv", 4), z = joined(SOCK_STREAM, "srv");
        close(y);
        const bool ok = y >= 0 && z >= 0 && FAILS(ECONNRESET, read(z, buf, 1));
        close(z);
        unlink("srv");
        ok;
    }));

    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    memset(a.sun_path, 'n', sizeof(a.sun_path));
    a.sun_path[50] = '\0';
    mkdir(a.sun_path, 0755);
    a.sun_path[50] = '/';
    check("a path may fill sun_path, without a zero", (x = socket(AF_UNIX, SOCK_DGRAM, 0)) >= 0 && bind(x, SA(&a), sizeof(a)) == 0
              && (len = sizeof(a), getsockname(x, SA(&a), &len)) == 0 && len == sizeof(a) + 1);
    close(x);
    char longest[109] = "";
    memcpy(longest, a.sun_path, 108);
    unlink(longest);
    longest[50] = '\0';
    rmdir(longest);
    check("an address of another family or length is EINVAL", (x = socket(AF_UNIX, SOCK_STREAM, 0)) >= 0
              && (a.sun_family = AF_INET, FAILS(EINVAL, bind(x, SA(&a), sizeof(a)))) && (a.sun_family = AF_UNIX, FAILS(EINVAL, bind(x, SA(&a), 1)))
              && FAILS(EINVAL, bind(x, SA(&a), sizeof(a) + 1)));
    close(x);
    check("socket() knows its types and protocols", FAILS(EPROTONOSUPPORT, socket(AF_UNIX, SOCK_STREAM, 7)) && FAILS(ESOCKTNOSUPPORT, socket(AF_UNIX, 9, 0))
              && (x = socket(AF_UNIX, SOCK_RAW, 0)) >= 0 && option(x, SO_TYPE) == SOCK_DGRAM && option(x, SO_DOMAIN) == AF_UNIX);
    close(x);
    int fd[2];
    check("socketpair() is for these alone", FAILS(EOPNOTSUPP, socketpair(AF_INET, SOCK_STREAM, 0, fd)));
}

static void abstract(void)
{
    struct sockaddr_un a;
    socklen_t len = sizeof(a);
    int l = serving("@espix.test", 2), c, d;

    check("an abstract name needs no file", l >= 0 && (c = joined(SOCK_STREAM, "@espix.test")) >= 0 && (d = accept(l, NULL, NULL)) >= 0
              && puts_to(c, "hi") && gets(d, "hi"));
    check("it is all its bytes, and taken while it is open", getsockname(l, SA(&a), &len) == 0 && len == 2 + 11 && memcmp(a.sun_path, "\0espix.test", 11) == 0
              && bound(SOCK_STREAM, "@espix.test") == -1 && errno == EADDRINUSE && joined(SOCK_STREAM, "@espix.tes") == -1 && errno == ECONNREFUSED);
    close(c);
    close(d);
    close(l);
    check("closed, it is free again", joined(SOCK_STREAM, "@espix.test") == -1 && errno == ECONNREFUSED && (l = serving("@espix.test", 1)) >= 0);
    close(l);
    a.sun_family = AF_UNIX;
    l = socket(AF_UNIX, SOCK_DGRAM, 0);
    check("bind() to a family alone finds a name", bind(l, SA(&a), 2) == 0 && (len = sizeof(a), getsockname(l, SA(&a), &len)) == 0 && len == 2 + 6 && a.sun_path[0] == '\0');
    close(l);
}

static void datagrams(void)
{
    struct sockaddr_un a = { 0 };
    socklen_t len = sizeof(a);
    char buf[16];
    const int s = bound(SOCK_DGRAM, "log"), c = bound(SOCK_DGRAM, "@me"), x = socket(AF_UNIX, SOCK_DGRAM, 0);

    check("sendto() a name, and who it was from", sendto(c, "to", 2, 0, at("log"), s_len) == 2 && recvfrom(s, buf, 16, 0, SA(&a), &len) == 2
              && len == 5 && memcmp(a.sun_path, "\0me", 3) == 0);
    check("the answer finds it", sendto(s, "re", 2, 0, SA(&a), len) == 2 && gets(c, "re"));
    len = sizeof(a);
    check("one without a name is from nobody", sendto(x, "anon", 4, 0, at("log"), s_len) == 4 && recvfrom(s, buf, 16, 0, SA(&a), &len) == 4 && len == 0);
    check("without an address or a peer, ENOTCONN", FAILS(ENOTCONN, send(x, "a", 1, 0)));
    check("connect() chooses the peer", connect(x, at("log"), s_len) == 0 && puts_to(x, "conn") && gets(s, "conn"));
    check("one that has chosen hears no other: EPERM", connect(s, at("@me"), s_len) == 0 && FAILS(EPERM, send(x, "a", 1, 0))
              && sendto(c, "ok", 2, 0, at("log"), s_len) == 2 && gets(s, "ok"));
    check("AF_UNSPEC lets go of it", (a.sun_family = AF_UNSPEC, connect(s, SA(&a), 2)) == 0 && puts_to(x, "again") && gets(s, "again"));
    const long t = now_ms();
    int n = 0;
    while (send(x, "fill", 4, MSG_DONTWAIT) == 4) {
        n++;
    }
    check("a queue that is full is EAGAIN", errno == EAGAIN && n >= 5 && now_ms() - t < 5000);
    close(s);
    check("and closed, ECONNREFUSED", FAILS(ECONNREFUSED, send(x, "a", 1, 0)) && FAILS(ENOTCONN, send(x, "a", 1, 0)));
    close(c);
    close(x);
}

static void waits(void)
{
    const int l = serving("srv", 1);
    int fd[2], p[2], c, d, e;
    char buf[8];
    struct sockaddr_in in = { .sin_family = AF_INET };

    check("poll(): a new socket hangs", (c = socket(AF_UNIX, SOCK_STREAM, 0)) >= 0 && polls(c, POLLIN | POLLOUT, 0) == (POLLOUT | POLLHUP));
    close(c);
    socketpair(AF_UNIX, SOCK_STREAM, 0, fd);
    check("poll(): connected, it can be written, and read once there is something",
          polls(fd[0], POLLIN | POLLOUT, 0) == POLLOUT && puts_to(fd[1], "x") && polls(fd[0], POLLIN | POLLOUT, 0) == (POLLIN | POLLOUT) && gets(fd[0], "x"));
    shutdown(fd[1], SHUT_WR);
    check("poll(): the other's shutdown", polls(fd[0], POLLIN | POLLRDHUP, 0) == (POLLIN | POLLRDHUP) && polls(fd[0], POLLIN, 0) == POLLIN);
    close(fd[1]);
    check("poll(): and its close", polls(fd[0], POLLIN | POLLOUT | POLLRDHUP, 0) == (POLLIN | POLLOUT | POLLRDHUP | POLLHUP) && polls(fd[0], 0, 0) == POLLHUP);
    close(fd[0]);

    socketpair(AF_UNIX, SOCK_STREAM, 0, fd);
    long t = now_ms();
    check("poll() keeps its time", polls(fd[0], POLLIN, 120) == 0 && now_ms() - t >= 115 && now_ms() - t < 400);
    pthread_t th = after(80, 'w', fd[1]);
    t = now_ms();
    check("and wakes for bytes", polls(fd[0], POLLIN, 3000) == POLLIN && now_ms() - t < 1000 && gets(fd[0], "late"));
    pthread_join(th, NULL);
    e = socket(AF_INET, SOCK_DGRAM, 0);
    bind(e, SA(&in), sizeof(in));
    (void)!pipe(p);
    struct pollfd set[3] = { { .fd = e, .events = POLLIN }, { .fd = fd[0], .events = POLLIN }, { .fd = p[0], .events = POLLIN } };
    th = after(80, 'w', fd[1]);
    t = now_ms();
    check("beside a network socket and a pipe too", poll(set, 3, 3000) == 1 && set[1].revents == POLLIN && set[0].revents == 0 && now_ms() - t < 1000
              && gets(fd[0], "late"));
    pthread_join(th, NULL);
    check("and the pipe is seen beside it", write(p[1], "x", 1) == 1 && poll(set, 3, 1000) == 1 && set[2].revents == POLLIN && set[1].revents == 0);
    fd_set rd, wr;
    FD_ZERO(&rd);
    FD_ZERO(&wr);
    FD_SET(fd[0], &rd);
    FD_SET(fd[0], &wr);
    check("select() as well", select(fd[0] + 1, &rd, &wr, NULL, NULL) == 1 && !FD_ISSET(fd[0], &rd) && FD_ISSET(fd[0], &wr));
    close(e);
    both(p);

    th = after(80, 'c', fd[1]);
    check("a waiting read ends when the other closes", read(fd[0], buf, 1) == 0);
    pthread_join(th, NULL);
    close(fd[0]);

    th = after(80, 'j', -1);
    check("accept() waits for a connection", (d = accept(l, NULL, NULL)) >= 0);
    pthread_join(th, NULL);
    close(d);
    close(s_later.fd);
    c = joined(SOCK_STREAM, "srv");
    d = joined(SOCK_STREAM, "srv");
    e = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    check("past the backlog, connect() is EAGAIN for one that may not wait", c >= 0 && d >= 0 && FAILS(EAGAIN, connect(e, at("srv"), s_len)));
    close(accept(l, NULL, NULL));
    check("and there is room when one is accepted", connect(e, at("srv"), s_len) == 0);
    close(c);
    close(d);
    close(e);
    close(accept(l, NULL, NULL));
    close(accept(l, NULL, NULL));

    const struct sigaction act = { .sa_handler = on_alarm };
    sigaction(SIGALRM, &act, NULL);
    alarm_ms(80);
    check("a signal ends accept() with EINTR", FAILS(EINTR, accept(l, NULL, NULL)));
    socketpair(AF_UNIX, SOCK_STREAM, 0, fd);
    alarm_ms(80);
    check("a read", FAILS(EINTR, read(fd[0], buf, 1)));
    alarm_ms(80);
    check("and poll()", (errno = 0, polls(fd[0], POLLIN, 3000)) == -1 && errno == EINTR);
    both(fd);
    close(l);
    unlink("srv");
}

/* ---------------------------------------------------------------- descriptors in messages */

/* A byte or more with descriptors beside it, and what came: how many, in fds; the flags in *flags. */
static ssize_t pass(int fd, const char *text, const int *fds, int n)
{
    char ctl[CMSG_SPACE(8 * sizeof(int))] = { 0 };
    struct iovec v = { (void *)(uintptr_t)text, strlen(text) };
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = CMSG_SPACE((size_t)n * sizeof(int)) };
    struct cmsghdr *const c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type  = SCM_RIGHTS;
    c->cmsg_len   = CMSG_LEN((size_t)n * sizeof(int));
    memcpy(CMSG_DATA(c), fds, (size_t)n * sizeof(int));
    return sendmsg(fd, &m, MSG_NOSIGNAL);
}

static ssize_t take(int fd, char *buf, size_t len, int *fds, int room, int *n, int flags, int *got)
{
    char ctl[CMSG_SPACE(8 * sizeof(int)) + CMSG_SPACE(sizeof(struct ucred))];
    struct iovec v = { buf, len };
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = room ? CMSG_LEN((size_t)room * sizeof(int)) : 0 };
    const ssize_t r = recvmsg(fd, &m, flags);
    *n = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); r >= 0 && c != NULL; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            *n = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            memcpy(fds, CMSG_DATA(c), (size_t)*n * sizeof(int));
        }
    }
    *got = m.msg_flags;
    return r;
}

/* Whether nobody has the other end of a pipe any more, within a while. */
static bool ends(int fd)
{
    char c;
    return (polls(fd, POLLIN, 2000) & POLLHUP) && read(fd, &c, 1) == 0;
}

static void passing(void)
{
    char buf[64];
    int fd[2], p[2], q[2], in[8], n, fl;

    socketpair(AF_UNIX, SOCK_STREAM, 0, fd);
    int f = open("passed", O_CREAT | O_RDWR | O_TRUNC, 0644);
    (void)!write(f, "0123456789", 10);
    lseek(f, 4, SEEK_SET);
    check("an open file goes along with a byte", pass(fd[0], "f", &f, 1) == 1 && take(fd[1], buf, 8, in, 8, &n, 0, &fl) == 1 && buf[0] == 'f' && n == 1 && fl == 0
              && in[0] != f);
    check("it is the same open file: its place is shared", read(in[0], buf, 2) == 2 && memcmp(buf, "45", 2) == 0 && lseek(f, 0, SEEK_CUR) == 6);
    close(f);
    check("and stays open without the sender's", read(in[0], buf, 8) == 4 && memcmp(buf, "6789", 4) == 0 && fcntl(in[0], F_GETFD) == 0);
    close(in[0]);

    (void)!pipe(p);
    (void)!pipe(q);
    int two[2] = { p[1], q[0] };
    check("several at once, and MSG_CMSG_CLOEXEC", pass(fd[0], "pp", two, 2) == 2 && take(fd[1], buf, 8, in, 8, &n, MSG_CMSG_CLOEXEC, &fl) == 2 && n == 2
              && fcntl(in[0], F_GETFD) == FD_CLOEXEC && fcntl(in[1], F_GETFD) == FD_CLOEXEC);
    close(p[1]);
    check("a pipe's ends work from there", write(in[0], "thru", 4) == 4 && read(p[0], buf, 8) == 4 && write(q[1], "back", 4) == 4 && read(in[1], buf, 8) == 4);
    close(in[0]);
    close(in[1]);
    check("the last of its writers gone, the pipe ends", ends(p[0]));
    close(p[0]);
    both(q);

    (void)!pipe(p);
    check("a read that does not ask for it closes it", pass(fd[0], "x", &p[1], 1) == 1 && close(p[1]) == 0 && read(fd[1], buf, 8) == 1 && ends(p[0]));
    close(p[0]);
    (void)!pipe(p);
    (void)!pipe(q);
    two[0] = p[1];
    two[1] = q[1];
    check("without room for all, the rest is closed: MSG_CTRUNC", pass(fd[0], "x", two, 2) == 1 && close(p[1]) == 0 && close(q[1]) == 0
              && take(fd[1], buf, 8, in, 1, &n, 0, &fl) == 1 && n == 1 && (fl & MSG_CTRUNC) && ends(q[0]) && polls(p[0], POLLIN, 0) == 0);
    close(in[0]);
    check("and with none, all", ends(p[0]));
    close(p[0]);
    close(q[0]);

    f = open("passed", O_RDONLY);
    check("a stream's read stops at the message that has one", puts_to(fd[0], "ab") && pass(fd[0], "c", &f, 1) == 1 && puts_to(fd[0], "de")
              && take(fd[1], buf, 16, in, 8, &n, 0, &fl) == 3 && n == 1 && gets(fd[1], "de"));
    close(in[0]);
    check("a number that is not open is EBADF, and nothing is sent", ({ const int bad = 999; FAILS(EBADF, pass(fd[0], "x", &bad, 1)); })
              && FAILS(EAGAIN, recv(fd[1], buf, 1, MSG_DONTWAIT)));
    close(f);
    f = open(".", O_RDONLY | O_DIRECTORY);
    check("a directory, for the at-calls", pass(fd[0], "d", &f, 1) == 1 && close(f) == 0 && take(fd[1], buf, 8, in, 8, &n, 0, &fl) == 1 && n == 1
              && (f = openat(in[0], "passed", O_RDONLY)) >= 0 && read(f, buf, 4) == 4 && memcmp(buf, "0123", 4) == 0);
    close(f);
    close(in[0]);
    f = 0;
    check("standard input, a terminal or not", pass(fd[0], "t", &f, 1) == 1 && take(fd[1], buf, 8, in, 8, &n, 0, &fl) == 1 && n == 1 && isatty(in[0]) == isatty(0));
    close(in[0]);

    socketpair(AF_UNIX, SOCK_DGRAM, 0, q);
    check("a socket, which goes on working", pass(fd[0], "s", &q[0], 1) == 1 && close(q[0]) == 0 && take(fd[1], buf, 8, in, 8, &n, 0, &fl) == 1 && n == 1
              && puts_to(in[0], "sock") && gets(q[1], "sock"));
    check("by datagram too, from a program to itself", pass(in[0], "", &q[1], 1) == 0 && take(q[1], buf, 8, &in[1], 7, &n, 0, &fl) == 0 && n == 1 && puts_to(in[0], "me") && gets(in[1], "me"));
    close(in[0]);
    close(in[1]);
    close(q[1]);

    (void)!pipe(p);
    check("closed unread, what was on its way is closed", pass(fd[0], "x", &p[1], 1) == 1 && close(p[1]) == 0 && close(fd[1]) == 0 && ends(p[0]));
    close(p[0]);
    close(fd[0]);

    /* Two that only each other's queues hold are no one's: what they carry is let go. */
    int g[2], h[2];
    (void)!pipe(p);
    socketpair(AF_UNIX, SOCK_STREAM, 0, g);
    socketpair(AF_UNIX, SOCK_STREAM, 0, h);
    const int one[2] = { h[1], p[1] };
    check("two sockets sent into each other, and forgotten, are closed", pass(g[0], "x", one, 2) == 1 && pass(h[0], "x", &g[1], 1) == 1
              && (both(g), both(h), close(p[1])) == 0 && ends(p[0]));
    close(p[0]);
    (void)!pipe(p);
    socketpair(AF_UNIX, SOCK_STREAM, 0, g);
    const int self[2] = { g[1], p[1] };
    check("and one sent into itself", pass(g[0], "x", self, 2) == 1 && (close(p[1]), close(g[1]), close(g[0])) == 0 && ends(p[0]));
    close(p[0]);
    socketpair(AF_UNIX, SOCK_STREAM, 0, g);
    socketpair(AF_UNIX, SOCK_STREAM, 0, h);
    check("but not one that can still be reached", pass(g[0], "x", &h[1], 1) == 1 && close(h[1]) == 0 && close(g[0]) == 0 && puts_to(h[0], "wait")
              && take(g[1], buf, 8, in, 8, &n, 0, &fl) == 1 && n == 1 && gets(in[0], "wait"));
    close(in[0]);
    close(g[1]);
    close(h[0]);
}

static void credentials(void)
{
    char buf[8], ctl[CMSG_SPACE(sizeof(struct ucred))] = { 0 };
    struct iovec v = { buf, sizeof(buf) };
    struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof(ctl) };
    struct ucred who = { 0 };
    int fd[2], on = 1;

    socketpair(AF_UNIX, SOCK_DGRAM, 0, fd);
    check("SO_PASSCRED says who sent a message", option(fd[1], SO_PASSCRED) == 0 && setsockopt(fd[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) == 0
              && option(fd[1], SO_PASSCRED) == 1 && puts_to(fd[0], "a") && recvmsg(fd[1], &m, 0) == 1 && m.msg_controllen == CMSG_SPACE(sizeof(who))
              && CMSG_FIRSTHDR(&m)->cmsg_type == SCM_CREDENTIALS && CMSG_FIRSTHDR(&m)->cmsg_len == CMSG_LEN(sizeof(who)));
    memcpy(&who, CMSG_DATA(CMSG_FIRSTHDR(&m)), sizeof(who));
    check("by number", who.pid == getpid() && who.uid == (uint32_t)getuid() && who.gid == (uint32_t)getgid());
    v.iov_len = 1;
    check("they can be given", sendmsg(fd[0], &m, 0) == 1 && recv(fd[1], buf, 8, 0) == 1);
    who.pid = 1;
    memcpy(CMSG_DATA(CMSG_FIRSTHDR(&m)), &who, sizeof(who));
    check("but another's only by root", getuid() == 0 || FAILS(EPERM, sendmsg(fd[0], &m, 0)));
    m.msg_controllen = 0;
    v.iov_len = sizeof(buf);
    check("no room for them is MSG_CTRUNC", puts_to(fd[0], "b") && recvmsg(fd[1], &m, 0) == 1 && m.msg_flags == MSG_CTRUNC);
    both(fd);
}

static unsigned sum(unsigned h, const char *p, ssize_t n)
{
    while (n-- > 0) {
        h = h * 31 + (unsigned char)*p++;
    }
    return h;
}

#define BULK (512 * 1024)

/* Another process: it connects, says who it is, and sends back a sum of all it is sent. */
int cmd_unixpeer(const char *dir)
{
    static char buf[5000];
    unsigned h = 0;
    ssize_t n;
    long total = 0;
    char line[32];
    const int fd = (chdir(dir) == 0) ? joined(SOCK_STREAM, "bulk") : -1;
    if (fd < 0) {
        return 1;
    }
    n = snprintf(line, sizeof(line), "%d.", (int)getpid());
    (void)!write(fd, line, (size_t)n);
    while (total < BULK && (n = read(fd, buf, sizeof(buf))) > 0) {
        h = sum(h, buf, n);
        total += n;
    }
    n = snprintf(line, sizeof(line), "%u.", h);
    (void)!write(fd, line, (size_t)n);
    /* And a pipe, to write in and give back. */
    int in[8], got, fl;
    if (take(fd, buf, 1, in, 8, &got, 0, &fl) == 1 && got == 1) {
        (void)!write(in[0], "from the peer", 13);
        pass(fd, "r", in, 1);
        close(in[0]);
    }
    while (read(fd, buf, 1) > 0) {
    }
    return 7;
}

static unsigned number(int fd)
{
    char buf[32] = "";
    for (size_t n = 0; n < sizeof(buf) - 1 && read(fd, &buf[n], 1) == 1 && buf[n] != '.'; n++) {
    }
    return (unsigned)strtoul(buf, NULL, 10);
}

static void processes(void)
{
    static char buf[7000];
    struct ucred who = { 0 };
    socklen_t len = sizeof(who);
    int fd[2], c = -1;
    unsigned h = 0;

    check("SO_PEERCRED of a pair is the caller", socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0 && getsockopt(fd[0], SOL_SOCKET, SO_PEERCRED, &who, &len) == 0
              && len == sizeof(who) && who.pid == getpid() && who.uid == (uint32_t)getuid() && who.gid == (uint32_t)getgid());
    both(fd);
    const int x = socket(AF_UNIX, SOCK_STREAM, 0);
    check("and nobody before a connection", getsockopt(x, SOL_SOCKET, SO_PEERCRED, &who, &len) == 0 && who.pid == 0 && who.uid == (uint32_t)-1);
    close(x);

    const int l = serving("bulk", 1);
    check("another process connects", l >= 0 && peer_start("unixpeer") && polls(l, POLLIN, 5000) == POLLIN && (c = accept(l, NULL, NULL)) >= 0);
    const unsigned pid = number(c);
    check("SO_PEERCRED is that one", getsockopt(c, SOL_SOCKET, SO_PEERCRED, &who, &len) == 0 && (unsigned)who.pid == pid && who.pid == s_peer.pid);
    long left = BULK;
    for (int i = 0; left > 0; i++) {
        const size_t n = (left < (long)sizeof(buf)) ? (size_t)left : sizeof(buf);
        for (size_t k = 0; k < n; k++) {
            buf[k] = (char)(i + k * 7);
        }
        const ssize_t put = write(c, buf, n);
        if (put != (ssize_t)n) {
            break;
        }
        h = sum(h, buf, put);
        left -= put;
    }
    check("half a megabyte arrives as it was sent", left == 0 && number(c) == h);
    int p[2], in[8], n, fl;
    (void)!pipe(p);
    check("a pipe passed to it is written there", pass(c, "p", &p[1], 1) == 1 && close(p[1]) == 0 && read(p[0], buf, 64) == 13 && memcmp(buf, "from the peer", 13) == 0);
    check("and comes back", take(c, buf, 1, in, 8, &n, 0, &fl) == 1 && n == 1 && write(in[0], "home", 4) == 4 && read(p[0], buf, 64) == 4);
    close(p[0]);
    close(in[0]);
    close(c);
    int st = 0;
    check("and the close ends the other", waitpid(s_peer.pid, &st, 0) == s_peer.pid && WIFEXITED(st) && WEXITSTATUS(st) == 7);
    close(s_peer.to);
    close(s_peer.from);

    check("a peer that is killed is the end", peer_start("unixpeer") && (c = accept(l, NULL, NULL)) >= 0 && number(c) == (unsigned)s_peer.pid
              && (kill(s_peer.pid, SIGKILL), polls(c, POLLIN, 5000) & POLLHUP) && read(c, buf, 1) == 0);
    waitpid(s_peer.pid, &st, 0);
    close(s_peer.to);
    close(s_peer.from);
    close(c);
    close(l);
}

int cmd_unixsock(const char *self, const char *dir)
{
    static char top[4096];
    if (realpath(dir, top) == NULL || chdir(top) != 0) {
        printf("unixsock: could not start: %s\n", strerror(errno));
        return 1;
    }
    check_start("unixsock", self, top);
    streams();
    flow();
    messages();
    names();
    abstract();
    datagrams();
    waits();
    passing();
    credentials();
    processes();
    return check_end();
}

#ifdef UNIXSOCK_MAIN
int main(int argc, char **argv)
{
    static char self[4096];
    if (argc > 2 && strcmp(argv[1], "unixpeer") == 0) {
        return cmd_unixpeer(argv[2]);
    }
    return cmd_unixsock((realpath(argv[0], self) != NULL) ? self : argv[0], (argc > 1) ? argv[1] : ".");
}
#endif
