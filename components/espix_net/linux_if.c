/*
 * The interfaces as Linux shows them to a program: the files of /proc/net, and the SIOCGIF ioctls.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>

#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "lwip/api.h"
#include "lwip/etharp.h"
#include "lwip/priv/sockets_priv.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/sockets.h"
#include "lwip/udp.h"

#include "espix_fs.h"
#include "espix_mem.h"
#include "espix_net.h"
#include "espix_net_priv.h"
#include "espix_proc.h"
#include "espix_syscall.h"

/* ------------------------------------------------------------------ */
/* What crossed an interface                                           */
/* ------------------------------------------------------------------ */

/* lwIP counts nothing in this build, so the calls between it and the drivers do: linked in place of IDF's. */
esp_err_t __real_esp_netif_receive(esp_netif_t *netif, void *buffer, size_t len, void *eb);
esp_err_t __real_esp_netif_transmit(esp_netif_t *netif, void *data, size_t len);
esp_err_t __real_esp_netif_transmit_wrap(esp_netif_t *netif, void *data, size_t len, void *pbuf);

esp_err_t __wrap_esp_netif_receive(esp_netif_t *netif, void *buffer, size_t len, void *eb)
{
    espix_net_count_t *const n = espix_net_counters(netif);
    if (n != NULL) {
        n->rx_bytes += len;
        n->rx_packets++;
    }
    return __real_esp_netif_receive(netif, buffer, len, eb);
}

static esp_err_t sent(esp_netif_t *netif, size_t len, esp_err_t err)
{
    espix_net_count_t *const n = espix_net_counters(netif);
    if (n != NULL && err == ESP_OK) {
        n->tx_bytes += len;
        n->tx_packets++;
    } else if (n != NULL) {
        n->tx_dropped++;
    }
    return err;
}

esp_err_t __wrap_esp_netif_transmit(esp_netif_t *netif, void *data, size_t len)
{
    return sent(netif, len, __real_esp_netif_transmit(netif, data, len));
}

esp_err_t __wrap_esp_netif_transmit_wrap(esp_netif_t *netif, void *data, size_t len, void *pbuf)
{
    return sent(netif, len, __real_esp_netif_transmit_wrap(netif, data, len, pbuf));
}

/* ------------------------------------------------------------------ */
/* The interfaces                                                      */
/* ------------------------------------------------------------------ */

uint32_t espix_net_if_flags(const espix_ifinfo_t *f)
{
    return (f->up ? IFF_UP | IFF_RUNNING : 0) |
           ((f->kind == ESPIX_IF_LO) ? IFF_LOOPBACK : (f->kind == ESPIX_IF_TUN) ? IFF_POINTOPOINT | IFF_NOARP
                                                                                : IFF_BROADCAST | IFF_MULTICAST);
}

/* Every interface, to be freed. */
static espix_ifinfo_t *interfaces(size_t *n)
{
    espix_ifinfo_t *const f = espix_calloc(ESPIX_NET_IF_LIMIT, sizeof(*f));
    *n = (f != NULL) ? espix_net_iflist(f, ESPIX_NET_IF_LIMIT) : 0;
    return f;
}

/* A file being written: what does not fit is left out. */
typedef struct {
    char  *buf;
    size_t cap, len;
    const espix_ifinfo_t *ifs;
    size_t n_ifs;
    bool   v6, udp;
} text_t;

static void __attribute__((format(printf, 2, 3))) put(text_t *t, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(t->buf + t->len, t->cap - t->len, fmt, ap);
    va_end(ap);
    if (n > 0 && t->len + (size_t)n < t->cap) {
        t->len += (size_t)n;
    } else {
        t->buf[t->len] = '\0';
    }
}

static void text_dev(text_t *t)
{
    put(t, "Inter-|   Receive                                                |  Transmit\n"
           " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");
    for (size_t i = 0; i < t->n_ifs; i++) {
        espix_net_count_t c;
        espix_net_count_of(t->ifs[i].name, &c);
        put(t, "%6s: %7lu %7lu    0    0    0     0          0         0 %8lu %7lu    0 %4lu    0     0       0          0\n",
            t->ifs[i].name, (unsigned long)c.rx_bytes, (unsigned long)c.rx_packets,
            (unsigned long)c.tx_bytes, (unsigned long)c.tx_packets, (unsigned long)c.tx_dropped);
    }
}

/* The networks the interfaces are on, and the way out: lwIP has no table beyond those. */
static void text_route(text_t *t)
{
    put(t, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
    char     name[ESPIX_IF_NAME_MAX];
    uint32_t gw = 0;
    if (espix_net_default_route(name, sizeof(name), &gw) && gw != 0) {
        put(t, "%s\t%08lX\t%08lX\t%04X\t0\t0\t0\t%08lX\t0\t0\t0\n", name, 0ul, (unsigned long)gw, 3, 0ul);
    }
    for (size_t i = 0; i < t->n_ifs; i++) {
        const espix_ifinfo_t *const f = &t->ifs[i];
        if (f->kind != ESPIX_IF_LO && f->up && f->has_addr) {
            put(t, "%s\t%08lX\t%08lX\t%04X\t0\t0\t0\t%08lX\t0\t0\t0\n", f->name, (unsigned long)(f->ip & f->netmask), 0ul, 1,
                (unsigned long)f->netmask);
        }
    }
}

static void text_if_inet6(text_t *t)
{
    for (size_t i = 0; i < t->n_ifs; i++) {
        const espix_ifinfo_t *const f = &t->ifs[i];
        for (int j = 0; j < f->n_ip6; j++) {
            struct in6_addr a;
            if (inet_pton(AF_INET6, f->ip6[j], &a) != 1) {
                continue;
            }
            for (int b = 0; b < 16; b++) {
                put(t, "%02x", a.s6_addr[b]);
            }
            const unsigned scope = (f->kind == ESPIX_IF_LO) ? 0x10 : (a.s6_addr[0] == 0xfe && (a.s6_addr[1] & 0xc0) == 0x80) ? 0x20 : 0;
            put(t, " %02x %02x %02x %02x %8s\n", (unsigned)f->index, f->ip6_prefix[j], scope,
                (f->ip6_flags[j] & ESPIX_IP6_TENTATIVE) ? 0x40u : 0x80u, f->name);
        }
    }
}

/* ------------------------------------------------------------------ */
/* lwIP's tables, on its own thread                                    */
/* ------------------------------------------------------------------ */

static esp_err_t text_arp(void *arg)
{
    text_t *const t = arg;
    put(t, "IP address       HW type     Flags       HW address            Mask     Device\n");
    for (size_t i = 0; i < ARP_TABLE_SIZE; i++) {
        ip4_addr_t      *ip;
        struct netif    *netif;
        struct eth_addr *mac;
        if (!etharp_get_entry(i, &ip, &netif, &mac)) {
            continue;
        }
        const char *name = "?";
        for (size_t k = 0; k < t->n_ifs; k++) {
            if (t->ifs[k].index == netif_get_index(netif)) {
                name = t->ifs[k].name;
            }
        }
        char at[ESPIX_IP4STR_MAX];
        put(t, "%-16s 0x1         0x2         %02x:%02x:%02x:%02x:%02x:%02x     *        %s\n",
            espix_net_ip4str(ip->addr, at, sizeof(at)), mac->addr[0], mac->addr[1], mac->addr[2],
            mac->addr[3], mac->addr[4], mac->addr[5], name);
    }
    return ESP_OK;
}

/* An address as Linux has it there: 32-bit words, each as this processor reads it. */
static void put_addr(text_t *t, const ip_addr_t *ip, uint16_t port)
{
    if (t->v6) {
        for (int i = 0; i < 4; i++) {
            put(t, "%08lX", IP_IS_V6_VAL(*ip) ? (unsigned long)ip_2_ip6(ip)->addr[i] : 0ul);
        }
        put(t, ":%04X ", port);
    } else {
        put(t, "%08lX:%04X ", (unsigned long)ip_2_ip4(ip)->addr, port);
    }
}

/* One bound to both families is IPv6's, as on Linux. */
static bool of_family(const text_t *t, const ip_addr_t *local)
{
    return t->v6 == !IP_IS_V4_VAL(*local);
}

/* The number of the program's socket that pcb is behind, and its user. */
static uint32_t socket_of(const void *pcb, uint16_t *uid)
{
    *uid = 0;
    for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; fd++) {
        const struct lwip_sock *const s = lwip_socket_dbg_get_socket(fd);
        const struct netconn *const conn = (s != NULL) ? s->conn : NULL;
        if (conn != NULL && conn->pcb.tcp == pcb) {
            return espix_proc_sock_no(fd, uid);
        }
    }
    return 0;
}

static void put_socket(text_t *t, int n, const void *pcb, const ip_addr_t *local, uint16_t lport, const ip_addr_t *remote,
                       uint16_t rport, unsigned state, uint32_t unsent)
{
    uint16_t uid;
    const uint32_t no = socket_of(pcb, &uid);
    put(t, "%4d: ", n);
    put_addr(t, local, lport);
    put_addr(t, (remote != NULL) ? remote : IP_ANY_TYPE, rport);
    put(t, "%02X %08lX:00000000 00:00000000 00000000 %5u        0 %lu 1 0000000000000000 0\n", state, (unsigned long)unsent, uid, (unsigned long)no);
}

static esp_err_t text_sockets(void *arg)
{
    /* Linux's numbers for enum tcp_state, CLOSED first. */
    static const uint8_t s_state[] = { 7, 10, 2, 3, 1, 4, 5, 8, 11, 9, 6 };
    text_t *const t = arg;
    int n = 0;

    put(t, "  sl  local_address %srem_address   %sst tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n",
        t->v6 ? "                        " : "", t->v6 ? "                         " : "");
    if (t->udp) {
        for (const struct udp_pcb *p = udp_pcbs; p != NULL; p = p->next) {
            if (of_family(t, &p->local_ip)) {
                put_socket(t, n++, p, &p->local_ip, p->local_port, &p->remote_ip, p->remote_port,
                           (p->flags & UDP_FLAGS_CONNECTED) ? 1 : 7, 0);
            }
        }
        return ESP_OK;
    }
    for (const struct tcp_pcb_listen *p = tcp_listen_pcbs.listen_pcbs; p != NULL; p = p->next) {
        if (of_family(t, &p->local_ip)) {
            put_socket(t, n++, p, &p->local_ip, p->local_port, NULL, 0, s_state[LISTEN], 0);
        }
    }
    const struct tcp_pcb *const lists[] = { tcp_active_pcbs, tcp_tw_pcbs };
    for (size_t i = 0; i < 2; i++) {
        for (const struct tcp_pcb *p = lists[i]; p != NULL; p = p->next) {
            if (of_family(t, &p->local_ip)) {
                put_socket(t, n++, p, &p->local_ip, p->local_port, &p->remote_ip, p->remote_port, s_state[p->state],
                           p->snd_lbb - p->lastack);
            }
        }
    }
    return ESP_OK;
}

static size_t proc_net(espix_proc_net_t which, char *buf, size_t cap)
{
    text_t t = { .buf = buf, .cap = cap };
    espix_ifinfo_t *const ifs = interfaces(&t.n_ifs);
    t.ifs  = ifs;
    buf[0] = '\0';
    switch (which) {
    case ESPIX_PROC_NET_ARP:      (void)esp_netif_tcpip_exec(text_arp, &t); break;
    case ESPIX_PROC_NET_DEV:      text_dev(&t); break;
    case ESPIX_PROC_NET_IF_INET6: text_if_inet6(&t); break;
    case ESPIX_PROC_NET_ROUTE:    text_route(&t); break;
    case ESPIX_PROC_NET_TCP:
    case ESPIX_PROC_NET_TCP6:
    case ESPIX_PROC_NET_UDP:
    case ESPIX_PROC_NET_UDP6:
        t.v6  = which == ESPIX_PROC_NET_TCP6 || which == ESPIX_PROC_NET_UDP6;
        t.udp = which == ESPIX_PROC_NET_UDP || which == ESPIX_PROC_NET_UDP6;
        (void)esp_netif_tcpip_exec(text_sockets, &t);
        break;
    default:
        break;
    }
    free(ifs);
    return t.len;
}

/* ------------------------------------------------------------------ */
/* ioctl()                                                             */
/* ------------------------------------------------------------------ */

static void ifreq_addr(struct espix_ifreq *r, uint32_t addr)
{
    const struct espix_sockaddr_in a = { .family = 2, .addr = addr };
    memcpy(r->data, &a, sizeof(a));
}

static int net_ifreq(uint32_t req, struct espix_ifreq *r)
{
    size_t n;
    espix_ifinfo_t *const ifs = interfaces(&n);
    const espix_ifinfo_t *f = NULL;
    int32_t v;

    memcpy(&v, r->data, sizeof(v));
    r->name[sizeof(r->name) - 1] = '\0';
    for (size_t i = 0; i < n && f == NULL; i++) {
        f = ((req == ESPIX_SIOCGIFNAME) ? ifs[i].index == v : strcmp(ifs[i].name, r->name) == 0) ? &ifs[i] : NULL;
    }
    int err = (ifs == NULL) ? -ENOMEM : (f == NULL) ? -ENODEV : 0;
    if (err == 0 && espix_ifreq_sets(req)) {
        err = espix_net_tun_set(f->name, req, r);
    } else if (err == 0) {
        memset(r->data, 0, sizeof(r->data));
        v = 0;
        switch (req) {
        case ESPIX_SIOCGIFNAME:   strlcpy(r->name, f->name, sizeof(r->name)); break;
        case ESPIX_SIOCGIFFLAGS:  v = (int16_t)espix_net_if_flags(f); break;
        case ESPIX_SIOCGIFINDEX:  v = f->index; break;
        case ESPIX_SIOCGIFMTU:    v = f->mtu; break;
        case ESPIX_SIOCGIFMETRIC:
        case ESPIX_SIOCGIFTXQLEN:
        case ESPIX_SIOCGIFMAP:    break;
        case ESPIX_SIOCGIFHWADDR: {
            const uint16_t type = (f->kind == ESPIX_IF_LO) ? 772 : f->has_mac ? 1 : 0xfffe;     /* ARPHRD_* */
            memcpy(r->data, &type, sizeof(type));
            memcpy(r->data + 2, f->mac, sizeof(f->mac));
            break;
        }
        case ESPIX_SIOCGIFADDR:
        case ESPIX_SIOCGIFDSTADDR:
        case ESPIX_SIOCGIFBRDADDR:
        case ESPIX_SIOCGIFNETMASK:
            err = f->has_addr ? 0 : -EADDRNOTAVAIL;
            ifreq_addr(r, (req == ESPIX_SIOCGIFNETMASK) ? f->netmask : (req != ESPIX_SIOCGIFBRDADDR) ? f->ip
                          : (f->kind == ESPIX_IF_LO) ? 0 : f->ip | ~f->netmask);
            break;
        default:
            err = -EOPNOTSUPP;
            break;
        }
        if (v != 0) {
            memcpy(r->data, &v, sizeof(v));
        }
    }
    free(ifs);
    return err;
}

void espix_net_linux_if_register(void)
{
    espix_fs_set_proc_net(proc_net);
    espix_proc_set_ifreq(net_ifreq);
}
