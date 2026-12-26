/*
 * curve25519-sha256 key exchange, and the key derivation that follows it.
 *
 * The delicate part is the exchange hash: it covers both version strings, both
 * complete KEXINIT payloads, the host key blob, both ephemeral public keys and
 * the shared secret, each in a specific encoding. Get one field's framing wrong
 * and the client rejects the signature with no hint as to which — so every
 * field here is written through the same ssh_put_* helpers the wire uses.
 */

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "monocypher.h"
#include "psa/crypto.h"

#include "espix_kernel.h"
#include "ssh_priv.h"

#define TAG "sshkex"

/* ------------------------------------------------------------------ */
/* KEXINIT — what we are willing to speak                              */
/* ------------------------------------------------------------------ */

/*
 * Exactly one algorithm per role. A single choice means no negotiation logic to
 * get wrong, and every one of these is backed by PSA Crypto, which is already
 * linked for TLS.
 */
/*
 * The strict-KEX marker is advertised as a pseudo "algorithm" alongside the
 * real one — that is how OpenSSH signals it. It enables the Terrapin
 * (CVE-2023-48795) mitigation: sequence numbers reset after NEWKEYS, so an
 * attacker cannot delete packets from the unauthenticated prefix undetected.
 * Terrapin attacks exactly the packet layer this file implements, so it is
 * worth the handful of lines.
 */
static const char *const KEX_ALGS      = "curve25519-sha256,"
                                         "kex-strict-s-v00@openssh.com";
#define KEX_ALG_PRIMARY  "curve25519-sha256"
#define KEX_STRICT_CLIENT "kex-strict-c-v00@openssh.com"
static const char *const CIPHER_ALGS   = "aes256-ctr";
static const char *const MAC_ALGS      = "hmac-sha2-256-etm@openssh.com";
static const char *const COMP_ALGS     = "none";

/* The heap the connection itself comes from, see conn_alloc() in ssh_server.c. */
static void *conn_mem(size_t n)
{
#if CONFIG_ESPIX_SSH_CONN_IN_PSRAM
    /*
     * Aligned and DMA-capable, because mbedtls drives SHA and AES by DMA over
     * buffers inside this allocation. ESP-IDF requires MALLOC_CAP_DMA for a DMA
     * buffer in external RAM, and warns that synchronising the cache for an
     * unaligned region can silently corrupt memory around it. The struct's
     * crypto buffers are cache-line aligned within it (see ssh_priv.h); this is
     * the other half, aligning the base so those offsets land where they claim.
     */
    void *p = heap_caps_aligned_alloc(SSH_DMA_ALIGN, n,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT |
                                      MALLOC_CAP_DMA);
    if (p != NULL) {
        return p;
    }
#endif
    /* Internal RAM is DMA-capable and cache-coherent, so the fallback needs
     * only the alignment. */
    return heap_caps_aligned_alloc(SSH_DMA_ALIGN, n,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

/* This exchange's state, made by whichever KEXINIT is first. */
static ssh_kex_t *kex_state(ssh_conn_t *c)
{
    if (c->kex == NULL && (c->kex = conn_mem(sizeof(*c->kex))) != NULL) {
        memset(c->kex, 0, sizeof(*c->kex));
    }
    return c->kex;
}

static void kex_state_free(ssh_conn_t *c)
{
    if (c->kex != NULL) {
        free(c->kex->theirs);
        crypto_wipe(c->kex, sizeof(*c->kex));
        free(c->kex);
        c->kex = NULL;
    }
}

esp_err_t ssh_kex_send_init(ssh_conn_t *c)
{
    ssh_kex_t *const x = kex_state(c);
    if (x == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ssh_buf_t b;
    ssh_buf_init(&b, c->out_buf, sizeof(c->out_buf));

    uint8_t cookie[16];
    /* esp_fill_random rather than PSA here: this is a nonce with no secrecy
     * requirement, and it avoids needing psa_crypto_init() before the banner. */
    esp_fill_random(cookie, sizeof(cookie));

    ssh_put_u8(&b, SSH_MSG_KEXINIT);
    ssh_put_raw(&b, cookie, sizeof(cookie));
    ssh_put_cstr(&b, KEX_ALGS);
    ssh_put_cstr(&b, ssh_hostkey_algs);
    ssh_put_cstr(&b, CIPHER_ALGS);      /* client to server */
    ssh_put_cstr(&b, CIPHER_ALGS);      /* server to client */
    ssh_put_cstr(&b, MAC_ALGS);
    ssh_put_cstr(&b, MAC_ALGS);
    ssh_put_cstr(&b, COMP_ALGS);
    ssh_put_cstr(&b, COMP_ALGS);
    ssh_put_cstr(&b, "");               /* languages, client to server */
    ssh_put_cstr(&b, "");               /* languages, server to client */
    ssh_put_u8(&b, 0);                  /* no guessed KEX packet follows */
    ssh_put_u32(&b, 0);                 /* reserved */

    if (b.bad || b.len > sizeof(x->ours)) {
        return ESP_ERR_INVALID_SIZE;
    }

    /* Kept because the exchange hash covers it verbatim. */
    memcpy(x->ours, b.buf, b.len);
    x->ours_len = b.len;

    return ssh_packet_write(c, &b);
}

/* Does `list`, a comma-separated name-list, contain `want`? */
static bool name_list_has(const uint8_t *list, size_t len, const char *want)
{
    const size_t want_len = strlen(want);
    size_t       start = 0;

    for (size_t i = 0; i <= len; i++) {
        if (i == len || list[i] == ',') {
            if (i - start == want_len &&
                memcmp(list + start, want, want_len) == 0) {
                return true;
            }
            start = i + 1;
        }
    }
    return false;
}

esp_err_t ssh_kex_take_init(ssh_conn_t *c)
{
    if (c->in_payload[0] != SSH_MSG_KEXINIT) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "expected KEXINIT, got msg %u",
                   c->in_payload[0]);
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* Kept verbatim for the exchange hash. */
    ssh_kex_t *const x = kex_state(c);
    if (x == NULL || x->theirs != NULL || (x->theirs = conn_mem(c->in_len)) == NULL) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "no memory for client KEXINIT (%u bytes)", (unsigned)c->in_len);
        return ESP_ERR_NO_MEM;
    }
    memcpy(x->theirs, c->in_payload, c->in_len);
    x->theirs_len = c->in_len;

    ssh_buf_t b;
    ssh_buf_read_from(&b, c->in_payload, c->in_len);
    ssh_skip(&b, 1);        /* message id */
    ssh_skip(&b, 16);       /* cookie */

    struct { const char *what; const char *need; } checks[] = {
        { "kex",      KEX_ALG_PRIMARY },
        { "host key", NULL },            /* the client's first that is ours */
        { "cipher",   CIPHER_ALGS },
        { "cipher",   CIPHER_ALGS },
        { "mac",      MAC_ALGS },
        { "mac",      MAC_ALGS },
    };

    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        size_t         len = 0;
        const uint8_t *list = ssh_get_string(&b, &len);
        if (b.bad) {
            return ESP_ERR_INVALID_SIZE;
        }
        if (i == 0 && !c->have_session_id) {        /* the first exchange settles both */
            c->strict_kex = name_list_has(list, len, KEX_STRICT_CLIENT);
            c->ext_info   = name_list_has(list, len, "ext-info-c");
        }
        if (checks[i].need == NULL) {
            c->hostkey = -1;
            for (size_t at = 0; at < len && c->hostkey < 0; ) {
                const uint8_t *const comma = memchr(list + at, ',', len - at);
                const size_t         n     = (comma != NULL) ? (size_t)(comma - list) - at : len - at;
                c->hostkey = ssh_hostkey_find(list + at, n);
                at += n + 1;
            }
        }
        if (checks[i].need == NULL ? c->hostkey < 0 : !name_list_has(list, len, checks[i].need)) {
            espix_klog(ESPIX_KLOG_WARN, TAG,
                       "client offers no %s we support (need %s)",
                       checks[i].what, checks[i].need != NULL ? checks[i].need : ssh_hostkey_algs);
            return ESP_ERR_NOT_SUPPORTED;
        }
    }

    espix_klog(ESPIX_KLOG_INFO, TAG, "algorithms agreed%s",
               c->strict_kex ? ", strict kex" : "");
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Exchange hash                                                       */
/* ------------------------------------------------------------------ */

/*
 * H = HASH( V_C ‖ V_S ‖ I_C ‖ I_S ‖ K_S ‖ Q_C ‖ Q_S ‖ K )   (RFC 5656 §4)
 *
 * Everything is a string except K, which is an mpint. The version strings carry
 * no CR/LF. Hashed incrementally rather than assembled, because I_C alone can be
 * 1.3KB and buffering the lot would double the per-connection cost.
 */
static esp_err_t exchange_hash(ssh_conn_t *c,
                               const uint8_t *host_blob, size_t host_blob_len,
                               const uint8_t *qc, const uint8_t *qs,
                               const uint8_t *secret, size_t secret_len,
                               uint8_t *out)
{
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    esp_err_t            ret = ESP_FAIL;
    uint8_t              scratch[8];
    ssh_buf_t            sb;

    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        return ESP_FAIL;
    }

/* Each field is length-prefixed on the wire, so the hash sees the same. */
#define HASH_RAW(p, n)                                                        \
    do {                                                                      \
        if (psa_hash_update(&op, (const uint8_t *)(p), (n)) != PSA_SUCCESS) {  \
            goto out;                                                         \
        }                                                                     \
    } while (0)

#define HASH_U32(v)                                                           \
    do {                                                                      \
        ssh_buf_init(&sb, scratch, sizeof(scratch));                           \
        ssh_put_u32(&sb, (uint32_t)(v));                                       \
        HASH_RAW(scratch, sb.len);                                             \
    } while (0)

#define HASH_STRING(p, n)                                                     \
    do {                                                                      \
        HASH_U32(n);                                                           \
        HASH_RAW(p, n);                                                        \
    } while (0)

    HASH_STRING(c->client_version, strlen(c->client_version));
    HASH_STRING(ssh_server_version, strlen(ssh_server_version));
    HASH_STRING(c->kex->theirs, c->kex->theirs_len);
    HASH_STRING(c->kex->ours, c->kex->ours_len);
    HASH_STRING(host_blob, host_blob_len);
    HASH_STRING(qc, SSH_X25519_LEN);
    HASH_STRING(qs, SSH_X25519_LEN);

    /* K as an mpint, which for a 32-byte secret with the high bit set means a
     * leading zero byte — the single most common place to get this wrong. */
    {
        uint8_t   mp[SSH_X25519_LEN + 8];
        ssh_buf_t mb;
        ssh_buf_init(&mb, mp, sizeof(mp));
        ssh_put_mpint(&mb, secret, secret_len);
        if (mb.bad) {
            goto out;
        }
        HASH_RAW(mp, mb.len);
    }

    size_t out_len = 0;
    if (psa_hash_finish(&op, out, SSH_HASH_LEN, &out_len) != PSA_SUCCESS ||
        out_len != SSH_HASH_LEN) {
        goto out;
    }

    ret = ESP_OK;
out:
    psa_hash_abort(&op);
    return ret;

#undef HASH_STRING
#undef HASH_U32
#undef HASH_RAW
}

/* ------------------------------------------------------------------ */
/* Key derivation (RFC 4253 §7.2)                                      */
/* ------------------------------------------------------------------ */

/*
 * K(X) = HASH(K ‖ H ‖ X ‖ session_id), extended by
 * K = K1 ‖ HASH(K ‖ H ‖ K1) ‖ ... when more output is needed.
 *
 * Our longest requirement is 32 bytes, exactly one SHA-256 block, so the
 * extension path is never taken — but it is implemented rather than asserted
 * away, because a future cipher choice would silently need it.
 */
static esp_err_t derive_key(ssh_conn_t *c, const uint8_t *secret,
                           size_t secret_len, const uint8_t *h, char letter,
                           uint8_t *out, size_t want)
{
    uint8_t   mp[SSH_X25519_LEN + 8];
    ssh_buf_t mb;
    ssh_buf_init(&mb, mp, sizeof(mp));
    ssh_put_mpint(&mb, secret, secret_len);
    if (mb.bad) {
        return ESP_FAIL;
    }

    size_t produced = 0;
    uint8_t block[SSH_HASH_LEN];

    while (produced < want) {
        psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
        if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
            return ESP_FAIL;
        }

        bool ok = psa_hash_update(&op, mp, mb.len) == PSA_SUCCESS &&
                  psa_hash_update(&op, h, SSH_HASH_LEN) == PSA_SUCCESS;

        if (ok && produced == 0) {
            ok = psa_hash_update(&op, (const uint8_t *)&letter, 1) == PSA_SUCCESS &&
                 psa_hash_update(&op, c->session_id,
                                 SSH_HASH_LEN) == PSA_SUCCESS;
        } else if (ok) {
            ok = psa_hash_update(&op, out, produced) == PSA_SUCCESS;
        }

        size_t n = 0;
        if (!ok || psa_hash_finish(&op, block, sizeof(block),
                                   &n) != PSA_SUCCESS) {
            psa_hash_abort(&op);
            return ESP_FAIL;
        }

        const size_t take = (want - produced < n) ? want - produced : n;
        memcpy(out + produced, block, take);
        produced += take;
    }

    return ESP_OK;
}

static esp_err_t import_sym(const uint8_t *key, size_t len,
                            psa_key_type_t type, psa_algorithm_t alg,
                            psa_key_usage_t usage,
                            mbedtls_svc_key_id_t *out)
{
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attr, usage);
    psa_set_key_algorithm(&attr, alg);
    psa_set_key_type(&attr, type);

    const psa_status_t st = psa_import_key(&attr, key, len, out);
    psa_reset_key_attributes(&attr);

    return (st == PSA_SUCCESS) ? ESP_OK : ESP_FAIL;
}

static void dir_release(ssh_dir_t *d)
{
    psa_cipher_abort(&d->cipher);
    psa_destroy_key(d->cipher_key);
    d->cipher_key = MBEDTLS_SVC_KEY_ID_INIT;
    d->active     = false;
}

static esp_err_t install_dir(ssh_dir_t *d, const uint8_t *iv,
                             const uint8_t *ckey, const uint8_t *mkey,
                             bool encrypt)
{
    dir_release(d);         /* a rekey's old keys */
    if (import_sym(ckey, SSH_AES_KEY_LEN, PSA_KEY_TYPE_AES, PSA_ALG_CTR,
                   encrypt ? PSA_KEY_USAGE_ENCRYPT : PSA_KEY_USAGE_DECRYPT,
                   &d->cipher_key) != ESP_OK) {
        return ESP_FAIL;
    }
    /*
     * The MAC key is not imported into PSA. HMAC is computed from the two
     * prepared states in ssh_transport.c, which needs the raw key and no key
     * slot -- see the note in ssh_dir_t.
     */
    ssh_mac_prepare(mkey, SSH_MAC_KEY_LEN, d->mac_inner, d->mac_outer);

    /*
     * CTR is a stream cipher, so one operation runs for the life of the
     * keys and the counter advances with it. Setting up per packet would
     * restart the keystream and produce garbage after the first.
     */
    d->cipher = psa_cipher_operation_init();
    const psa_status_t st = encrypt
        ? psa_cipher_encrypt_setup(&d->cipher, d->cipher_key, PSA_ALG_CTR)
        : psa_cipher_decrypt_setup(&d->cipher, d->cipher_key, PSA_ALG_CTR);
    if (st != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    if (psa_cipher_set_iv(&d->cipher, iv, SSH_AES_IV_LEN) != PSA_SUCCESS) {
        return ESP_FAIL;
    }

    d->active = true;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */

esp_err_t ssh_kex_reply(ssh_conn_t *c)
{
    /* KEX_ECDH_INIT already read by the caller: string Q_C. */
    ssh_buf_t in;
    ssh_buf_read_from(&in, c->in_payload, c->in_len);
    ssh_skip(&in, 1);

    size_t         qc_len = 0;
    const uint8_t *qc = ssh_get_string(&in, &qc_len);
    if (in.bad || qc == NULL || qc_len != SSH_X25519_LEN) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "bad KEX_ECDH_INIT");
        return ESP_ERR_INVALID_SIZE;
    }

    /* Copy: the reply we build reuses in_buf's neighbourhood. */
    uint8_t qc_copy[SSH_X25519_LEN];
    memcpy(qc_copy, qc, sizeof(qc_copy));

    /* Phase timings, DEBUG: all of this is CPU, and it holds up everything of a lower priority. */
    const int64_t t_kex0 = esp_timer_get_time();
    int64_t       t_mark = t_kex0;

    esp_err_t ret = ESP_FAIL;
    uint8_t   eph[SSH_X25519_LEN];
    uint8_t   qs[SSH_X25519_LEN];
    uint8_t   secret[SSH_X25519_LEN];
    uint8_t   h[SSH_HASH_LEN];
    static const uint8_t zero[SSH_X25519_LEN];

    if (psa_generate_random(eph, sizeof(eph)) != PSA_SUCCESS) {
        espix_klog(ESPIX_KLOG_ERROR, TAG, "no random numbers");
        return ESP_FAIL;
    }
    crypto_x25519_public_key(qs, eph);
    crypto_x25519(secret, eph, qc_copy);
    if (crypto_verify32(secret, zero) == 0) {       /* RFC 8731: the client's key was no key */
        espix_klog(ESPIX_KLOG_WARN, TAG, "the client's X25519 key is invalid");
        goto out;
    }

    espix_klog(ESPIX_KLOG_DEBUG, TAG, "timing: x25519 %lld ms",
               (long long)((esp_timer_get_time() - t_mark) / 1000));
    t_mark = esp_timer_get_time();

    size_t               host_blob_len = 0;
    const uint8_t *const host_blob     = ssh_hostkey_blob(c->hostkey, &host_blob_len);

    if (exchange_hash(c, host_blob, host_blob_len, qc_copy, qs,
                      secret, sizeof(secret), h) != ESP_OK) {
        goto out;
    }

    /* First KEX fixes the session id for the connection's lifetime. */
    if (!c->have_session_id) {
        memcpy(c->session_id, h, SSH_HASH_LEN);
        c->have_session_id = true;
    }

    /* H identifies the whole exchange. Logging it makes a mismatch visible
     * across runs and is not secret — it is sent in the clear as part of the
     * signature verification the client performs. */
    espix_klog(ESPIX_KLOG_DEBUG, TAG,
               "H %02x%02x%02x%02x%02x%02x%02x%02x, K_S %u, I_C %u, I_S %u",
               h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7],
               (unsigned)host_blob_len, (unsigned)c->kex->theirs_len,
               (unsigned)c->kex->ours_len);

    espix_klog(ESPIX_KLOG_DEBUG, TAG, "timing: exchange hash %lld ms",
               (long long)((esp_timer_get_time() - t_mark) / 1000));
    t_mark = esp_timer_get_time();

    uint8_t sig[128];
    size_t  sig_len = 0;
    if (ssh_hostkey_sign(c->hostkey, h, SSH_HASH_LEN, sig, sizeof(sig),
                         &sig_len) != ESP_OK) {
        goto out;
    }

    espix_klog(ESPIX_KLOG_DEBUG, TAG,
               "timing: sign %lld ms, kex compute %lld ms total",
               (long long)((esp_timer_get_time() - t_mark) / 1000),
               (long long)((esp_timer_get_time() - t_kex0) / 1000));

    {
        ssh_buf_t b;
        ssh_buf_init(&b, c->out_buf, sizeof(c->out_buf));
        ssh_put_u8(&b, SSH_MSG_KEX_ECDH_REPLY);
        ssh_put_string(&b, host_blob, host_blob_len);
        ssh_put_string(&b, qs, sizeof(qs));
        ssh_put_string(&b, sig, sig_len);
        if (ssh_packet_write(c, &b) != ESP_OK) {
            goto out;
        }
    }

    {
        ssh_buf_t b;
        ssh_buf_init(&b, c->out_buf, sizeof(c->out_buf));
        ssh_put_u8(&b, SSH_MSG_NEWKEYS);
        if (ssh_packet_write(c, &b) != ESP_OK) {
            goto out;
        }
    }

    /* What we send is under the new keys from here; what the client sends, once its NEWKEYS is here. */
    uint8_t iv[SSH_HASH_LEN], ckey[SSH_HASH_LEN], mkey[SSH_HASH_LEN];
    const bool keys =
        derive_key(c, secret, sizeof(secret), h, 'A', c->kex->rx_iv, SSH_AES_IV_LEN) == ESP_OK &&
        derive_key(c, secret, sizeof(secret), h, 'B', iv, SSH_AES_IV_LEN) == ESP_OK &&
        derive_key(c, secret, sizeof(secret), h, 'C', c->kex->rx_key, SSH_AES_KEY_LEN) == ESP_OK &&
        derive_key(c, secret, sizeof(secret), h, 'D', ckey, SSH_AES_KEY_LEN) == ESP_OK &&
        derive_key(c, secret, sizeof(secret), h, 'E', c->kex->rx_mac, SSH_MAC_KEY_LEN) == ESP_OK &&
        derive_key(c, secret, sizeof(secret), h, 'F', mkey, SSH_MAC_KEY_LEN) == ESP_OK;
    if (keys && install_dir(&c->tx, iv, ckey, mkey, true) == ESP_OK) {
        ret = ESP_OK;
    }
    crypto_wipe(ckey, sizeof(ckey));
    crypto_wipe(mkey, sizeof(mkey));

    /* Terrapin mitigation: each side's sequence numbers restart after its NEWKEYS, so nothing can be
     * dropped or inserted unseen. */
    if (c->strict_kex) {
        c->seq_out = 0;
    }

out:
    /* The ephemeral key has served its purpose either way; forward secrecy
     * depends on it not outliving the exchange. */
    crypto_wipe(eph, sizeof(eph));
    crypto_wipe(secret, sizeof(secret));
    return ret;
}

esp_err_t ssh_kex_new_keys(ssh_conn_t *c)
{
    if (c->in_payload[0] != SSH_MSG_NEWKEYS) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "expected NEWKEYS, got msg %u", c->in_payload[0]);
        return ESP_ERR_INVALID_RESPONSE;
    }
    const esp_err_t err = install_dir(&c->rx, c->kex->rx_iv, c->kex->rx_key, c->kex->rx_mac, false);
    kex_state_free(c);
    if (c->strict_kex) {
        c->seq_in = 0;
    }
    if (err == ESP_OK) {
        espix_klog(ESPIX_KLOG_INFO, TAG, "key exchange complete%s", c->strict_kex ? " (strict)" : "");
    }
    return err;
}

/*
 * Give back everything install_dir() took from the PSA key store.
 *
 * ssh_conn_t holds key *identifiers*, not keys: the slots live inside mbedTLS
 * and free(c) does not touch them. Four slots and two cipher operations per
 * connection went unreturned until this existed, which measured as roughly
 * 200-400 bytes of internal heap consumed per connection and never recovered --
 * about 4000 connections to exhaust the RAM. It never announced itself because
 * MBEDTLS_PSA_KEY_STORE_DYNAMIC is on by default in tf-psa-crypto, so slots are
 * heap-allocated with no fixed count; the static key store would have failed a
 * key exchange after MBEDTLS_PSA_KEY_SLOT_COUNT / 4 connections instead.
 *
 * Must run on *every* exit path, including the ones where the handshake never
 * finished -- missing the failure paths is how this class of bug survives. Safe
 * there: ssh_conn_t is calloc'd, psa_destroy_key(0) is a documented no-op, and
 * aborting a zeroed operation is valid.
 *
 * Not the host key. That one is imported once in ssh_hostkey.c and belongs to
 * the process, not to a connection.
 */
void ssh_kex_release(ssh_conn_t *c)
{
    dir_release(&c->rx);
    dir_release(&c->tx);
    kex_state_free(c);
}
