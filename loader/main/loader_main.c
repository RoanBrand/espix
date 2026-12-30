/*
 * espix loader: the app that makes one big kernel slot work.
 *
 * It runs only when the boot target is itself: after a fresh flash, after an
 * upgrade queued a file, and after a kernel failed to confirm and the bootloader
 * fell back. It never downloads -- it reads the state the kernel left in NVS,
 * installs the named /boot file into the kernel slot, points the bootloader at
 * the slot, and reboots. It writes the rootfs only to move it (grow.c).
 *
 * See docs/OTA.md.
 */
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_app_format.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "soc/soc.h"
#if CONFIG_IDF_TARGET_ESP32S3
#include "soc/efuse_reg.h"
#endif

#include "esp_littlefs.h"

#include "espix_gz.h"
#include "espix_ota.h"

#include "loader.h"

#define TAG       "loader"

/*
 * IDF's VFS will not mount at "/" (is_path_prefix_valid requires at least two
 * characters), and the kernel does not register littlefs at a path at all. The
 * loader has no other filesystem, so it mounts the rootfs under a prefix and
 * reaches the images through it.
 */
#define MOUNT_POINT "/fs"
#define BOOT_DIR    MOUNT_POINT "/boot"
#define NVS_NS    "espix_boot"
#define NAME_MAX_ 64

static const esp_partition_t *s_kernel;   /* ota_1 */

static esp_err_t mount_rootfs(void)
{
    const esp_vfs_littlefs_conf_t conf = {
        .base_path              = MOUNT_POINT,
        .partition_label        = "storage",
        .format_if_mount_failed = false,
    };
    const esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cannot mount the rootfs: %s", esp_err_to_name(err));
    }
    return err;
}

static bool state_get(nvs_handle_t h, const char *key, char *out, size_t len)
{
    out[0] = 0;
    size_t l = len;
    return (nvs_get_str(h, key, out, &l) == ESP_OK) && out[0] != 0;
}

static void state_set(nvs_handle_t h, const char *key, const char *val)
{
    if (val != NULL && val[0] != 0) {
        nvs_set_str(h, key, val);
    } else {
        nvs_erase_key(h, key);
    }
    nvs_commit(h);
}

/*
 * Copy a kernel file into the kernel slot. esp_ota_end() runs the image through
 * esp_image_verify(), so a file that is truncated or corrupt is refused here
 * rather than selected.
 */
static esp_err_t install_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "%s: cannot open", path);
        return ESP_ERR_NOT_FOUND;
    }

    esp_ota_handle_t h = 0;
    esp_err_t err = esp_ota_begin(s_kernel, OTA_WITH_SEQUENTIAL_WRITES, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "begin %s: %s", s_kernel->label, esp_err_to_name(err));
        fclose(f);
        return err;
    }

    static char buf[4096];
    size_t done = 0;
    ssize_t n = 0;
    espix_gunzip_t *const z = espix_gunzip_new(f);
    while (err == ESP_OK && (n = (z != NULL) ? espix_gunzip_read(z, buf, sizeof(buf)) : -1) > 0) {
        err = esp_ota_write(h, buf, (size_t)n);
        done += (size_t)n;
    }
    espix_gunzip_free(z);
    fclose(f);
    err = (n < 0) ? ESP_FAIL : err;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "stopped at %u: %s", (unsigned)done, esp_err_to_name(err));
        esp_ota_abort(h);
        return err;
    }

    err = esp_ota_end(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "the image was refused: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "installed %s into %s (%u bytes)", path, s_kernel->label,
             (unsigned)done);
    return esp_ota_set_boot_partition(s_kernel);
}

static void boot_kernel(void)
{
    if (esp_ota_set_boot_partition(s_kernel) != ESP_OK) {
        ESP_LOGE(TAG, "cannot select %s", s_kernel->label);
        return;
    }
    ESP_LOGI(TAG, "selecting %s and restarting", s_kernel->label);
    esp_restart();
}

/*
 * A short banner, so a board watched over UART right after a flash makes it
 * obvious the loader ran between the bootloader and the kernel. The version is
 * the loader's own (loader/version.txt), not the kernel's.
 */
static void banner(void)
{
    const esp_app_desc_t *d = esp_app_get_description();

    /* printf, not ESP_LOGI: the log prefix would run down the left of the logo
     * and wreck it. The activity lines that follow stay on the log. */
    printf("\n"
           "  ___  ___ _ __ (_)_  __\n"
           " / _ \\/ __| '_ \\| \\ \\/ /\n"
           "|  __/\\__ \\ |_) | |>  <    loader %s\n"
           " \\___||___/ .__/|_/_/\\_\\   %s\n"
           "          |_|\n"
           "\n",
           d->version, CONFIG_IDF_TARGET);
}

/*
 * Make storage fill the flash, then restart, so the bootloader reads the table again. A first
 * flash carries the table for the smallest chip an image is for.
 *
 * The size is the one the bootloader was built for, or told when it was flashed: the kernel
 * refuses a partition beyond it.
 */
static void provision(void)
{
    uint32_t flash = 0;
    esp_partition_info_t *table, *last = NULL;
    const size_t n = table_read(&table);
    for (size_t i = 0; i < n; i++) {
        if (last == NULL || table[i].pos.offset > last->pos.offset) {
            last = &table[i];
        }
    }
    if (last == NULL || strncmp((const char *)last->label, "storage", sizeof(last->label)) != 0 ||
        esp_flash_get_size(esp_flash_default_chip, &flash) != ESP_OK ||
        last->pos.offset + last->pos.size >= flash) {
        return;
    }

    ESP_LOGW(TAG, "flash is %u MB; the filesystem gets the rest of it",
             (unsigned)(flash / (1024 * 1024)));
    last->pos.size = flash - last->pos.offset;

    /* Keep running on the old one rather than restart into the same state forever. */
    if (!table_write()) {
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_LOGW(TAG, "partition table written; restarting");
    esp_restart();
}

/* A kernel that did not start may be the one for boards with PSRAM: that needs 8 MB of it, inside the chip. */
static void psram_hint(void)
{
#if CONFIG_IDF_TARGET_ESP32S3
    /* As esptool reads it: 0 none, 1 8 MB, 2 2 MB, 3 16 MB, 4 4 MB. */
    const uint32_t cap = REG_GET_FIELD(EFUSE_RD_MAC_SPI_SYS_4_REG, EFUSE_PSRAM_CAP) |
                         (REG_READ(EFUSE_RD_MAC_SPI_SYS_5_REG) >> 19 & 1) << 2;
    if (cap == 0 || cap == 2 || cap == 4) {
        ESP_LOGW(TAG, "this chip has %s: only espix-s3-nopsram starts on it", (cap == 0) ? "no PSRAM" : "too little PSRAM");
    }
#endif
}

/* Nowhere left to go: say so, slowly, instead of thrashing the slot. */
static void stall(const char *why)
{
    for (;;) {
        ESP_LOGE(TAG, "cannot continue: %s -- reflash the board", why);
        psram_hint();
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

void app_main(void)
{
    nvs_handle_t nvs = 0;
    char good[NAME_MAX_] = {0};
    char pending[NAME_MAX_] = {0};
    char previous[NAME_MAX_] = {0};
    char path[160];

    banner();

    /* Before anything else: make the partition table match the flash we have.
     * This may write it and restart, in which case the next run does the work
     * below. */
    provision();

    /* The loader is running, so it is good: keep the bootloader from marking it
     * aborted and losing it as a fallback target. */
    (void)esp_ota_mark_app_valid_cancel_rollback();

    s_kernel = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                        ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
    if (s_kernel == NULL) {
        stall("no kernel slot in the partition table");
    }
    ESP_LOGI(TAG, "kernel slot %s at 0x%06x", s_kernel->label,
             (unsigned)s_kernel->address);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK || nvs_open(NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) {
        ESP_LOGW(TAG, "no state to read; booting what is already installed");
        boot_kernel();
        return;
    }

    grow_slot(nvs);

    state_get(nvs, "good", good, sizeof(good));
    state_get(nvs, "pending", pending, sizeof(pending));
    state_get(nvs, "previous", previous, sizeof(previous));

    ESP_LOGI(TAG, "state: good='%s' previous='%s' pending='%s'",
             good, previous, pending);

    /* Did the last try fail? Then the kernel slot holds an image that did not
     * confirm, and the good file is what to put back. */
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    const bool failed = (esp_ota_get_state_partition(s_kernel, &st) == ESP_OK) &&
                        (st == ESP_OTA_IMG_ABORTED || st == ESP_OTA_IMG_INVALID);
    if (failed) {
        psram_hint();
    }

    if (mount_rootfs() != ESP_OK) {
        ESP_LOGW(TAG, "no rootfs; booting what is already installed");
        nvs_close(nvs);
        boot_kernel();
        return;
    }
    ESP_LOGI(TAG, "rootfs mounted");

    const char *target = NULL;
    if (failed && good[0] != 0) {
        target = good;
        ESP_LOGW(TAG, "%s did not confirm; restoring %s", s_kernel->label, good);
    } else if (!failed && pending[0] != 0) {
        target = pending;
        ESP_LOGI(TAG, "installing the queued image %s", pending);
    }

    if (target != NULL) {
        /*
         * A name means "a file in /boot", which is how a repository update
         * arrives and why /boot keeps two of them. A path means "install this
         * and keep no copy" -- the local-file path, where the image is wherever
         * it was pushed, /tmp is cleared by the kernel on the next boot, and
         * /boot is not disturbed at all.
         */
        if (target[0] == '/') {
            snprintf(path, sizeof(path), "%s%s", MOUNT_POINT, target);
        } else {
            snprintf(path, sizeof(path), "%s/%s", BOOT_DIR, target);
        }
        /* Every refusal clears pending: a file that cannot be installed now
         * will not be installable at the next boot either. */
        const esp_err_t verr = espix_ota_verify_file(path, s_kernel->size);
        if (verr == ESP_ERR_NOT_FOUND) {
            if (failed) {
                /* Nothing to restore. Do not select a failed slot and loop. */
                stall("the known-good image is missing from /boot");
            }
            ESP_LOGW(TAG, "%s is gone; booting what is installed", path);
            state_set(nvs, "pending", NULL);
        } else if (verr != ESP_OK) {
            ESP_LOGE(TAG, "%s does not verify (%s); not installing it", path,
                     esp_err_to_name(verr));
            if (failed) {
                stall("the known-good image in /boot is corrupt");
            }
            state_set(nvs, "pending", NULL);
        } else if (install_file(path) == ESP_OK) {
            state_set(nvs, "pending", NULL);
            nvs_close(nvs);
            esp_restart();
        } else {
            ESP_LOGE(TAG, "install failed; falling back");
            if (failed) {
                stall("the good image could not be installed");
            }
            state_set(nvs, "pending", NULL);

            /* The slot was erased for it, so put the good image back. */
            snprintf(path, sizeof(path), "%s/%s", BOOT_DIR, good);
            if (good[0] == 0 || strcmp(good, target) == 0 ||
                espix_ota_verify_file(path, s_kernel->size) != ESP_OK || install_file(path) != ESP_OK) {
                stall("the kernel slot was erased and the good image could not "
                      "be put back");
            }
            nvs_close(nvs);
            esp_restart();
        }
    }

    ESP_LOGI(TAG, "nothing queued and nothing to restore");
    nvs_close(nvs);
    boot_kernel();
}
