/*
 * A release's programs, libraries and loader: what the kernel image does not carry.
 *
 * The release has them in one tar with an index beside it. Each file is hashed
 * here first, and only those that differ are fetched, by their range in the tar.
 * See docs/OTA.md.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_net.h"
#include "espix_ota.h"

#define TAG "ota"

#define OS_RELEASE   "/usr/lib/os-release"
#define INDEX_PATH   "/var/lib/espix/files.index"
#define LOADER_FILE  "/boot/loader.bin"     /* goes to its slot and is then deleted */
#define LOADER_DEV   "/dev/ota0"

typedef struct {
    char     sha256[65];
    unsigned offset;
    unsigned size;
    unsigned mode;
    char     package[32];
    char     path[128];
} entry_t;

bool espix_ota_files_current(void)
{
    char build[16];
    return espix_fs_conf_get(OS_RELEASE, "BUILD_ID", build, sizeof(build)) &&
           strcmp(build, espix_build_id()) == 0;
}

static bool exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

/* A program that was removed stays removed; the libraries go everywhere. */
static bool wanted(const entry_t *e)
{
    char prog[48];
    snprintf(prog, sizeof(prog), "/bin/%s", e->package);
    if (strcmp(e->package, "base") != 0 && !exists(prog)) {
        return false;
    }
    return strncmp(e->path, "/etc/", 5) != 0 || !exists(e->path);
}

static bool current(const entry_t *e)
{
    const bool loader = strcmp(e->path, LOADER_FILE) == 0;
    char have[65];
    struct stat st;

    if (!loader && (stat(e->path, &st) != 0 || (size_t)st.st_size != e->size)) {
        return false;
    }
    return espix_net_sha256_file(loader ? LOADER_DEV : e->path, e->size, have) &&
           strcmp(have, e->sha256) == 0;
}

static void make_parents(const char *path)
{
    char dir[sizeof(((entry_t *)0)->path)];
    strlcpy(dir, path, sizeof(dir));
    for (char *p = strchr(dir + 1, '/'); p != NULL; p = strchr(p + 1, '/')) {
        *p = 0;
        mkdir(dir, 0755);
        *p = '/';
    }
}

/* The bootloader stays on the kernel's slot throughout, so an interrupted write is only done again. */
static esp_err_t install_loader(const char *path)
{
    const esp_partition_t *slot = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    esp_err_t e = espix_ota_verify_file(path);
    if (slot == NULL || e != ESP_OK) {
        return slot == NULL ? ESP_ERR_NOT_FOUND : e;
    }

    FILE *f = fopen(path, "rb");
    char *buf = malloc(4096);
    esp_ota_handle_t h = 0;
    e = (f == NULL || buf == NULL) ? ESP_ERR_NO_MEM
                                   : esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &h);
    if (e == ESP_OK) {
        size_t n;
        while (e == ESP_OK && (n = fread(buf, 1, 4096, f)) > 0) {
            e = esp_ota_write(h, buf, n);
        }
        if (e == ESP_OK) {
            e = esp_ota_end(h);         /* verifies the slot */
        } else {
            esp_ota_abort(h);
        }
    }
    free(buf);
    if (f != NULL) {
        fclose(f);
    }
    return e;
}

static esp_err_t install(const char *tar, const entry_t *e,
                         espix_ota_progress_fn progress, void *ctx,
                         char *err, size_t err_len)
{
    espix_fetch_info_t info = { 0 };

    make_parents(e->path);
    const espix_fetch_status_t st = espix_net_fetch_range(tar, e->offset, e->size, e->path,
                                                          e->sha256, progress, ctx, &info);
    if (st != ESPIX_FETCH_OK) {
        snprintf(err, err_len, "%s: %s", e->path,
                 st == ESPIX_FETCH_NO_ROOM  ? "no room"
                 : st == ESPIX_FETCH_IO     ? strerror(info.err)
                 : st == ESPIX_FETCH_BAD_HASH ? "checksum mismatch"
                                            : "cannot fetch it");
        return st == ESPIX_FETCH_NO_ROOM ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    if (strcmp(e->path, LOADER_FILE) != 0) {
        return ESP_OK;
    }

    esp_err_t r = ESP_FAIL;
    for (int i = 0; i < 3 && r != ESP_OK; i++) {
        r = install_loader(e->path);
    }
    unlink(e->path);
    if (r != ESP_OK) {
        snprintf(err, err_len, "the loader's slot did not take it (%s); run upgrade again",
                 esp_err_to_name(r));
    }
    return r;
}

esp_err_t espix_ota_files_update(const espix_ota_manifest_t *m, bool loader_only,
                                 espix_ota_progress_fn progress, void *ctx,
                                 unsigned *changed, char *err, size_t err_len)
{
    *changed = 0;
    err[0] = 0;

    make_parents(INDEX_PATH);
    if (espix_net_fetch(m->files, INDEX_PATH, m->files_sha256, NULL, NULL, NULL) !=
        ESPIX_FETCH_OK) {
        snprintf(err, err_len, "cannot fetch %s", m->files);
        return ESP_ERR_NOT_FOUND;
    }

    struct {
        char    tar[sizeof(m->files) + 32];
        char    line[320];
        entry_t e;
    } *w = heap_caps_calloc_prefer(1, sizeof(*w), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    FILE *f = fopen(INDEX_PATH, "r");
    esp_err_t r = (w != NULL && f != NULL) ? ESP_OK : ESP_FAIL;
    if (r != ESP_OK) {
        snprintf(err, err_len, "cannot read the index");
    }

    /* The tar is the index's neighbour, named on the "tar" line. */
    char *base = NULL;
    if (r == ESP_OK) {
        strlcpy(w->tar, m->files, sizeof(w->tar));
        base = strrchr(w->tar, '/') + 1;
    }

    while (r == ESP_OK && fgets(w->line, sizeof(w->line), f) != NULL) {
        entry_t *const e = &w->e;
        if (sscanf(w->line, "tar %31s", base) == 1) {
            continue;
        }
        if (sscanf(w->line, "%64s %u %u %o %31s %127s", e->sha256, &e->offset, &e->size,
                   &e->mode, e->package, e->path) != 6 || e->path[0] != '/') {
            snprintf(err, err_len, "the index has a line this espix cannot read");
            r = ESP_ERR_INVALID_RESPONSE;
            continue;
        }
        const bool loader = strcmp(e->path, LOADER_FILE) == 0;
        if ((loader_only && !loader) || !wanted(e)) {
            continue;
        }
        if (!current(e)) {
            r = install(w->tar, e, progress, ctx, err, err_len);
            *changed += (r == ESP_OK);
        }
        if (r == ESP_OK && !loader) {
            r = espix_fs_chmod(e->path, e->mode);
            if (r != ESP_OK) {
                snprintf(err, err_len, "%s: cannot set its mode", e->path);
            }
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    free(w);
    unlink(INDEX_PATH);
    return r;
}
