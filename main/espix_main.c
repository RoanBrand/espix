/*
 * espix boot: what starts, in which order.
 *
 * Each step is a component's own start function, and what a component needs to
 * do at shutdown it registers itself. This table is the one place that knows
 * them all, which keeps the components from having to reach for each other.
 *
 * No step waits for hardware or for a network: one that takes long carries on in
 * a thread of its own.
 */

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "espix_audio.h"
#include "espix_auth.h"
#include "espix_bt.h"
#include "espix_cmds.h"
#include "espix_fault.h"
#include "espix_fs.h"
#include "espix_i2s.h"
#include "espix_kernel.h"
#include "espix_mount.h"
#include "espix_net.h"
#include "espix_ota.h"
#include "espix_pkg.h"
#include "espix_proc.h"
#include "espix_shell.h"
#include "espix_svc.h"
#include "espix_time.h"
#include "espix_usb.h"

#define TAG "boot"

/* How long a network may take before this image counts as good without it. */
#define CONFIRM_WAIT_MS 15000

typedef struct {
    const char *name;
    esp_err_t (*start)(void);
} step_t;

/* What espix cannot run without: a failure panics, and a new image is rolled back. */
static const step_t s_core[] = {
    { "fault",      espix_fault_init },         /* first: it reports a mount that panics */
    { "rootfs",     espix_fs_mount_root },
    { "proc",       espix_proc_init },
    { "auth",       espix_auth_init },
};

static const step_t s_rest[] = {
    { "modes",      espix_fs_stamp_missing },   /* after auth, which writes its files */
    { "ota",        espix_ota_init },
    { "time",       espix_time_init },          /* before net: it waits for the first address */
    { "net",        espix_net_init },
    { "commands",   espix_cmds_register_all },
    { "mount",      espix_mount_init },         /* before usb: it mounts its disks */
    { "usb",        espix_usb_init },
#if CONFIG_ESPIX_AUDIO_SINK_BT_A2DP
    { "a2dp",       espix_bt_audio_sink_register },
#endif
#if CONFIG_ESPIX_I2S
    { "i2s",        espix_i2s_init },
#endif
#if CONFIG_ESPIX_AUDIO_NULL_SINK
    { "null audio", espix_audio_null_sink_register },   /* last, so a real one is the default */
#endif
    { "console",    espix_console_init },
    { "packages",   espix_pkg_init },           /* before services, which may be a package's */
    { "services",   espix_svc_init },           /* last: a unit may use anything above */
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

void app_main(void)
{
    espix_kernel_early_init();

    for (size_t i = 0; i < COUNT(s_core); i++) {
        const esp_err_t err = s_core[i].start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "%s did not start", s_core[i].name);
            ESP_ERROR_CHECK(err);
        }
    }
    for (size_t i = 0; i < COUNT(s_rest); i++) {
        const esp_err_t err = s_rest[i].start();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s: %s; going on without it", s_rest[i].name, esp_err_to_name(err));
        }
    }

    /* The boot is over; what follows needs it to have worked, the network's drivers included. */
    (void)espix_kernel_boot_settled_wait(CONFIRM_WAIT_MS);
    espix_ota_confirm_boot();
    espix_auth_convert_files();
}
