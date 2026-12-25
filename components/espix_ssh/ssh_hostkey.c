/*
 * The host's keys: ssh-ed25519, and ecdsa-sha2-nistp256 for the clients that know the host by it.
 * Each is generated once and kept, as hex in /etc/ssh, mode 0600 and root's: still plaintext, so
 * the mode is all that stands between another account on the device and the host's identity.
 */

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mbedtls/base64.h"
#include "monocypher-ed25519.h"
#include "monocypher.h"
#include "psa/crypto.h"

#include "espix_fs.h"
#include "espix_kernel.h"
#include "espix_ssh.h"
#include "ssh_priv.h"

#define TAG "sshkey"

#define KEY_DIR    "/etc/ssh"
#define SECRET_LEN 32           /* an Ed25519 seed, or a P-256 scalar */

typedef struct {
    const char *type, *path;
    uint8_t     blob[128];      /* the public key as SSH has it: working it out takes long */
    size_t      blob_len;       /* 0 while there is no key */
} hostkey_t;

/* By preference, as ssh_hostkey_algs is. */
enum { ED25519, ECDSA, KEYS };
static hostkey_t s_keys[KEYS] = {
    [ED25519] = { "ssh-ed25519", KEY_DIR "/host_ed25519_key" },
    [ECDSA]   = { "ecdsa-sha2-nistp256", KEY_DIR "/host_ecdsa_key" },
};
const char *const ssh_hostkey_algs = "ssh-ed25519,ecdsa-sha2-nistp256";

static uint8_t              s_ed25519[64];
static mbedtls_svc_key_id_t s_ecdsa;

int ssh_hostkey_find(const uint8_t *type, size_t len)
{
    for (int i = 0; i < KEYS; i++) {
        if (s_keys[i].blob_len > 0 && len == strlen(s_keys[i].type) && memcmp(type, s_keys[i].type, len) == 0) {
            return i;
        }
    }
    return -1;
}

const uint8_t *ssh_hostkey_blob(int key, size_t *len)
{
    *len = s_keys[key].blob_len;
    return s_keys[key].blob;
}

esp_err_t ssh_hostkey_sign(int key, const uint8_t *hash, size_t hash_len, uint8_t *out, size_t cap, size_t *out_len)
{
    uint8_t   raw[64], inner[80];
    size_t    raw_len = 0;
    ssh_buf_t b;
    ssh_buf_init(&b, out, cap);
    ssh_put_cstr(&b, s_keys[key].type);

    if (key == ED25519) {
        crypto_ed25519_sign(raw, s_ed25519, hash, hash_len);
        ssh_put_string(&b, raw, sizeof(raw));
    } else {
        /*
         * psa_sign_message, not psa_sign_hash: the exchange hash is the message here,
         * and what ECDSA signs is the SHA-256 of it. The other way round makes a valid
         * signature that no client accepts ("error in libcrypto").
         */
        if (psa_sign_message(s_ecdsa, PSA_ALG_ECDSA(PSA_ALG_SHA_256), hash, hash_len, raw, sizeof(raw),
                             &raw_len) != PSA_SUCCESS || raw_len != sizeof(raw)) {
            return ESP_FAIL;
        }
        ssh_buf_t ib;                       /* mpint r, mpint s: RFC 5656 3.1.2 */
        ssh_buf_init(&ib, inner, sizeof(inner));
        ssh_put_mpint(&ib, raw, 32);
        ssh_put_mpint(&ib, raw + 32, 32);
        ssh_put_string(&b, inner, ib.len);
    }
    *out_len = b.len;
    return b.bad ? ESP_ERR_INVALID_SIZE : ESP_OK;
}

/* ------------------------------------------------------------------- loading --- */

static bool read_secret(const char *path, uint8_t secret[SECRET_LEN])
{
    char        line[SECRET_LEN * 2 + 4] = "";
    FILE *const f = fopen(path, "r");
    if (f == NULL) {
        return false;
    }
    const bool got = fgets(line, sizeof(line), f) != NULL;
    fclose(f);
    for (int i = 0; i < SECRET_LEN; i++) {
        char byte[3] = { line[i * 2], line[i * 2 + 1], '\0' };
        if (!got || !isxdigit((unsigned char)byte[0]) || !isxdigit((unsigned char)byte[1])) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s is malformed; making a new one", path);
            return false;
        }
        secret[i] = (uint8_t)strtoul(byte, NULL, 16);
    }
    return true;
}

static bool write_secret(const char *path, const uint8_t secret[SECRET_LEN])
{
    char tmp[64];
    (void)mkdir(KEY_DIR, 0755);
    FILE *const f = espix_fs_replace_open(path, tmp, sizeof(tmp));
    if (f == NULL) {
        return false;
    }
    for (int i = 0; i < SECRET_LEN; i++) {
        fprintf(f, "%02x", secret[i]);
    }
    fputc('\n', f);
    return espix_fs_replace_close(f, tmp, path) == ESP_OK;
}

/* The public half and what a client shows of it, so that both can be looked up. */
static void publish(const hostkey_t *k)
{
    unsigned char b64[256];
    uint8_t       digest[SSH_HASH_LEN];
    size_t        n = 0;
    char          path[48];

    snprintf(path, sizeof(path), "%s.pub", k->path);
    struct stat st;
    if (stat(path, &st) != 0 && mbedtls_base64_encode(b64, sizeof(b64), &n, k->blob, k->blob_len) == 0) {
        FILE *const f = fopen(path, "w");
        if (f != NULL) {
            fprintf(f, "%s %s espix\n", k->type, (char *)b64);
            fclose(f);
        }
    }
    if (psa_hash_compute(PSA_ALG_SHA_256, k->blob, k->blob_len, digest, sizeof(digest), &n) == PSA_SUCCESS &&
        mbedtls_base64_encode(b64, sizeof(b64), &n, digest, sizeof(digest)) == 0) {
        b64[strcspn((char *)b64, "=")] = '\0';
        espix_klog(ESPIX_KLOG_INFO, TAG, "%s host key SHA256:%s", k->type, (char *)b64);
    }
}

/* Make the key ready from its secret, and its public half with it. False when the secret is none. */
static bool use_secret(int key, uint8_t secret[SECRET_LEN])
{
    hostkey_t *const k = &s_keys[key];
    uint8_t          pub[SSH_P256_POINT];
    size_t           pub_len = 32;
    ssh_buf_t        b;
    ssh_buf_init(&b, k->blob, sizeof(k->blob));
    ssh_put_cstr(&b, k->type);

    if (key == ED25519) {
        crypto_ed25519_key_pair(s_ed25519, pub, secret);        /* wipes the seed */
    } else {
        psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
        psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
        psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
        if (psa_import_key(&attr, secret, SECRET_LEN, &s_ecdsa) != PSA_SUCCESS ||
            psa_export_public_key(s_ecdsa, pub, sizeof(pub), &pub_len) != PSA_SUCCESS) {
            return false;
        }
        crypto_wipe(secret, SECRET_LEN);
        ssh_put_cstr(&b, "nistp256");
    }
    ssh_put_string(&b, pub, pub_len);
    k->blob_len = b.len;
    return true;
}

esp_err_t ssh_hostkey_init(void)
{
    if (psa_crypto_init() != PSA_SUCCESS) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "psa_crypto_init failed");
        return ESP_FAIL;
    }
    int ready = 0;
    for (int i = 0; i < KEYS; i++) {
        hostkey_t *const k = &s_keys[i];
        uint8_t          secret[SECRET_LEN];
        bool             ok = k->blob_len > 0 || (read_secret(k->path, secret) && use_secret(i, secret));
        /* Any 32 bytes are an Ed25519 seed; nearly any are a P-256 scalar. */
        for (int tries = 0; !ok && tries < 4; tries++) {
            uint8_t copy[SECRET_LEN];
            if (psa_generate_random(secret, sizeof(secret)) != PSA_SUCCESS) {
                break;
            }
            memcpy(copy, secret, sizeof(copy));
            ok = use_secret(i, copy);
            if (ok && !write_secret(k->path, secret)) {
                espix_klog(ESPIX_KLOG_ERROR, TAG, "cannot write %s (%s): the host key changes at each boot", k->path,
                           strerror(errno));
            }
            if (ok) {
                char pub[48];
                snprintf(pub, sizeof(pub), "%s.pub", k->path);
                (void)unlink(pub);              /* an earlier key's */
                espix_klog(ESPIX_KLOG_WARN, TAG, "made a new %s host key", k->type);
            }
        }
        crypto_wipe(secret, sizeof(secret));
        if (ok) {
            (void)espix_fs_ensure_mode(k->path, 0600);
            publish(k);
            ready++;
        }
    }
    return (ready > 0) ? ESP_OK : ESP_FAIL;
}
