/*
 * OTA: the kernel keeps images as files and the loader installs them.
 *
 * This side never writes an application slot. It archives the running image
 * into /boot, verifies and queues other images, and records good / previous /
 * pending in NVS for the loader to act on. See docs/OTA.md.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_netif.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "psa/crypto.h"
#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "espix_fs.h"
#include "espix_gz.h"
#include "espix_mem.h"
#include "espix_net.h"
#include "espix_time.h"
#include "espix_kernel.h"
#include "espix_task.h"
#include "espix_ota.h"

#define TAG "ota"

/* One flash sector, and it stays in .bss so a download costs no heap on the
 * path where heap is what runs out. */
#define OTA_CHUNK 4096

#define NVS_NS "espix_boot"

static int semver_cmp(const char *a, const char *b);

/* ------------------------------------------------------------------ */
/* State: what the loader will read                                    */
/* ------------------------------------------------------------------ */

static bool name_get(nvs_handle_t h, const char *key, char *out, size_t len)
{
    out[0] = 0;
    size_t l = len;
    return (nvs_get_str(h, key, out, &l) == ESP_OK) && out[0] != 0;
}

static void name_set(nvs_handle_t h, const char *key, const char *val)
{
    if (val != NULL && val[0] != 0) {
        nvs_set_str(h, key, val);
    } else {
        nvs_erase_key(h, key);
    }
    nvs_commit(h);
}

void espix_ota_self_name(char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return;
    }
    snprintf(buf, len, "espix-%s-%s.bin", espix_version(), espix_build_id());
}

void espix_ota_state(char *good, size_t gl, char *previous, size_t pl,
                     char *pending, size_t nl)
{
    if (good != NULL && gl > 0)      good[0] = 0;
    if (previous != NULL && pl > 0)  previous[0] = 0;
    if (pending != NULL && nl > 0)   pending[0] = 0;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    if (good != NULL)     name_get(h, "good", good, gl);
    if (previous != NULL) name_get(h, "previous", previous, pl);
    if (pending != NULL)  name_get(h, "pending", pending, nl);
    nvs_close(h);
}

bool espix_ota_pending(char *name, size_t len)
{
    char p[ESPIX_OTA_NAME_MAX] = {0};
    espix_ota_state(NULL, 0, NULL, 0, p, sizeof(p));
    if (p[0] == 0) {
        return false;
    }
    if (name != NULL && len > 0) {
        strlcpy(name, p, len);
    }
    return true;
}

bool espix_ota_previous(char *name, size_t len)
{
    char p[ESPIX_OTA_NAME_MAX] = {0};
    espix_ota_state(NULL, 0, p, sizeof(p), NULL, 0);
    if (p[0] == 0) {
        return false;
    }
    if (name != NULL && len > 0) {
        strlcpy(name, p, len);
    }
    return true;
}

/* Keep the named files; drop every other archived image, and copies that were
 * cut short. Steady state is two (good + previous), which is what makes room
 * for the next upgrade. */
static void prune_boot(const char *good, const char *previous, const char *pending)
{
    DIR *d = opendir(ESPIX_OTA_BOOT_DIR);
    if (d == NULL) {
        return;
    }

    struct dirent *de;
    char path[320];

    while ((de = readdir(d)) != NULL) {
        const char *n = de->d_name;
        const size_t l = strlen(n);

        const bool cut = strncmp(n, ".espix-", 7) == 0;
        if (!cut && (strncmp(n, "espix-", 6) != 0 || l < 5 ||
                     strcmp(n + l - 4, ".bin") != 0)) {
            continue;
        }
        if ((good != NULL && strcmp(n, good) == 0) ||
            (previous != NULL && strcmp(n, previous) == 0) ||
            (pending != NULL && strcmp(n, pending) == 0)) {
            continue;
        }
        snprintf(path, sizeof(path), ESPIX_OTA_BOOT_DIR "/%s", n);
        if (unlink(path) == 0) {
            espix_klog(ESPIX_KLOG_INFO, TAG, "dropped the old image %s", n);
        }
    }
    closedir(d);
}

/* Whether kernels are kept packed: this chip has the memory for it, and its loader can unpack them. */
static bool packs(void)
{
    const esp_partition_t *const loader = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    esp_app_desc_t d;

    return ESPIX_GZIP && loader != NULL && esp_ota_get_partition_description(loader, &d) == ESP_OK &&
           semver_cmp(d.version, "0.4.0") >= 0;
}

/* The room a kernel of `size` bytes takes in /boot. */
size_t espix_ota_room(size_t size)
{
    return packs() ? ESPIX_GZIP_ROOM(size) : size;
}

/* Copy len bytes of the running slot to part, reporting every 10%. */
static esp_err_t copy_slot(const esp_partition_t *run, uint32_t len,
                           const char *part, const char *name)
{
    FILE *f = fopen(part, "wb");
    if (f == NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "cannot write %s: %s", part,
                   strerror(errno));
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t *buf = malloc(OTA_CHUNK);
    if (buf == NULL) {
        fclose(f);
        unlink(part);
        return ESP_ERR_NO_MEM;
    }
    espix_gzip_t *const z = packs() ? espix_gzip_new(f) : NULL;

    /* Progress every 10% rather than an in-place line -- klog's flusher writes
     * whole lines, so a \r-updating bar would need the console lock for a
     * cosmetic gain. */
    esp_err_t e = ESP_OK;
    uint32_t off = 0;
    uint32_t remain = len;
    uint32_t next_pct = 10;

    while (remain > 0) {
        const size_t n = (remain > OTA_CHUNK) ? OTA_CHUNK : remain;
        if (esp_partition_read(run, off, buf, n) != ESP_OK ||
            !((z != NULL) ? espix_gzip_write(z, buf, n) : fwrite(buf, 1, n, f) == n)) {
            e = ESP_FAIL;
            break;
        }
        off += n;
        remain -= n;

        const uint32_t pct = (uint32_t)((uint64_t)off * 100 / len);
        if (pct >= next_pct) {
            espix_klog(ESPIX_KLOG_INFO, TAG, "archiving %s: %u%%", name,
                       (unsigned)pct);
            next_pct = pct + 10;
        }
    }
    free(buf);
    if (z != NULL && !espix_gzip_end(z)) {
        e = ESP_FAIL;
    }
    if (fclose(f) != 0 && e == ESP_OK) {
        e = ESP_FAIL;
    }
    return e;
}

bool espix_ota_disk_holds(size_t bytes)
{
    espix_fs_info_t fs;
    return espix_fs_stat_root(&fs) != ESP_OK || fs.total_bytes > bytes + fs.total_bytes / 20 + 128 * 1024;
}

/* Room for an archive of `bytes`, leaving 5% of / free: littlefs degrades when full. */
static bool archive_fits(size_t bytes)
{
    espix_fs_info_t fs;
    if (espix_fs_stat_root(&fs) != ESP_OK) {
        return false;
    }
    const size_t free_bytes = fs.total_bytes - fs.used_bytes;
    return free_bytes > bytes + fs.total_bytes / 20;
}

/* Drop the archives confirm would drop anyway: all but good and previous. */
static void prune_strays(void)
{
    char good[ESPIX_OTA_NAME_MAX] = {0};
    char prev[ESPIX_OTA_NAME_MAX] = {0};
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        name_get(h, "good", good, sizeof(good));
        name_get(h, "previous", prev, sizeof(prev));
        nvs_close(h);
    }
    prune_boot(good[0] ? good : NULL, prev[0] ? prev : NULL, NULL);
}

/* Given once this boot's image is confirmed and archived; before that, /boot is still being tidied. */
static SemaphoreHandle_t s_settled;

static void settled_wait(void)
{
    if (s_settled != NULL) {
        xSemaphoreTake(s_settled, portMAX_DELAY);
        xSemaphoreGive(s_settled);
    }
}

size_t espix_ota_slot_size(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    return (run != NULL) ? run->size : 0;
}

esp_err_t espix_ota_grow_slot(size_t size)
{
    const esp_partition_t *loader = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    nvs_handle_t h;

    esp_err_t e = (loader != NULL) ? nvs_open(NVS_NS, NVS_READWRITE, &h) : ESP_ERR_NOT_FOUND;
    if (e != ESP_OK) {
        return e;
    }
    name_set(h, "pending", NULL);
    name_set(h, "slot_err", NULL);
    e = nvs_set_u32(h, "slot", size);
    nvs_close(h);
    return (e == ESP_OK) ? esp_ota_set_boot_partition(loader) : e;
}

bool espix_ota_grow_failed(char *why, size_t len)
{
    nvs_handle_t h;

    why[0] = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        name_get(h, "slot_err", why, len);
        nvs_close(h);
    }
    return why[0] != 0;
}

static bool drop_archive(const char *key)
{
    char name[ESPIX_OTA_NAME_MAX] = {0};
    char path[320];
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    name_get(h, key, name, sizeof(name));
    nvs_close(h);
    snprintf(path, sizeof(path), ESPIX_OTA_BOOT_DIR "/%s", name);
    if (name[0] == 0 || unlink(path) != 0) {
        return false;
    }
    espix_klog(ESPIX_KLOG_INFO, TAG, "dropped %s, the %s image, for room", name, key);
    return true;
}

/* Room for `bytes`, at the cost of the oldest image if need be. */
static bool make_room(size_t bytes)
{
    if (archive_fits(bytes)) {
        return true;
    }
    prune_strays();
    return archive_fits(bytes) ||
           (drop_archive("previous") && archive_fits(bytes));
}

bool espix_ota_make_room(size_t bytes, bool drop_good)
{
    settled_wait();
    return make_room(bytes) ||
           (drop_good && drop_archive("good") && archive_fits(bytes));
}

/* A file of the right size, unpacked. */
static bool archived(const char *path, size_t size)
{
    FILE *const f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }
    espix_gunzip_t *const z = espix_gunzip_new(f);
    const bool same = z != NULL && espix_gunzip_size(z) == size;
    espix_gunzip_free(z);
    fclose(f);
    return same;
}

esp_err_t espix_ota_archive_self(char *name, size_t len)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    espix_ota_self_name(name, len);
    char path[320];
    snprintf(path, sizeof(path), ESPIX_OTA_BOOT_DIR "/%s", name);

    /* Verify against the hash baked into the image before copying it: this is
     * what makes the /boot file a trustworthy restore point rather than a copy
     * of whatever happens to be in the slot. */
    esp_partition_pos_t pos = { .offset = run->address, .size = run->size };
    esp_image_metadata_t meta;
    const esp_err_t verr = esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta);
    if (verr != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s does not verify (%s); not archiving",
                   run->label, esp_err_to_name(verr));
        return verr;
    }

    /* Of no use where the next kernel has no room beside it: that one would have to replace it. */
    const size_t room = espix_ota_room(meta.image_len);
    if (!espix_ota_disk_holds(2 * room)) {
        unlink(path);
        return ESP_ERR_NOT_SUPPORTED;
    }
    /* An older kernel or loader left it plain: packed now, if that takes nothing else's room. */
    struct stat was;
    const bool plain = stat(path, &was) == 0 && (size_t)was.st_size == meta.image_len;
    if (archived(path, meta.image_len) && !(plain && packs() && archive_fits(room))) {
        return ESP_OK;
    }
    if (!make_room(room)) {
        espix_fs_info_t fs = {0};
        (void)espix_fs_stat_root(&fs);
        espix_klog(ESPIX_KLOG_WARN, TAG, "no room to archive %s: %u KB free, "
                   "%u KB needed with 5%% of / kept free", name,
                   (unsigned)((fs.total_bytes - fs.used_bytes) / 1024),
                   (unsigned)((room + fs.total_bytes / 20) / 1024));
        return ESP_ERR_NO_MEM;
    }

    char part[328];
    snprintf(part, sizeof(part), ESPIX_OTA_BOOT_DIR "/.%s.part", name);

    /*
     * Say what is about to happen before it does: this writes a couple of MB to
     * littlefs, which is a visible pause in boot, and a silent pause reads as a
     * hang.
     */
    espix_klog(ESPIX_KLOG_INFO, TAG,
               "archiving this image to /boot/%s (%u bytes); this takes a moment",
               name, (unsigned)meta.image_len);

    /*
     * The slot verified, but the copy is what the loader will write back into
     * it, so the copy is checked too. Measured on an S3: one archive in five had
     * a single bit flipped, and the loader then installed it over the kernel.
     */
    esp_err_t e = ESP_FAIL;
    for (int attempt = 1; attempt <= 3 && e != ESP_OK; attempt++) {
        e = copy_slot(run, meta.image_len, part, name);
        if (e == ESP_OK) {
            e = espix_ota_verify_file(part, meta.image_len);
            if (e != ESP_OK) {
                espix_klog(ESPIX_KLOG_ERROR, TAG,
                           "the copy of %s does not verify (%s), attempt %d of 3",
                           name, esp_err_to_name(e), attempt);
            }
        }
    }
    if (e != ESP_OK || rename(part, path) != 0) {
        unlink(part);
        espix_klog(ESPIX_KLOG_ERROR, TAG, "could not archive %s", name);
        return ESP_FAIL;
    }

    struct stat st;
    espix_klog(ESPIX_KLOG_INFO, TAG, "archived %s (%u bytes)", name,
               (stat(path, &st) == 0) ? (unsigned)st.st_size : 0);
    return ESP_OK;
}

static void confirm(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;

    if (run == NULL || esp_ota_get_state_partition(run, &st) != ESP_OK) {
        return;                         /* no otadata; nothing to confirm */
    }

    char self[ESPIX_OTA_NAME_MAX];
    espix_ota_self_name(self, sizeof(self));

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        char good[ESPIX_OTA_NAME_MAX] = {0};
        char prev[ESPIX_OTA_NAME_MAX] = {0};

        name_get(h, "good", good, sizeof(good));
        name_get(h, "previous", prev, sizeof(prev));

        if (strcmp(good, self) != 0) {
            /* A new image is running: what was good becomes the rollback
             * target, unless this is the very first boot and there was none. */
            name_set(h, "previous", (good[0] != 0) ? good : prev);
            name_set(h, "good", self);
            prune_boot(self, (good[0] != 0) ? good : prev, NULL);
        }
        nvs_close(h);
    }

    if (st == ESP_OTA_IMG_PENDING_VERIFY || st == ESP_OTA_IMG_NEW) {
        const esp_err_t e = esp_ota_mark_app_valid_cancel_rollback();
        espix_klog(e == ESP_OK ? ESPIX_KLOG_INFO : ESPIX_KLOG_ERROR, TAG,
                   "%s: %s", run->label,
                   (e == ESP_OK) ? "confirmed; rollback cancelled"
                                 : esp_err_to_name(e));
    }
}

void espix_ota_confirm_boot(void)
{
    if (s_settled == NULL) {
        return;                         /* one slot: nothing to confirm or restore */
    }
    confirm();

    /* After the prune, which may have made the room. */
    char self[ESPIX_OTA_NAME_MAX];
    if (espix_fs_root_state() != ESPIX_FS_ROOT_RW) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "no writable rootfs; this image is not archived in /boot");
    } else {
        const esp_err_t err = espix_ota_archive_self(self, sizeof(self));
        if (err == ESP_OK) {
            espix_klog(ESPIX_KLOG_INFO, TAG, "running %s, archived as /boot/%s",
                       espix_ota_running_slot_name(), self);
        } else if (err == ESP_ERR_NOT_SUPPORTED) {
            espix_klog(ESPIX_KLOG_INFO, TAG, "/ is too small to keep a copy of the kernel");
        } else {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "this image is not archived in /boot; rollback will not "
                       "have it");
        }
    }
    xSemaphoreGive(s_settled);
}

/* ------------------------------------------------------------------ */
/* Handing an image to the loader                                      */
/* ------------------------------------------------------------------ */

esp_err_t espix_ota_download(const char *url, const char *name,
                             const char *expect_sha256,
                             espix_ota_progress_fn progress, void *ctx,
                             char *err, size_t err_len)
{
    if (err != NULL && err_len > 0) {
        err[0] = 0;
    }
    if (url == NULL || name == NULL || name[0] == 0 ||
        strchr(name, '/') != NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!espix_ota_available()) {
        if (err != NULL) {
            snprintf(err, err_len, "this image has no loader slot to install from");
        }
        return ESP_ERR_NOT_FOUND;
    }
    settled_wait();

    /*
     * The transfer is espix_net_fetch(): the same code the shell's `fetch` and
     * the launcher's first-run data use. That is the point of it -- the redirect
     * rules, the space check and the certificate bundle are one place rather
     * than one per caller, and a second copy would be the copy nobody remembered
     * to fix. What is left here is what is actually OTA's: where the file goes,
     * and what a failure is called.
     */
    char path[320];
    snprintf(path, sizeof(path), ESPIX_OTA_BOOT_DIR "/%s", name);

    espix_fetch_info_t info = { 0 };
    const size_t len = strlen(url);
    const bool   gz  = len > 3 && strcmp(url + len - 3, ".gz") == 0;
    const espix_fetch_status_t st = (packs() && !gz ? espix_net_fetch_packed : espix_net_fetch)(
        url, path, expect_sha256, progress, ctx, &info);

    switch (st) {
    case ESPIX_FETCH_OK:
        if (err != NULL) {
            snprintf(err, err_len, "downloaded %s (%u bytes)", name,
                     (unsigned)info.written);
        }
        return ESP_OK;

    case ESPIX_FETCH_NO_ROOM:
        /* The one refusal a user can act on, so it names the number rather than
         * saying "out of space" and leaving them to find the hole. */
        if (err != NULL) {
            snprintf(err, err_len, "no room: %u bytes free on /",
                     (unsigned)info.free_now);
        }
        return ESP_ERR_NO_MEM;

    case ESPIX_FETCH_BAD_HASH:
        if (err != NULL) {
            snprintf(err, err_len, "checksum mismatch: expected %.12s...",
                     expect_sha256);
        }
        return ESP_ERR_INVALID_CRC;

    case ESPIX_FETCH_NO_NET:
        if (err != NULL) {
            if (info.http_status > 0) {
                snprintf(err, err_len, "%s: the server answered HTTP %d", url,
                         info.http_status);
            } else {
                snprintf(err, err_len, "cannot reach %s", url);
            }
        }
        return ESP_ERR_NOT_FOUND;

    default:
        if (err != NULL) {
            snprintf(err, err_len, "cannot write %s", path);
        }
        return ESP_FAIL;
    }
}

esp_err_t espix_ota_adopt(const char *path, char *name, size_t len,
                          char *err, size_t err_len)
{
    if (err != NULL && err_len > 0) {
        err[0] = 0;
    }
    if (path == NULL || name == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    settled_wait();

    const char *base = strrchr(path, '/');
    base = (base != NULL) ? base + 1 : path;
    if (base[0] == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    char dst[320];
    snprintf(dst, sizeof(dst), ESPIX_OTA_BOOT_DIR "/%s", base);
    strlcpy(name, base, len);

    if (strcmp(path, dst) == 0) {
        return ESP_OK;                  /* already where the loader looks */
    }

    /*
     * Move when we can. The image normally arrives on the same littlefs
     * (/tmp/espix.bin) as /boot, and rename is atomic and needs no free space --
     * where the copy below needs the whole image's worth, which is what made an
     * OTA fail on a nearly-full filesystem. A source on another filesystem
     * (upgrade --file pointed at a mounted disk) still falls through to a copy.
     */
    if (rename(path, dst) == 0) {
        if (err != NULL) {
            snprintf(err, err_len, "adopted %s (moved)", name);
        }
        return ESP_OK;
    }

    FILE *in = fopen(path, "rb");
    if (in == NULL) {
        if (err != NULL) {
            snprintf(err, err_len, "%s: %s", path, strerror(errno));
        }
        return ESP_ERR_NOT_FOUND;
    }
    FILE *out = fopen(dst, "wb");
    if (out == NULL) {
        fclose(in);
        if (err != NULL) {
            snprintf(err, err_len, "cannot write %s: %s", dst, strerror(errno));
        }
        return ESP_ERR_NOT_FOUND;
    }

    static char buf[OTA_CHUNK];
    size_t n, done = 0;
    esp_err_t e = ESP_OK;

    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            e = ESP_ERR_NO_MEM;
            break;
        }
        done += n;
    }
    if (ferror(in)) {
        e = ESP_FAIL;
    }
    fclose(in);
    if (fclose(out) != 0 && e == ESP_OK) {
        e = ESP_FAIL;
    }

    if (e != ESP_OK || done == 0) {
        unlink(dst);
        if (err != NULL) {
            snprintf(err, err_len, "%s", (done == 0) ? "the file is empty"
                                                     : "the copy failed");
        }
        return (e != ESP_OK) ? e : ESP_FAIL;
    }

    if (err != NULL) {
        snprintf(err, err_len, "adopted %s (%u bytes)", name, (unsigned)done);
    }
    return ESP_OK;
}

esp_err_t espix_ota_queue(const char *name, char *err, size_t err_len)
{
    if (err != NULL && err_len > 0) {
        err[0] = 0;
    }
    if (name == NULL || name[0] == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    settled_wait();

    const esp_partition_t *loader = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (loader == NULL) {
        if (err != NULL) {
            snprintf(err, err_len, "the partition table has no loader slot (ota1)");
        }
        return ESP_ERR_NOT_FOUND;
    }

    /*
     * A name means a file in /boot, which is where a repository update is
     * adopted. An absolute path is the local-install case: the loader reads it
     * from where it already is, nothing is copied into /boot, and the two
     * retained copies there are left alone.
     */
    char path[320];
    if (name[0] == '/') {
        snprintf(path, sizeof(path), "%s", name);
    } else {
        snprintf(path, sizeof(path), ESPIX_OTA_BOOT_DIR "/%s", name);
    }
    const esp_err_t verr = espix_ota_verify_file(path, espix_ota_slot_size());
    if (verr == ESP_ERR_NOT_FOUND) {
        if (err != NULL) {
            snprintf(err, err_len, "%s: %s", path, strerror(errno));
        }
        return verr;
    }
    if (verr == ESP_ERR_INVALID_SIZE) {
        if (err != NULL) {
            snprintf(err, err_len, "%s is damaged, or larger than this board's kernel slot", path);
        }
        return verr;
    }
    if (verr != ESP_OK) {
        /* Refused here, because the loader writes the kernel slot from it. */
        if (err != NULL) {
            snprintf(err, err_len, "%s does not verify (%s): not a complete, "
                     "intact image", path, esp_err_to_name(verr));
        }
        return verr;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        if (err != NULL) {
            snprintf(err, err_len, "cannot record the pending image");
        }
        return ESP_FAIL;
    }
    name_set(h, "pending", name);
    nvs_close(h);

    const esp_err_t e = esp_ota_set_boot_partition(loader);
    if (e != ESP_OK) {
        /* Do not leave a pending image the loader will never be asked about. */
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            name_set(h, "pending", NULL);
            nvs_close(h);
        }
        if (err != NULL) {
            snprintf(err, err_len, "cannot select the loader to boot: %s",
                     esp_err_to_name(e));
        }
        return e;
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "queued %s for the loader", name);
    if (err != NULL) {
        snprintf(err, err_len, "queued %s", name);
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* The slot table, for upgrade --slots                                 */
/* ------------------------------------------------------------------ */

bool espix_ota_enabled(void)
{
    return CONFIG_ESPIX_OTA_ENABLED;
}

bool espix_ota_available(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                    ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL) != NULL;
}

static const char *short_name(uint8_t subtype, const char *label)
{
    switch (subtype) {
    case ESP_PARTITION_SUBTYPE_APP_FACTORY: return "factory";
    case ESP_PARTITION_SUBTYPE_APP_OTA_0:   return "ota0";
    case ESP_PARTITION_SUBTYPE_APP_OTA_1:   return "ota1";
    default:                                return label;
    }
}

static void sha_prefix(const esp_app_desc_t *d, char *out, size_t len)
{
    snprintf(out, len, "%02x%02x%02x%02x%02x",
             d->app_elf_sha256[0], d->app_elf_sha256[1], d->app_elf_sha256[2],
             d->app_elf_sha256[3], d->app_elf_sha256[4]);
    if (strlen(out) > 9) {
        out[9] = 0;
    }
}

size_t espix_ota_slots(espix_ota_slot_t *out, size_t n)
{
    if (out == NULL || n == 0) {
        return 0;
    }

    size_t count = 0;

    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP,
                                                     ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (; it != NULL && count < n; it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        espix_ota_slot_t *slot = &out[count];

        memset(slot, 0, sizeof(*slot));
        strlcpy(slot->name, short_name(p->subtype, p->label), sizeof(slot->name));
        slot->offset = p->address;
        slot->size   = p->size;

        esp_ota_img_states_t st;
        slot->state = (esp_ota_get_state_partition(p, &st) == ESP_OK) ? (int)st : -1;

        strlcpy(slot->role, "kernel", sizeof(slot->role));

        esp_app_desc_t desc;
        if (esp_ota_get_partition_description(p, &desc) == ESP_OK) {
            /* The loader is the only app whose IDF project is not "espix"; that
             * is a more honest discriminator than the partition's position. */
            if (strcmp(desc.project_name, "espix_loader") == 0) {
                strlcpy(slot->role, "loader", sizeof(slot->role));
            }
            strlcpy(slot->version, desc.version, sizeof(slot->version));
            sha_prefix(&desc, slot->build, sizeof(slot->build));
        }
        count++;
    }
    if (it != NULL) {
        esp_partition_iterator_release(it);
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* The update repo                                                     */
/* ------------------------------------------------------------------ */

#define OTA_CONF_PATH "/etc/espix.conf"
#define MANIFEST_MAX  ESPIX_SIZE(16384, 6144)

const char *espix_ota_source(void)
{
    /*
     * Read every time rather than caching for the boot: /etc/espix.conf is meant
     * to be hand-editable and take effect on the next command, the way
     * /etc/wifi.conf does. It is a few hundred bytes off littlefs.
     */
    static char url[256];

    char conf[256] = {0};

    /* An override is a whole URL, for pinning a version or a dev server.
     * Otherwise one base serves every target: the device asks for the manifest
     * filed under the board it is. */
    if (espix_fs_conf_get(OTA_CONF_PATH, "ota.url", conf, sizeof(conf)) &&
        conf[0] != '\0') {
        strlcpy(url, conf, sizeof(url));
    } else {
        snprintf(url, sizeof(url), "%s/espix-ota.json",
                 CONFIG_ESPIX_OTA_BASE_URL);
    }
    return url;
}

/*
 * A string field of a flat JSON object, matched on the quoted key so that
 * "version" cannot be found inside "min_version". Enough for a manifest this
 * project also writes: no nesting, no escapes, no allocations.
 */
static bool json_string(const char *json, const char *quoted_key,
                        char *out, size_t len)
{
    const char *p = strstr(json, quoted_key);
    if (p == NULL) {
        return false;
    }
    p += strlen(quoted_key);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != ':') {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;

    size_t i = 0;
    while (*p != '\0' && *p != '"' && i + 1 < len) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return true;
}

/* -1, 0 or 1; a missing component counts as zero, so "0.4" equals "0.4.0". */
static int semver_cmp(const char *a, const char *b)
{
    for (int i = 0; i < 3; i++) {
        char *ea;
        char *eb;
        const long x = strtol(a, &ea, 10);
        const long y = strtol(b, &eb, 10);
        if (x != y) {
            return (x < y) ? -1 : 1;
        }
        a = (*ea == '.') ? ea + 1 : ea;
        b = (*eb == '.') ? eb + 1 : eb;
    }
    return 0;
}

espix_ota_update_t espix_ota_compare(const char *version, const char *build)
{
    const int c = semver_cmp(version, espix_version());
    if (c > 0) {
        return ESPIX_OTA_UPDATE_AVAILABLE;
    }
    if (c < 0) {
        return ESPIX_OTA_UPDATE_UP_TO_DATE;
    }

    /* Same version. A different build is still worth having -- the middle rule
     * in docs/OTA.md, which makes a rebuilt rolling release an update rather
     * than a silent no-op. */
    if (build[0] != '\0' && strncasecmp(build, espix_build_id(), 9) != 0) {
        return ESPIX_OTA_UPDATE_AVAILABLE;
    }
    return ESPIX_OTA_UPDATE_UP_TO_DATE;
}

bool espix_ota_meets_min(const espix_ota_manifest_t *m)
{
    if (m == NULL || m->min_version[0] == '\0') {
        return true;
    }
    return semver_cmp(espix_version(), m->min_version) >= 0;
}

/* Collects the manifest body during perform(), for the same redirect reason as
 * the download sink above. */
typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} body_sink_t;

static esp_err_t on_manifest_data(esp_http_client_event_t *evt)
{
    body_sink_t *s = evt->user_data;

    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0 &&
        s->len + (size_t)evt->data_len < s->cap) {
        memcpy(s->buf + s->len, evt->data, evt->data_len);
        s->len += (size_t)evt->data_len;
        s->buf[s->len] = '\0';
    }
    return ESP_OK;
}

/*
 * Return the object value for quoted_key in a flat top-level object: the text
 * from its '{' through the matching '}'. The manifest is one file for every
 * board, and this is how a device finds its own entry without a JSON library.
 */
static bool json_subobject(const char *json, const char *quoted_key,
                           const char **out, size_t *out_len)
{
    const char *p = strstr(json, quoted_key);
    if (p == NULL) {
        return false;
    }
    p += strlen(quoted_key);
    while (*p != '\0' && *p != ':') {
        p++;
    }
    if (*p != ':') {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != '{') {
        return false;
    }

    const char *start = p;
    int depth = 0;
    bool in_string = false;

    for (; *p != '\0'; p++) {
        if (in_string) {
            if (*p == '\\' && p[1] != '\0') {
                p++;
            } else if (*p == '"') {
                in_string = false;
            }
            continue;
        }
        if (*p == '"') {
            in_string = true;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}' && --depth == 0) {
            *out = start;
            *out_len = (size_t)(p - start + 1);
            return true;
        }
    }
    return false;
}

static esp_err_t manifest_fetch(const char *url, espix_ota_manifest_t *m,
                                char *err, size_t err_len)
{
    if (err != NULL && err_len > 0) {
        err[0] = 0;
    }
    if (url == NULL || m == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(m, 0, sizeof(*m));

    char *buf = espix_any_malloc(MANIFEST_MAX);
    if (buf == NULL) {
        if (err != NULL) {
            snprintf(err, err_len, "no memory for the manifest (%u KiB internal free)",
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
        }
        return ESP_ERR_NO_MEM;
    }

    buf[0] = '\0';
    body_sink_t sink = { .buf = buf, .cap = MANIFEST_MAX };

    esp_http_client_config_t cfg = {
        .url                   = url,
        .timeout_ms            = CONFIG_ESPIX_OTA_TIMEOUT_MS,
        .buffer_size           = 1024,
        .buffer_size_tx        = 2048,
        .keep_alive_enable     = true,
        .event_handler         = on_manifest_data,
        .user_data             = &sink,
        .max_redirection_count = 5,
    };
    if (strncmp(url, "https://", 8) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        free(buf);
        if (err != NULL) {
            snprintf(err, err_len, "cannot start an HTTP client");
        }
        return ESP_FAIL;
    }

    esp_err_t e = esp_http_client_perform(c);
    const int status = esp_http_client_get_status_code(c);
    if (e == ESP_OK && status != 200) {
        if (err != NULL) {
            if (status == 404) {
                snprintf(err, err_len, "no manifest found (HTTP 404)");
            } else {
                snprintf(err, err_len, "%s: the server answered HTTP %d", url, status);
            }
        }
        e = ESP_ERR_NOT_FOUND;
    } else if (e != ESP_OK && err != NULL) {
        const char *why = (e == ESP_ERR_TIMEOUT)      ? "timed out"
                        : (e == ESP_ERR_HTTP_CONNECT) ? "could not connect"
                        : esp_err_to_name(e);
        snprintf(err, err_len, "cannot reach %s: %s", url, why);
    }

    esp_http_client_cleanup(c);

    if (e != ESP_OK) {
        free(buf);
        return e;
    }

    const char *obj = buf;
    char key[40];
    snprintf(key, sizeof(key), "\"%s\"", espix_board());

    const char *sub = NULL;
    size_t sublen = 0;
    if (json_subobject(buf, key, &sub, &sublen)) {
        ((char *)sub)[sublen] = '\0';   /* we own buf */
        obj = sub;
    } else if (strstr(buf, "\"boards\"") != NULL) {
        if (err != NULL) {
            snprintf(err, err_len, "%s: no build for %s", url, espix_board());
        }
        free(buf);
        return ESP_ERR_NOT_FOUND;
    }

    json_string(obj, "\"version\"",     m->version,     sizeof(m->version));
    json_string(obj, "\"build\"",       m->build,       sizeof(m->build));
    json_string(obj, "\"url\"",         m->url,         sizeof(m->url));
    json_string(obj, "\"sha256\"",      m->sha256,      sizeof(m->sha256));
    json_string(obj, "\"min_version\"", m->min_version, sizeof(m->min_version));
    json_string(obj, "\"chip\"",        m->chip,        sizeof(m->chip));
    json_string(obj, "\"files\"",       m->files,       sizeof(m->files));
    json_string(obj, "\"files_sha256\"", m->files_sha256, sizeof(m->files_sha256));
    json_string(obj, "\"via\"",         m->via,         sizeof(m->via));
    char size[16] = {0};
    json_string(obj, "\"size\"", size, sizeof(size));
    m->size = strtoul(size, NULL, 10);
    size[0] = 0;
    json_string(obj, "\"packed\"", size, sizeof(size));
    m->packed = strtoul(size, NULL, 10);
    size[0] = 0;
    json_string(obj, "\"slot\"", size, sizeof(size));
    m->slot = strtoul(size, NULL, 10);
    free(buf);

    if (m->version[0] == '\0') {
        if (err != NULL) {
            snprintf(err, err_len, "%s: the manifest has no version", url);
        }
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (m->url[0] == '\0') {
        if (err != NULL) {
            snprintf(err, err_len, "%s: the manifest has no image URL", url);
        }
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* Refuse a manifest that is not for this device, with a sentence rather
     * than a failed install. An empty field means "any" for older manifests. */
    if (m->board[0] != '\0' && strcmp(m->board, espix_board()) != 0) {
        if (err != NULL) {
            snprintf(err, err_len, "that update is for %s; this is %s",
                     m->board, espix_board());
        }
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (m->chip[0] != '\0' && strcmp(m->chip, espix_target()) != 0) {
        if (err != NULL) {
            snprintf(err, err_len, "that update is for %s silicon; this is %s",
                     m->chip, espix_target());
        }
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

/* A release too new for this espix may name the manifest of one on the way to it. */
esp_err_t espix_ota_manifest_fetch(const char *url, espix_ota_manifest_t *m,
                                   char *err, size_t err_len)
{
    esp_err_t e = manifest_fetch(url, m, err, err_len);
    for (int i = 0; i < 4 && e == ESP_OK && !espix_ota_meets_min(m) && m->via[0] != 0; i++) {
        char *via = strdup(m->via);
        e = (via != NULL) ? manifest_fetch(via, m, err, err_len) : ESP_ERR_NO_MEM;
        free(via);
    }
    return e;
}

/* ------------------------------------------------------------------ */
/* The cached verdict, for the greeting and the periodic check         */
/* ------------------------------------------------------------------ */

#define OTA_STATE_DIR  "/var/lib/espix"
#define OTA_STATE_PATH "/var/lib/espix/update"

static void state_save(const espix_ota_manifest_t *m, esp_err_t e)
{
    mkdir("/var/lib", 0755);
    mkdir(OTA_STATE_DIR, 0755);

    FILE *f = fopen(OTA_STATE_PATH, "w");
    if (f == NULL) {
        return;
    }
    fprintf(f, "# espix update state; written by the last check\n");
    fprintf(f, "checked=%ld\n", (long)time(NULL));
    if (e == ESP_OK && m != NULL) {
        fprintf(f, "version=%s\n", m->version);
        fprintf(f, "build=%s\n", m->build);
        if (m->files[0] != 0) {
            fprintf(f, "files=yes\n");
        }
    } else {
        fprintf(f, "error=%s\n", esp_err_to_name(e));
    }
    fclose(f);
}

/* What the last check found, without the URLs: the greeting reads it on a session's stack. */
typedef struct {
    char   version[32];
    char   build[72];
    bool   files;
    time_t checked;
} state_t;

static bool state_load(state_t *st)
{
    memset(st, 0, sizeof(*st));

    FILE *f = fopen(OTA_STATE_PATH, "r");
    if (f == NULL) {
        return false;
    }

    char line[128];
    while (fgets(line, sizeof(line), f) != NULL) {
        line[strcspn(line, "\r\n")] = 0;
        char *val = strchr(line, '=');
        if (val == NULL) {
            continue;
        }
        *val++ = 0;
        if (strcmp(line, "checked") == 0) {
            st->checked = (time_t)strtol(val, NULL, 10);
        } else if (strcmp(line, "version") == 0) {
            strlcpy(st->version, val, sizeof(st->version));
        } else if (strcmp(line, "build") == 0) {
            strlcpy(st->build, val, sizeof(st->build));
        } else if (strcmp(line, "files") == 0) {
            st->files = true;
        }
    }
    fclose(f);
    return st->version[0] != 0;
}

esp_err_t espix_ota_check(const char *url, espix_ota_manifest_t *m,
                          char *err, size_t err_len)
{
    const esp_err_t e = espix_ota_manifest_fetch(url, m, err, err_len);
    state_save(m, e);
    return e;
}

bool espix_ota_known_update(char *version, size_t len)
{
    state_t st;

    if (!state_load(&st) ||
        espix_ota_compare(st.version, st.build) != ESPIX_OTA_UPDATE_AVAILABLE) {
        return false;
    }
    if (version != NULL && len > 0) {
        strlcpy(version, st.version, len);
    }
    return true;
}

bool espix_ota_known_files(void)
{
    state_t st;

    return state_load(&st) && st.files && strcmp(st.build, espix_build_id()) == 0 &&
           !espix_ota_files_current();
}

#if CONFIG_ESPIX_OTA_AUTO_CHECK

static bool auto_check_enabled(void)
{
    char v[8] = {0};

    if (espix_fs_conf_get(OTA_CONF_PATH, "ota.auto_check", v, sizeof(v))) {
        return !(strcasecmp(v, "off") == 0 ||
                 strcasecmp(v, "no") == 0  ||
                 strcmp(v, "0") == 0);
    }
    return CONFIG_ESPIX_OTA_AUTO_CHECK;
}

/*
 * The check is event-driven: it runs once the network says an address exists,
 * not on a fixed delay, so it costs nothing at boot and does not wait five
 * minutes to notice a link that came up in two. The loop re-reads the routing
 * table itself, so any IP event is only a hint.
 *
 * The interval is measured on the monotonic clock, which NTP cannot move. The
 * stored wall time guards only the across-reboot case, and only while the clock
 * is trustworthy; a device with no time source checks once per boot, which is
 * the honest best a board with no RTC can do.
 */
#define OTA_WAKE_MS (15 * 60 * 1000)

static TaskHandle_t s_check_task;

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)id; (void)data;

    /* The event loop task must not do network work, so this only wakes the
     * checker; a notification arriving while it works is coalesced. */
    if (s_check_task != NULL) {
        xTaskNotifyGive(s_check_task);
    }
}

static void check_task(void *arg)
{
    (void)arg;
    const int64_t period_us =
        (int64_t)CONFIG_ESPIX_OTA_CHECK_PERIOD_S * 1000000LL;
    int64_t last_us = 0;

    for (;;) {
        if (espix_ota_available() && auto_check_enabled()) {
            state_t st;
            char ifname[ESPIX_IF_NAME_MAX];
            uint32_t gw;

            state_load(&st);

            const int64_t now = esp_timer_get_time();
            const bool routed = espix_net_default_route(ifname, sizeof(ifname), &gw);
            bool due = (last_us == 0) || (now - last_us >= period_us);

            if (due && espix_time_is_synced() && st.checked != 0) {
                const long delta = (long)time(NULL) - (long)st.checked;
                /* A negative delta means the clock was reset backwards since
                 * the last check; trust the monotonic interval instead. */
                due = (delta < 0) ||
                      (delta >= CONFIG_ESPIX_OTA_CHECK_PERIOD_S);
            }

            if (routed && due) {
                char err[128];
                espix_ota_manifest_t found;
                const esp_err_t e = espix_ota_check(espix_ota_source(), &found,
                                                    err, sizeof(err));
                last_us = now;
                if (e == ESP_OK) {
                    espix_klog(ESPIX_KLOG_INFO, TAG, "update check: %s available",
                               found.version);
                } else {
                    espix_klog(ESPIX_KLOG_WARN, TAG, "update check: %s", err);
                }
            }
        }

        /* A GOT_IP wakes us; the timeout is the backstop for the 24h re-check
         * and for a route that was already up when we registered. */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(OTA_WAKE_MS));
    }
}

#endif /* CONFIG_ESPIX_OTA_AUTO_CHECK */

esp_err_t espix_ota_init(void)
{
    if (!espix_ota_enabled()) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "OTA support not compiled in");
        return ESP_OK;
    }
    if (!espix_ota_available()) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "OTA is compiled in but there is no loader slot (ota1); "
                   "upgrade will refuse");
        return ESP_OK;
    }

    s_settled = xSemaphoreCreateBinary();
    if (espix_fs_root_state() == ESPIX_FS_ROOT_RW) {
        mkdir(ESPIX_OTA_BOOT_DIR, 0755);
    }

#if CONFIG_ESPIX_OTA_AUTO_CHECK
    /*
     * The default event loop that espix_time and espix_net also want, so that
     * this component's place in the boot order does not decide whether it
     * works -- whichever gets here first creates it.
     */
    const esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "no event loop: %s",
                   esp_err_to_name(loop_err));
    /*
     * PSRAM first: this task spends almost all its life blocked on a timer, and
     * its 8 kB of internal RAM is better spent on the audio codec. Internal is
     * still the fallback.
     */
    } else if (espix_kthread_start(&(const espix_kthread_t){
                   .name = "ota:check", .fn = check_task, .stack = 8192,
                   .priority = tskIDLE_PRIORITY + 1, .core = tskNO_AFFINITY },
                   &s_check_task) != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "no task for the periodic check");
    } else if (esp_event_handler_instance_register(
                   IP_EVENT, ESP_EVENT_ANY_ID, on_ip_event, NULL, NULL) != ESP_OK) {
        espix_klog(ESPIX_KLOG_WARN, TAG,
                   "no IP event handler; the check falls back to polling");
    }
#endif
    return ESP_OK;
}

const char *espix_ota_running_slot_name(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    return (run != NULL) ? short_name(run->subtype, run->label) : "?";
}
