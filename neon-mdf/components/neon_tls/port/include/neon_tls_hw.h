/**
 * @file    neon_tls_hw.h
 * @brief   Neon TLS hardware crypto: FX1 accelerators behind mbedTLS 3.6 (CONFIG_NEON_MDF_TLS_HW_CRYPTO).
 * @details mbedTLS keeps its software code; five small "Neon:" patches hand the operations the FX1 FPGA camera
 *          Profile 1 engines can do to port/neon_tls_hw.c, which calls the Neon drivers:
 *            gcm.h / gcm.c   AES-128 key kept by mbedtls_gcm_setkey(); mbedtls_gcm_crypt_and_tag() (encrypt) and
 *                            mbedtls_gcm_auth_decrypt() with a 96-bit IV and a 12..16-byte tag -> aes_gcm driver
 *            chacha20.c      every 64-byte keystream block -> chacha20 driver (Poly1305 stays in software)
 *            sha256.c        one-shot mbedtls_sha256() (also mbedtls_md() of a buffer) -> sha driver
 *            ecdsa.c         mbedtls_ecdsa_verify() and mbedtls_ecdsa_sign*() on P-256 (hash of any length) ->
 *                            ecdsa driver, only when the engine takes a digest (neon_ecdsa_get_input_kind() after
 *                            the first init: PDI profile1_1812 on)
 *          Everything else stays in software, and so does an operation whose engine is absent, busy (another
 *          task holds it) or fails. The counters of neon_tls_hw_get_stats() tell what ran where.
 *
 *          TLS 1.2 uses the engines only with suites whose bulk cipher they implement: offer
 *          neon_tls_hw_ciphersuites() through neon_tls_altcp_set_ciphersuites() (lwIP altcp clients) or
 *          mbedtls_ssl_conf_ciphersuites(). Servers that prefer AES-256-GCM (EMQX does) otherwise pick a suite
 *          the engines cannot run.
 * @note    The engines are shared: one mutex (FreeRTOS) serializes the AES-GCM and SHA hooks, another the ECDSA
 *          hooks; bare metal has one caller. Calls poll the engines (no interrupt), the longest is an ECDSA
 *          verification (about 32 ms on the 50 MHz engine of PDI profile1_crypto_1712).
 */
#ifndef __NEON_TLS_HW_H__
#define __NEON_TLS_HW_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
/* Hook result: the operation was not done, mbedTLS runs its software code. */
#define NEON_TLS_HW_NOT_HANDLED 1

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** Ciphersuite sets whose bulk cipher runs on the engines (TLS 1.2, ECDHE with ECDSA or RSA certificates). */
typedef enum {
    NEON_TLS_HW_SUITES_ALL = 0,      /* AES-128-GCM-SHA256 first, then ChaCha20-Poly1305-SHA256. */
    NEON_TLS_HW_SUITES_AES_GCM = 1,  /* ECDHE-ECDSA/RSA-WITH-AES-128-GCM-SHA256 only. */
    NEON_TLS_HW_SUITES_CHACHA20 = 2, /* ECDHE-ECDSA/RSA-WITH-CHACHA20-POLY1305-SHA256 only. */
} neon_tls_hw_suites_t;

/** Where the hooked operations ran since boot or neon_tls_hw_reset_stats(). */
typedef struct {
    uint32_t gcm_encrypt_hw;      /* AES-GCM encryptions on the engine. */
    uint32_t gcm_decrypt_hw;      /* AES-GCM authenticated decryptions on the engine. */
    uint32_t gcm_sw;              /* AES-GCM one-shot calls left to software (key size, IV, length, busy). */
    uint32_t gcm_auth_failed;     /* Engine decryptions that rejected the tag. */
    uint32_t gcm_bytes_hw;        /* Payload bytes through the engine. */
    uint32_t gcm_dma_in_place;    /* Engine messages whose payload the DMA moved in place (buffers in the window). */
    uint32_t gcm_dma_staged;      /* Engine messages whose payload the DMA moved through the staging buffer. */
    uint32_t gcm_dma_bypassed;    /* Engine messages moved by the CPU although the DMA path is configured. */
    uint32_t chacha20_blocks_hw;  /* ChaCha20 keystream blocks from the engine. */
    uint32_t chacha20_blocks_sw;  /* ChaCha20 blocks computed in software. */
    uint32_t sha256_hw;           /* One-shot SHA-256 on the engine. */
    uint32_t sha256_sw;           /* One-shot SHA-256 left to software. */
    uint32_t sha256_bytes_hw;
    uint32_t ecdsa_verify_hw;     /* P-256 verifications on the engine. */
    uint32_t ecdsa_verify_sw;     /* ECDSA verifications left to software (curve, hash size, input kind). */
    uint32_t ecdsa_sign_hw;       /* P-256 signatures on the engine (deterministic nonce, RFC 6979). */
    uint32_t ecdsa_sign_sw;       /* ECDSA signatures left to software. */
    uint32_t hw_errors;           /* Engine calls that failed (the operation then ran in software). */
    uint32_t hw_cycles;           /* CPU cycles spent inside engine calls (mcycle, wraps). */
    int last_ciphersuite;         /* IANA id of the last completed lwIP altcp handshake, 0 if none. */
} neon_tls_hw_stats_t;

struct altcp_tls_config;
struct mbedtls_ecp_group;
struct mbedtls_ecp_point;
struct mbedtls_mpi;
struct mbedtls_ssl_context;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Copy the counters.
 * @param[out] stats Destination.
 */
void neon_tls_hw_get_stats(neon_tls_hw_stats_t *stats);

/** @brief Clear the counters. */
void neon_tls_hw_reset_stats(void);

/**
 * @brief Ciphersuite list (0-terminated, static) for mbedtls_ssl_conf_ciphersuites().
 * @param[in] suites Set.
 * @return The list; NEON_TLS_HW_SUITES_ALL for an unknown value.
 */
const int *neon_tls_hw_ciphersuites(neon_tls_hw_suites_t suites);

/**
 * @brief Name of a ciphersuite id (mbedTLS name), "?" if unknown.
 * @param[in] ciphersuite IANA id.
 * @return Name.
 */
const char *neon_tls_hw_ciphersuite_name(int ciphersuite);

/**
 * @brief Offer only these ciphersuites in new sessions of an lwIP altcp TLS configuration.
 * @param[in,out] config Configuration from altcp_tls_create_config_client() (or server).
 * @param[in] ciphersuites 0-terminated list that stays valid while the configuration exists, NULL for the
 *            mbedTLS default.
 * @note Implemented in port/altcp_tls_mbedtls3.c. Call it under the tcpip core lock, between sessions.
 */
void neon_tls_altcp_set_ciphersuites(struct altcp_tls_config *config, const int *ciphersuites);

/* ---- hooks called by the patched mbedTLS sources (not for applications) ----------------------------------------- */
/** @brief Record the suite of a completed handshake (port/altcp_tls_mbedtls3.c). */
void neon_tls_hw_note_handshake(const struct mbedtls_ssl_context *ssl);

/**
 * @brief AES-GCM encryption hook (gcm.c mbedtls_gcm_crypt_and_tag(), MBEDTLS_GCM_ENCRYPT).
 * @return 0, a negative mbedTLS error, or NEON_TLS_HW_NOT_HANDLED.
 */
int neon_tls_hw_gcm_encrypt(const unsigned char key[16], size_t length, const unsigned char *iv, size_t iv_len,
                            const unsigned char *add, size_t add_len, const unsigned char *input,
                            unsigned char *output, size_t tag_len, unsigned char *tag);

/**
 * @brief AES-GCM authenticated decryption hook (gcm.c mbedtls_gcm_auth_decrypt()).
 * @return 0, MBEDTLS_ERR_GCM_AUTH_FAILED (output zeroed), or NEON_TLS_HW_NOT_HANDLED.
 */
int neon_tls_hw_gcm_decrypt(const unsigned char key[16], size_t length, const unsigned char *iv, size_t iv_len,
                            const unsigned char *add, size_t add_len, const unsigned char *tag, size_t tag_len,
                            const unsigned char *input, unsigned char *output);

/**
 * @brief ChaCha20 block hook (chacha20.c chacha20_block()): keystream of the RFC 8439 state.
 * @return 0 when keystream holds the block, NEON_TLS_HW_NOT_HANDLED otherwise.
 */
int neon_tls_hw_chacha20_block(const uint32_t state[16], unsigned char keystream[64]);

/**
 * @brief One-shot SHA-256 hook (sha256.c mbedtls_sha256(), is224 == 0).
 * @return 0 when output holds the digest, NEON_TLS_HW_NOT_HANDLED otherwise.
 */
int neon_tls_hw_sha256(const unsigned char *input, size_t ilen, unsigned char output[32]);

/**
 * @brief ECDSA verification hook (ecdsa.c mbedtls_ecdsa_verify_restartable() without restart context). P-256, hash of
 *        any length: the engine gets the integer mbedTLS derives (leftmost 256 bits, so a SHA-384 CertificateVerify
 *        runs on the engine too).
 * @return 0 (valid), MBEDTLS_ERR_ECP_VERIFY_FAILED, or NEON_TLS_HW_NOT_HANDLED.
 */
int neon_tls_hw_ecdsa_verify(const struct mbedtls_ecp_group *grp, const unsigned char *buf, size_t blen,
                             const struct mbedtls_ecp_point *Q, const struct mbedtls_mpi *r,
                             const struct mbedtls_mpi *s);

/**
 * @brief ECDSA signature hook (ecdsa.c mbedtls_ecdsa_sign_restartable() without restart context): P-256 over a
 *        hash of any length (leftmost 256 bits, as mbedTLS) on the engine. The engine's nonce is deterministic
 *        (RFC 6979 with HMAC-SHA-256 over the truncated hash), a valid nonce for every caller: f_rng is not used. With
 *        a SHA-256 hash the signature equals mbedTLS's deterministic one; with a longer hash it differs (mbedTLS runs
 *        its HMAC-DRBG with the message hash) but is just as valid.
 * @return 0 (r and s written), an mbedTLS error, or NEON_TLS_HW_NOT_HANDLED.
 */
int neon_tls_hw_ecdsa_sign(const struct mbedtls_ecp_group *grp, struct mbedtls_mpi *r, struct mbedtls_mpi *s,
                           const struct mbedtls_mpi *d, const unsigned char *buf, size_t blen);

#ifdef __cplusplus
}
#endif

#endif /* __NEON_TLS_HW_H__ */
