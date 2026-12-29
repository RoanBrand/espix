/*
 * A program as a network interface: what is behind /dev/net/tun. What lwIP sends out of one waits in the program's
 * queue, and is lost while that is full; what the program writes, lwIP has received. The descriptor is espix_proc's
 * (umode_unix.c).
 */
#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"

#include "espix_net.h"
#include "espix_net_priv.h"
#include "espix_proc.h"
#include "espix_syscall.h"

#define MTU_DEFAULT 1500
#define MTU_MIN     68
#define MTU_MAX     9000
#define NUMBERS     100         /* a name's %d is below this */

typedef struct tun {
    struct netif       netif;   /* first; its state stays NULL, as IDF takes any other for its own */
    struct tun        *next;
    struct espix_unix *app;
    espix_net_count_t  count;
    char               name[ESPIX_IF_NAME_MAX];
} tun_t;

/* Never taken on lwIP's task, which its holders wait for. */
static StaticSemaphore_t s_lock_mem;
static SemaphoreHandle_t s_lock;
static tun_t            *s_tuns;

/* ------------------------------------------------------------------ */
/* Packets                                                             */
/* ------------------------------------------------------------------ */

static void fill(void *data, void *ctx)
{
    const struct pbuf *const p = ctx;
    pbuf_copy_partial(p, data, p->tot_len, 0);
}

/* On lwIP's task. Nobody is told of one that is lost, as on Linux. */
static err_t tun_output(struct netif *netif, struct pbuf *p, const ip4_addr_t *to)
{
    tun_t *const t = (tun_t *)netif;
    (void)to;
    if (espix_proc_tun_give(t->app, p->tot_len, fill, p)) {
        t->count.tx_packets++;
        t->count.tx_bytes += p->tot_len;
    } else {
        t->count.tx_dropped++;
    }
    return ERR_OK;
}

static void *tun_packet(size_t len, void **data)
{
    /* With room before it for the header of an interface it may be forwarded to. */
    struct pbuf *const p = (len <= UINT16_MAX) ? pbuf_alloc(PBUF_LINK, (u16_t)len, PBUF_RAM) : NULL;
    *data = (p != NULL) ? p->payload : NULL;
    return p;
}

static void tun_drop(void *packet)
{
    pbuf_free(packet);
}

static int tun_send(void *tun, void *packet)
{
    tun_t *const       t = tun;
    struct pbuf *const p = packet;
    const uint8_t      v = (p->len > 0) ? *(const uint8_t *)p->payload >> 4 : 0;
    if (!netif_is_up(&t->netif) || (v != 4 && v != 6)) {
        pbuf_free(p);
        return netif_is_up(&t->netif) ? -EINVAL : -EIO;
    }
    t->count.rx_packets++;
    t->count.rx_bytes += p->tot_len;
    if (tcpip_input(p, &t->netif) != ERR_OK) {
        pbuf_free(p);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* The interfaces                                                      */
/* ------------------------------------------------------------------ */

static err_t tun_init(struct netif *n)
{
    n->name[0] = 't';
    n->name[1] = 'n';
    n->mtu     = MTU_DEFAULT;
    n->output  = tun_output;
    n->flags   = NETIF_FLAG_LINK_UP;
    return ERR_OK;
}

static esp_err_t do_add(void *ctx)
{
    tun_t *const t = ctx;
    return (netif_add(&t->netif, NULL, NULL, NULL, NULL, tun_init, tcpip_input) != NULL) ? ESP_OK : ESP_FAIL;
}

static esp_err_t do_remove(void *ctx)
{
    (void)espix_net_napt_netif(&((tun_t *)ctx)->netif, false);
    netif_remove(&((tun_t *)ctx)->netif);
    return ESP_OK;
}

static tun_t *find(const char *name)
{
    tun_t *t = s_tuns;
    while (t != NULL && strcmp(t->name, name) != 0) {
        t = t->next;
    }
    return t;
}

static bool taken(const char *name)
{
    espix_ifinfo_t *const f = heap_caps_malloc(sizeof(*f), MALLOC_CAP_SPIRAM);
    const bool there = f == NULL || espix_net_ifinfo(name, f) == ESP_OK;
    free(f);
    return there;
}

/* The name asked for, or one with a number where it has %d; "" is tun%d. */
static int choose(char name[ESPIX_IF_NAME_MAX])
{
    char ask[ESPIX_IF_NAME_MAX];
    strlcpy(ask, (name[0] != '\0') ? name : "tun%d", sizeof(ask));
    char *const at = strstr(ask, "%d");
    if (strpbrk(ask, "/ \t\n:") != NULL || (at != NULL && strchr(at + 1, '%') != NULL) || (at == NULL && strchr(ask, '%') != NULL)) {
        return -EINVAL;
    }
    if (at == NULL) {
        strlcpy(name, ask, ESPIX_IF_NAME_MAX);
        return (find(ask) != NULL) ? -EBUSY : taken(ask) ? -EINVAL : 0;
    }
    *at = '\0';
    for (int i = 0; i < NUMBERS; i++) {
        if (snprintf(name, ESPIX_IF_NAME_MAX, "%s%d%s", ask, i, at + 2) < ESPIX_IF_NAME_MAX && !taken(name)) {
            return 0;
        }
    }
    return -ENFILE;
}

static int tun_add(char name[ESPIX_IF_NAME_MAX], struct espix_unix *app, void **tun)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int r = (*tun != NULL) ? -EEXIST : choose(name);
    tun_t *const t = (r == 0) ? heap_caps_calloc(1, sizeof(*t), MALLOC_CAP_SPIRAM) : NULL;
    if (r == 0) {
        r = (t != NULL && esp_netif_tcpip_exec(do_add, t) == ESP_OK) ? 0 : -ENOMEM;
        if (r == 0) {
            t->app = app;
            strlcpy(t->name, name, sizeof(t->name));
            if (espix_net_register_netif(name, &t->netif, &t->count)) {
                t->next = s_tuns;
                s_tuns  = t;
                *tun    = t;
            } else {
                (void)esp_netif_tcpip_exec(do_remove, t);
                r = -ENFILE;
            }
        }
        if (r != 0) {
            free(t);
        }
    }
    xSemaphoreGive(s_lock);
    return r;
}

/* Once this is back, lwIP has nothing more for it. */
static void tun_remove(void *tun)
{
    tun_t *const t = tun;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (tun_t **at = &s_tuns; *at != NULL; at = &(*at)->next) {
        if (*at == t) {
            *at = t->next;
            break;
        }
    }
    espix_net_unregister_netif(&t->netif);
    (void)esp_netif_tcpip_exec(do_remove, t);
    xSemaphoreGive(s_lock);
    free(t);
}

static void tun_name(void *tun, char name[ESPIX_IF_NAME_MAX])
{
    strlcpy(name, ((tun_t *)tun)->name, ESPIX_IF_NAME_MAX);
}

/* ------------------------------------------------------------------ */
/* What a program sets                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    tun_t   *t;
    uint32_t req;
    const struct espix_ifreq *r;
} set_t;

/* On lwIP's task: 0 or a negative errno. */
static esp_err_t do_set(void *ctx)
{
    const set_t *const s = ctx;
    struct netif *const n = &s->t->netif;
    const bool has = !ip4_addr_isany_val(*netif_ip4_addr(n));
    struct espix_sockaddr_in sa;
    int32_t v;
    memcpy(&sa, s->r->data, sizeof(sa));
    memcpy(&v, s->r->data, sizeof(v));
    const ip4_addr_t a = { .addr = sa.addr };

    switch (s->req) {
    case ESPIX_SIOCSIFFLAGS:
        if (v & IFF_UP) {
            netif_set_up(n);
        } else {
            netif_set_down(n);
        }
        return 0;
    case ESPIX_SIOCSIFMTU:
        if (v < MTU_MIN || v > MTU_MAX) {
            return -EINVAL;
        }
        n->mtu = (u16_t)v;
        return 0;
    case ESPIX_SIOCSIFADDR: {
        /* A tunnel's address is its own alone, until a mask says more. */
        const ip4_addr_t one = { .addr = IPADDR_NONE };
        netif_set_addr(n, &a, &one, netif_ip4_gw(n));
        return 0;
    }
    case ESPIX_SIOCSIFNETMASK:
        if (!has || !ip4_addr_netmask_valid(a.addr)) {
            return has ? -EINVAL : -EADDRNOTAVAIL;
        }
        netif_set_netmask(n, &a);
        return 0;
    case ESPIX_SIOCSIFDSTADDR:          /* lwIP sends what is for a tunnel's gateway through it */
        if (!has) {
            return -EADDRNOTAVAIL;
        }
        netif_set_gw(n, &a);
        return 0;
    default:
        return -EOPNOTSUPP;
    }
}

int espix_net_tun_set(const char *name, uint32_t req, const struct espix_ifreq *r)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    set_t s = { .t = find(name), .req = req, .r = r };
    const int err = (s.t != NULL) ? esp_netif_tcpip_exec(do_set, &s) : -EOPNOTSUPP;     /* `ip` and the rest set the others */
    xSemaphoreGive(s_lock);
    return err;
}

void espix_net_tun_register(void)
{
    static const espix_proc_tun_t ops = {
        .add = tun_add, .remove = tun_remove, .name = tun_name, .packet = tun_packet, .send = tun_send, .drop = tun_drop,
    };
    s_lock = xSemaphoreCreateMutexStatic(&s_lock_mem);
    espix_proc_set_tun(&ops);
}
