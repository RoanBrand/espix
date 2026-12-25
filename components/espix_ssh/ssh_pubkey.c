/*
 * Users' public keys: which ones an account accepts, and whether a signature is one's.
 *
 * ~/.ssh/authorized_keys is OpenSSH's, a key to a line. One with options in front of it is not
 * used: an option takes something away from the key, and none are supported.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "mbedtls/base64.h"
#include "monocypher-ed25519.h"
#include "psa/crypto.h"

#include "espix_auth.h"
#include "espix_kernel.h"
#include "ssh_priv.h"

#define TAG "sshauth"

#define KEYS_MAX (32 * 1024)

#define ED25519 "ssh-ed25519"
#define ECDSA   "ecdsa-sha2-nistp256"
#define RSA     "ssh-rsa"

/* Signature algorithms, as server-sig-algs has them. An RSA key signs with SHA-2 or not at all. */
const char *const ssh_pubkey_algs = ED25519 "," ECDSA ",rsa-sha2-512,rsa-sha2-256";

static bool is(const uint8_t *s, size_t len, const char *want)
{
    return s != NULL && len == strlen(want) && memcmp(s, want, len) == 0;
}

/* ----------------------------------------------------------- authorized_keys --- */

/* Nobody but the account and root may be able to change it: sshd's StrictModes. */
static bool path_safe(const char *path, const espix_user_t *who)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    if ((st.st_uid != 0 && st.st_uid != who->uid) || (st.st_mode & 022) != 0) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "%s is not used: others could change it", path);
        return false;
    }
    return true;
}

/* Whether one line, cut up on the way, is the key `b64` of type `type`. */
static bool line_is_key(char *line, const char *type, const char *b64, const char *path, int lineno)
{
    static const char *const types[] = { ED25519, ECDSA, RSA };
    char *save = NULL;
    char *const word = strtok_r(line, " \t\r", &save);
    if (word == NULL || word[0] == '#') {
        return false;
    }
    char *const key = strtok_r(NULL, " \t\r", &save);
    if (key != NULL && strcmp(word, type) == 0) {
        return strcmp(key, b64) == 0;
    }
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (strcmp(word, types[i]) == 0) {
            return false;
        }
    }
    /* Another kind of key, or options: said only for the key that is being offered. */
    for (const char *w = key; w != NULL; w = strtok_r(NULL, " \t\r", &save)) {
        if (strcmp(w, b64) == 0) {
            espix_klog(ESPIX_KLOG_WARN, TAG, "%s:%d: options are not supported, so the key is not used", path,
                       lineno);
        }
    }
    return false;
}

bool ssh_pubkey_authorized(const char *user, const uint8_t *blob, size_t blob_len)
{
    espix_user_t who;
    if (espix_auth_lookup(user, &who) != ESP_OK) {
        return false;
    }
    char path[sizeof(who.home) + sizeof("/.ssh/authorized_keys")];
    const char *const home = (strcmp(who.home, "/") == 0) ? "" : who.home;
    static const char *const parts[] = { "/", "/.ssh", "/.ssh/authorized_keys" };
    struct stat st;
    snprintf(path, sizeof(path), "%s%s", home, parts[2]);
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > KEYS_MAX) {
        return false;
    }
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        snprintf(path, sizeof(path), "%s%s", home, parts[i]);
        if (!path_safe(path, &who)) {
            return false;
        }
    }

    ssh_buf_t      b;
    size_t         type_len = 0, b64_len = 0;
    ssh_buf_read_from(&b, (uint8_t *)blob, blob_len);
    const uint8_t *const type = ssh_get_string(&b, &type_len);
    char           type_str[32];
    const size_t   room = blob_len * 4 / 3 + 8;
    char *const    text = heap_caps_calloc(1, (size_t)st.st_size + 1 + room, MALLOC_CAP_SPIRAM);
    if (text == NULL || type == NULL || type_len >= sizeof(type_str)) {
        free(text);
        return false;
    }
    memcpy(type_str, type, type_len);
    type_str[type_len] = '\0';

    bool        found = false;
    char *const b64   = text + st.st_size + 1;
    FILE *const f     = fopen(path, "r");
    if (f != NULL && fread(text, 1, (size_t)st.st_size, f) == (size_t)st.st_size &&
        mbedtls_base64_encode((unsigned char *)b64, room, &b64_len, blob, blob_len) == 0) {
        int lineno = 1;
        for (char *line = text, *next; line != NULL && !found; line = next, lineno++) {
            next = strchr(line, '\n');
            if (next != NULL) {
                *next++ = '\0';
            }
            found = line_is_key(line, type_str, b64, path, lineno);
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    free(text);
    return found;
}

/* ---------------------------------------------------------------- signatures --- */

static bool psa_verify(psa_key_type_t type, psa_algorithm_t alg, const uint8_t *key, size_t key_len,
                       const uint8_t *msg, size_t msg_len, const uint8_t *sig, size_t sig_len)
{
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_MESSAGE);
    psa_set_key_algorithm(&attr, alg);
    psa_set_key_type(&attr, type);
    mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_import_key(&attr, key, key_len, &id) != PSA_SUCCESS) {
        return false;
    }
    const bool ok = psa_verify_message(id, alg, msg, msg_len, sig, sig_len) == PSA_SUCCESS;
    (void)psa_destroy_key(id);
    return ok;
}

/* An mpint's value in exactly `len` bytes. */
static bool mpint_fixed(ssh_buf_t *b, uint8_t *out, size_t len)
{
    size_t         n = 0;
    const uint8_t *p = ssh_get_string(b, &n);
    while (p != NULL && n > 0 && *p == 0) {
        p++;
        n--;
    }
    if (p == NULL || n > len) {
        return false;
    }
    memset(out, 0, len - n);
    memcpy(out + len - n, p, n);
    return true;
}

static bool ecdsa_verify(ssh_buf_t *key, ssh_buf_t *sig, const uint8_t *msg, size_t msg_len)
{
    size_t         n = 0, point_len = 0, inner_len = 0;
    const uint8_t *const curve = ssh_get_string(key, &n);
    const uint8_t *const point = ssh_get_string(key, &point_len);
    const uint8_t *const inner = ssh_get_string(sig, &inner_len);
    uint8_t        raw[64];
    ssh_buf_t      rs;
    if (!is(curve, n, "nistp256") || point == NULL || point_len != SSH_P256_POINT || inner == NULL) {
        return false;
    }
    ssh_buf_read_from(&rs, (uint8_t *)inner, inner_len);
    return mpint_fixed(&rs, raw, 32) && mpint_fixed(&rs, raw + 32, 32) &&
           psa_verify(PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1), PSA_ALG_ECDSA(PSA_ALG_SHA_256), point,
                      point_len, msg, msg_len, raw, sizeof(raw));
}

/* A DER tag and length in front of what comes next; its size. */
static size_t der_head(uint8_t *out, uint8_t tag, size_t len)
{
    size_t n = 0;
    out[n++] = tag;
    if (len < 0x80) {
        out[n++] = (uint8_t)len;
    } else {
        out[n++] = 0x82;
        out[n++] = (uint8_t)(len >> 8);
        out[n++] = (uint8_t)len;
    }
    return n;
}

/* PSA takes an RSA key as DER: SEQUENCE { INTEGER n, INTEGER e }. SSH's mpint is an INTEGER's contents. */
static bool rsa_verify(ssh_buf_t *key, ssh_buf_t *sig, psa_algorithm_t hash, const uint8_t *msg, size_t msg_len)
{
    size_t         e_len = 0, n_len = 0, s_len = 0;
    const uint8_t *const e = ssh_get_string(key, &e_len);
    const uint8_t *const n = ssh_get_string(key, &n_len);
    const uint8_t *const s = ssh_get_string(sig, &s_len);
    if (e == NULL || n == NULL || s == NULL || e_len == 0 || e_len > 8 || n_len < 256 || n_len > 1025) {
        return false;
    }
    const size_t mod_len = n_len - (n[0] == 0);
    uint8_t     *const der = heap_caps_calloc(1, 16 + n_len + e_len + mod_len, MALLOC_CAP_SPIRAM);
    if (der == NULL || s_len > mod_len) {
        free(der);
        return false;
    }
    uint8_t  head[4];
    uint8_t *w    = der;
    w += der_head(w, 0x30, der_head(head, 2, n_len) + n_len + der_head(head, 2, e_len) + e_len);
    w += der_head(w, 2, n_len);
    memcpy(w, n, n_len);
    w += n_len;
    w += der_head(w, 2, e_len);
    memcpy(w, e, e_len);
    w += e_len;
    /* The signature may come without its leading zeros, and PSA wants all of the modulus's length. */
    memcpy(w + mod_len - s_len, s, s_len);
    const bool ok = psa_verify(PSA_KEY_TYPE_RSA_PUBLIC_KEY, PSA_ALG_RSA_PKCS1V15_SIGN(hash), der, (size_t)(w - der),
                               msg, msg_len, w, mod_len);
    free(der);
    return ok;
}

bool ssh_pubkey_usable(const uint8_t *alg, size_t alg_len, const uint8_t *blob, size_t blob_len)
{
    ssh_buf_t b;
    size_t    n = 0;
    ssh_buf_read_from(&b, (uint8_t *)blob, blob_len);
    const uint8_t *const type = ssh_get_string(&b, &n);
    if (is(type, n, RSA)) {
        return is(alg, alg_len, "rsa-sha2-256") || is(alg, alg_len, "rsa-sha2-512");
    }
    return (is(type, n, ED25519) && is(alg, alg_len, ED25519)) || (is(type, n, ECDSA) && is(alg, alg_len, ECDSA));
}

bool ssh_pubkey_verify(const uint8_t *alg, size_t alg_len, const uint8_t *blob, size_t blob_len,
                       const uint8_t *sig, size_t sig_len, const uint8_t *msg, size_t msg_len)
{
    ssh_buf_t key, s;
    size_t    n = 0;
    ssh_buf_read_from(&key, (uint8_t *)blob, blob_len);
    ssh_buf_read_from(&s, (uint8_t *)sig, sig_len);
    (void)ssh_get_string(&key, &n);                     /* its type: ssh_pubkey_usable() */
    const uint8_t *const sig_alg = ssh_get_string(&s, &n);
    if (sig_alg == NULL || n != alg_len || memcmp(sig_alg, alg, n) != 0) {
        return false;
    }
    if (is(alg, alg_len, ED25519)) {
        size_t         pk_len = 0, raw_len = 0;
        const uint8_t *const pk  = ssh_get_string(&key, &pk_len);
        const uint8_t *const raw = ssh_get_string(&s, &raw_len);
        return pk != NULL && pk_len == 32 && raw != NULL && raw_len == 64 &&
               crypto_ed25519_check(raw, pk, msg, msg_len) == 0;
    }
    if (is(alg, alg_len, ECDSA)) {
        return ecdsa_verify(&key, &s, msg, msg_len);
    }
    return rsa_verify(&key, &s, is(alg, alg_len, "rsa-sha2-512") ? PSA_ALG_SHA_512 : PSA_ALG_SHA_256, msg, msg_len);
}
