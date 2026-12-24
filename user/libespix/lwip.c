/*
 * lwIP's names, which ESP-IDF's socket headers inline socket() and the rest to: an IDF-project app's
 * sockets are its own process's, as a POSIX app's are. Those headers give the app lwIP's option
 * numbers, flags, sockaddrs and errors; here they become Linux's, which the calls take.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdint.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <unistd.h>

/* A sockaddr's first two bytes are lwIP's length and family, and Linux's family. */
typedef struct sockaddr_in6 addr_t;

static const struct sockaddr *addr_in(addr_t *l, const void *a, socklen_t n)
{
    if (a == NULL || n > sizeof(*l)) {
        return a;
    }
    memcpy(l, a, n);
    l->sin6_family = ((const uint8_t *)a)[1];
    return (const struct sockaddr *)l;
}

static void addr_out(void *a, socklen_t n)
{
    if (a != NULL) {
        const uint16_t family = ((const struct sockaddr *)a)->sa_family;
        ((uint8_t *)a)[0] = (uint8_t)n;
        ((uint8_t *)a)[1] = (uint8_t)family;
    }
}

static int msg_in(int f)
{
    return ((f & 0x01) ? MSG_PEEK : 0) | ((f & 0x02) ? MSG_WAITALL : 0) | ((f & 0x04) ? MSG_OOB : 0) |
           ((f & 0x08) ? MSG_DONTWAIT : 0) | ((f & 0x10) ? MSG_MORE : 0) | ((f & 0x20) ? MSG_NOSIGNAL : 0);
}

/* lwIP's level and name, and Linux's. */
static int opt_in(int *level, int *name)
{
    static const struct {
        uint16_t klevel, kname;
        uint8_t  level, name;
    } t[] = {
        { 0xfff, 0x0004, SOL_SOCKET, SO_REUSEADDR }, { 0xfff, 0x0008, SOL_SOCKET, SO_KEEPALIVE },
        { 0xfff, 0x0020, SOL_SOCKET, SO_BROADCAST }, { 0xfff, 0x0080, SOL_SOCKET, SO_LINGER },
        { 0xfff, 0x1001, SOL_SOCKET, SO_SNDBUF },    { 0xfff, 0x1002, SOL_SOCKET, SO_RCVBUF },
        { 0xfff, 0x1005, SOL_SOCKET, SO_SNDTIMEO },  { 0xfff, 0x1006, SOL_SOCKET, SO_RCVTIMEO },
        { 0xfff, 0x1007, SOL_SOCKET, SO_ERROR },     { 0xfff, 0x1008, SOL_SOCKET, SO_TYPE },
        { 0xfff, 0x100b, SOL_SOCKET, SO_BINDTODEVICE },
        { IPPROTO_IP, 1, IPPROTO_IP, IP_TOS },       { IPPROTO_IP, 2, IPPROTO_IP, IP_TTL },
        { IPPROTO_IP, 3, IPPROTO_IP, IP_ADD_MEMBERSHIP }, { IPPROTO_IP, 4, IPPROTO_IP, IP_DROP_MEMBERSHIP },
        { IPPROTO_IP, 5, IPPROTO_IP, IP_MULTICAST_TTL },  { IPPROTO_IP, 6, IPPROTO_IP, IP_MULTICAST_IF },
        { IPPROTO_IP, 7, IPPROTO_IP, IP_MULTICAST_LOOP },
        { IPPROTO_TCP, 1, IPPROTO_TCP, TCP_NODELAY },     { IPPROTO_TCP, 3, IPPROTO_TCP, TCP_KEEPIDLE },
        { IPPROTO_TCP, 4, IPPROTO_TCP, TCP_KEEPINTVL },   { IPPROTO_TCP, 5, IPPROTO_TCP, TCP_KEEPCNT },
        { IPPROTO_IPV6, 12, IPPROTO_IPV6, IPV6_JOIN_GROUP }, { IPPROTO_IPV6, 13, IPPROTO_IPV6, IPV6_LEAVE_GROUP },
        { IPPROTO_IPV6, 27, IPPROTO_IPV6, IPV6_V6ONLY },
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        if (t[i].klevel == *level && t[i].kname == *name) {
            *level = t[i].level;
            *name  = t[i].name;
            return 0;
        }
    }
    errno = ENOPROTOOPT;
    return -1;
}

int lwip_socket(int domain, int type, int protocol)                 { return socket(domain, type, protocol); }
int lwip_listen(int s, int backlog)                                  { return listen(s, backlog); }
ssize_t lwip_send(int s, const void *p, size_t n, int f)             { return send(s, p, n, msg_in(f)); }
ssize_t lwip_recv(int s, void *p, size_t n, int f)                   { return recv(s, p, n, msg_in(f)); }
int lwip_shutdown(int s, int how)                                    { return shutdown(s, how); }
int lwip_close(int s)                                                { return close(s); }
int lwip_fcntl(int s, int cmd, int val)                              { return fcntl(s, cmd, val); }

int lwip_bind(int s, const struct sockaddr *a, socklen_t n)
{
    addr_t l;
    return bind(s, addr_in(&l, a, n), n);
}

int lwip_connect(int s, const struct sockaddr *a, socklen_t n)
{
    addr_t l;
    return connect(s, addr_in(&l, a, n), n);
}

int lwip_accept(int s, struct sockaddr *a, socklen_t *n)
{
    const int r = accept(s, a, n);
    if (r >= 0 && n != NULL) {
        addr_out(a, *n);
    }
    return r;
}

ssize_t lwip_sendto(int s, const void *p, size_t n, int f, const struct sockaddr *to, socklen_t tl)
{
    addr_t l;
    return sendto(s, p, n, msg_in(f), addr_in(&l, to, tl), tl);
}

ssize_t lwip_recvfrom(int s, void *p, size_t n, int f, struct sockaddr *from, socklen_t *fl)
{
    const ssize_t r = recvfrom(s, p, n, msg_in(f), from, fl);
    if (r >= 0 && fl != NULL) {
        addr_out(from, *fl);
    }
    return r;
}

int lwip_setsockopt(int s, int level, int opt, const void *v, socklen_t n)
{
    return (opt_in(&level, &opt) != 0) ? -1 : setsockopt(s, level, opt, v, n);
}

int lwip_getsockopt(int s, int level, int opt, void *v, socklen_t *n)
{
    return (opt_in(&level, &opt) != 0) ? -1 : getsockopt(s, level, opt, v, n);
}

int lwip_getsockname(int s, struct sockaddr *a, socklen_t *n)
{
    const int r = getsockname(s, a, n);
    if (r == 0) {
        addr_out(a, *n);
    }
    return r;
}

int lwip_getpeername(int s, struct sockaddr *a, socklen_t *n)
{
    const int r = getpeername(s, a, n);
    if (r == 0) {
        addr_out(a, *n);
    }
    return r;
}

int lwip_select(int n, fd_set *r, fd_set *w, fd_set *x, struct timeval *t)
{
    return select(n, r, w, x, t);
}

/* The hints' flags and the errors, lwIP's; its struct addrinfo is the same. */
int lwip_getaddrinfo(const char *node, const char *serv, const struct addrinfo *hints, struct addrinfo **res)
{
    struct addrinfo h = { 0 };
    if (hints != NULL) {
        h = *hints;
        h.ai_flags = (hints->ai_flags & 0x07) | ((hints->ai_flags & 0x08) ? AI_NUMERICSERV : 0) |
                     ((hints->ai_flags & 0x70) >> 1);
    }
    switch (getaddrinfo(node, serv, hints ? &h : NULL, res)) {
    case 0:
        for (struct addrinfo *a = *res; a != NULL; a = a->ai_next) {
            addr_out(a->ai_addr, a->ai_addrlen);
        }
        return 0;
    case EAI_NONAME:  return 200;
    case EAI_SERVICE: return 201;
    case EAI_MEMORY:  return 203;
    case EAI_FAMILY:  return 204;
    default:          return 202;       /* EAI_FAIL */
    }
}

void lwip_freeaddrinfo(struct addrinfo *ai)                          { freeaddrinfo(ai); }
struct hostent *lwip_gethostbyname(const char *name)                 { return gethostbyname(name); }

const char *lwip_inet_ntop(int af, const void *src, char *dst, socklen_t n)
{
    return inet_ntop(af, src, dst, n);
}

int lwip_inet_pton(int af, const char *src, void *dst)               { return inet_pton(af, src, dst); }

uint16_t lwip_htons(uint16_t x)                                      { return __builtin_bswap16(x); }
uint32_t lwip_htonl(uint32_t x)                                      { return __builtin_bswap32(x); }
uint32_t ipaddr_addr(const char *cp)                                 { return inet_addr(cp); }

/* An ip4_addr_t is one network-order word, as a struct in_addr is. */
char *ip4addr_ntoa(const void *addr)                                 { return inet_ntoa(*(const struct in_addr *)addr); }
