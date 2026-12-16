/**
 * @file    neon_tls_srtp.h
 * @brief   SRTP/SRTCP with the AEAD_AES_128_GCM profile (RFC 7714) for WebRTC media (CONFIG_NEON_MDF_TLS_DTLS_SRTP).
 * @details One context per direction (outbound or inbound), keyed from the DTLS-SRTP keying material:
 *            - session keys and salts: RFC 3711 4.3 key derivation (AES-128 counter mode PRF, key derivation rate 0;
 *              the 96-bit master salt is used as the leading 12 bytes of the 112-bit PRF salt, as libsrtp and
 *              pion/srtp do), labels 0x00/0x02 (SRTP key/salt) and 0x03/0x05 (SRTCP key/salt);
 *            - SRTP (RFC 7714 8.1): IV = (0x0000 || SSRC || ROC || SEQ) XOR salt, AAD = RTP header (CSRCs and
 *              extension included), payload encrypted in place, 16-byte tag appended;
 *            - SRTCP (RFC 7714 9.1, encrypted): IV = (0x0000 || SSRC || 0x0000 || 0 || index) XOR salt, AAD = first 8
 *              header bytes || E-flag/index, then tag and E-flag/index appended.
 *          The GCM work goes through mbedtls_gcm_crypt_and_tag()/mbedtls_gcm_auth_decrypt(): with
 *          CONFIG_NEON_MDF_TLS_HW_AES_GCM it runs on the FX1 AES-GCM engine (neon_tls_hw.h counters), otherwise in
 *          software.
 *
 *          State per context: one rollover counter (ROC) and one highest sequence number, so one media SSRC per
 *          direction (the WebRTC publisher has one video SSRC); the SRTCP index counts every protected RTCP packet.
 *          No replay database: inbound packets are only authenticated.
 * @note    A context is used by one task at a time. Packets are modified in place.
 */
#ifndef __NEON_TLS_SRTP_H__
#define __NEON_TLS_SRTP_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stddef.h>
#include <stdint.h>

#include "mbedtls/gcm.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define NEON_TLS_SRTP_PROFILE_AEAD_AES_128_GCM 0x0007U /* IANA DTLS-SRTP protection profile */
#define NEON_TLS_SRTP_KEY_BYTES 16U                    /* master key */
#define NEON_TLS_SRTP_SALT_BYTES 12U                   /* master salt */
#define NEON_TLS_SRTP_TAG_BYTES 16U
#define NEON_TLS_SRTP_MAX_TRAILER_BYTES 20U            /* SRTCP: tag + E-flag/index */
/* DTLS-SRTP keying material of the profile (RFC 5764 4.2): client key, server key, client salt, server salt. */
#define NEON_TLS_SRTP_KEYING_MATERIAL_BYTES (2U * (NEON_TLS_SRTP_KEY_BYTES + NEON_TLS_SRTP_SALT_BYTES))

/* Results (negative). */
#define NEON_TLS_SRTP_OK 0
#define NEON_TLS_SRTP_ERR_BAD_INPUT (-1)  /* not an RTP/RTCP packet, too short, no room for the trailer */
#define NEON_TLS_SRTP_ERR_AUTH (-2)       /* authentication tag mismatch */
#define NEON_TLS_SRTP_ERR_CRYPTO (-3)     /* mbedTLS/engine failure */

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct neon_tls_srtp_s {
    /* Owned by neon_tls_srtp.c. */
    mbedtls_gcm_context rtp_gcm;
    mbedtls_gcm_context rtcp_gcm;
    uint8_t rtp_salt[NEON_TLS_SRTP_SALT_BYTES];
    uint8_t rtcp_salt[NEON_TLS_SRTP_SALT_BYTES];
    uint32_t roc;           /* RTP rollover counter */
    uint16_t highest_seq;   /* highest RTP sequence number protected/accepted */
    uint8_t seq_valid;      /* highest_seq holds a packet */
    uint8_t ready;
    uint32_t rtcp_index;    /* next SRTCP index (outbound) */
    uint32_t rtp_packets;   /* packets protected/unprotected */
    uint32_t rtcp_packets;
    uint32_t auth_failures;
} neon_tls_srtp_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Derive the session keys of one direction from its master key and salt.
 * @param[out] ctx Context.
 * @param[in] profile NEON_TLS_SRTP_PROFILE_AEAD_AES_128_GCM.
 * @param[in] master_key NEON_TLS_SRTP_KEY_BYTES bytes.
 * @param[in] master_salt NEON_TLS_SRTP_SALT_BYTES bytes.
 * @return NEON_TLS_SRTP_OK, NEON_TLS_SRTP_ERR_BAD_INPUT (profile) or NEON_TLS_SRTP_ERR_CRYPTO.
 */
int neon_tls_srtp_init(neon_tls_srtp_t *ctx, uint32_t profile, const uint8_t *master_key, const uint8_t *master_salt);

/** @brief Wipe the keys. */
void neon_tls_srtp_free(neon_tls_srtp_t *ctx);

/**
 * @brief RTP -> SRTP in place.
 * @param[in,out] ctx Outbound context.
 * @param[in,out] packet RTP packet; capacity at least *size + NEON_TLS_SRTP_TAG_BYTES.
 * @param[in,out] size Packet length in, SRTP length out.
 * @param[in] capacity Bytes available at packet.
 * @return NEON_TLS_SRTP_OK or a negative NEON_TLS_SRTP_ERR_*.
 */
int neon_tls_srtp_protect(neon_tls_srtp_t *ctx, uint8_t *packet, size_t *size, size_t capacity);

/**
 * @brief SRTP -> RTP in place (authenticated).
 * @param[in,out] ctx Inbound context.
 * @param[in,out] packet SRTP packet.
 * @param[in,out] size Packet length in, RTP length out.
 * @return NEON_TLS_SRTP_OK or a negative NEON_TLS_SRTP_ERR_*.
 */
int neon_tls_srtp_unprotect(neon_tls_srtp_t *ctx, uint8_t *packet, size_t *size);

/**
 * @brief RTCP (compound) -> SRTCP in place, encrypted.
 * @param[in,out] ctx Outbound context.
 * @param[in,out] packet RTCP packet; capacity at least *size + NEON_TLS_SRTP_MAX_TRAILER_BYTES.
 * @param[in,out] size Packet length in, SRTCP length out.
 * @param[in] capacity Bytes available at packet.
 * @return NEON_TLS_SRTP_OK or a negative NEON_TLS_SRTP_ERR_*.
 */
int neon_tls_srtp_protect_rtcp(neon_tls_srtp_t *ctx, uint8_t *packet, size_t *size, size_t capacity);

/**
 * @brief SRTCP -> RTCP in place (authenticated; encrypted or E = 0).
 * @param[in,out] ctx Inbound context.
 * @param[in,out] packet SRTCP packet.
 * @param[in,out] size Packet length in, RTCP length out.
 * @return NEON_TLS_SRTP_OK or a negative NEON_TLS_SRTP_ERR_*.
 */
int neon_tls_srtp_unprotect_rtcp(neon_tls_srtp_t *ctx, uint8_t *packet, size_t *size);

#ifdef __cplusplus
}
#endif

#endif /* __NEON_TLS_SRTP_H__ */
