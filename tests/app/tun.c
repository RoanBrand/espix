/*
 * A program as a network interface, /dev/net/tun: sudo testapp tun. Nothing here is espix's, so Linux can be asked
 * what the answers are:
 *
 *   cc -DTUN_MAIN -o tun tests/app/tun.c -lpthread && sudo ./tun
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "peer.h"

#define FAILS(want, call) (errno = 0, (long)(call) == -1 && errno == (want))

#define US   "10.99.7.1"
#define THEM "10.99.7.2"        /* whom the program plays */
#define PORT 7799

static int  s_ask;              /* a socket, for the ioctls */
static char s_if[IFNAMSIZ];

static struct ifreq named(void)
{
    struct ifreq r = { 0 };
    strcpy(r.ifr_name, s_if);
    return r;
}

static uint32_t addr(const char *a) { return inet_addr(a); }

static bool set_addr(unsigned long req, const char *a)
{
    struct ifreq r = named();
    *(struct sockaddr_in *)&r.ifr_addr = (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr.s_addr = addr(a) };
    return ioctl(s_ask, req, &r) == 0;
}

static bool set_up(bool up)
{
    struct ifreq r = named();
    if (ioctl(s_ask, SIOCGIFFLAGS, &r) != 0) {
        return false;
    }
    r.ifr_flags = up ? r.ifr_flags | IFF_UP : r.ifr_flags & ~IFF_UP;
    return ioctl(s_ask, SIOCSIFFLAGS, &r) == 0;
}

static uint16_t sum(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++) {
        s += (uint32_t)b[i] << (i & 1 ? 0 : 8);
    }
    while (s >> 16) {
        s = (s & 0xffff) + (s >> 16);
    }
    return (uint16_t)~s;
}

/* The next IPv4 packet of that protocol, within a while; Linux sends others of its own accord. */
static ssize_t next(int fd, int proto, uint8_t *p, size_t cap)
{
    for (int i = 0; i < 50; i++) {
        struct pollfd q = { .fd = fd, .events = POLLIN };
        if (poll(&q, 1, 1000) != 1) {
            return -1;
        }
        const ssize_t n = read(fd, p, cap);
        if (n >= 20 && p[0] >> 4 == 4 && p[9] == proto) {
            return n;
        }
    }
    return -1;
}

static void swap(uint8_t *p)
{
    uint8_t t[4];
    memcpy(t, p + 12, 4), memcpy(p + 12, p + 16, 4), memcpy(p + 16, t, 4);
}

static int udp(void)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    const struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr.s_addr = addr(US) };
    const struct timeval tv = { .tv_sec = 2 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return (bind(fd, (const struct sockaddr *)&a, sizeof(a)) == 0) ? fd : -1;
}

static ssize_t say(int fd, const void *p, size_t n)
{
    const struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr.s_addr = addr(THEM) };
    return sendto(fd, p, n, 0, (const struct sockaddr *)&to, sizeof(to));
}

static void making(int *out)
{
    struct stat st;
    struct ifreq r = { .ifr_flags = IFF_TUN | IFF_NO_PI };
    unsigned has = 0;
    char b[64];
    int fd = open("/dev/net/tun", O_RDWR), type;
    socklen_t len = sizeof(type);

    check("/dev/net/tun is a device", stat("/dev/net/tun", &st) == 0 && S_ISCHR(st.st_mode));
    check("and opens as one", fd >= 0 && fstat(fd, &st) == 0 && S_ISCHR(st.st_mode));
    check("it is no interface yet", FAILS(EBADFD, read(fd, b, sizeof(b))) && FAILS(EBADFD, write(fd, b, sizeof(b))));
    check("it says what it can do", ioctl(fd, TUNGETFEATURES, &has) == 0 && (has & (IFF_TUN | IFF_NO_PI)) == (IFF_TUN | IFF_NO_PI));
    strcpy(r.ifr_name, "test%d");
    check("a name with %d has a number", ioctl(fd, TUNSETIFF, &r) == 0 && strcmp(r.ifr_name, "test0") == 0);
    strcpy(s_if, r.ifr_name);
    check("a descriptor is one interface", FAILS(EEXIST, ioctl(fd, TUNSETIFF, &r)));
    memset(&r, 0, sizeof(r));
    check("and says which", ioctl(fd, TUNGETIFF, &r) == 0 && strcmp(r.ifr_name, s_if) == 0 && (r.ifr_flags & 0xf) == IFF_TUN);
    check("and is no socket", FAILS(ENOTSOCK, getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len)));

    const int two = open("/dev/net/tun", O_RDWR);
    strcpy(r.ifr_name, s_if);
    r.ifr_flags = IFF_TUN | IFF_NO_PI;
    check("a name is one descriptor's", FAILS(EBUSY, ioctl(two, TUNSETIFF, &r)));
    strcpy(r.ifr_name, "lo");
    check("and not another kind of interface's", FAILS(EINVAL, ioctl(two, TUNSETIFF, &r)));
    close(two);
    *out = fd;
}

static void setting(void)
{
    struct ifreq r = named();
    check("it starts down", ioctl(s_ask, SIOCGIFFLAGS, &r) == 0 && !(r.ifr_flags & IFF_UP));
    check("it takes an address and a mask", set_addr(SIOCSIFADDR, US) && set_addr(SIOCSIFNETMASK, "255.255.255.0"));
    r = named(), r.ifr_mtu = 1280;
    check("and an MTU", ioctl(s_ask, SIOCSIFMTU, &r) == 0);
    check("and is put up", set_up(true));
    r = named();
    check("its flags are a tunnel's", ioctl(s_ask, SIOCGIFFLAGS, &r) == 0
          && (r.ifr_flags & (IFF_UP | IFF_RUNNING | IFF_POINTOPOINT | IFF_NOARP | IFF_BROADCAST))
             == (IFF_UP | IFF_RUNNING | IFF_POINTOPOINT | IFF_NOARP));
    r = named();
    check("the MTU is kept", ioctl(s_ask, SIOCGIFMTU, &r) == 0 && r.ifr_mtu == 1280);
    r = named();
    check("and the mask", ioctl(s_ask, SIOCGIFNETMASK, &r) == 0
          && ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr == addr("255.255.255.0"));
    r = named();
    check("it has no hardware address", ioctl(s_ask, SIOCGIFHWADDR, &r) == 0 && r.ifr_hwaddr.sa_family == 0xfffe);
}

static void packets(int fd)
{
    uint8_t p[2048], q[2048];
    const int s = udp();
    struct pollfd w = { .fd = fd, .events = POLLIN | POLLOUT };

    fcntl(fd, F_SETFL, O_NONBLOCK);
    while (read(fd, p, sizeof(p)) > 0) {
    }
    check("with nothing to read it does not wait, asked so", errno == EAGAIN);
    check("poll() says so too", poll(&w, 1, 0) == 1 && w.revents == POLLOUT);
    fcntl(fd, F_SETFL, 0);

    check("a socket sends to somebody there", s >= 0 && say(s, "ping", 4) == 4);
    ssize_t n = next(fd, 17, p, sizeof(p));
    check("the program reads the packet", n == 32 && memcmp(p + 28, "ping", 4) == 0 && sum(p, 20) == 0);
    uint32_t from, to;
    memcpy(&from, p + 12, 4), memcpy(&to, p + 16, 4);
    check("from this interface's address to theirs", from == addr(US) && to == addr(THEM));
    swap(p);
    memcpy(p + 28, "ngpi", 4);              /* the same sum */
    check("and answers, and the socket has it", write(fd, p, 32) == 32 && recv(s, q, sizeof(q), 0) == 4 && memcmp(q, "ngpi", 4) == 0);

    uint8_t e[28] = { 0x45, 0, 0, 28, 0, 1, 0, 0, 64, 1 };
    memcpy(e + 12, &to, 4), memcpy(e + 16, &from, 4);
    uint16_t c = htons(sum(e, 20));
    memcpy(e + 10, &c, 2);
    e[20] = 8, e[25] = 7, e[27] = 9;
    c = htons(sum(e + 20, 8));
    memcpy(e + 22, &c, 2);
    check("a ping is answered", write(fd, e, 28) == 28 && (n = next(fd, 1, p, sizeof(p))) == 28 && p[20] == 0 && p[25] == 7 && p[27] == 9);

    check("two go", say(s, "first", 5) == 5 && say(s, "second", 6) == 6);
    check("a short read has the start of one, and the next read the other", next(fd, 17, p, 24) == 24 && next(fd, 17, p, sizeof(p)) == 34 && memcmp(p + 28, "second", 6) == 0);
    check("what is no packet is refused", FAILS(EINVAL, write(fd, "\x10 is no packet", 14)));

    memset(q, 'x', sizeof(q));
    bool sent = true;
    for (int i = 0; i < 1500; i++) {
        sent = say(s, q, 1000) == 1000 && sent;
    }
    check("a program that does not read holds nobody up", sent);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    int have = 0;
    while (read(fd, p, sizeof(p)) > 0) {
        have++;
    }
    fcntl(fd, F_SETFL, 0);
    check("the first of them wait for it, the rest are lost", have >= 16 && have < 1500);
    check("and then it goes on", say(s, "ping", 4) == 4 && next(fd, 17, p, sizeof(p)) == 32);
    close(s);
}

/* TCP through the program and back: each packet's two addresses swapped, which leaves its sums right. */
static volatile bool s_run;

static void *reflect(void *arg)
{
    const int fd = *(int *)arg;
    uint8_t p[2048];
    while (s_run) {
        struct pollfd q = { .fd = fd, .events = POLLIN };
        if (poll(&q, 1, 100) == 1) {
            const ssize_t n = read(fd, p, sizeof(p));
            if (n >= 20 && p[0] >> 4 == 4) {
                swap(p);
                (void)!write(fd, p, (size_t)n);
            }
        }
    }
    return NULL;
}

#define MUCH (2 * 1024 * 1024)

static void *sender(void *arg)
{
    static uint8_t b[8192];
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr.s_addr = addr(THEM) };
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    (void)arg;
    for (size_t i = 0; i < sizeof(b); i++) {
        b[i] = (uint8_t)(i * 7);
    }
    if (connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0) {
        for (size_t done = 0; done < MUCH;) {
            const ssize_t n = send(fd, b + done % sizeof(b), sizeof(b) - done % sizeof(b), 0);
            if (n <= 0) {
                break;
            }
            done += (size_t)n;
        }
    }
    close(fd);
    return NULL;
}

static void stream(int fd)
{
    static uint8_t b[8192];
    struct sockaddr_in at = { .sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr.s_addr = addr(US) }, from = { 0 };
    socklen_t len = sizeof(from);
    pthread_t t[2];
    struct timespec t0, t1;
    const int on = 1, l = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    if (bind(l, (struct sockaddr *)&at, sizeof(at)) != 0 || listen(l, 1) != 0) {
        check("a listener on the interface's address", false);
        return;
    }
    s_run = true;
    pthread_create(&t[0], NULL, reflect, &fd);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pthread_create(&t[1], NULL, sender, NULL);
    const int c = accept(l, (struct sockaddr *)&from, &len);
    check("a connection to them comes back as one from them", c >= 0 && from.sin_addr.s_addr == addr(THEM));
    size_t got = 0;
    bool same = true;
    for (ssize_t n; (n = recv(c, b, sizeof(b), 0)) > 0; got += (size_t)n) {
        for (ssize_t i = 0; i < n; i++) {
            same = same && b[i] == (uint8_t)((got + (size_t)i) % sizeof(b) * 7);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    check("2 MB through the program arrive as they were sent", got == MUCH && same);
    pthread_join(t[1], NULL);
    s_run = false;
    pthread_join(t[0], NULL);
    close(c), close(l);
    const long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    printf("tun: 2 MB in %ld ms, each packet out to the program and back in\n", ms);
}

static void ending(int fd)
{
    struct ifreq r;
    uint8_t p[64] = { 0x45 };
    check("an interface that is down takes nothing", set_up(false) && FAILS(EIO, write(fd, p, 28)));
    check("and is up again", set_up(true));
    const int copy = dup(fd);
    close(fd);
    r = named();
    check("it is there while a descriptor is", ioctl(s_ask, SIOCGIFFLAGS, &r) == 0);
    close(copy);
    r = named();
    check("and gone after the last", FAILS(ENODEV, ioctl(s_ask, SIOCGIFFLAGS, &r)));

    if (setgid(65534) == 0 && setuid(65534) == 0) {
        fd = open("/dev/net/tun", O_RDWR);
        memset(&r, 0, sizeof(r));
        r.ifr_flags = IFF_TUN | IFF_NO_PI;
        check("only root makes one", fd >= 0 && FAILS(EPERM, ioctl(fd, TUNSETIFF, &r)));
        close(fd);
    }
}

int cmd_tun(void)
{
    int fd = -1;
    check_start("tun", NULL, NULL);
    s_ask = socket(AF_INET, SOCK_DGRAM, 0);
    making(&fd);
    setting();
    packets(fd);
    stream(fd);
    ending(fd);
    close(s_ask);
    return check_end();
}

#ifdef TUN_MAIN
int main(void) { return cmd_tun(); }
#endif
