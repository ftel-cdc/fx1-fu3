/**
 * @file    neon_tls_hw.c
 * @brief   Neon TLS hardware crypto: hooks of the patched mbedTLS sources onto the FX1 crypto drivers.
 * @details See neon_tls_hw.h. Each engine is opened on first use and stays open; an engine that is absent
 *          (other FX1 images: init returns NEON_NOT_SUPPORTED) is never tried again. Locking:
 *            - ChaCha20: one block takes a few microseconds, done inside a critical section (a mutex per block
 *              would cost more than the block);
 *            - AES-GCM, SHA-256: one FreeRTOS mutex (waits at most NEON_TLS_HW_LOCK_WAIT_MS, then the operation runs
 *              in software);
 *            - ECDSA: its own mutex (an operation takes 17-32 ms and must not hold SRTP's AES-GCM back), waits at
 *              most NEON_TLS_HW_ECDSA_LOCK_WAIT_MS; bare metal: no lock (one caller).
 *          ECDSA is used only when the engine takes the digest (neon_ecdsa_get_input_kind() after init).
 *          Fallback rules: an engine error leads to the software code, except when the engine may already have
 *          overwritten an in-place buffer (AES-GCM with output overlapping input): the call then fails
 *          (MBEDTLS_ERR_PLATFORM_HW_ACCEL_FAILED, or MBEDTLS_ERR_GCM_AUTH_FAILED for a decryption) rather than
 *          run the software on corrupted input.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_tls_hw.h"
#include "fx1_fw.h"
#include <string.h>

#include "sdkconfig.h"
#include "mbedtls/error.h"
#include "mbedtls/ecp.h"
#include "mbedtls/gcm.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/ssl.h"
#include "mbedtls/ssl_ciphersuites.h"
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_AES_GCM)
#include "aes_gcm/neon_aes_gcm.h"
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_CHACHA20)
#include "chacha20/neon_chacha20.h"
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_SHA256)
#include "sha/neon_sha.h"
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_ECDSA)
#include "ecdsa/neon_ecdsa.h"
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define NEON_TLS_HW_LOCK_WAIT_MS 20U
/* ECDSA: one engine operation takes up to ~32 ms, the software one ~0.7 s: wait longer before falling back. */
#define NEON_TLS_HW_ECDSA_LOCK_WAIT_MS 250U

#if !defined(CONFIG_NEON_MDF_TLS_HW_GCM_MIN_BYTES)
#define CONFIG_NEON_MDF_TLS_HW_GCM_MIN_BYTES 0
#endif
#if !defined(CONFIG_NEON_MDF_TLS_HW_SHA256_MIN_BYTES)
#define CONFIG_NEON_MDF_TLS_HW_SHA256_MIN_BYTES 0
#endif

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum {
    HW_ENGINE_UNKNOWN = 0, /* Not opened yet. */
    HW_ENGINE_READY = 1,
    HW_ENGINE_ABSENT = 2,  /* init failed: software only. */
} hw_engine_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static neon_tls_hw_stats_t hw_stats;
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
static SemaphoreHandle_t hw_mutex;
#if defined(CONFIG_NEON_MDF_TLS_HW_ECDSA)
static SemaphoreHandle_t hw_ecdsa_mutex; /* own lock: an ECDSA operation must not hold AES-GCM (SRTP) back */
#endif
#endif

static const int hw_suites_all[] = {
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256, MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256, 0};
static const int hw_suites_aes_gcm[] = {MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
                                        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, 0};
static const int hw_suites_chacha20[] = {MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
                                         MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256, 0};

#if defined(CONFIG_NEON_MDF_TLS_HW_AES_GCM)
static neon_aes_gcm_handle_t hw_gcm;
static hw_engine_t hw_gcm_engine;
static uint8_t hw_gcm_key[16];     /* key loaded in the engine (valid while hw_gcm.key_loaded) */
#if defined(CONFIG_NEON_MDF_TLS_HW_GCM_DMA) /* nested: kconfig writes an empty value for an unmet dependency */
#if CONFIG_NEON_MDF_TLS_HW_GCM_DMA_STAGE_BYTES > 0
/* Staging buffer the AES DMA reaches (DDR4 window .aes_dma): records and packets outside the window go through it. */
static uint8_t hw_gcm_stage[(CONFIG_NEON_MDF_TLS_HW_GCM_DMA_STAGE_BYTES + 3) & ~3] NEON_AES_GCM_DMA_BUFFER;
#endif
#endif
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_CHACHA20)
static neon_chacha20_handle_t hw_chacha;
static hw_engine_t hw_chacha_engine;
static uint32_t hw_chacha_key[8];  /* key words loaded in the engine (valid while hw_chacha.key_loaded) */
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_SHA256)
static neon_sha_handle_t hw_sha;
static hw_engine_t hw_sha_engine;
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_ECDSA)
static neon_ecdsa_handle_t hw_ecdsa;
static hw_engine_t hw_ecdsa_engine;
#endif

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static uint32_t hw_cycles(void) __attribute__((unused));
static int hw_lock(void) __attribute__((unused));
static void hw_unlock(void) __attribute__((unused));
static int hw_overlap(const void *a, const void *b, size_t size_bytes) __attribute__((unused));
static int hw_below(size_t size_bytes, uint32_t minimum) __attribute__((unused));
#if defined(CONFIG_NEON_MDF_TLS_HW_AES_GCM)
static void hw_gcm_open(void);
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_ECDSA)
static int hw_ecdsa_lock(void);
static void hw_ecdsa_unlock(void);
static int hw_ecdsa_open(void);
static void hw_ecdsa_digest(const unsigned char *buf, size_t blen, uint8_t digest[NEON_ECDSA_P256_INPUT_BYTES]);
#endif
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
static int hw_mutex_take(SemaphoreHandle_t *mutex, uint32_t wait_ms) __attribute__((unused));
static void hw_mutex_give(SemaphoreHandle_t mutex) __attribute__((unused));
#endif

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/

/** @copydoc neon_tls_hw_get_stats */
void neon_tls_hw_get_stats(neon_tls_hw_stats_t *stats) {
    if (stats != NULL) {
        *stats = hw_stats;
#if defined(CONFIG_NEON_MDF_TLS_HW_AES_GCM)
        if (hw_gcm_engine == HW_ENGINE_READY) {
            stats->gcm_dma_in_place = hw_gcm.dma_in_place;
            stats->gcm_dma_staged = hw_gcm.dma_staged;
            stats->gcm_dma_bypassed = hw_gcm.dma_bypassed;
        }
#endif
    }
}

/** @copydoc neon_tls_hw_reset_stats */
void neon_tls_hw_reset_stats(void) {
    const int last = hw_stats.last_ciphersuite;
    memset(&hw_stats, 0, sizeof(hw_stats));
    hw_stats.last_ciphersuite = last;
}

/** @copydoc neon_tls_hw_ciphersuites */
const int *neon_tls_hw_ciphersuites(neon_tls_hw_suites_t suites) {
    switch (suites) {
        case NEON_TLS_HW_SUITES_AES_GCM:
            return hw_suites_aes_gcm;
        case NEON_TLS_HW_SUITES_CHACHA20:
            return hw_suites_chacha20;
        default:
            return hw_suites_all;
    }
}

/** @copydoc neon_tls_hw_ciphersuite_name */
const char *neon_tls_hw_ciphersuite_name(int ciphersuite) {
    const char *name = mbedtls_ssl_get_ciphersuite_name(ciphersuite);
    return name != NULL ? name : "?";
}

/** @copydoc neon_tls_hw_note_handshake */
void neon_tls_hw_note_handshake(const struct mbedtls_ssl_context *ssl) {
    if (ssl != NULL) {
        hw_stats.last_ciphersuite = mbedtls_ssl_get_ciphersuite_id_from_ssl(ssl);
    }
}

/** @copydoc neon_tls_hw_gcm_encrypt */
FX1_SEND_PATH int neon_tls_hw_gcm_encrypt(const unsigned char key[16], size_t length, const unsigned char *iv, size_t iv_len,
                            const unsigned char *add, size_t add_len, const unsigned char *input,
                            unsigned char *output, size_t tag_len, unsigned char *tag) {
#if defined(CONFIG_NEON_MDF_TLS_HW_AES_GCM)
    if (hw_below(length, CONFIG_NEON_MDF_TLS_HW_GCM_MIN_BYTES) || iv_len != NEON_AES_GCM_IV_BYTES ||
        tag_len < NEON_AES_GCM_TAG_MIN_BYTES || tag_len > NEON_AES_GCM_TAG_MAX_BYTES || length > 0xFFFFFFFFUL ||
        add_len > 0xFFFFFFFFUL || hw_gcm_engine == HW_ENGINE_ABSENT || !hw_lock()) {
        ++hw_stats.gcm_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    const uint32_t start = hw_cycles();
    neon_status_t status = NEON_OK;
    hw_gcm_open();
    if (hw_gcm_engine != HW_ENGINE_READY) {
        status = NEON_NOT_SUPPORTED;
    } else if (hw_gcm.key_loaded == 0U || memcmp(hw_gcm_key, key, sizeof(hw_gcm_key)) != 0) {
        status = neon_aes_gcm_set_key(&hw_gcm, key, sizeof(hw_gcm_key));
        memcpy(hw_gcm_key, key, sizeof(hw_gcm_key));
    }
    if (status == NEON_OK) {
        status = neon_aes_gcm_encrypt(&hw_gcm, iv, add, (uint32_t)add_len, input, output, (uint32_t)length, tag,
                                      (uint32_t)tag_len);
    }
    hw_stats.hw_cycles += hw_cycles() - start;
    hw_unlock();
    if (status == NEON_OK) {
        ++hw_stats.gcm_encrypt_hw;
        hw_stats.gcm_bytes_hw += (uint32_t)length;
        return 0;
    }
    if (status == NEON_NOT_SUPPORTED) {
        ++hw_stats.gcm_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    ++hw_stats.hw_errors;
    if (hw_overlap(input, output, length)) {
        return MBEDTLS_ERR_PLATFORM_HW_ACCEL_FAILED; /* the plaintext may be partly overwritten */
    }
    ++hw_stats.gcm_sw;
    return NEON_TLS_HW_NOT_HANDLED;
#else
    (void)key, (void)length, (void)iv, (void)iv_len, (void)add, (void)add_len, (void)input, (void)output;
    (void)tag_len, (void)tag;
    return NEON_TLS_HW_NOT_HANDLED;
#endif
}

/** @copydoc neon_tls_hw_gcm_decrypt */
int neon_tls_hw_gcm_decrypt(const unsigned char key[16], size_t length, const unsigned char *iv, size_t iv_len,
                            const unsigned char *add, size_t add_len, const unsigned char *tag, size_t tag_len,
                            const unsigned char *input, unsigned char *output) {
#if defined(CONFIG_NEON_MDF_TLS_HW_AES_GCM)
    if (hw_below(length, CONFIG_NEON_MDF_TLS_HW_GCM_MIN_BYTES) || iv_len != NEON_AES_GCM_IV_BYTES ||
        tag_len < NEON_AES_GCM_TAG_MIN_BYTES || tag_len > NEON_AES_GCM_TAG_MAX_BYTES || length > 0xFFFFFFFFUL ||
        add_len > 0xFFFFFFFFUL || hw_gcm_engine == HW_ENGINE_ABSENT || !hw_lock()) {
        ++hw_stats.gcm_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    const uint32_t start = hw_cycles();
    neon_status_t status = NEON_OK;
    hw_gcm_open();
    if (hw_gcm_engine != HW_ENGINE_READY) {
        status = NEON_NOT_SUPPORTED;
    } else if (hw_gcm.key_loaded == 0U || memcmp(hw_gcm_key, key, sizeof(hw_gcm_key)) != 0) {
        status = neon_aes_gcm_set_key(&hw_gcm, key, sizeof(hw_gcm_key));
        memcpy(hw_gcm_key, key, sizeof(hw_gcm_key));
    }
    if (status == NEON_OK) {
        status = neon_aes_gcm_decrypt(&hw_gcm, iv, add, (uint32_t)add_len, input, output, (uint32_t)length, tag,
                                      (uint32_t)tag_len);
    }
    const uint32_t error = hw_gcm.last_error;
    hw_stats.hw_cycles += hw_cycles() - start;
    hw_unlock();
    if (status == NEON_OK) {
        ++hw_stats.gcm_decrypt_hw;
        hw_stats.gcm_bytes_hw += (uint32_t)length;
        return 0;
    }
    if (status == NEON_NOT_SUPPORTED) {
        ++hw_stats.gcm_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    if (status == NEON_ERROR && error == NEON_AES_GCM_ERROR_AUTH) {
        ++hw_stats.gcm_auth_failed;
        if (length != 0U) {
            memset(output, 0, length); /* as mbedtls_gcm_auth_decrypt() */
        }
        return MBEDTLS_ERR_GCM_AUTH_FAILED;
    }
    ++hw_stats.hw_errors;
    if (hw_overlap(input, output, length)) {
        return MBEDTLS_ERR_GCM_AUTH_FAILED; /* the ciphertext may be partly overwritten: reject the record */
    }
    ++hw_stats.gcm_sw;
    return NEON_TLS_HW_NOT_HANDLED;
#else
    (void)key, (void)length, (void)iv, (void)iv_len, (void)add, (void)add_len, (void)tag, (void)tag_len;
    (void)input, (void)output;
    return NEON_TLS_HW_NOT_HANDLED;
#endif
}

/** @copydoc neon_tls_hw_chacha20_block */
int neon_tls_hw_chacha20_block(const uint32_t state[16], unsigned char keystream[64]) {
#if defined(CONFIG_NEON_MDF_TLS_HW_CHACHA20)
    if (hw_chacha_engine == HW_ENGINE_ABSENT) {
        ++hw_stats.chacha20_blocks_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    /* RFC 8439 state: constants, key words 4..11, counter 12, nonce words 13..15 (little-endian words). */
    uint8_t nonce[NEON_CHACHA20_NONCE_BYTES];
    for (uint32_t i = 0U; i < 3U; ++i) {
        const uint32_t word = state[13U + i];
        nonce[4U * i] = (uint8_t)word;
        nonce[4U * i + 1U] = (uint8_t)(word >> 8U);
        nonce[4U * i + 2U] = (uint8_t)(word >> 16U);
        nonce[4U * i + 3U] = (uint8_t)(word >> 24U);
    }
    const uint32_t start = hw_cycles();
    neon_status_t status = NEON_OK;
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
    taskENTER_CRITICAL();
#endif
    if (hw_chacha_engine == HW_ENGINE_UNKNOWN) {
        hw_chacha_engine =
            neon_chacha20_init(&hw_chacha, NEON_CHACHA20_0) == NEON_OK ? HW_ENGINE_READY : HW_ENGINE_ABSENT;
    }
    if (hw_chacha_engine != HW_ENGINE_READY) {
        status = NEON_NOT_SUPPORTED;
    } else if (hw_chacha.key_loaded == 0U || memcmp(hw_chacha_key, &state[4], sizeof(hw_chacha_key)) != 0) {
        uint8_t key[NEON_CHACHA20_KEY_BYTES];
        for (uint32_t i = 0U; i < 8U; ++i) {
            const uint32_t word = state[4U + i];
            key[4U * i] = (uint8_t)word;
            key[4U * i + 1U] = (uint8_t)(word >> 8U);
            key[4U * i + 2U] = (uint8_t)(word >> 16U);
            key[4U * i + 3U] = (uint8_t)(word >> 24U);
        }
        status = neon_chacha20_set_key(&hw_chacha, key);
        memcpy(hw_chacha_key, &state[4], sizeof(hw_chacha_key));
        volatile uint8_t *wipe = key;
        for (uint32_t i = 0U; i < sizeof(key); ++i) {
            wipe[i] = 0U;
        }
    }
    if (status == NEON_OK) {
        status = neon_chacha20_block(&hw_chacha, nonce, state[12], keystream);
    }
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
    taskEXIT_CRITICAL();
#endif
    hw_stats.hw_cycles += hw_cycles() - start;
    if (status == NEON_OK) {
        ++hw_stats.chacha20_blocks_hw;
        return 0;
    }
    if (status != NEON_NOT_SUPPORTED) {
        ++hw_stats.hw_errors;
    }
    ++hw_stats.chacha20_blocks_sw;
    return NEON_TLS_HW_NOT_HANDLED;
#else
    (void)state, (void)keystream;
    return NEON_TLS_HW_NOT_HANDLED;
#endif
}

/** @copydoc neon_tls_hw_sha256 */
int neon_tls_hw_sha256(const unsigned char *input, size_t ilen, unsigned char output[32]) {
#if defined(CONFIG_NEON_MDF_TLS_HW_SHA256)
    if (hw_below(ilen, CONFIG_NEON_MDF_TLS_HW_SHA256_MIN_BYTES) || ilen > 0xFFFFFFFFUL ||
        hw_sha_engine == HW_ENGINE_ABSENT || !hw_lock()) {
        ++hw_stats.sha256_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    const uint32_t start = hw_cycles();
    neon_status_t status = NEON_OK;
    if (hw_sha_engine == HW_ENGINE_UNKNOWN) {
        hw_sha_engine = neon_sha_init(&hw_sha, NEON_SHA_0) == NEON_OK ? HW_ENGINE_READY : HW_ENGINE_ABSENT;
    }
    if (hw_sha_engine != HW_ENGINE_READY) {
        status = NEON_NOT_SUPPORTED;
    } else {
        status = neon_sha_compute(&hw_sha, NEON_SHA_ALGORITHM_SHA256, input, (uint32_t)ilen, output,
                                  NEON_SHA256_DIGEST_BYTES);
    }
    hw_stats.hw_cycles += hw_cycles() - start;
    hw_unlock();
    if (status == NEON_OK) {
        ++hw_stats.sha256_hw;
        hw_stats.sha256_bytes_hw += (uint32_t)ilen;
        return 0;
    }
    if (status != NEON_NOT_SUPPORTED) {
        ++hw_stats.hw_errors;
    }
    ++hw_stats.sha256_sw;
    return NEON_TLS_HW_NOT_HANDLED;
#else
    (void)input, (void)ilen, (void)output;
    return NEON_TLS_HW_NOT_HANDLED;
#endif
}

/** @copydoc neon_tls_hw_ecdsa_verify */
int neon_tls_hw_ecdsa_verify(const struct mbedtls_ecp_group *grp, const unsigned char *buf, size_t blen,
                             const struct mbedtls_ecp_point *Q, const struct mbedtls_mpi *r,
                             const struct mbedtls_mpi *s) {
#if defined(CONFIG_NEON_MDF_TLS_HW_ECDSA)
    /* The engine serves only when it takes the digest (input kind DIGEST, checked when hw_ecdsa_open() opens it). */
    if (grp == NULL || grp->id != MBEDTLS_ECP_DP_SECP256R1 || blen == 0U || hw_ecdsa_engine == HW_ENGINE_ABSENT) {
        ++hw_stats.ecdsa_verify_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    uint8_t digest[NEON_ECDSA_P256_INPUT_BYTES];
    hw_ecdsa_digest(buf, blen, digest);
    uint8_t point[1U + NEON_ECDSA_P256_PUBLIC_KEY_BYTES];
    uint8_t signature[NEON_ECDSA_P256_SIGNATURE_BYTES];
    size_t point_size = 0U;
    if (mbedtls_ecp_point_write_binary(grp, Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &point_size, point, sizeof(point)) != 0 ||
        point_size != sizeof(point)) {
        ++hw_stats.ecdsa_verify_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    if (mbedtls_mpi_write_binary(r, signature, NEON_ECDSA_P256_BYTES) != 0 ||
        mbedtls_mpi_write_binary(s, &signature[NEON_ECDSA_P256_BYTES], NEON_ECDSA_P256_BYTES) != 0) {
        return MBEDTLS_ERR_ECP_VERIFY_FAILED; /* r or s >= 2^256: out of range */
    }
    if (!hw_ecdsa_lock()) {
        ++hw_stats.ecdsa_verify_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    const uint32_t start = hw_cycles();
    neon_status_t status = NEON_NOT_SUPPORTED;
    uint32_t valid = 0U;
    if (hw_ecdsa_open()) {
        status = neon_ecdsa_verify(&hw_ecdsa, NEON_ECDSA_CURVE_P256, &point[1], digest, signature, &valid);
    }
    hw_stats.hw_cycles += hw_cycles() - start;
    hw_ecdsa_unlock();
    if (status == NEON_OK) {
        ++hw_stats.ecdsa_verify_hw;
        return valid != 0U ? 0 : MBEDTLS_ERR_ECP_VERIFY_FAILED;
    }
    if (status != NEON_NOT_SUPPORTED) {
        ++hw_stats.hw_errors;
    }
    ++hw_stats.ecdsa_verify_sw;
    return NEON_TLS_HW_NOT_HANDLED;
#else
    (void)grp, (void)buf, (void)blen, (void)Q, (void)r, (void)s;
    return NEON_TLS_HW_NOT_HANDLED;
#endif
}

/** @copydoc neon_tls_hw_ecdsa_sign */
int neon_tls_hw_ecdsa_sign(const struct mbedtls_ecp_group *grp, struct mbedtls_mpi *r, struct mbedtls_mpi *s,
                           const struct mbedtls_mpi *d, const unsigned char *buf, size_t blen) {
#if defined(CONFIG_NEON_MDF_TLS_HW_ECDSA)
    if (grp == NULL || grp->id != MBEDTLS_ECP_DP_SECP256R1 || blen == 0U || hw_ecdsa_engine == HW_ENGINE_ABSENT) {
        ++hw_stats.ecdsa_sign_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    uint8_t digest[NEON_ECDSA_P256_INPUT_BYTES];
    hw_ecdsa_digest(buf, blen, digest);
    uint8_t key[NEON_ECDSA_P256_BYTES];
    uint8_t signature[NEON_ECDSA_P256_SIGNATURE_BYTES];
    if (mbedtls_mpi_cmp_int(d, 1) < 0 || mbedtls_mpi_cmp_mpi(d, &grp->N) >= 0 ||
        mbedtls_mpi_write_binary(d, key, sizeof(key)) != 0) {
        ++hw_stats.ecdsa_sign_sw; /* out of range: software reports the error */
        return NEON_TLS_HW_NOT_HANDLED;
    }
    if (!hw_ecdsa_lock()) {
        mbedtls_platform_zeroize(key, sizeof(key));
        ++hw_stats.ecdsa_sign_sw;
        return NEON_TLS_HW_NOT_HANDLED;
    }
    const uint32_t start = hw_cycles();
    neon_status_t status = NEON_NOT_SUPPORTED;
    if (hw_ecdsa_open()) {
        status = neon_ecdsa_sign(&hw_ecdsa, NEON_ECDSA_CURVE_P256, key, digest, signature);
    }
    mbedtls_platform_zeroize(key, sizeof(key));
    hw_stats.hw_cycles += hw_cycles() - start;
    hw_ecdsa_unlock();
    if (status == NEON_OK) {
        int ret = mbedtls_mpi_read_binary(r, signature, NEON_ECDSA_P256_BYTES);
        if (ret == 0) {
            ret = mbedtls_mpi_read_binary(s, &signature[NEON_ECDSA_P256_BYTES], NEON_ECDSA_P256_BYTES);
        }
        ++hw_stats.ecdsa_sign_hw;
        return ret;
    }
    if (status != NEON_NOT_SUPPORTED) {
        ++hw_stats.hw_errors;
    }
    ++hw_stats.ecdsa_sign_sw;
    return NEON_TLS_HW_NOT_HANDLED;
#else
    (void)grp, (void)r, (void)s, (void)d, (void)buf, (void)blen;
    return NEON_TLS_HW_NOT_HANDLED;
#endif
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static uint32_t hw_cycles(void) {
    uint32_t value;
    __asm__ volatile("csrr %0, mcycle" : "=r"(value));
    return value;
}

/* Take the AES-GCM/SHA mutex (created on first use); 0 when another task keeps it too long. */
static int hw_lock(void) {
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
    return hw_mutex_take(&hw_mutex, NEON_TLS_HW_LOCK_WAIT_MS);
#else
    return 1;
#endif
}

static void hw_unlock(void) {
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
    hw_mutex_give(hw_mutex);
#endif
}

#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
/* Take *mutex, creating it on first use; 1 before the scheduler runs (one caller). */
static int hw_mutex_take(SemaphoreHandle_t *mutex, uint32_t wait_ms) {
    if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) {
        return 1;
    }
    if (*mutex == NULL) {
        vTaskSuspendAll();
        if (*mutex == NULL) {
            *mutex = xSemaphoreCreateMutex();
        }
        (void)xTaskResumeAll();
        if (*mutex == NULL) {
            return 0;
        }
    }
    return xSemaphoreTake(*mutex, pdMS_TO_TICKS(wait_ms)) == pdTRUE;
}

static void hw_mutex_give(SemaphoreHandle_t mutex) {
    if (mutex != NULL && xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
        (void)xSemaphoreGive(mutex);
    }
}
#endif

#if defined(CONFIG_NEON_MDF_TLS_HW_ECDSA)
/* Take the ECDSA mutex (the engine is independent of AES-GCM/SHA). */
static int hw_ecdsa_lock(void) {
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
    return hw_mutex_take(&hw_ecdsa_mutex, NEON_TLS_HW_ECDSA_LOCK_WAIT_MS);
#else
    return 1;
#endif
}

static void hw_ecdsa_unlock(void) {
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
    hw_mutex_give(hw_ecdsa_mutex);
#endif
}

/* First use (ECDSA lock held): open the engine. It serves mbedTLS only when it takes the digest (input kind DIGEST,
 * which neon_ecdsa_init() detects by default); an engine that re-hashes its input is closed again and ECDSA stays in
 * software. 1 when ready. */
static int hw_ecdsa_open(void) {
    if (hw_ecdsa_engine == HW_ENGINE_UNKNOWN) {
        /* Set once the init (and its input-kind probe) is over: other tasks test the state without the lock. */
        hw_engine_t engine = HW_ENGINE_ABSENT;
        if (neon_ecdsa_init(&hw_ecdsa, NEON_ECDSA_0) == NEON_OK) {
            if (neon_ecdsa_get_input_kind(&hw_ecdsa) == NEON_ECDSA_INPUT_DIGEST) {
                engine = HW_ENGINE_READY;
            } else {
                (void)neon_ecdsa_deinit(&hw_ecdsa);
            }
        }
        hw_ecdsa_engine = engine;
    }
    return hw_ecdsa_engine == HW_ENGINE_READY ? 1 : 0;
}

/* Engine input block for a hash of blen bytes on P-256: the integer mbedTLS derive_mpi() takes, i.e. the leftmost
 * 256 bits of a longer hash (SHA-384/512, e.g. a DTLS CertificateVerify after a peer chose ecdsa+SHA-384), a shorter
 * one right-aligned behind leading zeros. The engine then computes the same e (and the same RFC 6979 h1 octets). */
static void hw_ecdsa_digest(const unsigned char *buf, size_t blen, uint8_t digest[NEON_ECDSA_P256_INPUT_BYTES]) {
    if (blen >= NEON_ECDSA_P256_INPUT_BYTES) {
        memcpy(digest, buf, NEON_ECDSA_P256_INPUT_BYTES);
    } else {
        memset(digest, 0, NEON_ECDSA_P256_INPUT_BYTES - blen);
        memcpy(&digest[NEON_ECDSA_P256_INPUT_BYTES - blen], buf, blen);
    }
}
#endif

static int hw_overlap(const void *a, const void *b, size_t size_bytes) {
    const uintptr_t x = (uintptr_t)a;
    const uintptr_t y = (uintptr_t)b;
    return size_bytes != 0U && x < y + size_bytes && y < x + size_bytes;
}

/* size_bytes < minimum (a function: the Kconfig minimum may be 0). */
static int hw_below(size_t size_bytes, uint32_t minimum) {
    return size_bytes < (size_t)minimum;
}

#if defined(CONFIG_NEON_MDF_TLS_HW_AES_GCM)
/* First use (lock held): open the engine. With CONFIG_NEON_MDF_TLS_HW_GCM_DMA the payload goes by DMA (in place when
 * the record or packet lies in the DMA window, else through hw_gcm_stage); when the controller does not answer the
 * engine keeps the AXI window path. */
static void hw_gcm_open(void) {
    if (hw_gcm_engine != HW_ENGINE_UNKNOWN) {
        return;
    }
    hw_gcm_engine = neon_aes_gcm_init(&hw_gcm, NEON_AES_GCM_0) == NEON_OK ? HW_ENGINE_READY : HW_ENGINE_ABSENT;
#if defined(CONFIG_NEON_MDF_TLS_HW_GCM_DMA)
    if (hw_gcm_engine == HW_ENGINE_READY) {
        neon_aes_gcm_config_t config = {.data_path = NEON_AES_GCM_DATA_DMA,
                                        .dma_min_bytes = CONFIG_NEON_MDF_TLS_HW_GCM_DMA_MIN_BYTES};
#if CONFIG_NEON_MDF_TLS_HW_GCM_DMA_STAGE_BYTES > 0
        config.dma_buffer = hw_gcm_stage;
        config.dma_buffer_bytes = sizeof(hw_gcm_stage);
#endif
        (void)neon_aes_gcm_set_config(&hw_gcm, &config);
    }
#endif
}
#endif
