/*
 * OTA: kernels are files, and the loader installs them.
 *
 * The kernel never writes an application slot -- it cannot write the one it is
 * running from, and with a single kernel slot there is no other. Instead it
 * keeps images as files under /boot, records which is good, previous and
 * pending in NVS, and hands over to the loader (ota_1) when something needs
 * installing. The loader does the flash write. See docs/OTA.md.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESPIX_OTA_NAME_MAX  64
#define ESPIX_OTA_BOOT_DIR  "/boot"

typedef struct {
    char     name[16];                  /* "ota0", "ota1", "factory" */
    char     role[8];                   /* "kernel" or "loader" */
    char     version[32];               /* from the slot's app descriptor */
    char     build[72];                 /* its espix build id, if any */
    uint32_t offset;
    uint32_t size;
    int      state;                     /* esp_ota_img_states_t, or -1 */
} espix_ota_slot_t;

bool   espix_ota_enabled(void);
bool   espix_ota_available(void);
esp_err_t espix_ota_init(void);

/* The name this running image should have under /boot. */
void   espix_ota_self_name(char *buf, size_t len);

/* "ota0" / "ota1" / "factory" for the partition we booted from. */
const char *espix_ota_running_slot_name(void);

/*
 * Make sure /boot holds this running image, verified against the hash baked
 * into the slot, and record it as good. Called on every boot; cheap when the
 * file is already there.
 */
esp_err_t espix_ota_archive_self(char *name, size_t len);

/* The NVS triad, for the greeting and for --slots. */
void   espix_ota_state(char *good, size_t gl,
                       char *previous, size_t pl,
                       char *pending, size_t nl);

/* Application partitions, for --slots. */
size_t espix_ota_slots(espix_ota_slot_t *out, size_t n);

/* ------------------------------------------------------------------ */
/* Handing an image to the loader                                      */
/* ------------------------------------------------------------------ */

/* As espix_fetch_progress_fn: the destination is passed so one reporter can
 * serve several files, which is what a caller watching a queue wants. */
typedef void (*espix_ota_progress_fn)(void *ctx, const char *path,
                                      size_t done, size_t total);

/* Download url into /boot/<name>, then check it against expect_sha256. */
esp_err_t espix_ota_download(const char *url, const char *name,
                             const char *expect_sha256,
                             espix_ota_progress_fn progress, void *ctx,
                             char *err, size_t err_len);

/*
 * Check a kernel's file, which may be a gzip one, on its own: esptool appends the SHA-256 of
 * everything before it. ESP_ERR_INVALID_CRC is a file whose bytes have changed, ESP_ERR_INVALID_VERSION
 * not a kernel, ESP_ERR_INVALID_SIZE one of more than max bytes, unpacked.
 */
esp_err_t espix_ota_verify_file(const char *path, size_t max);

/* Record name as pending and select the loader; the caller then reboots. The
 * file is verified first: the loader writes the kernel slot from it. */
esp_err_t espix_ota_queue(const char *name, char *err, size_t err_len);

/* Name one of these, if set. */
bool   espix_ota_pending(char *name, size_t len);
bool   espix_ota_previous(char *name, size_t len);

/* Copy a local file into /boot under its own basename. --file. */
esp_err_t espix_ota_adopt(const char *path, char *name, size_t len,
                          char *err, size_t err_len);

/* ------------------------------------------------------------------ */
/* The update repo                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    char version[32];
    char build[72];
    char url[256];
    char sha256[72];
    char min_version[32];
    char via[256];                      /* manifest to go by when min_version is not met */
    char board[24];                     /* "s3-n16r8"; empty means "any" */
    char chip[16];                      /* "esp32s3"; empty means "any" */
    size_t size;                        /* the image's; 0 when it does not say */
    size_t packed;                      /* of the file at url, when that is a gzip one */
    size_t slot;                        /* the kernel slot its layout has; 0 likewise */
    char files[256];                    /* index of the release's files; empty for none */
    char files_sha256[72];
} espix_ota_manifest_t;                 /* over 1 KB: not for a stack */

typedef enum {
    ESPIX_OTA_UPDATE_UP_TO_DATE = 0,
    ESPIX_OTA_UPDATE_AVAILABLE,
    ESPIX_OTA_UPDATE_UNKNOWN,
} espix_ota_update_t;

const char *espix_ota_source(void);
esp_err_t espix_ota_manifest_fetch(const char *url, espix_ota_manifest_t *m,
                                   char *err, size_t err_len);
espix_ota_update_t espix_ota_compare(const char *version, const char *build);
bool espix_ota_meets_min(const espix_ota_manifest_t *m);
esp_err_t espix_ota_check(const char *url, espix_ota_manifest_t *m,
                          char *err, size_t err_len);
bool espix_ota_known_update(char *version, size_t len);

/* The kernel slot's size, which an image has to fit. */
size_t espix_ota_slot_size(void);

/* Have the loader make it `size` bytes at the next restart, by moving /. When it could not, the
 * second says why. */
esp_err_t espix_ota_grow_slot(size_t size);
bool espix_ota_grow_failed(char *why, size_t len);

/* The room a kernel of `size` bytes takes in /boot, where it is packed if this board can. */
size_t espix_ota_room(size_t size);

/* Whether / could hold `bytes` of kernels at all, with the system's own files on it. */
bool espix_ota_disk_holds(size_t bytes);

/* Make room on / for a download of `bytes`, dropping the previous image, and with `drop_good` the
 * running one's archive too, which leaves nothing to roll back to. */
bool espix_ota_make_room(size_t bytes, bool drop_good);

/* Whether /bin and /lib are this kernel's release's (/usr/lib/os-release says whose they are). */
bool espix_ota_files_current(void);

/* The last check found the files of the running release, and they are not installed. */
bool espix_ota_known_files(void);

/* Bring the programs that are installed, the libraries and the loader to the release's, or only
 * the loader: it goes before a kernel, which may count on what it can do. */
esp_err_t espix_ota_files_update(const espix_ota_manifest_t *m, bool loader_only,
                                 espix_ota_progress_fn progress, void *ctx,
                                 unsigned *changed, char *err, size_t err_len);

/* Confirm this image: roll the NVS triad, prune /boot, cancel rollback, and
 * archive the image if /boot has no copy. An upgrade waits for this. */
void espix_ota_confirm_boot(void);

#ifdef __cplusplus
}
#endif
