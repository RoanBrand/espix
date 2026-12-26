/* Linux's values to and from the kernel's, for what an app's syscalls carry (linux_abi.h). */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/param.h>
#include <sys/poll.h>
#include <sys/termios.h>

#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "linux_abi.h"

/* Up to ERANGE the two agree. */
static const uint8_t s_errno[] = {
    [ENOMSG] = 42, [EIDRM] = 43, [ECHRNG] = 44, [EL2NSYNC] = 45, [EL3HLT] = 46, [EL3RST] = 47,
    [ELNRNG] = 48, [EUNATCH] = 49, [ENOCSI] = 50, [EL2HLT] = 51, [EDEADLK] = LX_EDEADLK, [ENOLCK] = 37,
    [EBADE] = 52, [EBADR] = 53, [EXFULL] = 54, [ENOANO] = 55, [EBADRQC] = 56, [EBADSLT] = 57,
    [EDEADLOCK] = LX_EDEADLK, [EBFONT] = 59, [ENOSTR] = 60, [ENODATA] = 61, [ETIME] = 62, [ENOSR] = 63,
    [ENONET] = 64, [ENOPKG] = 65, [EREMOTE] = 66, [ENOLINK] = 67, [EADV] = 68, [ESRMNT] = 69,
    [ECOMM] = 70, [EPROTO] = 71, [EMULTIHOP] = 72, [EDOTDOT] = 73, [EBADMSG] = 74, [EFTYPE] = 22,
    [ENOTUNIQ] = 76, [EBADFD] = 77, [EREMCHG] = 78, [ELIBACC] = 79, [ELIBBAD] = 80, [ELIBSCN] = 81,
    [ELIBMAX] = 82, [ELIBEXEC] = 83, [ENOSYS] = LX_ENOSYS, [ENOTEMPTY] = 39, [ENAMETOOLONG] = 36,
    [ELOOP] = 40, [EOPNOTSUPP] = 95, [EPFNOSUPPORT] = 96, [ECONNRESET] = 104, [ENOBUFS] = 105,
    [EAFNOSUPPORT] = 97, [EPROTOTYPE] = 91, [ENOTSOCK] = 88, [ENOPROTOOPT] = 92, [ESHUTDOWN] = 108,
    [ECONNREFUSED] = 111, [EADDRINUSE] = 98, [ECONNABORTED] = 103, [ENETUNREACH] = 101, [ENETDOWN] = 100,
    [ETIMEDOUT] = LX_ETIMEDOUT, [EHOSTDOWN] = 112, [EHOSTUNREACH] = 113, [EINPROGRESS] = 115,
    [EALREADY] = 114, [EDESTADDRREQ] = 89, [EMSGSIZE] = 90, [EPROTONOSUPPORT] = 93,
    [ESOCKTNOSUPPORT] = 94, [EADDRNOTAVAIL] = 99, [ENETRESET] = 102, [EISCONN] = 106, [ENOTCONN] = 107,
    [ETOOMANYREFS] = 109, [EPROCLIM] = 11, [EUSERS] = 87, [EDQUOT] = 122, [ESTALE] = 116,
    [ENOTSUP] = LX_ENOTSUP, [ENOMEDIUM] = 123, [EILSEQ] = 84, [EOVERFLOW] = 75, [ECANCELED] = 125,
    [ENOTRECOVERABLE] = 131, [EOWNERDEAD] = 130, [ESTRPIPE] = 86, [EHWPOISON] = 133, [EISNAM] = 120,
    [EKEYEXPIRED] = 127, [EKEYREJECTED] = 129, [EKEYREVOKED] = 128,
};
_Static_assert(EPERM == 1 && EAGAIN == 11 && EINVAL == 22 && EPIPE == 32 && ERANGE == 34, "the low errnos are Linux's");

int lx_errno(int e)
{
    return (e > ERANGE && e < (int)sizeof(s_errno) && s_errno[e] != 0) ? s_errno[e] : e;
}

typedef struct {
    uint32_t lx, k;
} pair_t;

static uint32_t bits_in(uint32_t v, const pair_t *t, size_t n)
{
    uint32_t out = 0;
    for (size_t i = 0; i < n; i++) {
        out |= (v & t[i].lx) ? t[i].k : 0;
    }
    return out;
}

static uint32_t bits_out(uint32_t v, const pair_t *t, size_t n)
{
    uint32_t out = 0;
    for (size_t i = 0; i < n; i++) {
        out |= (v & t[i].k) ? t[i].lx : 0;
    }
    return out;
}

#define IN(v, t)  bits_in((v), (t), sizeof(t) / sizeof((t)[0]))
#define OUT(v, t) bits_out((v), (t), sizeof(t) / sizeof((t)[0]))

/* ------------------------------------------------------------------ files and clocks */

_Static_assert(O_ACCMODE == LX_O_ACCMODE && O_WRONLY == 1 && O_RDWR == 2, "the access modes are Linux's");

/* O_DIRECT has nothing to do here, and is dropped. */
static const pair_t s_open[] = {
    { LX_O_CREAT, O_CREAT }, { LX_O_EXCL, O_EXCL }, { LX_O_NOCTTY, O_NOCTTY }, { LX_O_TRUNC, O_TRUNC },
    { LX_O_APPEND, O_APPEND }, { LX_O_NONBLOCK, O_NONBLOCK }, { LX_O_DSYNC, O_SYNC },
    { LX_O_NOFOLLOW, O_NOFOLLOW },
};

int lx_open_in(uint32_t flags)
{
    return (int)((flags & LX_O_ACCMODE) | IN(flags, s_open));
}

uint32_t lx_open_out(int flags)
{
    return ((uint32_t)flags & O_ACCMODE) | OUT((uint32_t)flags, s_open);
}

bool lx_clock(uint32_t clock, clockid_t *k)
{
    switch (clock) {
    case 0:                             /* CLOCK_REALTIME */
    case 5:                             /* and _COARSE */
        *k = CLOCK_REALTIME;
        return true;
    case 1:                             /* CLOCK_MONOTONIC */
    case 4:                             /* _RAW */
    case 6:                             /* _COARSE */
    case 7:                             /* CLOCK_BOOTTIME: it never suspends */
        *k = CLOCK_MONOTONIC;
        return true;
    default:
        return false;
    }
}

uint8_t lx_dirent_type(uint8_t type)
{
    switch (type) {
    case DT_REG: return 8;
    case DT_DIR: return 4;
    case DT_CHR: return 2;
    case DT_LNK: return 10;
    case DT_SOCK: return 12;
    case DT_FIFO: return 1;
    default:     return 0;
    }
}

/* ------------------------------------------------------------------ poll */

/* IDF's POLLPRI is its POLLRDBAND, and its POLLWRNORM its POLLOUT. */
static const pair_t s_poll[] = {
    { 0x001, POLLIN }, { 0x040, POLLRDNORM }, { 0x002, POLLPRI }, { 0x080, POLLRDBAND },
    { 0x004, POLLOUT }, { 0x100, POLLWRNORM }, { 0x200, POLLWRBAND },
    { 0x008, POLLERR }, { 0x010, POLLHUP }, { 0x020, POLLNVAL },
};

short lx_poll_in(short events)  { return (short)IN((uint16_t)events, s_poll); }
short lx_poll_out(short events) { return (short)OUT((uint16_t)events, s_poll); }

/* ------------------------------------------------------------------ termios */

static const pair_t s_iflag[] = {
    { 0x0001, IGNBRK }, { 0x0002, BRKINT }, { 0x0004, IGNPAR }, { 0x0008, PARMRK }, { 0x0010, INPCK },
    { 0x0020, ISTRIP }, { 0x0040, INLCR }, { 0x0080, IGNCR }, { 0x0100, ICRNL }, { 0x0200, IUCLC },
    { 0x0400, IXON }, { 0x0800, IXANY }, { 0x1000, IXOFF },
};
static const pair_t s_oflag[] = {
    { 0x01, OPOST }, { 0x02, OLCUC }, { 0x04, ONLCR }, { 0x08, OCRNL }, { 0x10, ONOCR }, { 0x20, ONLRET },
    { 0x40, OFILL },
};
/* CS6 and CS7 are one bit each, and CS8 both. */
static const pair_t s_cflag[] = {
    { 0x010, CS6 }, { 0x020, CS7 }, { 0x040, CSTOPB }, { 0x080, CREAD }, { 0x100, PARENB }, { 0x200, PARODD },
    { 0x400, HUPCL }, { 0x800, CLOCAL },
};
static const pair_t s_lflag[] = {
    { 0x0001, ISIG }, { 0x0002, ICANON }, { 0x0008, ECHO }, { 0x0010, ECHOE }, { 0x0020, ECHOK },
    { 0x0040, ECHONL }, { 0x0080, NOFLSH }, { 0x0100, TOSTOP }, { 0x8000, IEXTEN },
};
/* c_cc: Linux's subscript, by the kernel's. */
static const uint8_t s_cc[NCCS] = {
    [VINTR] = 0, [VQUIT] = 1, [VERASE] = 2, [VKILL] = 3, [VEOF] = 4, [VTIME] = 5, [VMIN] = 6,
    [VSTART] = 8, [VSTOP] = 9, [VSUSP] = 10, [VEOL] = 11,
};

/* A speed lives in c_cflag: B0 to B38400 are 0 to 15, and B57600 on are CBAUDEX with 1 to 15. */
#define LX_CBAUD   0x100fu
#define LX_CBAUDEX 0x1000u

void lx_termios_in(const struct espix_termios *l, struct termios *k)
{
    const uint32_t b = l->cflag & LX_CBAUD;
    memset(k, 0, sizeof(*k));
    k->c_iflag  = (tcflag_t)IN(l->iflag, s_iflag);
    k->c_oflag  = (tcflag_t)IN(l->oflag, s_oflag);
    k->c_cflag  = (tcflag_t)IN(l->cflag, s_cflag);
    k->c_lflag  = (tcflag_t)IN(l->lflag, s_lflag);
    k->c_ispeed = k->c_ospeed = (b & LX_CBAUDEX) ? B38400 + (b & 0xf) : b;
    for (int i = 0; i < NCCS; i++) {
        k->c_cc[i] = l->cc[s_cc[i]];
    }
}

void lx_termios_out(const struct termios *k, struct espix_termios *l)
{
    const uint32_t b = k->c_ospeed;
    memset(l, 0, sizeof(*l));
    l->iflag = OUT(k->c_iflag, s_iflag);
    l->oflag = OUT(k->c_oflag, s_oflag);
    l->cflag = OUT(k->c_cflag, s_cflag) | ((b > B38400) ? LX_CBAUDEX | (b - B38400) : b);
    l->lflag = OUT(k->c_lflag, s_lflag);
    for (int i = 0; i < NCCS; i++) {
        l->cc[s_cc[i]] = k->c_cc[i];
    }
}

/* ------------------------------------------------------------------ sockets */

typedef struct {
    uint8_t  level, name;
    uint16_t klevel, kname;
} opt_t;

static const opt_t s_opts[] = {
    { LX_SOL_SOCKET,  2, SOL_SOCKET,   SO_REUSEADDR },
    { LX_SOL_SOCKET,  3, SOL_SOCKET,   SO_TYPE },
    { LX_SOL_SOCKET,  4, SOL_SOCKET,   SO_ERROR },
    { LX_SOL_SOCKET,  6, SOL_SOCKET,   SO_BROADCAST },
    { LX_SOL_SOCKET,  7, SOL_SOCKET,   SO_SNDBUF },
    { LX_SOL_SOCKET,  8, SOL_SOCKET,   SO_RCVBUF },
    { LX_SOL_SOCKET,  9, SOL_SOCKET,   SO_KEEPALIVE },
    { LX_SOL_SOCKET, 11, SOL_SOCKET,   SO_NO_CHECK },
    { LX_SOL_SOCKET, 13, SOL_SOCKET,   SO_LINGER },
    { LX_SOL_SOCKET, 15, SOL_SOCKET,   SO_REUSEPORT },
    { LX_SOL_SOCKET, 25, SOL_SOCKET,   SO_BINDTODEVICE },
    { LX_SOL_SOCKET, 30, SOL_SOCKET,   SO_ACCEPTCONN },
    { LX_SOL_SOCKET, 66, SOL_SOCKET,   SO_RCVTIMEO },       /* the 64-bit timeval's */
    { LX_SOL_SOCKET, 67, SOL_SOCKET,   SO_SNDTIMEO },
    { IPPROTO_IP,     1, IPPROTO_IP,   IP_TOS },
    { IPPROTO_IP,     2, IPPROTO_IP,   IP_TTL },
    { IPPROTO_IP,     8, IPPROTO_IP,   IP_PKTINFO },
    { IPPROTO_IP,    32, IPPROTO_IP,   IP_MULTICAST_IF },
    { IPPROTO_IP,    33, IPPROTO_IP,   IP_MULTICAST_TTL },
    { IPPROTO_IP,    34, IPPROTO_IP,   IP_MULTICAST_LOOP },
    { IPPROTO_IP,    35, IPPROTO_IP,   IP_ADD_MEMBERSHIP },
    { IPPROTO_IP,    36, IPPROTO_IP,   IP_DROP_MEMBERSHIP },
    { IPPROTO_TCP,    1, IPPROTO_TCP,  TCP_NODELAY },
    { IPPROTO_TCP,    4, IPPROTO_TCP,  TCP_KEEPIDLE },
    { IPPROTO_TCP,    5, IPPROTO_TCP,  TCP_KEEPINTVL },
    { IPPROTO_TCP,    6, IPPROTO_TCP,  TCP_KEEPCNT },
    { IPPROTO_IPV6,   7, IPPROTO_IPV6, IPV6_CHECKSUM },
    { IPPROTO_IPV6,  20, IPPROTO_IPV6, IPV6_JOIN_GROUP },
    { IPPROTO_IPV6,  21, IPPROTO_IPV6, IPV6_LEAVE_GROUP },
    { IPPROTO_IPV6,  26, IPPROTO_IPV6, IPV6_V6ONLY },
};

bool lx_sockopt(int *level, int *name)
{
    for (size_t i = 0; i < sizeof(s_opts) / sizeof(s_opts[0]); i++) {
        if (s_opts[i].level == *level && s_opts[i].name == *name) {
            *level = s_opts[i].klevel;
            *name  = s_opts[i].kname;
            return true;
        }
    }
    return false;
}

static const pair_t s_msg[] = {
    { 0x0001, MSG_OOB }, { 0x0002, MSG_PEEK }, { 0x0040, MSG_DONTWAIT }, { 0x0100, MSG_WAITALL },
    { 0x4000, MSG_NOSIGNAL }, { 0x8000, MSG_MORE },
};

int lx_msg_in(int flags) { return (int)IN((uint32_t)flags, s_msg); }

_Static_assert(AF_UNSPEC == 0 && AF_INET == 2 && AF_INET6 == 10 && SOCK_STREAM == 1 && SOCK_DGRAM == 2 &&
               SOCK_RAW == 3 && offsetof(struct sockaddr_in, sin_port) == 2 && sizeof(struct sockaddr_in) == 16 &&
               offsetof(struct sockaddr_in6, sin6_addr) == 8 && sizeof(struct sockaddr_in6) == 28,
               "families, types and sockaddrs past their first two bytes are Linux's");

void lx_sockaddr_in(void *addr, size_t len)
{
    struct sockaddr *const sa = addr;
    uint16_t family;
    memcpy(&family, addr, sizeof(family));
    sa->sa_len    = (uint8_t)len;
    sa->sa_family = (family > UINT8_MAX) ? UINT8_MAX : (sa_family_t)family;
}

void lx_sockaddr_out(void *addr)
{
    const uint16_t family = ((const struct sockaddr *)addr)->sa_family;
    memcpy(addr, &family, sizeof(family));
}

static const pair_t s_ai[] = {
    { 0x01, AI_PASSIVE }, { 0x02, AI_CANONNAME }, { 0x04, AI_NUMERICHOST }, { 0x08, AI_V4MAPPED },
    { 0x10, AI_ALL }, { 0x20, AI_ADDRCONFIG }, { 0x400, AI_NUMERICSERV },
};

int lx_ai_flags_in(int flags) { return (int)IN((uint32_t)flags, s_ai); }

int32_t lx_eai(int eai)
{
    switch (eai) {
    case EAI_NONAME:  return -ESPIX_EAI(2);
    case EAI_SERVICE: return -ESPIX_EAI(8);
    case EAI_MEMORY:  return -ESPIX_EAI(10);
    case EAI_FAMILY:  return -ESPIX_EAI(6);
    default:          return -ESPIX_EAI(4);     /* EAI_FAIL */
    }
}
