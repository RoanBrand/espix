/*
 * Waiting for sockets, and what they hold: testapp netwait. Nothing here is espix's, so Linux can be asked what the
 * answers are:
 *
 *   cc -DNETWAIT_MAIN -o netwait tests/app/netwait.c -lpthread && ./netwait
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "peer.h"

#define ROUNDS 400
#define PAIRS  3
#define STREAM (600 * 1024)

static int64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/* A socket on 127.0.0.1, and where it is. */
static int local(int type, struct sockaddr_in *at)
{
    const int s = socket(AF_INET, type, 0);
    socklen_t n = sizeof(*at);
    *at = (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    return (s >= 0 && bind(s, (struct sockaddr *)at, n) == 0 && getsockname(s, (struct sockaddr *)at, &n) == 0) ? s : -1;
}

/* Two UDP sockets that talk to each other. */
static bool udp_pair(int s[2])
{
    struct sockaddr_in a, b;
    s[0] = local(SOCK_DGRAM, &a);
    s[1] = local(SOCK_DGRAM, &b);
    return s[0] >= 0 && s[1] >= 0 && connect(s[0], (struct sockaddr *)&b, sizeof(b)) == 0 &&
           connect(s[1], (struct sockaddr *)&a, sizeof(a)) == 0;
}

static uint8_t at(int seed, size_t i) { return (uint8_t)(seed * 31 + i * 7 + (i >> 8)); }

static void datagrams(void)
{
    static const int size[] = { 1, 63, 1000, 1400 };
    int  s[2];
    char small[8] = "";
    const long page = sysconf(_SC_PAGESIZE);
    char *const    got = malloc(3 * (size_t)page);
    uint8_t *const mem = (uint8_t *)(((uintptr_t)got + (uintptr_t)page - 1) & ~((uintptr_t)page - 1));
    static uint8_t out[1400];

    check("two UDP sockets", udp_pair(s) && got != NULL);
    bool same = true, kept = true;
    for (int i = 0; i < 4; i++) {
        /* Across the end of a page, at an odd address. */
        uint8_t *const in = mem + page - ((size[i] > 1) ? size[i] / 2 | 1 : 1);
        for (int j = 0; j < size[i]; j++) {
            out[j] = at(i, (size_t)j);
        }
        memset(mem, 0xee, 2 * (size_t)page);
        same &= send(s[0], out, (size_t)size[i], 0) == size[i] && recv(s[1], in, 1400, 0) == size[i] &&
                memcmp(in, out, (size_t)size[i]) == 0;
        kept &= in[-1] == 0xee && in[size[i]] == 0xee;
    }
    check("a datagram comes whole across two pages", same);
    check("and nothing around it changes", kept);

    send(s[0], "0123456789", 10, 0);
    send(s[0], "next", 4, 0);
    check("a small buffer gets what fits, and that is its length", recv(s[1], small, 4, 0) == 4 && strcmp(small, "0123") == 0);
    check("a look leaves it", recv(s[1], small, 8, MSG_PEEK) == 4 && memcmp(small, "next", 4) == 0);
    check("the rest of the long one is gone", recv(s[1], small, 8, 0) == 4 && memcmp(small, "next", 4) == 0);
    check("none there is EAGAIN", recv(s[1], small, 8, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    check("an empty one is 0", send(s[0], "", 0, 0) == 0 && recv(s[1], small, 8, 0) == 0);

    struct sockaddr_in from = { 0 }, me;
    socklen_t n = sizeof(from), m = sizeof(me);
    getsockname(s[0], (struct sockaddr *)&me, &m);
    send(s[0], "who", 3, 0);
    check("its sender is known", recvfrom(s[1], small, 8, 0, (struct sockaddr *)&from, &n) == 3 &&
          from.sin_port == me.sin_port && from.sin_addr.s_addr == me.sin_addr.s_addr);

    int came = 0;
    for (int i = 0; i < 48; i++) {
        out[0] = (uint8_t)i;
        send(s[0], out, 1000, 0);
    }
    usleep(50000);
    while (recv(s[1], mem, 1400, MSG_DONTWAIT) == 1000 && mem[0] == came) {
        came++;
    }
    check("48 that nobody reads yet wait, in order", came == 48);
    free(got);
    close(s[0]);
    close(s[1]);
}

/* Connections that nobody has accepted yet: all of them wait, and what they sent with them. */
static void crowd(void)
{
    struct sockaddr_in at;
    int       c[12], in = 0, right = 0;
    const int door = local(SOCK_STREAM, &at);
    check("a server with a queue of 16", door >= 0 && listen(door, 16) == 0);
    for (int i = 0; i < 12; i++) {
        const uint8_t me = (uint8_t)i;
        c[i] = socket(AF_INET, SOCK_STREAM, 0);
        in += connect(c[i], (struct sockaddr *)&at, sizeof(at)) == 0 && send(c[i], &me, 1, MSG_NOSIGNAL) == 1;
    }
    check("12 connect while it is busy", in == 12);
    for (int i = 0; i < 12; i++) {
        struct pollfd w = { .fd = door, .events = POLLIN };
        uint8_t   who = 99, back = 99;
        const int s = (poll(&w, 1, 2000) == 1) ? accept(door, NULL, NULL) : -1;
        if (s >= 0 && read(s, &who, 1) == 1 && who < 12 && send(s, &who, 1, MSG_NOSIGNAL) == 1) {
            right += read(c[who], &back, 1) == 1 && back == who;
        }
        close(s);
    }
    check("and each is served in the end", right == 12);
    for (int i = 0; i < 12; i++) {
        close(c[i]);
    }
    close(door);
}

/* One end of a ball game: waits in one poll for its UDP socket and its Unix socket, and answers on the other kind. */
struct player {
    int  udp, un, rounds, late, wrong;
    bool serves;
};

static void *play(void *arg)
{
    struct player *const p = arg;
    uint32_t ball = 0;
    if (p->serves) {
        (void)!write(p->udp, &ball, sizeof(ball));
    }
    for (int i = 0; i < p->rounds; i++) {
        struct pollfd w[2] = { { .fd = p->udp, .events = POLLIN }, { .fd = p->un, .events = POLLIN } };
        const int n = poll(w, 2, 2000);
        if (n <= 0) {
            p->late++;
            break;
        }
        const int in = (w[0].revents & POLLIN) ? p->udp : p->un;
        uint32_t  got = 0;
        p->wrong += n != 1 || read(in, &got, sizeof(got)) != sizeof(got) || got < ball;
        ball = got + 1;
        if (!(p->serves && i == p->rounds - 1)) {
            (void)!write((ball & 2) ? p->un : p->udp, &ball, sizeof(ball));
        }
    }
    return NULL;
}

static void rallies(void)
{
    struct player p[2 * PAIRS] = { 0 };
    pthread_t     t[2 * PAIRS];
    for (int i = 0; i < PAIRS; i++) {
        int u[2], x[2];
        check("a pair of each kind", udp_pair(u) && socketpair(AF_UNIX, SOCK_STREAM, 0, x) == 0);
        for (int j = 0; j < 2; j++) {
            p[2 * i + j] = (struct player){ .udp = u[j], .un = x[j], .rounds = ROUNDS, .serves = j == 0 };
        }
    }
    for (int i = 0; i < 2 * PAIRS; i++) {
        pthread_create(&t[i], NULL, play, &p[i]);
    }
    int late = 0, wrong = 0;
    for (int i = 0; i < 2 * PAIRS; i++) {
        pthread_join(t[i], NULL);
        late  += p[i].late;
        wrong += p[i].wrong;
        close(p[i].udp);
        close(p[i].un);
    }
    check("no wait misses what it waits for", late == 0);
    check("and each says which socket", wrong == 0);
}

static volatile sig_atomic_t s_rang;
static void rang(int sig) { (void)sig; s_rang++; }

static void ends(void)
{
    int s[2];
    struct sockaddr_in a;
    udp_pair(s);
    struct pollfd w = { .fd = s[1], .events = POLLIN };

    int64_t t = now_us();
    const int none = poll(&w, 1, 60);
    t = now_us() - t;
    check("a wait for nothing ends at its time", none == 0 && t >= 60000 && t < 1000000);

    /* A signal let in only while waiting ends each wait, whenever it comes. */
    struct sigaction act = { .sa_handler = rang };
    sigset_t block, during;
    sigaction(SIGALRM, &act, NULL);
    sigemptyset(&during);
    sigemptyset(&block);
    sigaddset(&block, SIGALRM);
    pthread_sigmask(SIG_BLOCK, &block, NULL);
    int ended = 0;
    for (int i = 1; i <= 150; i++) {
        const struct itimerval in = { .it_value.tv_usec = 1 + (i * 37) % 2500 };
        const struct timespec  most = { .tv_sec = 2 };
        s_rang = 0;
        setitimer(ITIMER_REAL, &in, NULL);
        ended += ppoll(&w, 1, &most, &during) == -1 && errno == EINTR && s_rang == 1;
    }
    pthread_sigmask(SIG_UNBLOCK, &block, NULL);
    signal(SIGALRM, SIG_DFL);
    check("a signal ends every wait", ended == 150);
    close(s[0]);
    close(s[1]);

    const int l = local(SOCK_STREAM, &a);
    const int c = socket(AF_INET, SOCK_STREAM, 0);
    char b;
    check("a TCP connection", l >= 0 && listen(l, 1) == 0 && connect(c, (struct sockaddr *)&a, sizeof(a)) == 0);
    const int d = accept(l, NULL, NULL);
    w = (struct pollfd){ .fd = d, .events = POLLIN };
    check("has nothing yet", poll(&w, 1, 0) == 0);
    close(c);
    check("its end is something to read", poll(&w, 1, 2000) == 1 && (w.revents & POLLIN) && read(d, &b, 1) == 0);
    close(d);
    close(l);
}

static void *pour(void *arg)
{
    const int s = *(const int *)arg;
    static uint8_t b[3000];
    for (size_t done = 0; done < STREAM;) {
        const size_t n = (STREAM - done < sizeof(b)) ? STREAM - done : sizeof(b);
        for (size_t i = 0; i < n; i++) {
            b[i] = at(3, done + i);
        }
        if (send(s, b, n, 0) != (ssize_t)n) {
            break;
        }
        done += n;
    }
    shutdown(s, SHUT_WR);
    return NULL;
}

/* More than a window, for one who reads late. */
static void slow_reader(void)
{
    struct sockaddr_in a;
    const int l = local(SOCK_STREAM, &a);
    int       c = socket(AF_INET, SOCK_STREAM, 0);
    pthread_t t;
    static uint8_t b[1999];
    listen(l, 1);
    connect(c, (struct sockaddr *)&a, sizeof(a));
    const int d = accept(l, NULL, NULL);
    pthread_create(&t, NULL, pour, &c);
    usleep(300000);
    size_t  done = 0;
    bool    same = true;
    ssize_t n;
    while ((n = recv(d, b, sizeof(b), 0)) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            same &= b[i] == at(3, done + (size_t)i);
        }
        done += (size_t)n;
    }
    pthread_join(t, NULL);
    check("a late reader of TCP gets it all", n == 0 && done == STREAM);
    check("as it was sent", same);
    close(d);
    close(c);
    close(l);
}

/* The other process: a server at "<how>:<port>" that nobody calls, waiting until it is killed. */
static int server(const char *arg)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(atoi(arg + 2)) };
    const int l = socket(AF_INET, SOCK_STREAM, 0);
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(l, 1) != 0) {
        puts("no");
        return 1;
    }
    puts("up");
    fflush(stdout);
    /* 0 is the pipe from the one that asks, which says nothing. */
    struct pollfd w[2] = { { .fd = l, .events = POLLIN }, { .fd = 0, .events = POLLIN } };
    return (arg[0] == 'a') ? accept(l, NULL, NULL) : poll(w, (arg[0] == 'b') ? 2 : 1, -1);
}

static void killed(void)
{
    static const char *const how[] = { "accept", "poll", "both of a poll" };
    char what[80], arg[16];
    for (int i = 0; i < 3; i++) {
        struct sockaddr_in a;
        close(local(SOCK_STREAM, &a));
        snprintf(arg, sizeof(arg), "%c:%d", how[i][0], ntohs(a.sin_port));
        s_file = arg;
        const bool up = peer_start("netwait") && strcmp(answer(5000), "up") == 0;
        usleep(50000);
        const int st = peer_end(SIGTERM);
        const int l  = socket(AF_INET, SOCK_STREAM, 0);
        snprintf(what, sizeof(what), "a server killed in its %s leaves the port", how[i]);
        check(what, up && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM && bind(l, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(l, 1) == 0);
        close(l);
    }
}

int cmd_netwait(const char *self, const char *arg)
{
    if (arg != NULL) {
        return server(arg);
    }
    check_start("netwait", self, NULL);
    datagrams();
    crowd();
    rallies();
    ends();
    slow_reader();
    killed();
    return check_end();
}

#ifdef NETWAIT_MAIN
int main(int argc, char **argv) { return cmd_netwait(argv[0], (argc > 2) ? argv[2] : NULL); }
#endif
