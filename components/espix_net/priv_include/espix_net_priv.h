/* Internal to the espix_net component. */
#pragma once

#include "esp_netif.h"
#include "lwip/netif.h"

#include "espix_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The interface table. espix owns the naming: an entry is created when we
 * create the underlying netif, so names are deterministic rather than
 * discovered. `lo` is synthesised and has no netif.
 */
#define ESPIX_IF_MAX 8

/* What crossed an interface since the boot, or 4 GB ago: as Linux counts with 32 bits. */
typedef struct {
    uint32_t rx_bytes, rx_packets, tx_bytes, tx_packets, tx_dropped;
} espix_net_count_t;

typedef struct {
    char            name[ESPIX_IF_NAME_MAX];
    espix_if_kind_t kind;
    esp_netif_t    *netif;      /* NULL for synthesised entries */
    espix_net_count_t count;
    bool            napt;       /* espix turned NAPT on for this one */
    bool            gone;       /* unregistered; the slot waits for its name */
} espix_if_entry_t;

/*
 * Register a netif under a Linux-style name. This is also where the hostname
 * gets applied — lwip keeps it per-netif, so doing it here means every future
 * interface (eth0, usb0) inherits it without remembering to.
 */
esp_err_t espix_net_register_if(const char *name, espix_if_kind_t kind,
                                esp_netif_t *netif);

/*
 * Take an interface out of the table before its netif is destroyed -- Thread's,
 * whose stack destroys it on stop. The slot is kept, marked gone, and reused if
 * the name registers again, so an entry pointer another caller holds never
 * starts naming a different interface.
 */
void espix_net_unregister_if(const char *name);

/* Look up an entry by espix name, or NULL. */
const espix_if_entry_t *espix_net_find_if(const char *name);

/* Look up the espix name for a netif, or NULL. */
const char *espix_net_name_of(esp_netif_t *netif);

/* wifi.c */
esp_err_t espix_net_wifi_start(void);

/* bridge.c: is `name` configured as a bridge port? Used at netif creation time. */
bool espix_net_bridge_wants(const char *name);

/* usb_ncm.c: bring up usb0. Absent when CONFIG_ESPIX_USB_NCM_ENABLED is off,
 * so callers guard on it rather than relying on a stub. */
#if CONFIG_ESPIX_USB_NCM_ENABLED
esp_err_t espix_net_usb_start(void);
#endif

/* eth.c: bring up eth0. Absent when CONFIG_ESPIX_ETH_ENABLED is off (and that
 * option does not exist at all on a target without SOC_EMAC_SUPPORTED). */
#if CONFIG_ESPIX_ETH_ENABLED
esp_err_t espix_net_eth_start(void);

/* eth.c: the PHY's last negotiated link, as the connect/disconnect events left
 * it. Zeros mean no carrier. Read by fill_ifinfo() for eth0's media line; the
 * event that sets it and the shell task that reads it are different tasks, but
 * a one-call-stale pair is harmless for a display value. */
void espix_net_eth_link(uint16_t *mbps, bool *full);
#endif

/* abi.c: publish the network syscall surface to loadable apps. */
void espix_net_rtnl_register(void);     /* rtnl.c */

/* /proc/net and the interface ioctls (linux_if.c). */
void               espix_net_linux_if_register(void);
uint32_t           espix_net_if_flags(const espix_ifinfo_t *f);     /* IFF_* */
espix_net_count_t *espix_net_counters(const esp_netif_t *netif);    /* NULL for one that is not in the table */
void               espix_net_count_of(const char *name, espix_net_count_t *out);

/* Rewrite /etc/wifi.conf. Reading it back is espix_fs_conf_get(). */
esp_err_t espix_net_conf_write_wifi(const char *ssid, const char *psk);

/* The nameservers changed, or may have: /etc/resolv.conf follows (resolv.c). */
void espix_net_resolv_update(void);

#ifdef __cplusplus
}
#endif

/*
 * NAPT for a netif espix did not create through esp_netif -- a VPN or a PPP
 * tunnel. The name table cannot see those, so this takes the netif itself;
 * it is the same switch espix_net_napt() throws for a name.
 */
esp_err_t espix_net_napt_netif(struct netif *netif, bool enable);

/*
 * A raw lwIP netif has no esp_netif behind it and no place in the interface
 * table, so ip and ifconfig would never show it, and its lwIP number is not
 * the name anyone uses. Whoever creates one registers it here, under the name
 * it answers to.
 */
/* count: where its traffic is counted, or NULL. False when there are too many. */
bool espix_net_register_netif(const char *name, struct netif *netif, const espix_net_count_t *count);
void espix_net_unregister_netif(struct netif *netif);

/* What a program sets of an interface it is (tun.c): 0, or a negative errno, -EOPNOTSUPP for any other. */
struct espix_ifreq;
int  espix_net_tun_set(const char *name, uint32_t req, const struct espix_ifreq *r);
void espix_net_tun_register(void);

/*
 * Give an interface its IPv6 link-local, as Linux gives every interface one.
 * Called on link-up, and from the GOT_IP paths as a fallback, because creation
 * needs the netif up. No-op without IPv6, and harmless when one is already
 * there.
 */
esp_err_t espix_net_ip6_linklocal(esp_netif_t *netif);
