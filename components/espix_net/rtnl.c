/*
 * rtnetlink: the interfaces, their addresses, the routes and the neighbours, as Linux lists them to `ip` and to
 * getifaddrs(). Only what asks is answered; `ip` in the shell sets things here.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>

#include <linux/rtnetlink.h>

#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "lwip/etharp.h"

#include "espix_mem.h"
#include "espix_net.h"
#include "espix_net_priv.h"
#include "espix_proc.h"

#define LX_AF_INET6 10
#define LOWER_UP    0x10000

/* The answer being written. A message that does not fit is left out whole. */
typedef struct {
    uint8_t *out;
    size_t   cap, len;
    size_t   msg;               /* where the message under way starts */
    bool     over;              /* and it does not fit */
    const struct nlmsghdr *req;
    uint32_t port;
    uint8_t  family;            /* asked for, 0 for any */
    int      index;             /* asked for, 0 for all */
    const espix_ifinfo_t *ifs;
    size_t   n_ifs;
} reply_t;

static void add(reply_t *r, const void *p, size_t len)
{
    const size_t room = NLMSG_ALIGN(len);
    if (r->over || r->cap - r->len < room) {
        r->over = true;
        return;
    }
    memset(r->out + r->len, 0, room);
    memcpy(r->out + r->len, p, len);
    r->len += room;
}

static void msg_begin(reply_t *r, uint16_t type, const void *body, size_t len)
{
    const bool dump = (r->req->nlmsg_flags & NLM_F_DUMP) != 0;
    const struct nlmsghdr h = { .nlmsg_type = type, .nlmsg_flags = dump ? NLM_F_MULTI : 0,
                                .nlmsg_seq = r->req->nlmsg_seq, .nlmsg_pid = r->port };
    r->msg  = r->len;
    r->over = false;
    add(r, &h, sizeof(h));
    add(r, body, len);
}

static void attr(reply_t *r, uint16_t type, const void *p, size_t len)
{
    const struct rtattr a = { .rta_len = (uint16_t)RTA_LENGTH(len), .rta_type = type };
    add(r, &a, sizeof(a));
    add(r, p, len);
}

static void attr32(reply_t *r, uint16_t type, uint32_t v)
{
    attr(r, type, &v, sizeof(v));
}

static void msg_end(reply_t *r)
{
    if (r->over) {
        r->len = r->msg;
        return;
    }
    const uint32_t len = r->len - r->msg;
    memcpy(r->out + r->msg, &len, sizeof(len));
}

static void link_msg(reply_t *r, const espix_ifinfo_t *f)
{
    const bool lo = f->kind == ESPIX_IF_LO;
    const struct ifinfomsg m = { .ifi_type = lo ? 772 : f->has_mac ? 1 : 0xfffe, .ifi_index = f->index,
                                 .ifi_flags = espix_net_if_flags(f) | (f->up ? LOWER_UP : 0) };
    static const uint8_t all[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }, none[6];
    const uint8_t state = lo ? 0 : f->up ? 6 : 2;       /* IF_OPER_UNKNOWN, UP, DOWN */
    espix_net_count_t c;
    espix_net_count_of(f->name, &c);
    const struct rtnl_link_stats st = { .rx_packets = c.rx_packets, .tx_packets = c.tx_packets, .rx_bytes = c.rx_bytes,
                                        .tx_bytes = c.tx_bytes, .tx_dropped = c.tx_dropped };
    msg_begin(r, RTM_NEWLINK, &m, sizeof(m));
    attr(r, IFLA_IFNAME, f->name, strlen(f->name) + 1);
    attr32(r, IFLA_MTU, f->mtu);
    attr(r, IFLA_OPERSTATE, &state, sizeof(state));
    if (lo || f->has_mac) {
        attr(r, IFLA_ADDRESS, lo ? none : f->mac, 6);
        attr(r, IFLA_BROADCAST, lo ? none : all, 6);
    }
    attr(r, IFLA_STATS, &st, sizeof(st));
    msg_end(r);
}

static uint8_t prefix_of(uint32_t netmask)
{
    return (uint8_t)__builtin_popcount(netmask);
}

static void addr_msgs(reply_t *r, const espix_ifinfo_t *f)
{
    const bool lo = f->kind == ESPIX_IF_LO;
    if (f->has_addr && f->ip != 0 && r->family != LX_AF_INET6) {
        const struct ifaddrmsg m = { .ifa_family = AF_INET, .ifa_prefixlen = prefix_of(f->netmask), .ifa_flags = IFA_F_PERMANENT,
                                     .ifa_scope = lo ? RT_SCOPE_HOST : RT_SCOPE_UNIVERSE, .ifa_index = (uint32_t)f->index };
        msg_begin(r, RTM_NEWADDR, &m, sizeof(m));
        attr32(r, IFA_ADDRESS, f->ip);
        attr32(r, IFA_LOCAL, f->ip);
        if (!lo) {
            attr32(r, IFA_BROADCAST, f->ip | ~f->netmask);
        }
        attr(r, IFA_LABEL, f->name, strlen(f->name) + 1);
        msg_end(r);
    }
    for (int i = 0; i < f->n_ip6 && r->family != AF_INET; i++) {
        struct in6_addr a;
        if (inet_pton(AF_INET6, f->ip6[i], &a) != 1) {
            continue;
        }
        const bool local = a.s6_addr[0] == 0xfe && (a.s6_addr[1] & 0xc0) == 0x80;
        const struct ifaddrmsg m = { .ifa_family = LX_AF_INET6, .ifa_prefixlen = f->ip6_prefix[i],
                                     .ifa_flags = (f->ip6_flags[i] & ESPIX_IP6_TENTATIVE) ? IFA_F_TENTATIVE : IFA_F_PERMANENT,
                                     .ifa_scope = lo ? RT_SCOPE_HOST : local ? RT_SCOPE_LINK : RT_SCOPE_UNIVERSE,
                                     .ifa_index = (uint32_t)f->index };
        msg_begin(r, RTM_NEWADDR, &m, sizeof(m));
        attr(r, IFA_ADDRESS, &a, sizeof(a));
        msg_end(r);
    }
}

/* IPv4's: the way out, and the networks the interfaces are on. lwIP has no table beyond those. */
static void route_msgs(reply_t *r)
{
    struct rtmsg m = { .rtm_family = AF_INET, .rtm_table = RT_TABLE_MAIN, .rtm_protocol = RTPROT_KERNEL, .rtm_type = RTN_UNICAST };
    char     name[ESPIX_IF_NAME_MAX];
    uint32_t gw = 0;
    if (r->family == LX_AF_INET6) {
        return;
    }
    const bool out = espix_net_default_route(name, sizeof(name), &gw) && gw != 0;
    for (size_t i = 0; i < r->n_ifs && out; i++) {
        if (strcmp(r->ifs[i].name, name) == 0) {
            msg_begin(r, RTM_NEWROUTE, &m, sizeof(m));
            attr32(r, RTA_GATEWAY, gw);
            attr32(r, RTA_OIF, (uint32_t)r->ifs[i].index);
            msg_end(r);
        }
    }
    m.rtm_scope = RT_SCOPE_LINK;
    for (size_t i = 0; i < r->n_ifs; i++) {
        const espix_ifinfo_t *const f = &r->ifs[i];
        if (f->kind != ESPIX_IF_LO && f->up && f->has_addr && f->ip != 0) {
            m.rtm_dst_len = prefix_of(f->netmask);
            msg_begin(r, RTM_NEWROUTE, &m, sizeof(m));
            attr32(r, RTA_DST, f->ip & f->netmask);
            attr32(r, RTA_OIF, (uint32_t)f->index);
            attr32(r, RTA_PREFSRC, f->ip);
            msg_end(r);
        }
    }
}

/* lwIP's ARP table, on its own thread. */
static esp_err_t neigh_msgs(void *arg)
{
    reply_t *const r = arg;
    for (size_t i = 0; i < ARP_TABLE_SIZE && r->family != LX_AF_INET6; i++) {
        ip4_addr_t      *ip;
        struct netif    *netif;
        struct eth_addr *mac;
        if (etharp_get_entry(i, &ip, &netif, &mac)) {
            const struct ndmsg m = { .ndm_family = AF_INET, .ndm_ifindex = netif_get_index(netif), .ndm_state = NUD_REACHABLE,
                                     .ndm_type = RTN_UNICAST };
            msg_begin(r, RTM_NEWNEIGH, &m, sizeof(m));
            attr32(r, NDA_DST, ip->addr);
            attr(r, NDA_LLADDR, mac->addr, sizeof(mac->addr));
            msg_end(r);
        }
    }
    return ESP_OK;
}

/* The interface a question names, by index or IFLA_IFNAME; -errno. */
static int link_named(const reply_t *r)
{
    const struct ifinfomsg *const m = NLMSG_DATA(r->req);
    int len = (int)IFLA_PAYLOAD(r->req);
    if (len < 0) {
        return -EINVAL;
    }
    for (size_t i = 0; i < r->n_ifs; i++) {
        bool is = m->ifi_index > 0 && r->ifs[i].index == m->ifi_index;
        int  left = len;
        for (struct rtattr *a = IFLA_RTA(m); m->ifi_index <= 0 && RTA_OK(a, left); a = RTA_NEXT(a, left)) {
            const size_t n = strnlen(RTA_DATA(a), (size_t)RTA_PAYLOAD(a));
            is |= a->rta_type == IFLA_IFNAME && n == strlen(r->ifs[i].name) && memcmp(RTA_DATA(a), r->ifs[i].name, n) == 0;
        }
        if (is) {
            return r->ifs[i].index;
        }
    }
    return -ENODEV;
}

static int answer(reply_t *r, bool root)
{
    const uint16_t type = r->req->nlmsg_type;
    const bool dump = (r->req->nlmsg_flags & NLM_F_DUMP) != 0;
    if (type < NLMSG_MIN_TYPE) {
        return 0;
    }
    if (type % 4 != RTM_GETLINK % 4) {
        return root ? -EOPNOTSUPP : -EPERM;
    }
    if (!dump && type != RTM_GETLINK) {
        return -EOPNOTSUPP;
    }
    r->family = (r->req->nlmsg_len > (uint32_t)NLMSG_HDRLEN) ? *(const uint8_t *)NLMSG_DATA(r->req) : 0;
    r->index  = dump ? 0 : link_named(r);
    if (r->index < 0) {
        return r->index;
    }
    switch (type) {
    case RTM_GETLINK:
    case RTM_GETADDR:
        for (size_t i = 0; i < r->n_ifs; i++) {
            if (type == RTM_GETADDR) {
                addr_msgs(r, &r->ifs[i]);
            } else if (r->index == 0 || r->index == r->ifs[i].index) {
                link_msg(r, &r->ifs[i]);
            }
        }
        break;
    case RTM_GETROUTE:
        route_msgs(r);
        break;
    case RTM_GETNEIGH:
        (void)esp_netif_tcpip_exec(neigh_msgs, r);
        break;
    default:
        return -EOPNOTSUPP;
    }
    return 0;
}

static size_t rtnl(const void *req, size_t len, uint32_t port, bool root, void *out, size_t cap)
{
    reply_t r = { .out = out, .cap = cap, .port = port };
    espix_ifinfo_t *const ifs = espix_calloc(ESPIX_NET_IF_LIMIT, sizeof(*ifs));
    r.n_ifs = (ifs != NULL) ? espix_net_iflist(ifs, ESPIX_NET_IF_LIMIT) : 0;
    r.ifs   = ifs;
    int left = (int)len;
    for (const struct nlmsghdr *h = req; NLMSG_OK(h, left); h = NLMSG_NEXT(h, left)) {
        r.req = h;
        r.cap = cap - 64;
        const int err = (ifs == NULL) ? -ENOMEM : answer(&r, root);
        /* The end of a list, or what went wrong; either in the room kept for it. */
        r.cap = cap;
        const bool dump = (h->nlmsg_flags & NLM_F_DUMP) != 0;
        if (err != 0 || !dump) {
            if (err != 0 || (h->nlmsg_flags & NLM_F_ACK)) {
                const struct nlmsgerr e = { .error = err, .msg = *h };
                msg_begin(&r, NLMSG_ERROR, &e, sizeof(e));
                msg_end(&r);
            }
        } else {
            const int32_t zero = 0;
            msg_begin(&r, NLMSG_DONE, &zero, sizeof(zero));
            msg_end(&r);
        }
    }
    free(ifs);
    return r.len;
}

void espix_net_rtnl_register(void)
{
    espix_proc_set_rtnl(rtnl);
}
