/*
 * The interfaces, asked by ioctl(), against getifaddrs(), and the files of /proc/net against sockets made here: testapp ifs.
 * Nothing here is espix's, so Linux can be asked what the answers are:
 *
 *   cc -DIFS_MAIN -o ifs tests/app/ifs.c && ./ifs
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "peer.h"

/* True when `call` failed with `want`. */
#define FAILS(want, call) (errno = 0, (long)(call) == -1 && errno == (want))

#define FLAGS (IFF_UP | IFF_BROADCAST | IFF_LOOPBACK | IFF_RUNNING | IFF_MULTICAST)

static int s_fd;

static bool ask(unsigned long req, const char *name, struct ifreq *r)
{
    memset(r, 0, sizeof(*r));
    strcpy(r->ifr_name, name);
    return ioctl(s_fd, req, r) == 0;
}

static uint32_t v4(const struct sockaddr *a)
{
    return ((const struct sockaddr_in *)a)->sin_addr.s_addr;
}

/* Whether a file has a line with `want` in it, and how many lines it has. */
static bool file_has(const char *path, const char *want, int *lines)
{
    char line[256];
    bool found = false;
    FILE *f = fopen(path, "r");
    *lines = 0;
    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        found = found || strstr(line, want) != NULL;
        ++*lines;
    }
    if (f != NULL) {
        fclose(f);
    }
    return found;
}

static int listening(int type, struct sockaddr_in *at)
{
    socklen_t len = sizeof(*at);
    const int fd = socket(AF_INET, type, 0);
    *at = (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    return (bind(fd, (struct sockaddr *)at, len) == 0 && (type != SOCK_STREAM || listen(fd, 1) == 0)
            && getsockname(fd, (struct sockaddr *)at, &len) == 0) ? fd : -1;
}

static void requests(const struct ifaddrs *all)
{
    bool index = true, flags = true, addr = true, mask = true, mtu = true, hw = true, conf = true;
    struct ifreq r, list[32];
    struct ifconf c = { .ifc_len = sizeof(list), .ifc_req = list };
    int n4 = 0;
    char name[IF_NAMESIZE];

    conf = ioctl(s_fd, SIOCGIFCONF, &c) == 0 && c.ifc_len % (int)sizeof(struct ifreq) == 0;
    const int listed = c.ifc_len / (int)sizeof(struct ifreq);
    for (const struct ifaddrs *a = all; a != NULL; a = a->ifa_next) {
        const unsigned i = if_nametoindex(a->ifa_name);
        index = index && i != 0 && if_indextoname(i, name) == name && strcmp(name, a->ifa_name) == 0;
        flags = flags && ask(SIOCGIFFLAGS, a->ifa_name, &r) && ((unsigned)r.ifr_flags & FLAGS) == (a->ifa_flags & FLAGS);
        mtu   = mtu && ask(SIOCGIFMTU, a->ifa_name, &r) && (r.ifr_mtu > 500 || !(a->ifa_flags & IFF_UP));
        hw    = hw && ask(SIOCGIFHWADDR, a->ifa_name, &r) && ((a->ifa_flags & IFF_LOOPBACK) ? r.ifr_hwaddr.sa_family == 772 : r.ifr_hwaddr.sa_family != 772);
        if (a->ifa_addr == NULL || a->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        n4++;
        addr = addr && ask(SIOCGIFADDR, a->ifa_name, &r) && r.ifr_addr.sa_family == AF_INET && v4(&r.ifr_addr) == v4(a->ifa_addr);
        mask = mask && ask(SIOCGIFNETMASK, a->ifa_name, &r) && v4(&r.ifr_netmask) == v4(a->ifa_netmask);
        if (a->ifa_flags & IFF_BROADCAST) {
            mask = mask && ask(SIOCGIFBRDADDR, a->ifa_name, &r) && v4(&r.ifr_broadaddr) == (v4(a->ifa_addr) | ~v4(a->ifa_netmask));
        }
        bool in = false;
        for (int k = 0; k < listed; k++) {
            in = in || (strcmp(list[k].ifr_name, a->ifa_name) == 0 && v4(&list[k].ifr_addr) == v4(a->ifa_addr));
        }
        conf = conf && in;
    }
    check("a name's number, and the number's name", index);
    check("its flags", flags);
    check("its address", addr && n4 > 0);
    check("its mask and broadcast address", mask);
    check("its MTU", mtu);
    check("what kind of hardware it is", hw);
    check("all with an IPv4 address in one call", conf && listed == n4);
    c = (struct ifconf){ .ifc_len = 0, .ifc_req = NULL };
    check("which also says how much room it needs", ioctl(s_fd, SIOCGIFCONF, &c) == 0 && c.ifc_len == n4 * (int)sizeof(struct ifreq));
    c = (struct ifconf){ .ifc_len = sizeof(struct ifreq) + 4, .ifc_req = list };
    check("and fills no more than there is", ioctl(s_fd, SIOCGIFCONF, &c) == 0 && c.ifc_len == (int)sizeof(struct ifreq));
}

/* One question about the interface `name`, or with none a list; the first message of the answer, and how long the answer is. */
static const struct nlmsghdr *question(int fd, int type, int flags, const char *name, ssize_t *got)
{
    static _Alignas(4) char buf[8192];
    struct {
        struct nlmsghdr  h;
        struct ifinfomsg m;
        struct rtattr    a;
        char             name[IF_NAMESIZE];
    } ask = { .h = { .nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg)), .nlmsg_type = type, .nlmsg_flags = NLM_F_REQUEST | flags, .nlmsg_seq = 77 } };
    if (name != NULL) {
        ask.a = (struct rtattr){ .rta_type = IFLA_IFNAME, .rta_len = RTA_LENGTH(strlen(name) + 1) };
        strcpy(ask.name, name);
        ask.h.nlmsg_len += RTA_ALIGN(ask.a.rta_len);
    }
    *got = (send(fd, &ask, ask.h.nlmsg_len, 0) == (ssize_t)ask.h.nlmsg_len) ? recv(fd, buf, sizeof(buf), 0) : -1;
    return (const struct nlmsghdr *)buf;
}

static void netlink(void)
{
    struct sockaddr_nl me = { .nl_family = AF_NETLINK }, from;
    socklen_t len = sizeof(me);
    ssize_t got;
    const int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    check("a netlink socket has its number", fd >= 0 && bind(fd, (struct sockaddr *)&me, sizeof(me)) == 0 &&
          getsockname(fd, (struct sockaddr *)&me, &len) == 0 && len == 12 && me.nl_family == AF_NETLINK && me.nl_pid != 0);
    const struct nlmsghdr *h = question(fd, RTM_GETLINK, 0, "lo", &got);
    const struct ifinfomsg *const m = NLMSG_DATA(h);
    check("an interface by name, in one message", got > 0 && h->nlmsg_type == RTM_NEWLINK && h->nlmsg_len == (unsigned)got && h->nlmsg_flags == 0 &&
          h->nlmsg_seq == 77 && h->nlmsg_pid == me.nl_pid && m->ifi_type == 772 && (unsigned)m->ifi_index == if_nametoindex("lo") && (m->ifi_flags & IFF_LOOPBACK));
    h = question(fd, RTM_GETLINK, 0, "nosuch0", &got);
    check("one that is not there", got > 0 && h->nlmsg_type == NLMSG_ERROR && ((struct nlmsgerr *)NLMSG_DATA(h))->error == -ENODEV);
    h = question(fd, RTM_GETLINK, 0, "l", &got);
    check("nor one that only starts so", got > 0 && h->nlmsg_type == NLMSG_ERROR);
    struct nlmsghdr past[2] = { { .nlmsg_len = 0x80000010u, .nlmsg_type = RTM_GETLINK, .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP } };
    const bool sent = send(fd, past, sizeof(past), 0) == sizeof(past);
    past[0].nlmsg_len = 8;
    check("a message longer or shorter than it can be is no message", sent && send(fd, past, sizeof(past), 0) == sizeof(past) &&
          FAILS(EAGAIN, recv(fd, past, sizeof(past), MSG_DONTWAIT)));
    h = question(fd, RTM_DELADDR, NLM_F_ACK, NULL, &got);
    check("a change is refused a user", got > 0 && h->nlmsg_type == NLMSG_ERROR && ((struct nlmsgerr *)NLMSG_DATA(h))->error == -EPERM &&
          ((struct nlmsgerr *)NLMSG_DATA(h))->msg.nlmsg_type == RTM_DELADDR);
    h = question(fd, RTM_GETLINK, NLM_F_DUMP, NULL, &got);
    check("a list's messages say there are more", got > 0 && h->nlmsg_type == RTM_NEWLINK && (h->nlmsg_flags & NLM_F_MULTI));
    while (recv(fd, &from, sizeof(from), MSG_DONTWAIT) > 0) {
    }
    check("and nothing waits after it", errno == EAGAIN);
    struct nlmsghdr one = { .nlmsg_len = sizeof(one), .nlmsg_type = NLMSG_NOOP, .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK };
    char ack[64];
    len = sizeof(from);
    check("the kernel is who answers", send(fd, &one, sizeof(one), 0) == sizeof(one) && recvfrom(fd, ack, sizeof(ack), 0, (struct sockaddr *)&from, &len) > 0 &&
          len == 12 && from.nl_family == AF_NETLINK && from.nl_pid == 0);
    check("a protocol there is not", FAILS(EPROTONOSUPPORT, socket(AF_NETLINK, SOCK_RAW, 31)));
    close(fd);
}

int cmd_ifs(void)
{
    struct ifaddrs *all = NULL;
    struct ifreq r;
    int lines = 0, listed = 0, names = 0;
    char want[96], at[40];

    check_start("ifs", NULL, NULL);
    s_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (s_fd < 0 || getifaddrs(&all) != 0) {
        printf("ifs: could not start: %s\n", strerror(errno));
        return 2;
    }
    requests(all);
    netlink();
    bool own = true;
    for (const struct ifaddrs *a = all; a != NULL; a = a->ifa_next) {
        const struct sockaddr_ll *const ll = (const struct sockaddr_ll *)a->ifa_addr;
        own = own && (ll == NULL || ll->sll_family != AF_PACKET || ((unsigned)ll->sll_ifindex == if_nametoindex(a->ifa_name) &&
               (ll->sll_halen == 6 || (ll->sll_hatype != 1 && ll->sll_hatype != 772)) && names++ >= 0));
    }
    check("getifaddrs() has each interface's own address", own && names > 0);
    names = 0;
    check("an interface that is not there", !ask(SIOCGIFFLAGS, "nosuch0", &r) && errno == ENODEV && if_nametoindex("nosuch0") == 0);
    check("a number that is not one", if_indextoname(9999, at) == NULL && errno == ENXIO);
    const int file = open("/proc/version", O_RDONLY);
    check("only a socket can be asked", FAILS(ENOTTY, ioctl(file, SIOCGIFFLAGS, &r)));
    close(file);

    struct if_nameindex *const ix = if_nameindex();
    bool devs = true;
    for (const struct if_nameindex *i = ix; i != NULL && i->if_name != NULL; i++, names++) {
        snprintf(want, sizeof(want), "%s:", i->if_name);
        devs = devs && i->if_index == if_nametoindex(i->if_name) && file_has("/proc/net/dev", want, &lines);
    }
    check("/proc/net/dev has a line for each", ix != NULL && names > 0 && devs && lines == names + 2);
    if_freenameindex(ix);
    freeifaddrs(all);
    check("/proc/net/route has its header", file_has("/proc/net/route", "Iface\tDestination\tGateway", &lines) && lines >= 1);
    check("/proc/net/arp too", file_has("/proc/net/arp", "IP address       HW type     Flags", &lines));

    struct sockaddr_in to, mine, dg;
    socklen_t len = sizeof(mine);
    const int ls = listening(SOCK_STREAM, &to), cl = socket(AF_INET, SOCK_STREAM, 0), us = listening(SOCK_DGRAM, &dg);
    snprintf(want, sizeof(want), ": %08X:%04X 00000000:0000 0A", to.sin_addr.s_addr, ntohs(to.sin_port));
    check("/proc/net/tcp shows one that listens", ls >= 0 && file_has("/proc/net/tcp", want, &lines));
    struct stat st;
    fstat(ls, &st);
    snprintf(want, sizeof(want), " %5u %8d %lu ", (unsigned)getuid(), 0, (unsigned long)st.st_ino);
    check("whose it is, and its number", file_has("/proc/net/tcp", want, &lines));
    connect(cl, (struct sockaddr *)&to, sizeof(to));
    const int ac = accept(ls, NULL, NULL);
    getsockname(cl, (struct sockaddr *)&mine, &len);
    snprintf(want, sizeof(want), ": %08X:%04X %08X:%04X 01", mine.sin_addr.s_addr, ntohs(mine.sin_port), to.sin_addr.s_addr, ntohs(to.sin_port));
    char back[96];
    snprintf(back, sizeof(back), ": %08X:%04X %08X:%04X 01", to.sin_addr.s_addr, ntohs(to.sin_port), mine.sin_addr.s_addr, ntohs(mine.sin_port));
    check("and both ends of a connection", ac >= 0 && file_has("/proc/net/tcp", want, &lines) && file_has("/proc/net/tcp", back, &lines));
    snprintf(want, sizeof(want), ": %08X:%04X 00000000:0000 07", dg.sin_addr.s_addr, ntohs(dg.sin_port));
    check("/proc/net/udp a bound one", us >= 0 && file_has("/proc/net/udp", want, &lines));
    close(ac), close(cl), close(ls), close(us);
    check("and it goes when it is closed", !file_has("/proc/net/udp", want, &lines));

    struct sockaddr_un un = { .sun_family = AF_UNIX };
    snprintf(un.sun_path + 1, sizeof(un.sun_path) - 1, "ifs-%ld", (long)getpid());
    const int u = socket(AF_UNIX, SOCK_STREAM, 0);
    listed = bind(u, (struct sockaddr *)&un, offsetof(struct sockaddr_un, sun_path) + 1 + strlen(un.sun_path + 1));
    listen(u, 1);
    snprintf(want, sizeof(want), "00010000 0001 01");
    snprintf(at, sizeof(at), " @%s", un.sun_path + 1);
    check("/proc/net/unix has a name without a file", listed == 0 && file_has("/proc/net/unix", want, &lines) && file_has("/proc/net/unix", at, &lines));
    close(u);
    close(s_fd);
    return check_end();
}

#ifdef IFS_MAIN
int main(void)
{
    return cmd_ifs();
}
#endif
