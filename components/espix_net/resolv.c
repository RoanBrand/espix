/* /etc/resolv.conf, for an app whose libc has its own resolver: rewritten when other nameservers arrive. */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_net.h"
#include "espix_net_priv.h"

#define RESOLV_PATH "/etc/resolv.conf"

static void resolv_write(void *arg)
{
    (void)arg;
    uint32_t dns[2];
    const size_t n = espix_net_dns(dns, 2);
    char want[96] = "", have[sizeof(want)] = "", ip[ESPIX_IP4STR_MAX];
    for (size_t i = 0; i < n; i++) {
        strlcat(want, "nameserver ", sizeof(want));
        strlcat(want, espix_net_ip4str(dns[i], ip, sizeof(ip)), sizeof(want));
        strlcat(want, "\n", sizeof(want));
    }

    FILE *f = fopen(RESOLV_PATH, "r");
    if (f != NULL) {
        have[fread(have, 1, sizeof(have) - 1, f)] = '\0';
        fclose(f);
    }
    if (n > 0 && strcmp(want, have) != 0) {
        char tmp[32];
        f = espix_fs_replace_open(RESOLV_PATH, tmp, sizeof(tmp));
        if (f != NULL) {
            (void)fputs(want, f);       /* a failure is the close's too */
        }
        if (f == NULL || espix_fs_replace_close(f, tmp, RESOLV_PATH) != ESP_OK) {
            espix_klog(ESPIX_KLOG_WARN, "net", "cannot write %s", RESOLV_PATH);
        }
    }
    vTaskDelete(NULL);
}

/* From the event task, whose stack is too small for a file; and a flash write needs one in internal RAM. */
void espix_net_resolv_update(void)
{
    if (espix_fs_root_state() == ESPIX_FS_ROOT_RW) {
        (void)xTaskCreate(resolv_write, "resolv", 4096, NULL, 2, NULL);
    }
}
