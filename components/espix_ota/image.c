/*
 * Whether a kernel's file is whole. The loader has this file too, and asks again before it erases the slot.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include "esp_app_format.h"
#include "psa/crypto.h"

#include "espix_gz.h"
#include "espix_ota.h"

#define CHUNK 4096
#define SHA   32

static bool take(espix_gunzip_t *z, void *buf, size_t len)
{
    return espix_gunzip_read(z, buf, len) == (ssize_t)len;
}

static esp_err_t verify(espix_gunzip_t *z, uint8_t *buf, size_t max)
{
    const esp_image_header_t *const hdr = (const esp_image_header_t *)buf;
    const size_t size = espix_gunzip_size(z);

    if (size <= CHUNK + SHA || !take(z, buf, CHUNK) || hdr->magic != ESP_IMAGE_HEADER_MAGIC || hdr->hash_appended != 1) {
        return ESP_ERR_INVALID_VERSION;
    }
    if (size > max) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t want[SHA], got[SHA];
    size_t  got_len = 0;
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;

    psa_crypto_init();
    bool ok = psa_hash_setup(&op, PSA_ALG_SHA_256) == PSA_SUCCESS && psa_hash_update(&op, buf, CHUNK) == PSA_SUCCESS;
    for (size_t left = size - CHUNK - SHA; ok && left > 0;) {
        const size_t n = MIN(left, (size_t)CHUNK);
        ok = take(z, buf, n) && psa_hash_update(&op, buf, n) == PSA_SUCCESS;
        left -= n;
    }
    ok = ok && take(z, want, SHA) && psa_hash_finish(&op, got, SHA, &got_len) == PSA_SUCCESS;
    psa_hash_abort(&op);
    return !ok ? ESP_FAIL : (memcmp(want, got, SHA) == 0) ? ESP_OK : ESP_ERR_INVALID_CRC;
}

esp_err_t espix_ota_verify_file(const char *path, size_t max)
{
    FILE *const f = fopen(path, "rb");
    if (f == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    espix_gunzip_t *const z   = espix_gunzip_new(f);
    uint8_t *const        buf = malloc(CHUNK);
    const esp_err_t       e   = (z != NULL && buf != NULL) ? verify(z, buf, max) : ESP_ERR_NO_MEM;

    free(buf);
    espix_gunzip_free(z);
    fclose(f);
    return e;
}
