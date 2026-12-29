/*
 * The VPN server's ciphers, by Monocypher rather than the reference code wireguard_lwip brings: half the time a byte,
 * and half a key exchange. The linker's --wrap sends its calls here (CMakeLists.txt).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "monocypher.h"

#define TAG 16

/* WireGuard's nonce: four zero bytes, then the packet's counter. */
static crypto_aead_ctx begin(uint64_t counter, const uint8_t *key)
{
    crypto_aead_ctx c;
    uint8_t nonce[12] = { 0 };
    memcpy(nonce + 4, &counter, sizeof(counter));
    crypto_aead_init_ietf(&c, key, nonce);
    return c;
}

void __wrap_chacha20poly1305_encrypt(uint8_t *dst, const uint8_t *src, size_t len, const uint8_t *ad, size_t ad_len,
                                     uint64_t counter, const uint8_t *key)
{
    crypto_aead_ctx c = begin(counter, key);
    crypto_aead_write(&c, dst, dst + len, ad, ad_len, src, len);
    crypto_wipe(&c, sizeof(c));
}

bool __wrap_chacha20poly1305_decrypt(uint8_t *dst, const uint8_t *src, size_t len, const uint8_t *ad, size_t ad_len,
                                     uint64_t counter, const uint8_t *key)
{
    if (len < TAG) {
        return false;
    }
    crypto_aead_ctx c = begin(counter, key);
    const bool ok = crypto_aead_read(&c, dst, src + len - TAG, ad, ad_len, src, len - TAG) == 0;
    crypto_wipe(&c, sizeof(c));
    return ok;
}

void __wrap_xchacha20poly1305_encrypt(uint8_t *dst, const uint8_t *src, size_t len, const uint8_t *ad, size_t ad_len,
                                      const uint8_t *nonce, const uint8_t *key)
{
    crypto_aead_lock(dst, dst + len, key, nonce, ad, ad_len, src, len);
}

bool __wrap_xchacha20poly1305_decrypt(uint8_t *dst, const uint8_t *src, size_t len, const uint8_t *ad, size_t ad_len,
                                      const uint8_t *nonce, const uint8_t *key)
{
    return len >= TAG && crypto_aead_unlock(dst, src + len - TAG, key, nonce, ad, ad_len, src, len - TAG) == 0;
}

/* 0, or -1 for a peer's key that gives no secret. Monocypher always clamps, as every caller asks. */
int __wrap_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t base[32], int clamp)
{
    static const uint8_t zero[32];
    (void)clamp;
    crypto_x25519(out, scalar, base);
    return (crypto_verify32(out, zero) == 0) ? -1 : 0;
}
