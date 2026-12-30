/*
 * espix networking core: init order, the interface table, hostname, and the
 * read-only views the commands render.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_event.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"   /* esp_netif_get_netif_impl: the lwIP netif */
#include "lwip/ip6_addr.h"
#include "lwip/lwip_napt.h"
#include "lwip/netdb.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_net.h"
#include "espix_net_priv.h"
#include "espix_task.h"
#include "espix_thread.h"

#define TAG "net"

#define HOSTNAME_PATH "/etc/hostname"

static espix_if_entry_t s_ifs[ESPIX_IF_MAX];
static size_t           s_if_count;

/*
 * The table changes after boot -- Thread registers thread0 when it starts and
 * removes it when it stops, and its stack destroys the netif then -- so a reader
 * and that removal must not overlap. Recursive, because a reader filling an
 * entry calls back into the table (espix_net_find_if()).
 */
static StaticSemaphore_t s_if_lock_buf;
static SemaphoreHandle_t s_if_lock;

static void if_lock(void)
{
    if (s_if_lock == NULL) {
        s_if_lock = xSemaphoreCreateRecursiveMutexStatic(&s_if_lock_buf);
    }
    xSemaphoreTakeRecursive(s_if_lock, portMAX_DELAY);
}

static void if_unlock(void)
{
    xSemaphoreGiveRecursive(s_if_lock);
}
static char             s_hostname[ESPIX_HOSTNAME_MAX];
static bool             s_inited;

/* ------------------------------------------------------------------ */
/* Formatting helpers                                                  */
/* ------------------------------------------------------------------ */

const char *espix_net_ip4str(uint32_t addr, char *buf, size_t len)
{
    /* Same byte order as esp_ip4_addr_t.addr: octets ascending from the LSB. */
    snprintf(buf, len, "%u.%u.%u.%u",
             (unsigned)(addr & 0xff),
             (unsigned)((addr >> 8) & 0xff),
             (unsigned)((addr >> 16) & 0xff),
             (unsigned)((addr >> 24) & 0xff));
    return buf;
}

int espix_net_prefix_len(uint32_t netmask)
{
    int bits = 0;
    for (int i = 0; i < 32; i++) {
        if (netmask & (1u << i)) {
            bits++;
        }
    }
    return bits;
}

/*
 * IPv6 addresses from a netif. lwIP tracks which of its address slots are in
 * use (state) but not the prefix length, so the caller says what to print.
 */
static void fill_ip6(struct netif *n, espix_ifinfo_t *out, uint8_t prefix)
{
#if LWIP_IPV6
    for (int i = 0; i < LWIP_IPV6_NUM_ADDRESSES && out->n_ip6 < ESPIX_IP6_MAX; i++) {
        const ip6_addr_t *a = netif_ip6_addr(n, i);
        if (a == NULL || ip6_addr_isinvalid(netif_ip6_addr_state(n, i))) {
            continue;
        }
        char *text = out->ip6[out->n_ip6];
        (void)ip6addr_ntoa_r(a, text, ESPIX_IP6STR_MAX);

        /* lwIP prints these in upper case; Linux and OpenThread do not, and the
         * scope check below spells its link-local prefix in lower case. */
        for (; *text != '\0'; text++) {
            if (*text >= 'A' && *text <= 'F') {
                *text = (char)(*text - 'A' + 'a');
            }
        }

        out->ip6_prefix[out->n_ip6] = prefix;
        out->ip6_flags[out->n_ip6] =
            ip6_addr_istentative(netif_ip6_addr_state(n, i)) ? ESPIX_IP6_TENTATIVE : 0;
        out->n_ip6++;
    }
#else
    (void)n;
    (void)out;
    (void)prefix;
#endif
}

/* ------------------------------------------------------------------ */
/* Interface table                                                     */
/* ------------------------------------------------------------------ */

esp_err_t espix_net_register_if(const char *name, espix_if_kind_t kind,
                                esp_netif_t *netif)
{
    if (name == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if_lock();

    /* A name registers once: again after an unregister, it takes its old slot. */
    espix_if_entry_t *e = NULL;
    for (size_t i = 0; i < s_if_count; i++) {
        if (strcmp(s_ifs[i].name, name) == 0) {
            e = &s_ifs[i];
            break;
        }
    }
    if (e == NULL) {
        if (s_if_count >= ESPIX_IF_MAX) {
            if_unlock();
            return ESP_ERR_NO_MEM;
        }
        e = &s_ifs[s_if_count++];
        strlcpy(e->name, name, sizeof(e->name));
    }
    e->kind  = kind;
    e->netif = netif;
    e->napt  = false;
    e->gone  = false;
    if_unlock();

    /*
     * Apply the hostname here rather than in the WiFi path. lwip stores it per
     * netif, so a device with several interfaces otherwise ends up announcing
     * different names on each — which is exactly the arduino-esp32 behaviour
     * where WiFi reports esp32s3-xxxxxx and USB-NCM reports "espressif".
     */
    if (netif != NULL && s_hostname[0] != '\0') {
        esp_netif_set_hostname(netif, s_hostname);
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "%s: registered", e->name);
    return ESP_OK;
}

#define ESPIX_RAW_MAX 4

/* Tunnels: lwIP's own interfaces, which esp_netif has nothing of. */
static struct {
    char                     name[ESPIX_IF_NAME_MAX];
    struct netif            *netif;
    const espix_net_count_t *count;
} s_raw[ESPIX_RAW_MAX];
static size_t s_raw_count;

/* On every packet, so without the lock: an entry, once there, stays where it is. */
espix_net_count_t *espix_net_counters(const esp_netif_t *netif)
{
    for (size_t i = 0; i < s_if_count; i++) {
        if (s_ifs[i].netif == netif) {
            return &s_ifs[i].count;
        }
    }
    return NULL;
}

void espix_net_count_of(const char *name, espix_net_count_t *out)
{
    *out = (espix_net_count_t){ 0 };
    if_lock();
    for (size_t i = 0; i < s_if_count; i++) {
        if (strcmp(s_ifs[i].name, name) == 0) {
            *out = s_ifs[i].count;
        }
    }
    for (size_t i = 0; i < s_raw_count; i++) {
        if (s_raw[i].count != NULL && strcmp(s_raw[i].name, name) == 0) {
            *out = *s_raw[i].count;
        }
    }
    if_unlock();
}

void espix_net_unregister_if(const char *name)
{
    if (name == NULL) {
        return;
    }
    if_lock();
    for (size_t i = 0; i < s_if_count; i++) {
        if (strcmp(s_ifs[i].name, name) == 0) {
            s_ifs[i].netif = NULL;
            s_ifs[i].napt  = false;
            s_ifs[i].gone  = true;
            espix_klog(ESPIX_KLOG_INFO, TAG, "%s: unregistered", name);
            break;
        }
    }
    if_unlock();
}

const espix_if_entry_t *espix_net_find_if(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    const espix_if_entry_t *found = NULL;
    if_lock();
    for (size_t i = 0; i < s_if_count; i++) {
        if (!s_ifs[i].gone && strcmp(s_ifs[i].name, name) == 0) {
            found = &s_ifs[i];
            break;
        }
    }
    if_unlock();
    return found;
}

const char *espix_net_name_of(esp_netif_t *netif)
{
    const char *found = NULL;
    if_lock();
    for (size_t i = 0; i < s_if_count; i++) {
        if (!s_ifs[i].gone && netif != NULL && s_ifs[i].netif == netif) {
            found = s_ifs[i].name;
            break;
        }
    }
    if_unlock();
    if (found != NULL) {
        return found;
    }
    return NULL;
}

/*
 * Every interface gets an IPv6 link-local once it is up, the way Linux gives
 * one to every interface. esp_netif does not, and without it the interface has
 * no IPv6 at all -- which is also why OpenThread's border router could not send
 * a Router Solicitation on the backbone ("Failed to send RS", once per
 * interval) and therefore had no upstream NAT64 prefix to learn.
 *
 * Creation only works on an up netif, so this is called on link-up (with the
 * GOT_IP paths as a fallback) rather than at registration. Doing it twice is
 * harmless: the getter answers first, and a netif that is not up yet is left
 * for the next call rather than reported as a failure.
 */
esp_err_t espix_net_ip6_linklocal(esp_netif_t *netif)
{
#if CONFIG_LWIP_IPV6
    if (netif == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const char *name = espix_net_name_of(netif);
    if (name == NULL) {
        name = "?";
    }

    esp_ip6_addr_t existing;
    if (esp_netif_get_ip6_linklocal(netif, &existing) == ESP_OK) {
        return ESP_OK;
    }
    if (!esp_netif_is_netif_up(netif)) {
        return ESP_ERR_INVALID_STATE;
    }

    const esp_err_t err = esp_netif_create_ip6_linklocal(netif);
    if (err == ESP_OK) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s: IPv6 link-local up", name);
    } else {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s: no IPv6 link-local: %s",
                   name, esp_err_to_name(err));
    }
    return err;
#else
    (void)netif;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool espix_net_register_netif(const char *name, struct netif *netif, const espix_net_count_t *count)
{
    if_lock();
    size_t i = 0;
    while (i < s_raw_count && s_raw[i].netif != netif && strcmp(s_raw[i].name, name) != 0) {
        i++;
    }
    const bool room = i < ESPIX_RAW_MAX;
    if (room) {
        strlcpy(s_raw[i].name, name, sizeof(s_raw[i].name));
        s_raw[i].netif = netif;
        s_raw[i].count = count;
        s_raw_count    = (i == s_raw_count) ? s_raw_count + 1 : s_raw_count;
    }
    if_unlock();
    return room;
}

void espix_net_unregister_netif(struct netif *netif)
{
    if_lock();
    for (size_t i = 0; i < s_raw_count; i++) {
        if (s_raw[i].netif == netif) {
            s_raw[i] = s_raw[--s_raw_count];
            break;
        }
    }
    if_unlock();
}

/*
 * A registered raw netif: no esp_netif to ask, so its state comes from lwIP,
 * which is where its routing and its packets actually live.
 */
static void fill_raw_ifinfo(const char *name, struct netif *n, espix_ifinfo_t *out)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->name, name, sizeof(out->name));

    out->kind  = ESPIX_IF_TUN;
    out->index = netif_get_index(n);
    out->mtu   = n->mtu;
    out->up    = netif_is_up(n);      /* a tunnel has no link to come up */

    if (n->hwaddr_len == 6) {
        memcpy(out->mac, n->hwaddr, 6);
        out->has_mac = true;
    }

    const ip4_addr_t *ip = netif_ip4_addr(n);
    if (ip != NULL && !ip4_addr_isany_val(*ip)) {
        out->has_addr = true;
        out->ip       = ip4_addr_get_u32(ip);
        out->netmask  = ip4_addr_get_u32(netif_ip4_netmask(n));
        out->gw       = ip4_addr_get_u32(netif_ip4_gw(n));
    }
#if CONFIG_LWIP_IPV4_NAPT
    out->napt = n->napt;
#endif

    fill_ip6(n, out, 64);
}

static void fill_ifinfo(const espix_if_entry_t *e, espix_ifinfo_t *out)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->name, e->name, sizeof(out->name));
    out->kind = e->kind;

    if (e->kind == ESPIX_IF_LO) {
        /* Synthesised: lwip's loopback is per-interface, not a netif of its
         * own, so there is nothing to query. Reported for familiarity. */
        out->up       = true;
        out->has_addr = true;
        out->ip       = 0x0100007f;   /* 127.0.0.1 */
        out->netmask  = 0x000000ff;   /* /8 */
        out->mtu      = 65535;
        out->index    = 1;
        strlcpy(out->ip6[0], "::1", ESPIX_IP6STR_MAX);
        out->ip6_prefix[0] = 128;
        out->n_ip6         = 1;
        return;
    }

    if (e->netif == NULL) {
        return;
    }

    out->up    = esp_netif_is_netif_up(e->netif);
    out->napt  = e->napt;
    out->index = esp_netif_get_netif_impl_index(e->netif);

    uint16_t mtu = 0;
    if (esp_netif_get_mtu(e->netif, &mtu) == ESP_OK) {
        out->mtu = mtu;
    }

    /* All zeros is "no link-layer address" -- what Thread's glue netif reports --
     * not a MAC to print. */
    static const uint8_t k_no_mac[6] = { 0 };
    if (esp_netif_get_mac(e->netif, out->mac) == ESP_OK &&
        memcmp(out->mac, k_no_mac, sizeof(k_no_mac)) != 0) {
        out->has_mac = true;
    }

    /* The PHY's negotiated media, which no esp_netif getter exposes. */
#if CONFIG_ESPIX_ETH_ENABLED
    if (e->kind == ESPIX_IF_ETH) {
        espix_net_eth_link(&out->link_mbps, &out->link_full);
    }
#endif

    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(e->netif, &ip) == ESP_OK && ip.ip.addr != 0) {
        out->has_addr = true;
        out->ip       = ip.ip.addr;
        out->netmask  = ip.netmask.addr;
        out->gw       = ip.gw.addr;
    }

    struct netif *n = (struct netif *)esp_netif_get_netif_impl(e->netif);
    if (n != NULL) {
        fill_ip6(n, out, 64);
    }

#if CONFIG_ESPIX_THREAD
    /*
     * Thread's addresses are OpenThread's: the mesh-local prefix, the RLOC, the
     * link-local. Ask the stack rather than the glue's netif, which does not
     * carry all of them.
     */
    if (e->kind == ESPIX_IF_THREAD) {
        espix_thread_status_t st;
        if (espix_thread_status(&st) == ESP_OK && st.started && st.n_addrs > 0) {
            out->n_ip6 = 0;
            for (size_t k = 0; k < st.n_addrs && out->n_ip6 < ESPIX_IP6_MAX; k++) {
                strlcpy(out->ip6[out->n_ip6], st.addrs[k], ESPIX_IP6STR_MAX);
                out->ip6_prefix[out->n_ip6] = 64;
                out->ip6_flags[out->n_ip6]  = 0;
                out->n_ip6++;
            }
        }
    }
#endif
}

_Static_assert(ESPIX_IF_MAX + ESPIX_RAW_MAX == ESPIX_NET_IF_LIMIT,
               "ESPIX_NET_IF_LIMIT must cover the named table and the raw netifs");

size_t espix_net_iflist(espix_ifinfo_t *out, size_t n)
{
    size_t count = 0;
    if_lock();
    for (size_t i = 0; i < s_if_count && count < n; i++) {
        if (!s_ifs[i].gone) {
            fill_ifinfo(&s_ifs[i], &out[count++]);
        }
    }

    /* Then the ones espix made itself and registered, so a tunnel shows up
     * beside the interfaces it runs over. */
    for (size_t i = 0; i < s_raw_count && count < n; i++) {
        fill_raw_ifinfo(s_raw[i].name, s_raw[i].netif, &out[count++]);
    }
    if_unlock();
    return count;
}

esp_err_t espix_net_ifinfo(const char *name, espix_ifinfo_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = ESP_ERR_NOT_FOUND;
    if_lock();
    const espix_if_entry_t *e = espix_net_find_if(name);
    if (e != NULL) {
        fill_ifinfo(e, out);
        err = ESP_OK;
    } else {
        for (size_t i = 0; i < s_raw_count; i++) {
            if (strcmp(s_raw[i].name, name) == 0) {
                fill_raw_ifinfo(s_raw[i].name, s_raw[i].netif, out);
                err = ESP_OK;
                break;
            }
        }
    }
    if_unlock();
    return err;
}

/*
 * NAPT is per interface and lwIP keeps no query for it, so the table
 * remembers what espix turned on. The netif is the authority for the
 * forwarding itself; this is only so `nat status` can answer.
 */
esp_err_t espix_net_napt(const char *name, bool enable)
{
#if CONFIG_LWIP_IPV4_NAPT
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if_lock();
    for (size_t i = 0; i < s_if_count; i++) {
        if (strcmp(s_ifs[i].name, name) != 0) {
            continue;
        }
        if (s_ifs[i].netif != NULL) {
            err = enable ? esp_netif_napt_enable(s_ifs[i].netif)
                         : esp_netif_napt_disable(s_ifs[i].netif);
            if (err == ESP_OK) {
                s_ifs[i].napt = enable;
            }
        }
        break;
    }
    /* A program's, by /dev/net/tun. */
    for (size_t i = 0; err == ESP_ERR_NOT_FOUND && i < s_raw_count; i++) {
        if (strcmp(s_raw[i].name, name) == 0) {
            err = espix_net_napt_netif(s_raw[i].netif, enable);
        }
    }
    if_unlock();
    return err;
#else
    (void)name;
    (void)enable;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

#if CONFIG_LWIP_IPV4_NAPT
typedef struct {
    struct netif *netif;
    bool          enable;
} napt_t;

static esp_err_t do_napt(void *ctx)
{
    const napt_t *const n = ctx;
    ip_napt_enable_netif(n->netif, n->enable ? 1 : 0);
    return ESP_OK;
}
#endif

/* On lwIP's task: a packet may be looking in the tables that this makes or frees. */
esp_err_t espix_net_napt_netif(struct netif *netif, bool enable)
{
#if CONFIG_LWIP_IPV4_NAPT
    if (netif == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return esp_netif_tcpip_exec(do_napt, &(napt_t){ .netif = netif, .enable = enable });
#else
    (void)netif;
    (void)enable;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool espix_net_napt_enabled(const char *name)
{
    const espix_if_entry_t *e = espix_net_find_if(name);
    return e != NULL && e->napt;
}

bool espix_net_default_route(char *ifname, size_t len, uint32_t *gw)
{
    esp_netif_t *def = esp_netif_get_default_netif();
    if (def == NULL) {
        return false;
    }

    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(def, &ip) != ESP_OK || ip.gw.addr == 0) {
        return false;
    }

    const char *name = espix_net_name_of(def);
    if (ifname != NULL) {
        strlcpy(ifname, name ? name : "?", len);
    }
    if (gw != NULL) {
        *gw = ip.gw.addr;
    }
    return true;
}

size_t espix_net_dns(uint32_t *out, size_t n)
{
    esp_netif_t *def = esp_netif_get_default_netif();
    if (def == NULL || out == NULL) {
        return 0;
    }

    static const esp_netif_dns_type_t types[] = {
        ESP_NETIF_DNS_MAIN, ESP_NETIF_DNS_BACKUP,
    };

    size_t count = 0;
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]) && count < n; i++) {
        esp_netif_dns_info_t dns;
        if (esp_netif_get_dns_info(def, types[i], &dns) == ESP_OK &&
            dns.ip.u_addr.ip4.addr != 0) {
            out[count++] = dns.ip.u_addr.ip4.addr;
        }
    }
    return count;
}

esp_err_t espix_net_resolve(const char *host, uint32_t *out_ip)
{
    if (host == NULL || out_ip == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const struct addrinfo hints = {
        .ai_family   = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *res = NULL;

    if (getaddrinfo(host, NULL, &hints, &res) != 0 || res == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    *out_ip = ((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Hostname                                                            */
/* ------------------------------------------------------------------ */

const char *espix_net_hostname(void)
{
    return s_hostname;
}

static void generate_hostname(char *out, size_t len)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    /* Same shape arduino-esp32 uses (target + last 3 MAC bytes), but lowercase:
     * DNS is case-insensitive and lowercase is what router UIs display. */
    snprintf(out, len, "%s-%02x%02x%02x", CONFIG_IDF_TARGET,
             mac[3], mac[4], mac[5]);
}

static void load_hostname(void)
{
    FILE *f = fopen(HOSTNAME_PATH, "r");
    if (f != NULL) {
        char line[ESPIX_HOSTNAME_MAX] = {0};
        if (fgets(line, sizeof(line), f) != NULL) {
            line[strcspn(line, "\r\n")] = '\0';
            if (line[0] != '\0') {
                strlcpy(s_hostname, line, sizeof(s_hostname));
            }
        }
        fclose(f);
    }

    if (s_hostname[0] == '\0') {
        generate_hostname(s_hostname, sizeof(s_hostname));
        /* Write it out so it is visible and editable from here on. */
        FILE *w = fopen(HOSTNAME_PATH, "w");
        if (w != NULL) {
            fprintf(w, "%s\n", s_hostname);
            fclose(w);
        } else {
            espix_klog(ESPIX_KLOG_WARN, TAG, "cannot write %s: %s",
                       HOSTNAME_PATH, strerror(errno));
        }
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "hostname %s", s_hostname);

    /* The kernel keeps the node name for `uname -n`; networking owns it. */
    espix_kernel_set_nodename(s_hostname);
}

esp_err_t espix_net_set_hostname(const char *name, bool persist)
{
    if (name == NULL || name[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    strlcpy(s_hostname, name, sizeof(s_hostname));
    espix_kernel_set_nodename(s_hostname);

    /* Every interface, for the reason in espix_net_register_if(). */
    if_lock();
    for (size_t i = 0; i < s_if_count; i++) {
        if (s_ifs[i].netif != NULL) {
            esp_netif_set_hostname(s_ifs[i].netif, s_hostname);
        }
    }
    if_unlock();

    if (persist) {
        FILE *f = fopen(HOSTNAME_PATH, "w");
        if (f == NULL) {
            return ESP_FAIL;
        }
        fprintf(f, "%s\n", s_hostname);
        fclose(f);
    }

    return ESP_OK;
}

/* ------------------------------------------------------------------ */

/*
 * The drivers, on a thread of their own: Wi-Fi's calibration and the Ethernet
 * PHY's reset take a second that nothing else in the boot depends on. A failure
 * costs that link and nothing more.
 */
static void interfaces_start(void *arg)
{
    (void)arg;

    esp_err_t err = espix_net_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "wifi start failed: %s",
                   esp_err_to_name(err));
    }

#if CONFIG_ESPIX_USB_NCM_ENABLED
    /* usb0 is registered whether or not anything is plugged in. */
    err = espix_net_usb_start();
    if (err != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "usb-ncm start failed: %s",
                   esp_err_to_name(err));
    }
#endif

#if CONFIG_ESPIX_ETH_ENABLED
    /* After wlan0: the route policy prefers Ethernet, and so sees Wi-Fi's state. */
    err = espix_net_eth_start();
    if (err != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "eth start failed: %s",
                   esp_err_to_name(err));
    }
#endif

    /* It can only bridge interfaces that exist. */
    (void)espix_net_bridge_apply();

#if CONFIG_ESPIX_THREAD
    /* Last: a border router wants its backbone, eth0, already registered. */
    err = espix_thread_init();
    if (err != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "thread: %s", esp_err_to_name(err));
    }
#endif

    espix_kernel_boot_release();
}

esp_err_t espix_net_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

#if CONFIG_ESPIX_MDNS
    if (espix_net_mdns_init() != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "mDNS did not register for the address event");
    }
#endif

    /* esp_wifi keeps its calibration and its own state here. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "nvs unusable, erasing");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "nvs init failed: %s",
                   esp_err_to_name(err));
        return err;
    }

    ESP_ERROR_CHECK(esp_netif_init());

    /* espix_time initialises before this and needs the same loop, so whichever
     * gets there first creates it and the other accepts what it finds. */
    const esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(loop_err);
    }

    /* Before any interface is registered, so each one picks it up. */
    load_hostname();

    espix_net_register_if("lo", ESPIX_IF_LO, NULL);
    espix_net_rtnl_register();
    espix_net_linux_if_register();
    espix_net_tun_register();

    s_inited = true;

    /* Core 0, where the drivers' interrupts stay; internal, as NVS writes flash. */
    espix_kernel_boot_hold();
    err = espix_kthread_start(&(const espix_kthread_t){
        .name = "net:start", .fn = interfaces_start, .stack = 6144,
        .priority = 5, .core = 0, .internal_stack = true }, NULL);
    if (err != ESP_OK) {
        interfaces_start(NULL);
    }
    return ESP_OK;
}

#if !CONFIG_ESPIX_USB_NCM_ENABLED
/*
 * Stubs for a build without USB-NCM, so `usb` stays a command that explains
 * itself. A command that disappears from a build leaves the user comparing
 * their device against documentation and guessing; one that says it was not
 * built in has answered the question.
 */
void espix_net_usb_status(espix_usb_status_t *out)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));   /* .built stays false */
    }
}

esp_err_t espix_net_conf_write_usb(espix_usb_mode_t mode)
{
    (void)mode;
    return ESP_ERR_NOT_SUPPORTED;
}
#endif
