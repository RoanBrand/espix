/*
 * Network commands: ip, ifconfig, route, ping, wifi, hostname.
 *
 * `ip` and the net-tools pair (ifconfig/route) render the same espix_ifinfo_t
 * data, so the legacy views cannot drift from the modern ones.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "ping/ping_sock.h"

#include "espix_cmds_priv.h"
#include "espix_kernel.h"
#include "espix_net.h"
#include "espix_shell.h"
#include "sdkconfig.h"

/* Bridge ports: the bridge never has more members than this. */
#define BRIDGE_PORTS_MAX 6

/*
 * Every interface, from the heap: a full listing is ESPIX_NET_IF_LIMIT records
 * of several hundred bytes each, too much for a command's stack. NULL, having
 * said why, if it cannot be had.
 */
static espix_ifinfo_t *iflist_get(espix_session_t *s, size_t *n)
{
    espix_ifinfo_t *ifs = calloc(ESPIX_NET_IF_LIMIT, sizeof(*ifs));
    if (ifs == NULL) {
        espix_eprintf(s, "out of memory\n");
        *n = 0;
        return NULL;
    }
    *n = espix_net_iflist(ifs, ESPIX_NET_IF_LIMIT);
    return ifs;
}
#define SCAN_MAX   24

/* ------------------------------------------------------------------ */
/* Shared rendering                                                    */
/* ------------------------------------------------------------------ */

static const char *kind_flags(espix_if_kind_t kind)
{
    switch (kind) {
    case ESPIX_IF_LO:  return "LOOPBACK";
    case ESPIX_IF_ETH: return "BROADCAST,MULTICAST";
    case ESPIX_IF_TUN: return "POINTOPOINT,NOARP";
    case ESPIX_IF_THREAD: return "BROADCAST,MULTICAST";
    default:           return "BROADCAST,MULTICAST";
    }
}

static void mac_str(const uint8_t mac[6], char *buf, size_t len)
{
    snprintf(buf, len, "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/*
 * The negotiated Ethernet media, in the shape net-tools prints it. Only eth0
 * has such a thing; everything else gets no line rather than an empty one.
 * "none" is no carrier -- the PHY reports no speed until the link comes up.
 */
static bool media_str(const espix_ifinfo_t *i, char *buf, size_t len)
{
    if (i->kind != ESPIX_IF_ETH) {
        return false;
    }
    if (i->link_mbps == 0) {
        snprintf(buf, len, "Ethernet autoselect (none)");
        return true;
    }
    const char *base = (i->link_mbps == 1000) ? "1000baseT"
                     : (i->link_mbps == 100)  ? "100baseTX"
                     : (i->link_mbps == 10)   ? "10baseT"
                                              : "unknown";
    snprintf(buf, len, "Ethernet autoselect (%s <%s-duplex>)", base,
             i->link_full ? "full" : "half");
    return true;
}

static const char *ip6_scope(const char *addr)
{
    if (strncmp(addr, "fe80", 4) == 0) {
        return "link";
    }
    if (strcmp(addr, "::1") == 0) {
        return "host";
    }
    return "global";
}

static void print_ip_iface(espix_session_t *s, const espix_ifinfo_t *i,
                           bool with_addr, bool v4, bool v6)
{
    espix_printf(s, "%d: %s: <%s%s> mtu %u\n",
                 i->index, i->name,
                 i->up ? "UP," : "",
                 kind_flags(i->kind),
                 (unsigned)i->mtu);

    if (i->has_mac) {
        char mac[18];
        mac_str(i->mac, mac, sizeof(mac));
        espix_printf(s, "    link/ether %s\n", mac);
    } else if (i->kind != ESPIX_IF_LO) {
        espix_puts(s, "    link/none\n");
    }

    if (!with_addr) {
        return;
    }

    if (v4 && i->has_addr) {
        char ip[ESPIX_IP4STR_MAX];
        espix_printf(s, "    inet %s/%d\n",
                     espix_net_ip4str(i->ip, ip, sizeof(ip)),
                     espix_net_prefix_len(i->netmask));
    }
    if (v6) {
        for (uint8_t k = 0; k < i->n_ip6; k++) {
            espix_printf(s, "    inet6 %s/%u scope %s%s\n", i->ip6[k],
                         i->ip6_prefix[k], ip6_scope(i->ip6[k]),
                         (i->ip6_flags[k] & ESPIX_IP6_TENTATIVE) ? " tentative" : "");
        }
    }
}

/*
 * ip -br: one line per interface, the shape iproute2's brief mode prints --
 * state first, then addresses. Trailing spaces are avoided by leading each
 * address with a space rather than ending with one.
 */
static void print_ip_brief(espix_session_t *s, const espix_ifinfo_t *i,
                           bool with_addr, bool v4, bool v6)
{
    const bool any = !with_addr || (v4 && i->has_addr) || (v6 && i->n_ip6 > 0);
    espix_printf(s, any ? "%-10s %-5s" : "%-10s %s", i->name, i->up ? "UP" : "DOWN");

    if (!with_addr) {
        if (i->has_mac) {
            char mac[18];
            mac_str(i->mac, mac, sizeof(mac));
            espix_printf(s, " %s", mac);
        }
        espix_printf(s, " mtu %u", (unsigned)i->mtu);
        espix_puts(s, "\n");
        return;
    }

    if (v4 && i->has_addr) {
        char ip[ESPIX_IP4STR_MAX];
        espix_printf(s, " %s/%d", espix_net_ip4str(i->ip, ip, sizeof(ip)),
                     espix_net_prefix_len(i->netmask));
    }
    if (v6) {
        for (uint8_t k = 0; k < i->n_ip6; k++) {
            espix_printf(s, " %s/%u", i->ip6[k], i->ip6_prefix[k]);
        }
    }
    espix_puts(s, "\n");
}

/* ------------------------------------------------------------------ */
/* ip                                                                  */
/* ------------------------------------------------------------------ */

static int ip_show(espix_session_t *s, const char *dev, bool with_addr,
                   bool v4, bool v6, bool brief)
{
    size_t          n   = 0;
    espix_ifinfo_t *ifs = iflist_get(s, &n);
    if (ifs == NULL) {
        return 1;
    }

    for (size_t i = 0; i < n; i++) {
        if (dev != NULL && strcmp(dev, ifs[i].name) != 0) {
            continue;
        }
        if (brief) {
            print_ip_brief(s, &ifs[i], with_addr, v4, v6);
        } else {
            print_ip_iface(s, &ifs[i], with_addr, v4, v6);
        }
    }
    free(ifs);
    return 0;
}

/*
 * The on-link prefix an address belongs to: the address with every bit past the
 * prefix length cleared. Linux prints the network, not the host address, and the
 * two differ whenever the host part is not zero.
 */
static bool ip6_net_of(const char *addr, uint8_t prefix, char *out, size_t len)
{
    struct in6_addr a6;

    if (prefix > 128 || lwip_inet_pton(AF_INET6, addr, &a6) != 1) {
        return false;
    }
    for (int bit = prefix; bit < 128; bit++) {
        a6.s6_addr[bit / 8] &= (uint8_t)~(0x80 >> (bit % 8));
    }
    if (lwip_inet_ntop(AF_INET6, &a6, out, len) == NULL) {
        return false;
    }
    /* lwIP's text is upper case; Linux's is not, and so is not this. */
    for (char *c = out; *c != '\0'; c++) {
        if (*c >= 'A' && *c <= 'F') {
            *c = (char)(*c - 'A' + 'a');
        }
    }
    return true;
}

static void ip_route6(espix_session_t *s, const espix_ifinfo_t *ifs, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char    seen[4][ESPIX_IP6STR_MAX];
        uint8_t n_seen = 0;

        for (uint8_t k = 0; k < ifs[i].n_ip6; k++) {
            char net[ESPIX_IP6STR_MAX];

            if (!ip6_net_of(ifs[i].ip6[k], ifs[i].ip6_prefix[k], net,
                            sizeof(net))) {
                continue;
            }
            /* Addresses that share a prefix are one route, as Linux shows it. */
            bool dup = false;
            for (uint8_t d = 0; d < n_seen; d++) {
                if (strcmp(seen[d], net) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                continue;
            }
            if (n_seen < sizeof(seen) / sizeof(seen[0])) {
                strlcpy(seen[n_seen++], net, sizeof(seen[0]));
            }
            espix_printf(s, "%s/%u dev %s proto kernel scope link\n", net,
                         ifs[i].ip6_prefix[k], ifs[i].name);
        }
    }
}

static int ip_route(espix_session_t *s, bool v4, bool v6)
{
    size_t          n   = 0;
    espix_ifinfo_t *ifs = iflist_get(s, &n);
    if (ifs == NULL) {
        return 1;
    }

    if (v4) {
        char     dev[ESPIX_IF_NAME_MAX];
        uint32_t gw = 0;

        if (espix_net_default_route(dev, sizeof(dev), &gw)) {
            char g[ESPIX_IP4STR_MAX];
            espix_printf(s, "default via %s dev %s\n",
                         espix_net_ip4str(gw, g, sizeof(g)), dev);
        }

        /* On-link routes, which are implicit in each address/mask. */
        for (size_t i = 0; i < n; i++) {
            if (!ifs[i].has_addr || ifs[i].kind == ESPIX_IF_LO) {
                continue;
            }
            char net[ESPIX_IP4STR_MAX];
            espix_printf(s, "%s/%d dev %s scope link\n",
                         espix_net_ip4str(ifs[i].ip & ifs[i].netmask,
                                          net, sizeof(net)),
                         espix_net_prefix_len(ifs[i].netmask), ifs[i].name);
        }
    }

    if (v6) {
        ip_route6(s, ifs, n);
    }
    free(ifs);
    return 0;
}

/*
 * host: what a name resolves to, in both families. espix's own commands were
 * IPv4-only -- ping resolves a 32-bit address -- so this is the view that shows
 * an AAAA at all, and the one that shows what DNS64 hands a Thread client: a v4
 * name answered as an address in the border router's NAT64 prefix.
 */
static int cmd_host(espix_session_t *s, int argc, char **argv)
{
    if (argc < 2) {
        espix_eprintf(s, "usage: host <name>\n");
        return 1;
    }

    const struct addrinfo hints = {
        .ai_family   = AF_UNSPEC,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *res = NULL;
    if (getaddrinfo(argv[1], NULL, &hints, &res) != 0 || res == NULL) {
        espix_eprintf(s, "host: %s: not found\n", argv[1]);
        return 1;
    }

    int shown = 0;
    for (const struct addrinfo *a = res; a != NULL; a = a->ai_next) {
        char buf[46];               /* enough for the longest IPv6 text */

        if (a->ai_family == AF_INET) {
            const struct sockaddr_in *in = (const struct sockaddr_in *)a->ai_addr;
            espix_printf(s, "%s has address %s\n", argv[1],
                         lwip_inet_ntop(AF_INET, &in->sin_addr, buf, sizeof(buf)));
            shown++;
        } else if (a->ai_family == AF_INET6) {
            const struct sockaddr_in6 *in6 =
                (const struct sockaddr_in6 *)a->ai_addr;
            lwip_inet_ntop(AF_INET6, &in6->sin6_addr, buf, sizeof(buf));
            for (char *c = buf; *c != '\0'; c++) {     /* lwIP's is upper case */
                if (*c >= 'A' && *c <= 'F') {
                    *c = (char)(*c - 'A' + 'a');
                }
            }
            espix_printf(s, "%s has IPv6 address %s\n", argv[1], buf);
            shown++;
        }
    }
    freeaddrinfo(res);

    if (shown == 0) {
        espix_eprintf(s, "host: %s: no addresses\n", argv[1]);
        return 1;
    }
    return 0;
}

static int cmd_ip(espix_session_t *s, int argc, char **argv)
{
    int  fam   = 0;         /* 0: the object's default; 4 or 6: pinned */
    bool brief = false;
    int  i     = 1;

    /*
     * iproute2's flags come before the object: -4, -6, -br, -brief. Anything
     * else breaks the loop and is taken as the object.
     */
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-6") == 0) {
            fam = 6;
        } else if (strcmp(argv[i], "-4") == 0) {
            fam = 4;
        } else if (strcmp(argv[i], "-br") == 0 ||
                   strcmp(argv[i], "-brief") == 0) {
            brief = true;
        } else {
            break;
        }
    }

    const char *obj = (i < argc) ? argv[i++] : "addr";

    /*
     * Skip `show` and `dev`, which iproute2 accepts and mostly ignores:
     * `ip addr show wlan0`, `ip addr show dev wlan0` and `ip addr wlan0` are
     * all the same command there. Without this, `show` is read as the interface
     * name, matches nothing, and the output is silently empty -- which reads as
     * "that interface does not exist" rather than "that word was not
     * understood". Worth having because it is what fingers type: this suite's
     * own author wrote `ip addr show wlan0` in a test without thinking about it,
     * and spent a minute wondering why wlan0 had no address.
     */
    while (i < argc &&
           (strcmp(argv[i], "show") == 0 || strcmp(argv[i], "dev") == 0)) {
        i++;
    }

    const char *dev = (i < argc) ? argv[i] : NULL;

    /* addr and link show both families unless one is asked for. */
    const bool v4 = (fam != 6);
    const bool v6 = (fam != 4);

    /* Accept the usual abbreviations: ip a, ip l, ip r. */
    if (strncmp(obj, "a", 1) == 0) {
        return ip_show(s, dev, true, v4, v6, brief);
    }
    if (strncmp(obj, "l", 1) == 0) {
        return ip_show(s, dev, false, v4, v6, brief);
    }
    if (strncmp(obj, "r", 1) == 0) {
        /* route follows iproute2: IPv4 unless -6 is given. */
        return ip_route(s, fam != 6, fam == 6);
    }

    espix_eprintf(s, "usage: ip [-4|-6] [-br] {addr|link|route} [dev]\n");
    return 1;
}

/* ------------------------------------------------------------------ */
/* ifconfig / route — same data, net-tools format                       */
/* ------------------------------------------------------------------ */

static int cmd_ifconfig(espix_session_t *s, int argc, char **argv)
{
    const char *dev = (argc > 1) ? argv[1] : NULL;

    size_t          n   = 0;
    espix_ifinfo_t *ifs = iflist_get(s, &n);
    if (ifs == NULL) {
        return 1;
    }
    bool           shown = false;

    for (size_t i = 0; i < n; i++) {
        const espix_ifinfo_t *f = &ifs[i];
        if (dev != NULL && strcmp(dev, f->name) != 0) {
            continue;
        }
        shown = true;

        const char *encap = (f->kind == ESPIX_IF_LO)     ? "Local Loopback"
                          : (f->kind == ESPIX_IF_TUN)    ? "Tunnel"
                          : (f->kind == ESPIX_IF_THREAD) ? "Thread"
                                                         : "Ethernet";
        espix_printf(s, "%-9s Link encap:%s", f->name, encap);
        if (f->has_mac) {
            char mac[18];
            mac_str(f->mac, mac, sizeof(mac));
            espix_printf(s, "  HWaddr %s", mac);
        }
        espix_puts(s, "\n");

        if (f->has_addr) {
            char ip[ESPIX_IP4STR_MAX], nm[ESPIX_IP4STR_MAX];
            espix_printf(s, "          inet addr:%s  Mask:%s\n",
                         espix_net_ip4str(f->ip, ip, sizeof(ip)),
                         espix_net_ip4str(f->netmask, nm, sizeof(nm)));
        }
        for (uint8_t k = 0; k < f->n_ip6; k++) {
            const char *scope = (strncmp(f->ip6[k], "fe80", 4) == 0) ? "Link"
                              : (strcmp(f->ip6[k], "::1") == 0)     ? "Host"
                                                                    : "Global";
            espix_printf(s, "          inet6 addr: %s/%u  Scope:%s\n",
                         f->ip6[k], f->ip6_prefix[k], scope);
        }

        espix_printf(s, "          %s  MTU:%u\n",
                     f->up ? "UP RUNNING" : "DOWN", (unsigned)f->mtu);

        char media[48];
        if (media_str(f, media, sizeof(media))) {
            espix_printf(s, "          media: %s\n", media);
        }
        espix_puts(s, "\n");
    }

    if (dev != NULL && !shown) {
        espix_eprintf(s, "ifconfig: %s: no such interface\n", dev);
        free(ifs);
        return 1;
    }
    free(ifs);
    return 0;
}

static int cmd_route(espix_session_t *s, int argc, char **argv)
{
    (void)argc;
    (void)argv;

    espix_printf(s, "%-16s %-16s %-16s %-6s %s\n",
                 "Destination", "Gateway", "Genmask", "Flags", "Iface");

    char     dev[ESPIX_IF_NAME_MAX];
    uint32_t gw = 0;
    if (espix_net_default_route(dev, sizeof(dev), &gw)) {
        char g[ESPIX_IP4STR_MAX];
        espix_printf(s, "%-16s %-16s %-16s %-6s %s\n", "default",
                     espix_net_ip4str(gw, g, sizeof(g)), "0.0.0.0", "UG", dev);
    }

    size_t          n   = 0;
    espix_ifinfo_t *ifs = iflist_get(s, &n);
    if (ifs == NULL) {
        return 1;
    }
    for (size_t i = 0; i < n; i++) {
        if (!ifs[i].has_addr || ifs[i].kind == ESPIX_IF_LO) {
            continue;
        }
        char net[ESPIX_IP4STR_MAX], nm[ESPIX_IP4STR_MAX];
        espix_printf(s, "%-16s %-16s %-16s %-6s %s\n",
                     espix_net_ip4str(ifs[i].ip & ifs[i].netmask,
                                      net, sizeof(net)),
                     "0.0.0.0",
                     espix_net_ip4str(ifs[i].netmask, nm, sizeof(nm)),
                     "U", ifs[i].name);
    }
    free(ifs);
    return 0;
}

/* ------------------------------------------------------------------ */
/* ping                                                                */
/* ------------------------------------------------------------------ */

#define PING_DONE_BIT BIT0

/*
 * Shared by the command and esp_ping's thread, which calls on_ping_end once per
 * run, possibly after the command has returned and its session is gone. Whoever
 * finishes last frees it; a detached thread prints nothing.
 */
typedef struct {
    espix_session_t   *s;
    char               host[64];
    EventGroupHandle_t done;
    SemaphoreHandle_t  lock;
    bool               detached;
    uint32_t           replies;
} ping_ctx_t;

static void ping_ctx_free(ping_ctx_t *c)
{
    vEventGroupDelete(c->done);
    vSemaphoreDelete(c->lock);
    free(c);
}

/* Take the lock and say whether the command is still there to print to. */
static bool ping_attached(ping_ctx_t *c)
{
    xSemaphoreTake(c->lock, portMAX_DELAY);
    if (c->detached) {
        xSemaphoreGive(c->lock);
        return false;
    }
    return true;
}

static void ping_success(esp_ping_handle_t hdl, void *args)
{
    ping_ctx_t *c = args;
    if (!ping_attached(c)) {
        return;
    }
    uint32_t    elapsed = 0, seqno = 0, size = 0;
    uint8_t     ttl = 0;
    ip_addr_t   target;

    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TTL, &ttl, sizeof(ttl));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target, sizeof(target));
    esp_ping_get_profile(hdl, ESP_PING_PROF_SIZE, &size, sizeof(size));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed, sizeof(elapsed));

    /* lwIP spells IPv6 in upper case; Linux's ping does not. */
    char from[IPADDR_STRLEN_MAX];
    ipaddr_ntoa_r(&target, from, sizeof(from));
    for (char *p = from; *p != '\0'; p++) {
        if (*p >= 'A' && *p <= 'F') {
            *p = (char)(*p - 'A' + 'a');
        }
    }

    /* esp_ping reads the TTL from an IPv4 header only; it never learns an IPv6
     * reply's hop limit, so there is nothing true to print for one. */
    if (IP_IS_V6(&target)) {
        espix_printf(c->s, "%u bytes from %s: icmp_seq=%u time=%u ms\n",
                     (unsigned)size, from, (unsigned)seqno, (unsigned)elapsed);
    } else {
        espix_printf(c->s, "%u bytes from %s: icmp_seq=%u ttl=%u time=%u ms\n",
                     (unsigned)size, from,
                     (unsigned)seqno, (unsigned)ttl, (unsigned)elapsed);
    }
    xSemaphoreGive(c->lock);
}

static void ping_timeout(esp_ping_handle_t hdl, void *args)
{
    ping_ctx_t *c = args;
    uint32_t    seqno = 0;

    if (!ping_attached(c)) {
        return;
    }
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    espix_printf(c->s, "Request timeout for icmp_seq %u\n", (unsigned)seqno);
    xSemaphoreGive(c->lock);
}

static void ping_end(esp_ping_handle_t hdl, void *args)
{
    ping_ctx_t *c = args;
    uint32_t    tx = 0, rx = 0, total = 0;

    if (!ping_attached(c)) {
        ping_ctx_free(c);       /* the command has gone; this was the last use */
        return;
    }

    esp_ping_get_profile(hdl, ESP_PING_PROF_REQUEST, &tx, sizeof(tx));
    esp_ping_get_profile(hdl, ESP_PING_PROF_REPLY, &rx, sizeof(rx));
    esp_ping_get_profile(hdl, ESP_PING_PROF_DURATION, &total, sizeof(total));

    c->replies = rx;
    const unsigned loss = (tx > 0) ? (unsigned)(100 * (tx - rx) / tx) : 100;

    espix_printf(c->s, "\n--- %s ping statistics ---\n", c->host);
    espix_printf(c->s,
                 "%u packets transmitted, %u received, %u%% packet loss, "
                 "time %ums\n",
                 (unsigned)tx, (unsigned)rx, loss, (unsigned)total);

    xEventGroupSetBits(c->done, PING_DONE_BIT);
    xSemaphoreGive(c->lock);
}

/*
 * Where to ping, in either family. An IPv6 literal is recognised by its colon
 * and may carry a zone (fe80::1%eth0); a name is IPv4 unless -6 asks for its
 * AAAA, as iputils' ping does with -4/-6. The zone, or -I, binds the socket to
 * that interface, which is what a link-local destination needs.
 */
static bool ping_target(espix_session_t *s, const char *host, int fam,
                        ip_addr_t *out, char *ifname, size_t ifname_len)
{
    memset(out, 0, sizeof(*out));

#if CONFIG_LWIP_IPV6
    if (fam == 6 || (fam == 0 && strchr(host, ':') != NULL)) {
        char text[INET6_ADDRSTRLEN + ESPIX_IF_NAME_MAX];
        strlcpy(text, host, sizeof(text));
        char *zone = strchr(text, '%');
        if (zone != NULL) {
            *zone++ = '\0';
            strlcpy(ifname, zone, ifname_len);
        }

        struct in6_addr a6;
        if (inet_pton(AF_INET6, text, &a6) != 1) {
            const struct addrinfo hints = { .ai_family = AF_INET6 };
            struct addrinfo *res = NULL;
            if (getaddrinfo(text, NULL, &hints, &res) != 0 || res == NULL) {
                espix_eprintf(s, "ping: %s: Name or service not known\n", host);
                return false;
            }
            a6 = ((const struct sockaddr_in6 *)res->ai_addr)->sin6_addr;
            freeaddrinfo(res);
        }
        IP_SET_TYPE_VAL(*out, IPADDR_TYPE_V6);
        inet6_addr_to_ip6addr(ip_2_ip6(out), &a6);

        if (ip6_addr_islinklocal(ip_2_ip6(out)) && ifname[0] == '\0') {
            espix_eprintf(s, "ping: %s is link-local: say which interface, "
                             "%s%%eth0 or -I eth0\n", host, host);
            return false;
        }
        return true;
    }
#endif

    if (fam == 6) {
        espix_eprintf(s, "ping: IPv6 is not built in\n");
        return false;
    }
    uint32_t addr = 0;
    if (espix_net_resolve(host, &addr) != ESP_OK) {
        espix_eprintf(s, "ping: %s: Name or service not known\n", host);
        return false;
    }
    IP_SET_TYPE_VAL(*out, IPADDR_TYPE_V4);
    ip_2_ip4(out)->addr = addr;
    return true;
}

static int ping_run(espix_session_t *s, int argc, char **argv, int fam)
{
    const char *host  = NULL;
    uint32_t    count = 0;   /* until ^C, as on Linux */
    char        ifname[ESPIX_IF_NAME_MAX] = "";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            count = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "-I") == 0 && i + 1 < argc) {
            strlcpy(ifname, argv[++i], sizeof(ifname));
        } else if (strcmp(argv[i], "-4") == 0) {
            fam = 4;
        } else if (strcmp(argv[i], "-6") == 0) {
            fam = 6;
        } else {
            host = argv[i];
        }
    }

    if (host == NULL) {
        espix_eprintf(s, "usage: %s [-4|-6] [-c count] [-I iface] <host>\n", argv[0]);
        return 1;
    }

    ip_addr_t target;
    if (!ping_target(s, host, fam, &target, ifname, sizeof(ifname))) {
        return 1;
    }

    uint32_t ifindex = 0;
    if (ifname[0] != '\0') {
        espix_ifinfo_t info;
        if (espix_net_ifinfo(ifname, &info) != ESP_OK || info.index <= 0) {
            espix_eprintf(s, "ping: %s: no such interface\n", ifname);
            return 1;
        }
        ifindex = (uint32_t)info.index;
    }

    ping_ctx_t *const ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        return 1;
    }
    ctx->s    = s;
    ctx->done = xEventGroupCreate();
    ctx->lock = xSemaphoreCreateMutex();
    strlcpy(ctx->host, host, sizeof(ctx->host));
    if (ctx->done == NULL || ctx->lock == NULL) {
        if (ctx->done != NULL) {
            vEventGroupDelete(ctx->done);
        }
        if (ctx->lock != NULL) {
            vSemaphoreDelete(ctx->lock);
        }
        free(ctx);
        return 1;
    }

    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.count       = count;
    cfg.target_addr = target;
    cfg.interface   = ifindex;
    /* Its thread prints the replies, through whatever the process has as descriptor 1. */
    cfg.task_stack_size = 4096;

    const esp_ping_callbacks_t cbs = {
        .cb_args         = ctx,
        .on_ping_success = ping_success,
        .on_ping_timeout = ping_timeout,
        .on_ping_end     = ping_end,
    };

    char ipbuf[IPADDR_STRLEN_MAX];
    ipaddr_ntoa_r(&target, ipbuf, sizeof(ipbuf));
    for (char *p = ipbuf; *p != '\0'; p++) {
        if (*p >= 'A' && *p <= 'F') {
            *p = (char)(*p - 'A' + 'a');
        }
    }
    espix_printf(s, "PING %s (%s): %u data bytes\n", host, ipbuf,
                 (unsigned)cfg.data_size);

    esp_ping_handle_t hdl = NULL;
    if (esp_ping_new_session(&cfg, &cbs, &hdl) != ESP_OK) {
        espix_eprintf(s, "ping: cannot create session\n");
        ping_ctx_free(ctx);
        return 1;
    }

    esp_ping_start(hdl);

    /* Until on_ping_end, which a stop runs too, so ^C still prints the
     * statistics. A bounded run has a margin over its worst case, so a wedged
     * session cannot hold the shell forever. */
    const TickType_t limit = (count == 0) ? portMAX_DELAY
        : pdMS_TO_TICKS((cfg.interval_ms + cfg.timeout_ms) * (count + 2));
    const TickType_t start = xTaskGetTickCount();

    while ((xEventGroupGetBits(ctx->done) & PING_DONE_BIT) == 0) {
        if (espix_shell_stopping(s) ||
            (limit != portMAX_DELAY && xTaskGetTickCount() - start >= limit)) {
            /* A stop lands after the current receive and the interval's wait. */
            esp_ping_stop(hdl);
            xEventGroupWaitBits(ctx->done, PING_DONE_BIT, pdFALSE, pdTRUE,
                                pdMS_TO_TICKS(cfg.timeout_ms + cfg.interval_ms + 500));
            break;
        }
        xEventGroupWaitBits(ctx->done, PING_DONE_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(50));
    }

    esp_ping_stop(hdl);
    esp_ping_delete_session(hdl);

    xSemaphoreTake(ctx->lock, portMAX_DELAY);
    const bool ended = (xEventGroupGetBits(ctx->done) & PING_DONE_BIT) != 0;
    const bool heard = ctx->replies > 0;
    ctx->detached = !ended;
    xSemaphoreGive(ctx->lock);
    if (ended) {
        ping_ctx_free(ctx);
    }
    return (ended && heard) ? 0 : 1;
}

static int cmd_ping(espix_session_t *s, int argc, char **argv)
{
    return ping_run(s, argc, argv, 0);
}

/* ping6 is ping -6, as iputils has made it. */
static int cmd_ping6(espix_session_t *s, int argc, char **argv)
{
    return ping_run(s, argc, argv, 6);
}

/* ------------------------------------------------------------------ */
/* wifi                                                                */
/* ------------------------------------------------------------------ */

static const char *wifi_state_str(espix_wifi_state_t st)
{
    switch (st) {
    case ESPIX_WIFI_OFF:        return "off";
    case ESPIX_WIFI_IDLE:       return "idle";
    case ESPIX_WIFI_CONNECTING: return "connecting";
    case ESPIX_WIFI_CONNECTED:  return "connected";
    default:                    return "?";
    }
}

static int wifi_scan(espix_session_t *s)
{
    espix_ap_t *aps = calloc(SCAN_MAX, sizeof(espix_ap_t));
    if (aps == NULL) {
        return 1;
    }

    size_t found = 0;
    espix_printf(s, "scanning...\n");

    const esp_err_t err = espix_net_wifi_scan(aps, SCAN_MAX, &found);
    if (err != ESP_OK) {
        espix_eprintf(s, "wifi: scan failed: %s\n", esp_err_to_name(err));
        free(aps);
        return 1;
    }

    espix_printf(s, "%-32s %4s %3s %s\n", "SSID", "RSSI", "CH", "SECURITY");
    for (size_t i = 0; i < found; i++) {
        espix_printf(s, "%-32s %4d %3u %s\n",
                     aps[i].ssid[0] ? aps[i].ssid : "(hidden)",
                     aps[i].rssi, aps[i].channel,
                     aps[i].secure ? "secured" : "open");
    }

    free(aps);
    return 0;
}

/* NULL when the driver is not up; the state line already says so. */
static const char *wifi_ps_name(espix_wifi_ps_t ps)
{
    switch (ps) {
    case ESPIX_WIFI_PS_NONE:      return "off (radio stays on)";
    case ESPIX_WIFI_PS_MIN_MODEM: return "modem sleep (wakes for the AP's beacon)";
    case ESPIX_WIFI_PS_MAX_MODEM: return "modem sleep, long listen interval";
    default:                      return NULL;
    }
}

static int wifi_status(espix_session_t *s)
{
    espix_wifi_status_t st;
    if (espix_net_wifi_status(&st) != ESP_OK) {
        return 1;
    }

    espix_printf(s, "state:  %s%s\n", wifi_state_str(st.state),
                 st.gave_up ? " (gave up)" : "");
    if (st.ssid[0] != '\0') {
        espix_printf(s, "ssid:   %s\n", st.ssid);
    }
    if (st.state == ESPIX_WIFI_CONNECTED) {
        espix_printf(s, "signal: %d dBm\nchannel: %u\n", st.rssi, st.channel);
    }
    /*
     * Whether the radio sleeps, in words.
     *
     * Not decoration: on the default MIN_MODEM the station wakes once per DTIM
     * to hear the AP's beacon, so every exchange can wait on the next one --
     * and espix never calls esp_wifi_set_ps(), so nothing in this source says
     * which mode is in force. Working that out otherwise means reading IDF's
     * defaults and doing arithmetic on beacon intervals, which is a poor way to
     * answer "why is my board blinking".
     *
     * No beacon interval is printed alongside, deliberately. A station cannot
     * read the AP's schedule through the public API -- wifi_ap_record_t has no
     * such field, and beacon_interval exists only in wifi_ap_config_t, for a
     * soft-AP. Printing 100 TU because it is the usual default would be a
     * number that looks measured and is not.
     */
    const char *ps = wifi_ps_name(st.ps);
    if (ps != NULL) {
        espix_printf(s, "power:  %s\n", ps);
    }

    if (st.retries > 0) {
        espix_printf(s, "retries: %u (last reason %d)\n",
                     st.retries, st.last_reason);
    }
    if (st.retry_delay_ms > 0) {
        espix_printf(s, "next try: in up to %u s\n", st.retry_delay_ms / 1000);
    }
    if (st.gave_up) {
        espix_printf(s, "         credentials rejected; fix /etc/wifi.conf "
                        "and run 'wifi connect'\n");
    }

    espix_ifinfo_t info;
    if (espix_net_ifinfo("wlan0", &info) == ESP_OK && info.has_addr) {
        char ip[ESPIX_IP4STR_MAX];
        espix_printf(s, "address: %s/%d\n",
                     espix_net_ip4str(info.ip, ip, sizeof(ip)),
                     espix_net_prefix_len(info.netmask));
    }

    uint32_t dns[2];
    const size_t n = espix_net_dns(dns, 2);
    for (size_t i = 0; i < n; i++) {
        char d[ESPIX_IP4STR_MAX];
        espix_printf(s, "dns:     %s\n", espix_net_ip4str(dns[i], d, sizeof(d)));
    }
    return 0;
}

/*
 * The AP half of `wifi`: a separate interface (wlan1) because it can run
 * beside the station, not instead of it.
 */
static int wifi_ap(espix_session_t *s, int argc, char **argv)
{
    const char *action = (argc > 0) ? argv[0] : "status";

    if (strcmp(action, "start") == 0) {
        const char *ssid = (argc > 1) ? argv[1] : NULL;
        const char *psk  = (argc > 2) ? argv[2] : NULL;
        const uint8_t channel = (argc > 3) ? (uint8_t)atoi(argv[3]) : 0;

        const esp_err_t err = espix_net_wifi_ap_start(ssid, psk, channel);
        if (err == ESP_ERR_NOT_FOUND) {
            espix_eprintf(s, "wifi ap: no SSID given and none in /etc/wifi.conf\n");
            espix_eprintf(s, "         usage: wifi ap start <ssid> [psk] [channel]\n");
            return 1;
        }
        if (err != ESP_OK) {
            espix_eprintf(s, "wifi ap: %s\n", esp_err_to_name(err));
            return 1;
        }
        espix_printf(s, "wlan1: AP '%s' starting; see 'wifi ap status'\n",
                     (ssid != NULL) ? ssid : "(from /etc/wifi.conf)");
        if (ssid != NULL && s->uid != 0) {
            espix_printf(s, "note: not saved; run as root to keep it across reboots\n");
        }
        return 0;
    }

    if (strcmp(action, "stop") == 0) {
        const esp_err_t err = espix_net_wifi_ap_stop();
        if (err == ESP_ERR_INVALID_STATE) {
            espix_printf(s, "wlan1: AP is not running\n");
            return 0;
        }
        if (err != ESP_OK) {
            espix_eprintf(s, "wifi ap: %s\n", esp_err_to_name(err));
            return 1;
        }
        return 0;
    }

    if (strcmp(action, "status") == 0) {
        espix_wifi_ap_status_t st;
        espix_net_wifi_ap_status(&st);
        if (!st.started) {
            espix_printf(s, "wlan1: AP not running\n");
            return 0;
        }
        char ip[ESPIX_IP4STR_MAX];
        espix_printf(s, "wlan1: AP '%s' on channel %u%s\n", st.ssid,
                     (unsigned)st.channel, st.napt ? ", nat on" : "");
        if (st.ip != 0) {
            espix_printf(s, "ip:      %s/%d\n",
                         espix_net_ip4str(st.ip, ip, sizeof(ip)),
                         espix_net_prefix_len(st.netmask));
        }
        espix_printf(s, "clients: %u\n", st.clients);
        return 0;
    }

    espix_eprintf(s, "usage: wifi ap {start [ssid] [psk] [channel]|stop|status}\n");
    return 1;
}

static int cmd_wifi(espix_session_t *s, int argc, char **argv)
{
    const char *sub = (argc > 1) ? argv[1] : "status";

    if (strcmp(sub, "ap") == 0) {
        return wifi_ap(s, (argc > 2) ? argc - 2 : 0, (argc > 2) ? argv + 2 : NULL);
    }
    if (strcmp(sub, "scan") == 0) {
        return wifi_scan(s);
    }
    if (strcmp(sub, "status") == 0) {
        return wifi_status(s);
    }
    if (strcmp(sub, "disconnect") == 0) {
        return espix_net_wifi_disconnect() == ESP_OK ? 0 : 1;
    }
    /*
     * The radio's sleep behaviour, which is the difference between a board that
     * answers in 4ms and one that answers in 60 -- see espix_wifi_set_ps().
     */
    if (strcmp(sub, "ps") == 0) {
        if (argc <= 2 || strcmp(argv[2], "status") == 0) {
            espix_wifi_status_t st;
            if (espix_net_wifi_status(&st) != ESP_OK) {
                espix_eprintf(s, "wifi ps: the driver is not up\n");
                return 1;
            }
            const char *name = wifi_ps_name(st.ps);
            espix_printf(s, "wifi ps: %s\n", name != NULL ? name : "unknown");
            return 0;
        }

        espix_wifi_ps_t mode;
        if (strcmp(argv[2], "off") == 0 || strcmp(argv[2], "none") == 0) {
            mode = ESPIX_WIFI_PS_NONE;
        } else if (strcmp(argv[2], "min") == 0) {
            mode = ESPIX_WIFI_PS_MIN_MODEM;
        } else if (strcmp(argv[2], "max") == 0) {
            mode = ESPIX_WIFI_PS_MAX_MODEM;
        } else {
            espix_eprintf(s, "usage: wifi ps {status|off|min|max}\n");
            return 1;
        }

        const esp_err_t err = espix_wifi_set_ps(mode);
        if (err != ESP_OK) {
            espix_eprintf(s, "wifi ps: %s\n", esp_err_to_name(err));
            return 1;
        }
        espix_printf(s, "wifi ps: %s\n", argv[2]);
        return 0;
    }
    if (strcmp(sub, "connect") == 0) {
        const char *ssid = (argc > 2) ? argv[2] : NULL;
        const char *psk  = (argc > 3) ? argv[3] : "";

        const esp_err_t err = espix_net_wifi_connect(ssid, ssid ? psk : NULL);
        if (err == ESP_ERR_NOT_FOUND) {
            espix_eprintf(s, "wifi: no ssid given and none in /etc/wifi.conf\n");
            return 1;
        }
        if (err != ESP_OK) {
            espix_eprintf(s, "wifi: %s\n", esp_err_to_name(err));
            return 1;
        }
        espix_printf(s, "connecting; watch 'wifi status' or dmesg\n");
        return 0;
    }

    espix_eprintf(s, "usage: wifi {scan|connect [ssid] [psk]|disconnect|status"
                     "|ps [off|min|max]}\n");
    return 1;
}

/* ------------------------------------------------------------------ */
/* hostname                                                            */
/* ------------------------------------------------------------------ */

static int cmd_hostname(espix_session_t *s, int argc, char **argv)
{
    if (argc < 2) {
        espix_printf(s, "%s\n", espix_net_hostname());
        return 0;
    }

    if (espix_net_set_hostname(argv[1], true) != ESP_OK) {
        espix_eprintf(s, "hostname: cannot set\n");
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* usb                                                                 */
/* ------------------------------------------------------------------ */

#if CONFIG_ESPIX_USB_NCM_ENABLED

/*
 * usb0's configuration, beside `wifi` and for the same reason: espix has no
 * text editor, so a setting that lives in a file needs a command to write it.
 */
static int usb_status(espix_session_t *s)
{
    espix_usb_status_t st;
    espix_net_usb_status(&st);

    if (!st.built) {
        espix_eprintf(s, "usb-ncm was not built into this image "
                        "(CONFIG_ESPIX_USB_NCM_ENABLED)\n");
        return 1;
    }

    espix_printf(s, "mode:   %s\n",
                 (st.mode == ESPIX_USB_MODE_SERVER)
                     ? "server (espix hands the computer an address)"
                     : "client (espix asks the computer's network)");

    if (!st.started) {
        espix_printf(s, "state:  not started\n");
        return 0;
    }

    /*
     * "link" rather than "state", because it is the USB link being reported and
     * not the interface: usb0 exists either way, and what changes is whether a
     * computer is on the other end of the cable.
     */
    espix_printf(s, "link:   %s\n",
                 st.attached ? "attached" : "no host (unplugged)");

    if (st.has_addr) {
        char ip[ESPIX_IP4STR_MAX];
        espix_printf(s, "addr:   %s/%d\n",
                     espix_net_ip4str(st.ip, ip, sizeof(ip)),
                     espix_net_prefix_len(st.netmask));
        if (st.mode == ESPIX_USB_MODE_SERVER) {
            espix_printf(s, "        ssh %s from the computer\n",
                         espix_net_ip4str(st.ip, ip, sizeof(ip)));
        }
    } else if (st.attached) {
        espix_printf(s, "addr:   none yet\n");
    }

    return 0;
}

static int cmd_usb(espix_session_t *s, int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        return usb_status(s);
    }

    if (strcmp(argv[1], "mode") == 0) {
        if (argc < 3) {
            espix_eprintf(s, "usage: usb mode {server|client}\n");
            return 1;
        }

        espix_usb_mode_t mode;
        if (strcmp(argv[2], "server") == 0) {
            mode = ESPIX_USB_MODE_SERVER;
        } else if (strcmp(argv[2], "client") == 0) {
            mode = ESPIX_USB_MODE_CLIENT;
        } else {
            espix_eprintf(s, "usb: %s: want 'server' or 'client'\n", argv[2]);
            return 1;
        }

        const esp_err_t err = espix_net_conf_write_usb(mode);
        if (err == ESP_ERR_NOT_SUPPORTED) {
            espix_eprintf(s, "usb-ncm was not built into this image\n");
            return 1;
        }
        if (err != ESP_OK) {
            espix_eprintf(s, "usb: %s\n", esp_err_to_name(err));
            return 1;
        }

        /*
         * Said plainly rather than left to be discovered. Server and client are
         * different netif flags, fixed when the interface is created, so this
         * cannot take effect until the interface is built again.
         */
        espix_printf(s, "written to /etc/usb.conf; takes effect after reboot\n");
        return 0;
    }

    espix_eprintf(s, "usage: usb {status|mode {server|client}}\n");
    return 1;
}

#endif /* CONFIG_ESPIX_USB_NCM_ENABLED */

/* ------------------------------------------------------------------ */

/*
 * NAPT enable/disable, and the status view. Linux reaches this through
 * nftables/iptables; espix has no firewall, so this is the one knob and it is
 * deliberately per-interface and explicit (`nat on wlan1`).
 */
static int cmd_nat(espix_session_t *s, int argc, char **argv)
{
    if (argc >= 3 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        const bool on = strcmp(argv[1], "on") == 0;
        const esp_err_t err = espix_net_napt(argv[2], on);
        if (err == ESP_ERR_NOT_SUPPORTED) {
            espix_eprintf(s, "nat: this image is not a router (CONFIG_ESPIX_NET_ROUTER)\n");
            return 1;
        }
        if (err == ESP_ERR_NOT_FOUND) {
            espix_eprintf(s, "nat: no such interface: %s\n", argv[2]);
            return 1;
        }
        if (err != ESP_OK) {
            espix_eprintf(s, "nat: %s: %s\n", argv[2], esp_err_to_name(err));
            return 1;
        }
        espix_printf(s, "%s: nat %s\n", argv[2], on ? "on" : "off");
        return 0;
    }

    if (argc >= 2 && strcmp(argv[1], "status") != 0 && strcmp(argv[1], "show") != 0) {
        espix_eprintf(s, "usage: nat [status] | nat {on|off} <dev>\n");
        return 1;
    }

    size_t          n   = 0;
    espix_ifinfo_t *ifs = iflist_get(s, &n);
    if (ifs == NULL) {
        return 1;
    }
    for (size_t i = 0; i < n; i++) {
        if (ifs[i].kind == ESPIX_IF_LO) {
            continue;
        }
        espix_printf(s, "%-8s nat %s\n", ifs[i].name, ifs[i].napt ? "on" : "off");
    }
    free(ifs);
    return 0;
}

/* ------------------------------------------------------------------ */

/*
 * The bridge is setup, not a hot-plug: membership is fixed when the port
 * netifs are created, so these edit /etc/bridge.conf and say so.
 */
static int cmd_bridge(espix_session_t *s, int argc, char **argv)
{
#if !CONFIG_ESPIX_NET_BRIDGE
    (void)argc;
    (void)argv;
    espix_eprintf(s, "bridge: this image has no L2 bridge (CONFIG_ESPIX_NET_BRIDGE)\n");
    return 1;
#endif
    const char *sub = (argc > 1) ? argv[1] : "show";

    if (strcmp(sub, "add") == 0 || strcmp(sub, "del") == 0) {
        if (argc < 3) {
            espix_eprintf(s, "usage: bridge {add|del} <port>\n");
            return 1;
        }
        const char *port = argv[2];
        if (strcmp(port, "wlan0") == 0) {
            espix_eprintf(s, "bridge: wlan0 is the station; 802.11 frames carry three\n");
            espix_eprintf(s, "        addresses, and a bridge needs the fourth -- it cannot\n");
            espix_eprintf(s, "        be a port. A station uplink uses the L2 forwarder.\n");
            return 1;
        }
        const esp_err_t err = (sub[0] == 'a')
                                  ? espix_net_bridge_conf_add(port)
                                  : espix_net_bridge_conf_del(port);
        if (err != ESP_OK) {
            espix_eprintf(s, "bridge: %s\n", esp_err_to_name(err));
            return 1;
        }
        espix_printf(s, "bridge: %s %s; takes effect after reboot\n", sub, port);
        return 0;
    }

    if (strcmp(sub, "addr") == 0) {
        if (argc < 3 ||
            (strcmp(argv[2], "client") != 0 && strcmp(argv[2], "server") != 0)) {
            espix_eprintf(s, "usage: bridge addr {client|server}\n");
            return 1;
        }
        const bool server = strcmp(argv[2], "server") == 0;
        if (espix_net_bridge_conf_addr(server) != ESP_OK) {
            espix_eprintf(s, "bridge: cannot write /etc/bridge.conf\n");
            return 1;
        }
        espix_printf(s, "bridge: address %s; takes effect after reboot\n", argv[2]);
        return 0;
    }

    if (strcmp(sub, "show") != 0) {
        espix_eprintf(s, "usage: bridge {show|add|del <port>|addr {client|server}}\n");
        return 1;
    }

    if (!espix_net_bridge_active()) {
        espix_printf(s, "br0: not up (no ports in /etc/bridge.conf)\n");
        return 0;
    }

    espix_printf(s, "br0: address %s\n",
                 espix_net_bridge_server() ? "server" : "client");

    espix_ifinfo_t br;
    if (espix_net_ifinfo("br0", &br) == ESP_OK && br.has_addr) {
        char ip[ESPIX_IP4STR_MAX];
        espix_printf(s, "ip:      %s/%d\n",
                     espix_net_ip4str(br.ip, ip, sizeof(ip)),
                     espix_net_prefix_len(br.netmask));
    }

    char ports[BRIDGE_PORTS_MAX][ESPIX_IF_NAME_MAX];
    const size_t n = espix_net_bridge_portlist(ports, BRIDGE_PORTS_MAX);
    espix_printf(s, "ports:  ");
    for (size_t i = 0; i < n; i++) {
        espix_printf(s, " %s", ports[i]);
    }
    espix_printf(s, "\n");
    return 0;
}

/* Implemented in cmd_fetch.c: the HTTP(S) client lives there so this file
 * keeps to sockets and interfaces. */
extern int cmd_fetch(espix_session_t *s, int argc, char **argv);

static espix_cmd_t s_net_cmds[] = {
    { .name = "ip",       .fn = cmd_ip,
      .help = "show addresses, links and routes",
      .usage = "ip [-4|-6] [-br] {addr|link|route} [dev]" },
    { .name = "ifconfig", .fn = cmd_ifconfig,
      .help = "show interfaces (net-tools style)",
      .usage = "ifconfig [dev]" },
    { .name = "route",    .fn = cmd_route,
      .help = "show the routing table (net-tools style)",
      .usage = "route" },
    { .name = "ping",     .fn = cmd_ping,
      .help = "send ICMP echo requests, IPv4 or IPv6",
      .usage = "ping [-4|-6] [-c count] [-I iface] <host>[%iface]" },
    { .name = "ping6",    .fn = cmd_ping6,
      .help = "ping -6",
      .usage = "ping6 [-c count] [-I iface] <host>[%iface]" },
    { .name = "nat",      .fn = cmd_nat,
      .help = "masquerade an interface behind the default route",
      .usage = "nat [status] | nat {on|off} <dev>" },
    { .name = "bridge",   .fn = cmd_bridge,
      .help = "show or configure the L2 bridge (br0)",
      .usage = "bridge {show|add|del <port>|addr {client|server}}" },
    { .name = "wifi",     .fn = cmd_wifi,
      .help = "scan, connect and inspect the WiFi station",
      .usage = "wifi {scan|connect|disconnect|status|ap ...}" },
#if CONFIG_ESPIX_USB_NCM_ENABLED
    { .name = "usb",      .fn = cmd_usb,
      .help = "configure and inspect the USB-NCM link",
      .usage = "usb {status|mode {server|client}}" },
#endif
    { .name = "host",     .fn = cmd_host,
      .help = "resolve a name, in both address families",
      .usage = "host <name>" },
    { .name = "hostname", .fn = cmd_hostname,
      .help = "show or set the hostname",
      .usage = "hostname [name]" },
    { .name = "fetch",    .fn = cmd_fetch,
      .help = "download a file over HTTP(S)",
      .usage = "fetch <url> <path>" },
};

void espix_cmds_register_net(void)
{
    espix_cmds_register_table(s_net_cmds,
                             sizeof(s_net_cmds) / sizeof(s_net_cmds[0]));
}
