/*
 * Fetching a file over HTTP(S).
 *
 * One implementation, deliberately. `upgrade` installs a kernel image through
 * here and `fetch` downloads anything else, because underneath they are the same
 * operation with different trust afterwards: stream a body into a file, refuse
 * when it will not fit, verify it when the caller knows a digest, and rename it
 * into place so an interrupted transfer never leaves something that looks whole.
 * A second copy would be a second thing to fix the day the redirect or the TLS
 * rules change -- and it would be the copy nobody remembered to fix.
 *
 * It is also where the network policy lives. None of this is reachable from an
 * app: what a program needs off the network is declared in a manifest, and
 * espix_appdata_ensure() is what reads that, so a program still cannot open a
 * connection even though the thing that installed it can. The HTTP and TLS
 * stacks are the ones espix already links -- esp_http_client over mbedtls, with
 * the certificate bundle `upgrade` uses -- so a download costs RAM only while
 * it runs and nothing at all when it is idle.
 *
 * The space check is not tidiness. This filesystem also holds the kernel the
 * board booted from, and filling it does not fail cleanly at the end: it leaves
 * a filesystem with no room to write the config that would tidy up next boot.
 * So the room is measured before the first byte and again against the server's
 * Content-Length, and every caller is handed enough to say where room usually
 * comes from -- on this system, an old kernel still sitting in /boot.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

#include "espix_fs.h"
#include "espix_gz.h"
#include "espix_kernel.h"
#include "espix_mem.h"
#include "espix_net.h"
#include "espix_task.h"
#include "espix_time.h"

#define TAG "fetch"

#define BAD_DATE (MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE)

/* IDF's check against the bundle, which esp_crt_bundle_attach() sets; it is in no header. */
int esp_crt_verify_callback(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags);

static int trust_verify(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    /* A board that does not know the time can still update. */
    if (!espix_time_is_synced()) {
        *flags &= ~BAD_DATE;
    }
    const int rc = esp_crt_verify_callback(ctx, crt, depth, flags);

    if (*flags & BAD_DATE) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "refused: a certificate is valid from %04d-%02d-%02d to %04d-%02d-%02d, by this clock not today",
                   crt->valid_from.year, crt->valid_from.mon, crt->valid_from.day,
                   crt->valid_to.year, crt->valid_to.mon, crt->valid_to.day);
    }
    return rc;
}

esp_err_t espix_net_tls_trust(void *conf)
{
    const esp_err_t err = esp_crt_bundle_attach(conf);

    if (err == ESP_OK && conf != NULL) {
        mbedtls_ssl_conf_verify(conf, trust_verify, NULL);
    }
    return err;
}

/*
 * Leave the filesystem room to be a filesystem. One that writes its last byte
 * cannot write anything else, including the message that would have explained
 * what went wrong.
 */
#define FETCH_RESERVE (64 * 1024)

/* Hashing is streamed, so one chunk is enough and it comes from the heap: the
 * task that fetches may be an app's, with a stack that cannot spare 4 KB. */
#define HASH_CHUNK 4096

typedef struct {
    FILE                   *f;
    espix_gzip_t           *z;          /* packs what goes into f, or NULL */
    const char             *path;       /* for the progress reports */
    size_t                  done;
    size_t                  total;      /* Content-Length, 0 if it did not say */
    size_t                  limit;      /* bytes we may write */
    bool                    too_big;
    bool                    io_error;
    espix_fetch_progress_fn progress;
    void                   *ctx;
} fetch_sink_t;

static esp_err_t fetch_event(esp_http_client_event_t *evt)
{
    fetch_sink_t *s = evt->user_data;

    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key != NULL &&
        evt->header_value != NULL &&
        strcasecmp(evt->header_key, "Content-Length") == 0) {
        /*
         * Refused here rather than at the end, because the point of knowing the
         * size is not to report it -- it is to stop before writing four
         * megabytes into a three megabyte hole and leaving the filesystem full.
         */
        s->total = (size_t)strtoul(evt->header_value, NULL, 10);
        if ((s->z != NULL ? ESPIX_GZIP_ROOM(s->total) : s->total) > s->limit) {
            s->too_big = true;
            return ESP_FAIL;            /* aborts the transfer */
        }
    } else if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        if ((s->z != NULL ? espix_gzip_size(s->z) : s->done) + (size_t)evt->data_len > s->limit) {
            s->too_big = true;          /* no Content-Length, or it lied */
            return ESP_FAIL;
        }
        if (!((s->z != NULL) ? espix_gzip_write(s->z, evt->data, (size_t)evt->data_len)
                             : fwrite(evt->data, 1, (size_t)evt->data_len, s->f) == (size_t)evt->data_len)) {
            s->io_error = true;
            return ESP_FAIL;
        }
        s->done += (size_t)evt->data_len;
        if (s->progress != NULL) {
            s->progress(s->ctx, s->path, s->done, s->total);
        }
    }
    return ESP_OK;
}

#define TRANSFER_STACK ESPIX_SIZE(8192, 6144)   /* a TLS handshake used 3.3 KB; packing takes 2.5 on top */

typedef struct {
    esp_http_client_handle_t client;
    esp_err_t                err;
    espix_task_exit_t        exit;
} transfer_t;

static void transfer_task(void *arg)
{
    transfer_t *const t = arg;
    t->err = esp_http_client_perform(t->client);
    espix_task_exited(&t->exit);
}

/* On a stack of its own: a TLS handshake needs more than a shell's has left. */
static esp_err_t transfer(esp_http_client_handle_t client)
{
    transfer_t t = { .client = client, .err = ESP_ERR_NO_MEM };

    if (espix_task_exit_init(&t.exit) &&
        espix_kthread_start(&(const espix_kthread_t){
            .name = "fetch", .fn = transfer_task, .arg = &t, .stack = TRANSFER_STACK,
            .priority = uxTaskPriorityGet(NULL), .core = tskNO_AFFINITY,
            .thread = true }, &t.exit.task) == ESP_OK) {
        espix_task_exit_wait(&t.exit, 0);
    }
    espix_task_exit_deinit(&t.exit);
    return t.err;
}

static bool sha256_file(const char *path, size_t max, bool unpack, char out[65])
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }

    espix_gunzip_t *const z   = unpack ? espix_gunzip_new(f) : NULL;
    uint8_t *const        buf = malloc(HASH_CHUNK);

    psa_crypto_init();
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    if (buf == NULL || (unpack && z == NULL) || psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        free(buf);
        espix_gunzip_free(z);
        fclose(f);
        return false;
    }

    bool   ok   = true;
    size_t left = (max > 0) ? max : SIZE_MAX;
    while (ok && left > 0) {
        const size_t  want = (left < HASH_CHUNK) ? left : HASH_CHUNK;
        const ssize_t n    = (z != NULL) ? espix_gunzip_read(z, buf, want) : (ssize_t)fread(buf, 1, want, f);
        if (n <= 0) {
            ok = n == 0;
            break;
        }
        ok = (psa_hash_update(&op, buf, (size_t)n) == PSA_SUCCESS);
        left -= (size_t)n;
    }
    if (ferror(f)) {
        ok = false;
    }
    free(buf);
    espix_gunzip_free(z);
    fclose(f);

    uint8_t mac[32];
    size_t  maclen = 0;
    if (!ok || psa_hash_finish(&op, mac, sizeof(mac), &maclen) != PSA_SUCCESS ||
        maclen != 32) {
        return false;
    }
    for (size_t i = 0; i < 32; i++) {
        sprintf(out + i * 2, "%02x", mac[i]);
    }
    out[64] = 0;
    return true;
}

bool espix_net_sha256_file(const char *path, size_t max, char out[65])
{
    return sha256_file(path, max, false, out);
}

static espix_fetch_status_t fetch(const char *url, size_t offset, size_t length,
                                  const char *path, const char *expect_sha256, bool pack,
                                  espix_fetch_progress_fn progress, void *ctx,
                                  espix_fetch_info_t *info)
{
    espix_fetch_info_t local = { 0 };
    if (info == NULL) {
        info = &local;
    }

    if (url == NULL || path == NULL || url[0] == 0 || path[0] == 0) {
        return ESPIX_FETCH_ARG;
    }

    espix_fs_info_t fs;
    if (espix_fs_stat_root(&fs) != ESP_OK) {
        return ESPIX_FETCH_IO;
    }
    info->free_now = fs.total_bytes - fs.used_bytes;
    const size_t limit =
        (info->free_now > FETCH_RESERVE) ? info->free_now - FETCH_RESERVE : 0;

    /*
     * A name of its own for the bytes while they arrive. Writing straight over
     * the destination would make an interrupted fetch indistinguishable from a
     * complete one, which matters most for the file that is read on the very
     * next boot.
     */
    char part[320];
    if (snprintf(part, sizeof(part), "%s.part", path) >= (int)sizeof(part)) {
        return ESPIX_FETCH_ARG;
    }

    FILE *f = fopen(part, "wb");
    if (f == NULL) {
        /* Kept because the caller can say something useful about it: EACCES on
         * a system path means "install it with the privilege to write there",
         * which is a different instruction from "the filesystem is broken". */
        info->err = (errno != 0) ? errno : EIO;
        return ESPIX_FETCH_IO;
    }

    fetch_sink_t sink = { .f = f, .path = path, .limit = limit,
                          .progress = progress, .ctx = ctx };

    esp_http_client_config_t cfg = {
        .url                   = url,
        .event_handler         = fetch_event,
        .user_data             = &sink,
        .timeout_ms            = 30000,
        .buffer_size           = 4096,
        /*
         * The request line is built in buffer_size_tx, whose default is 512 --
         * too short for a redirect target, which is how a file host answers.
         */
        .buffer_size_tx        = 2048,
        .keep_alive_enable     = false,
        .max_redirection_count = 5,
        /* esp_http_client follows 3xx inside perform(); a raw file host 302s. */
        .disable_auto_redirect = false,
    };
    if (strncmp(url, "https://", 8) == 0) {
        /* The same trust store `upgrade` uses -- one bundle, not two. */
        cfg.crt_bundle_attach = espix_net_tls_trust;
    }

    /* Through the redactor: an update URL carries a password in its query. */
    char safe[256];
    espix_net_redact_url(url, safe, sizeof(safe));
    espix_klog(ESPIX_KLOG_INFO, TAG, "fetching %s (%u KiB free)", safe,
               (unsigned)(info->free_now / 1024));

    sink.z = pack ? espix_gzip_new(f) : NULL;
    if (pack && sink.z == NULL) {
        info->err = ENOMEM;
        fclose(f);
        remove(part);
        return ESPIX_FETCH_IO;
    }

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        if (pack) {
            espix_gzip_end(sink.z);
        }
        fclose(f);
        remove(part);
        return ESPIX_FETCH_NO_NET;
    }

    if (length > 0) {
        char range[48];
        snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)offset,
                 (unsigned)(offset + length - 1));
        esp_http_client_set_header(c, "Range", range);
    }

    const esp_err_t err = transfer(c);
    info->http_status   = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    const bool packed  = !pack || espix_gzip_end(sink.z);
    const bool flushed = (fclose(f) == 0) && packed;

    info->written = sink.done;
    info->need    = sink.total;

    if (sink.too_big) {
        remove(part);
        return ESPIX_FETCH_NO_ROOM;
    }
    if (err == ESP_ERR_NO_MEM && sink.done == 0) {
        info->err = ENOMEM;
        remove(part);
        return ESPIX_FETCH_IO;
    }
    if (sink.io_error || !flushed) {
        if (info->err == 0) {
            info->err = (errno != 0) ? errno : EIO;
        }
        remove(part);
        return ESPIX_FETCH_IO;
    }
    /* 206 is the range; a server that ignores ranges answers 200 with everything. */
    if (err != ESP_OK || info->http_status != (length > 0 ? 206 : 200) ||
        sink.done == 0 || (length > 0 && sink.done != length)) {
        remove(part);
        return ESPIX_FETCH_NO_NET;
    }

    if (expect_sha256 != NULL && expect_sha256[0] != 0) {
        char actual[65];
        if (!sha256_file(part, 0, pack, actual)) {
            remove(part);
            return ESPIX_FETCH_IO;
        }
        if (strcasecmp(actual, expect_sha256) != 0) {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "%s: sha256 %s, wanted %s", path, actual, expect_sha256);
            remove(part);
            return ESPIX_FETCH_BAD_HASH;
        }
    }

    if (rename(part, path) != 0) {
        info->err = (errno != 0) ? errno : EIO;
        remove(part);
        return ESPIX_FETCH_IO;
    }

    return ESPIX_FETCH_OK;
}

espix_fetch_status_t espix_net_fetch(const char *url, const char *path, const char *expect_sha256,
                                     espix_fetch_progress_fn progress, void *ctx, espix_fetch_info_t *info)
{
    return fetch(url, 0, 0, path, expect_sha256, false, progress, ctx, info);
}

espix_fetch_status_t espix_net_fetch_packed(const char *url, const char *path, const char *expect_sha256,
                                            espix_fetch_progress_fn progress, void *ctx, espix_fetch_info_t *info)
{
    return fetch(url, 0, 0, path, expect_sha256, true, progress, ctx, info);
}

espix_fetch_status_t espix_net_fetch_range(const char *url, size_t offset, size_t length,
                                           const char *path, const char *expect_sha256,
                                           espix_fetch_progress_fn progress, void *ctx, espix_fetch_info_t *info)
{
    return fetch(url, offset, length, path, expect_sha256, false, progress, ctx, info);
}
