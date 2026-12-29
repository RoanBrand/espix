/* The client's tun.h on /dev/net/tun: packets go straight between the kernel's IP stack and WireGuard. */
#include "tun.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "platform.h"
#include "tailscaled.h"
#include "wg.h"

#define NAME    "tailscale0"
#define TSMP    99          /* tailscaled's own messages, never the IP stack's */
#define ANSWERS 8           /* of ours to those, waiting for the next step */

struct tsnet_tun {
    tsnet_tun_cfg_t cfg;
    tsnet_aips_t    routes;
    tsnet_filter_t *filter;
    uint8_t       (*jailed)[32];
    size_t          n_jailed;
    struct {
        uint8_t data[TSNET_TSMP_PONG_LEN];
        size_t  len;
    } answers[ANSWERS];
    size_t          n_answers;
};

static int     s_fd = -1;
static uint8_t s_ip4[4];

static int address(int s, struct ifreq *ifr, unsigned long what, const uint8_t ip4[4])
{
    struct sockaddr_in *const a = (struct sockaddr_in *)&ifr->ifr_addr;
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    memcpy(&a->sin_addr, ip4, 4);
    return ioctl(s, what, ifr);
}

int tun_open(const uint8_t ip4[4])
{
    static const uint8_t mask[4] = { 255, 192, 0, 0 };      /* 100.64.0.0/10, every tailnet's */
    struct ifreq ifr = { 0 };

    const int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    const int s  = socket(AF_INET, SOCK_DGRAM, 0);
    ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
    strcpy(ifr.ifr_name, NAME);
    int ok = fd >= 0 && s >= 0 && ioctl(fd, TUNSETIFF, &ifr) == 0 &&
             address(s, &ifr, SIOCSIFADDR, ip4) == 0 && address(s, &ifr, SIOCSIFNETMASK, mask) == 0;
    ifr.ifr_mtu = TSNET_WG_TUN_MTU;
    ok = ok && ioctl(s, SIOCSIFMTU, &ifr) == 0;
    ifr.ifr_flags = IFF_UP;
    ok = ok && ioctl(s, SIOCSIFFLAGS, &ifr) == 0;

    const int err = errno;
    close(s);
    if (!ok) {
        close(fd);
        errno = err;
        return -1;
    }
    memcpy(s_ip4, ip4, 4);
    s_fd = fd;
    return 0;
}

tsnet_tun_t *tsnet_tun_new(const tsnet_tun_cfg_t *cfg)
{
    tsnet_tun_t *const t = calloc(1, sizeof *t);
    if (t == NULL || (t->filter = tsnet_filter_new()) == NULL) {
        free(t);
        return NULL;
    }
    t->cfg = *cfg;
    tsnet_aips_init(&t->routes);
    return t;
}

void tsnet_tun_free(tsnet_tun_t *t)
{
    if (t != NULL) {
        tsnet_aips_free(&t->routes);
        tsnet_filter_free(t->filter);
        free(t->jailed);
        free(t);
    }
}

int tsnet_tun_set_addr(tsnet_tun_t *t, const uint8_t ip4[4])
{
    (void)t;
    if (memcmp(ip4, s_ip4, 4) != 0) {
        tun_new_address(ip4);
    }
    return 0;
}

int tsnet_tun_set_routes(tsnet_tun_t *t, const uint8_t peer[32], const tsnet_prefix_t *routes, size_t n)
{
    tsnet_aips_remove_peer(&t->routes, peer);
    for (size_t i = 0; i < n; i++) {
        if (tsnet_aips_insert(&t->routes, routes[i].ip.ip, routes[i].ip.is6, routes[i].bits, peer) != 0) {
            return -1;
        }
    }
    return 0;
}

static size_t jailed_at(const tsnet_tun_t *t, const uint8_t peer[32])
{
    size_t i = 0;
    while (i < t->n_jailed && memcmp(t->jailed[i], peer, 32) != 0) {
        i++;
    }
    return i;
}

int tsnet_tun_set_jailed(tsnet_tun_t *t, const uint8_t peer[32], bool jailed)
{
    const size_t i = jailed_at(t, peer);
    if (!jailed && i < t->n_jailed) {
        memmove(t->jailed[i], t->jailed[--t->n_jailed], 32);
    } else if (jailed && i == t->n_jailed) {
        uint8_t (*const more)[32] = realloc(t->jailed, (t->n_jailed + 1) * sizeof *more);
        if (more == NULL) {
            return -1;
        }
        t->jailed = more;
        memcpy(t->jailed[t->n_jailed++], peer, 32);
    }
    return 0;
}

void tsnet_tun_remove_peer(tsnet_tun_t *t, const uint8_t peer[32])
{
    tsnet_aips_remove_peer(&t->routes, peer);
    tsnet_tun_set_jailed(t, peer, false);
}

int tsnet_tun_set_filter(tsnet_tun_t *t, const char *rules_json, const tsnet_prefix_t *local, size_t n_local)
{
    return tsnet_filter_set(t->filter, rules_json, local, n_local);
}

/* WireGuard must not be called from here: an answer waits for the step. */
static void answer(tsnet_tun_t *t, const uint8_t *pkt, size_t len)
{
    if (len > 0 && t->n_answers < ANSWERS) {
        memcpy(t->answers[t->n_answers].data, pkt, len);
        t->answers[t->n_answers++].len = len;
    }
}

void tsnet_tun_deliver(tsnet_tun_t *t, const uint8_t peer[32], const uint8_t *pkt, size_t len)
{
    uint8_t own[TSNET_TSMP_PONG_LEN];
    _Static_assert(TSNET_TSMP_REJECT_LEN <= sizeof own, "an answer fits");

    if (len < 20 || pkt[0] >> 4 != 4 || !tsnet_aips_allowed(&t->routes, peer, pkt + 12, false)) {
        return;
    }
    if (pkt[9] == TSMP) {
        answer(t, own, tsnet_tsmp_pong(pkt, len, own));
        return;
    }
    const bool jailed = jailed_at(t, peer) < t->n_jailed;
    if (!(jailed ? tsnet_filter_in_jailed : tsnet_filter_in)(t->filter, pkt, len)) {
        answer(t, own, tsnet_tsmp_reject(pkt, len, jailed ? TSNET_REJECT_SHIELDS : TSNET_REJECT_ACLS, own));
        return;
    }
    (void)!write(s_fd, pkt, len);       /* a full queue drops it, as any network does */
}

void tsnet_tun_step(tsnet_tun_t *t)
{
    enum { BURST = 64 };
    uint8_t pkt[TSNET_WG_TUN_MTU];

    for (int i = 0; i < BURST && s_fd >= 0; i++) {
        const ssize_t n = read(s_fd, pkt, sizeof pkt);
        if (n < 0) {
            break;
        }
        const uint8_t *const peer = n >= 20 ? tsnet_aips_lookup(&t->routes, pkt + 16, false) : NULL;
        if (peer != NULL) {
            const bool jailed = jailed_at(t, peer) < t->n_jailed;
            if ((jailed ? tsnet_filter_out_jailed : tsnet_filter_out)(t->filter, pkt, (size_t)n)) {
                t->cfg.send(t->cfg.ctx, peer, pkt, (size_t)n);
            }
        }
    }
    for (size_t i = 0; i < t->n_answers; i++) {
        const uint8_t *const peer = tsnet_aips_lookup(&t->routes, t->answers[i].data + 16, false);
        if (peer != NULL) {
            t->cfg.send(t->cfg.ctx, peer, t->answers[i].data, t->answers[i].len);
        }
    }
    t->n_answers = 0;
}

bool tsnet_tun_pending(const tsnet_tun_t *t)
{
    return t->n_answers > 0;
}

int tsnet_tun_fd(const tsnet_tun_t *t)
{
    (void)t;
    return s_fd;
}
