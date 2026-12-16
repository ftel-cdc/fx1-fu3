/**
 * @file    crypto_test_mbedtls_config.h
 * @brief   mbedTLS 3.6 configuration of FX1_CRYPTO_TEST: software reference crypto only (no TLS, no X.509).
 * @details The software results are the reference for the hardware accelerators (AES-128-GCM, ChaCha20,
 *          SHA-256, ECDSA P-256) and the baseline of the speed table. Heap: FreeRTOS (pvPortMalloc).
 */
#ifndef CRYPTO_TEST_MBEDTLS_CONFIG_H
#define CRYPTO_TEST_MBEDTLS_CONFIG_H

#include <stddef.h>

void *crypto_test_calloc(size_t count, size_t size);
void crypto_test_free(void *pointer);

#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_PLATFORM_CALLOC_MACRO crypto_test_calloc
#define MBEDTLS_PLATFORM_FREE_MACRO crypto_test_free
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_DEPRECATED_REMOVED

#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_AES_FEWER_TABLES
#define MBEDTLS_GCM_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_MD_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECDSA_DETERMINISTIC
#define MBEDTLS_HMAC_DRBG_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C

#endif /* CRYPTO_TEST_MBEDTLS_CONFIG_H */
