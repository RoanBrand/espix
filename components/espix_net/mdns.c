/*
 * mDNS/DNS-SD: <hostname>.local, so a client reaches the board without an
 * address.
 *
 * The responder is espressif/mdns rather than anything written here: probing
 * and conflict resolution, the cache-flush bit, per-interface sockets and
 * DNS-SD browsing are the parts of mDNS that look simple and are not. What
 * this file decides is what is advertised: the name espix keeps in
 * /etc/hostname, and the services that say they run (espix_net_announce()).
 *
 * It starts on the address event rather than at init, because the responder
 * needs an interface with an address; the call is idempotent, since the event
 * fires again on every address change.
 */

#include "esp_event.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mdns.h"

#include <string.h>
#include <strings.h>

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_net.h"

static const char *TAG = "espix:mdns";

#define MDNS_CONF_PATH "/etc/mdns.conf"

/*
 * On unless /etc/mdns.conf says otherwise: the Raspberry Pi bargain, where the
 * name works out of the box and one line turns the announcement off. Read at
 * start, so a change wants a reload rather than a reflash.
 */
static bool mdns_wanted(void)
{
    char v[8] = {0};

    if (espix_fs_conf_get(MDNS_CONF_PATH, "enabled", v, sizeof(v))) {
        return !(strcasecmp(v, "no") == 0 || strcasecmp(v, "off") == 0 ||
                 strcmp(v, "0") == 0);
    }
    return true;
}

static bool s_up;
static bool s_off;                      /* by MDNS_CONF_PATH */
static esp_event_handler_instance_t s_ip_handler;

/* What runs, and the lock over it and s_up. */
#define SERVICES_MAX 8
static struct {
    const char *type;
    uint16_t    port;
} s_services[SERVICES_MAX];
static SemaphoreHandle_t s_lock;

void espix_net_announce(const char *type, uint16_t port)
{
    if (s_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t at = SERVICES_MAX;
    for (size_t i = 0; i < SERVICES_MAX; i++) {
        if (s_services[i].port != 0 && strcmp(s_services[i].type, type) == 0) {
            at = i;
            break;
        }
        at = (s_services[i].port == 0 && at == SERVICES_MAX) ? i : at;
    }
    if (at < SERVICES_MAX && s_services[at].port != port) {
        if (s_up && !s_off && s_services[at].port != 0) {
            (void)mdns_service_remove(type, "_tcp");
        }
        s_services[at].type = type;
        s_services[at].port = port;
        if (s_up && !s_off && port != 0) {
            (void)mdns_service_add(NULL, type, "_tcp", port, NULL, 0);
        }
    }
    xSemaphoreGive(s_lock);
}

static esp_err_t start(void)
{
    if (s_up) {
        return ESP_OK;
    }

    if (!mdns_wanted()) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "disabled by %s", MDNS_CONF_PATH);
        s_up = s_off = true;            /* decided once; the event fires often */
        return ESP_OK;
    }

    esp_err_t e = mdns_init();
    if (e != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "mdns_init: %s", esp_err_to_name(e));
        return e;
    }

    const char *host = espix_net_hostname();
    if (host == NULL || host[0] == 0) {
        host = "espix";
    }

    e = mdns_hostname_set(host);
    if (e != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "hostname: %s", esp_err_to_name(e));
        return e;
    }

    (void)mdns_instance_name_set(host);
    for (size_t i = 0; i < SERVICES_MAX; i++) {
        if (s_services[i].port != 0) {
            (void)mdns_service_add(NULL, s_services[i].type, "_tcp", s_services[i].port, NULL, 0);
        }
    }

    s_up = true;
    espix_klog(ESPIX_KLOG_INFO, TAG, "advertising %s.local", host);
    return ESP_OK;
}

esp_err_t espix_net_mdns_start(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const esp_err_t e = start();
    xSemaphoreGive(s_lock);
    return e;
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;

    if (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_ETH_GOT_IP) {
        (void)espix_net_mdns_start();
    }
}

esp_err_t espix_net_mdns_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    return esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                               on_ip_event, NULL,
                                               &s_ip_handler);
}
