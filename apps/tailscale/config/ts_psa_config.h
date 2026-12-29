/* What ts_tls_config.h needs of the crypto under it. Random numbers are the kernel's. */
#pragma once

#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_FS_IO
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_HAVE_TIME_DATE
#define MBEDTLS_PLATFORM_MS_TIME_ALT

#define MBEDTLS_MD_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_PK_PARSE_EC_EXTENDED
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C

#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_ECP_NIST_OPTIM

#define PSA_WANT_ALG_SHA_256            1
#define PSA_WANT_ALG_SHA_384            1
#define PSA_WANT_ALG_SHA_512            1
#define PSA_WANT_ALG_HMAC               1
#define PSA_WANT_ALG_TLS12_PRF          1
#define PSA_WANT_ALG_ECDH               1
#define PSA_WANT_ALG_ECDSA              1
#define PSA_WANT_ALG_RSA_PKCS1V15_SIGN  1
#define PSA_WANT_ALG_GCM                1
#define PSA_WANT_ALG_CHACHA20_POLY1305  1

#define PSA_WANT_ECC_SECP_R1_256        1
#define PSA_WANT_ECC_SECP_R1_384        1
#define PSA_WANT_ECC_MONTGOMERY_255     1

#define PSA_WANT_KEY_TYPE_DERIVE            1
#define PSA_WANT_KEY_TYPE_HMAC              1
#define PSA_WANT_KEY_TYPE_AES               1
#define PSA_WANT_KEY_TYPE_CHACHA20          1
#define PSA_WANT_KEY_TYPE_RSA_PUBLIC_KEY    1
#define PSA_WANT_KEY_TYPE_RSA_KEY_PAIR_BASIC 1
#define PSA_WANT_KEY_TYPE_ECC_PUBLIC_KEY    1
#define PSA_WANT_KEY_TYPE_ECC_KEY_PAIR_BASIC    1
#define PSA_WANT_KEY_TYPE_ECC_KEY_PAIR_IMPORT   1
#define PSA_WANT_KEY_TYPE_ECC_KEY_PAIR_EXPORT   1
#define PSA_WANT_KEY_TYPE_ECC_KEY_PAIR_GENERATE 1
