/**
 * @file    neon_tls_srtp.c
 * @brief   SRTP/SRTCP AEAD_AES_128_GCM (RFC 7714) with RFC 3711 key derivation; see neon_tls_srtp.h.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_tls_srtp.h"
#include <string.h>

#include "mbedtls/aes.h"
#include "mbedtls/platform_util.h"
#if defined(NEON_FAST_SEND_PATH)
#include "fx1_fw.h" /* FX1_SEND_PATH */
#else
#define FX1_SEND_PATH /* also built for the PC */
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define SRTP_LABEL_RTP_KEY 0x00U
#define SRTP_LABEL_RTP_SALT 0x02U
#define SRTP_LABEL_RTCP_KEY 0x03U
#define SRTP_LABEL_RTCP_SALT 0x05U
#define SRTP_RTP_HEADER_BYTES 12U
#define SRTP_RTCP_HEADER_BYTES 8U
#define SRTP_RTCP_INDEX_BYTES 4U
#define SRTP_RTCP_E_FLAG 0x80000000UL
#define SRTP_IV_BYTES 12U

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static int srtp_kdf(const uint8_t *master_key, const uint8_t *master_salt, uint8_t label, uint8_t *out,
                    size_t out_bytes);
static uint32_t srtp_be32(const uint8_t *p);
static void srtp_put_be32(uint8_t *p, uint32_t value);
static int srtp_rtp_header_size(const uint8_t *packet, size_t size, size_t *header_size);
static void srtp_iv(uint8_t iv[SRTP_IV_BYTES], const uint8_t salt[NEON_TLS_SRTP_SALT_BYTES], uint32_t ssrc,
                    uint32_t high, uint32_t low, uint32_t low_bytes);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
int neon_tls_srtp_init(neon_tls_srtp_t *ctx, uint32_t profile, const uint8_t *master_key, const uint8_t *master_salt) {
    if (ctx == NULL || master_key == NULL || master_salt == NULL ||
        profile != NEON_TLS_SRTP_PROFILE_AEAD_AES_128_GCM) {
        return NEON_TLS_SRTP_ERR_BAD_INPUT;
    }
    memset(ctx, 0, sizeof(*ctx));
    mbedtls_gcm_init(&ctx->rtp_gcm);
    mbedtls_gcm_init(&ctx->rtcp_gcm);
    uint8_t key[NEON_TLS_SRTP_KEY_BYTES];
    int ret = srtp_kdf(master_key, master_salt, SRTP_LABEL_RTP_KEY, key, sizeof(key));
    if (ret == 0) {
        ret = mbedtls_gcm_setkey(&ctx->rtp_gcm, MBEDTLS_CIPHER_ID_AES, key, 128U);
    }
    if (ret == 0) {
        ret = srtp_kdf(master_key, master_salt, SRTP_LABEL_RTP_SALT, ctx->rtp_salt, sizeof(ctx->rtp_salt));
    }
    if (ret == 0) {
        ret = srtp_kdf(master_key, master_salt, SRTP_LABEL_RTCP_KEY, key, sizeof(key));
    }
    if (ret == 0) {
        ret = mbedtls_gcm_setkey(&ctx->rtcp_gcm, MBEDTLS_CIPHER_ID_AES, key, 128U);
    }
    if (ret == 0) {
        ret = srtp_kdf(master_key, master_salt, SRTP_LABEL_RTCP_SALT, ctx->rtcp_salt, sizeof(ctx->rtcp_salt));
    }
    mbedtls_platform_zeroize(key, sizeof(key));
    if (ret != 0) {
        neon_tls_srtp_free(ctx);
        return NEON_TLS_SRTP_ERR_CRYPTO;
    }
    ctx->ready = 1U;
    return NEON_TLS_SRTP_OK;
}

void neon_tls_srtp_free(neon_tls_srtp_t *ctx) {
    if (ctx == NULL) {
        return;
    }
    mbedtls_gcm_free(&ctx->rtp_gcm);
    mbedtls_gcm_free(&ctx->rtcp_gcm);
    mbedtls_platform_zeroize(ctx, sizeof(*ctx));
}

FX1_SEND_PATH int neon_tls_srtp_protect(neon_tls_srtp_t *ctx, uint8_t *packet, size_t *size, size_t capacity) {
    size_t header = 0U;
    if (ctx == NULL || !ctx->ready || packet == NULL || size == NULL ||
        srtp_rtp_header_size(packet, *size, &header) != 0 || *size + NEON_TLS_SRTP_TAG_BYTES > capacity) {
        return NEON_TLS_SRTP_ERR_BAD_INPUT;
    }
    const uint16_t seq = (uint16_t)(((uint16_t)packet[2] << 8U) | packet[3]);
    /* Sender ROC: the sequence number wrapped (a step back of more than half the space). */
    if (ctx->seq_valid && seq < ctx->highest_seq && (uint16_t)(ctx->highest_seq - seq) > 0x8000U) {
        ++ctx->roc;
    }
    ctx->highest_seq = seq;
    ctx->seq_valid = 1U;
    uint8_t iv[SRTP_IV_BYTES];
    srtp_iv(iv, ctx->rtp_salt, srtp_be32(&packet[8]), ctx->roc, seq, 2U);
    const size_t payload = *size - header;
    if (mbedtls_gcm_crypt_and_tag(&ctx->rtp_gcm, MBEDTLS_GCM_ENCRYPT, payload, iv, sizeof(iv), packet, header,
                                  &packet[header], &packet[header], NEON_TLS_SRTP_TAG_BYTES, &packet[*size]) != 0) {
        return NEON_TLS_SRTP_ERR_CRYPTO;
    }
    *size += NEON_TLS_SRTP_TAG_BYTES;
    ++ctx->rtp_packets;
    return NEON_TLS_SRTP_OK;
}

int neon_tls_srtp_unprotect(neon_tls_srtp_t *ctx, uint8_t *packet, size_t *size) {
    size_t header = 0U;
    if (ctx == NULL || !ctx->ready || packet == NULL || size == NULL || *size < NEON_TLS_SRTP_TAG_BYTES ||
        srtp_rtp_header_size(packet, *size - NEON_TLS_SRTP_TAG_BYTES, &header) != 0) {
        return NEON_TLS_SRTP_ERR_BAD_INPUT;
    }
    const uint16_t seq = (uint16_t)(((uint16_t)packet[2] << 8U) | packet[3]);
    /* RFC 3711 3.3.1 index estimate: ROC - 1, ROC or ROC + 1 around the highest sequence number. */
    uint32_t roc = ctx->roc;
    if (ctx->seq_valid) {
        if (ctx->highest_seq < 0x8000U) {
            if (seq > ctx->highest_seq && (uint16_t)(seq - ctx->highest_seq) > 0x8000U) {
                roc = ctx->roc - 1U;
            }
        } else if (seq < (uint16_t)(ctx->highest_seq - 0x8000U)) {
            roc = ctx->roc + 1U;
        }
    }
    uint8_t iv[SRTP_IV_BYTES];
    srtp_iv(iv, ctx->rtp_salt, srtp_be32(&packet[8]), roc, seq, 2U);
    const size_t payload = *size - header - NEON_TLS_SRTP_TAG_BYTES;
    const int ret = mbedtls_gcm_auth_decrypt(&ctx->rtp_gcm, payload, iv, sizeof(iv), packet, header,
                                             &packet[header + payload], NEON_TLS_SRTP_TAG_BYTES, &packet[header],
                                             &packet[header]);
    if (ret != 0) {
        ++ctx->auth_failures;
        return ret == MBEDTLS_ERR_GCM_AUTH_FAILED ? NEON_TLS_SRTP_ERR_AUTH : NEON_TLS_SRTP_ERR_CRYPTO;
    }
    if (!ctx->seq_valid || roc > ctx->roc || (roc == ctx->roc && seq > ctx->highest_seq)) {
        ctx->roc = roc;
        ctx->highest_seq = seq;
        ctx->seq_valid = 1U;
    }
    *size -= NEON_TLS_SRTP_TAG_BYTES;
    ++ctx->rtp_packets;
    return NEON_TLS_SRTP_OK;
}

int neon_tls_srtp_protect_rtcp(neon_tls_srtp_t *ctx, uint8_t *packet, size_t *size, size_t capacity) {
    if (ctx == NULL || !ctx->ready || packet == NULL || size == NULL || *size < SRTP_RTCP_HEADER_BYTES ||
        (packet[0] >> 6) != 2U || *size + NEON_TLS_SRTP_MAX_TRAILER_BYTES > capacity) {
        return NEON_TLS_SRTP_ERR_BAD_INPUT;
    }
    const uint32_t index = ctx->rtcp_index & 0x7FFFFFFFUL;
    uint8_t iv[SRTP_IV_BYTES];
    srtp_iv(iv, ctx->rtcp_salt, srtp_be32(&packet[4]), 0U, index, 4U);
    uint8_t aad[SRTP_RTCP_HEADER_BYTES + SRTP_RTCP_INDEX_BYTES];
    memcpy(aad, packet, SRTP_RTCP_HEADER_BYTES);
    srtp_put_be32(&aad[SRTP_RTCP_HEADER_BYTES], SRTP_RTCP_E_FLAG | index);
    const size_t payload = *size - SRTP_RTCP_HEADER_BYTES;
    if (mbedtls_gcm_crypt_and_tag(&ctx->rtcp_gcm, MBEDTLS_GCM_ENCRYPT, payload, iv, sizeof(iv), aad, sizeof(aad),
                                  &packet[SRTP_RTCP_HEADER_BYTES], &packet[SRTP_RTCP_HEADER_BYTES],
                                  NEON_TLS_SRTP_TAG_BYTES, &packet[*size]) != 0) {
        return NEON_TLS_SRTP_ERR_CRYPTO;
    }
    srtp_put_be32(&packet[*size + NEON_TLS_SRTP_TAG_BYTES], SRTP_RTCP_E_FLAG | index);
    *size += NEON_TLS_SRTP_MAX_TRAILER_BYTES;
    ctx->rtcp_index = (index + 1U) & 0x7FFFFFFFUL;
    ++ctx->rtcp_packets;
    return NEON_TLS_SRTP_OK;
}

int neon_tls_srtp_unprotect_rtcp(neon_tls_srtp_t *ctx, uint8_t *packet, size_t *size) {
    if (ctx == NULL || !ctx->ready || packet == NULL || size == NULL ||
        *size < SRTP_RTCP_HEADER_BYTES + NEON_TLS_SRTP_MAX_TRAILER_BYTES || (packet[0] >> 6) != 2U) {
        return NEON_TLS_SRTP_ERR_BAD_INPUT;
    }
    const size_t total = *size;
    const uint32_t e_index = srtp_be32(&packet[total - SRTP_RTCP_INDEX_BYTES]);
    const uint32_t index = e_index & 0x7FFFFFFFUL;
    const uint8_t *tag = &packet[total - NEON_TLS_SRTP_MAX_TRAILER_BYTES];
    const size_t body = total - NEON_TLS_SRTP_MAX_TRAILER_BYTES; /* header + (encrypted) payload */
    uint8_t iv[SRTP_IV_BYTES];
    srtp_iv(iv, ctx->rtcp_salt, srtp_be32(&packet[4]), 0U, index, 4U);
    int ret;
    if ((e_index & SRTP_RTCP_E_FLAG) != 0U) {
        uint8_t aad[SRTP_RTCP_HEADER_BYTES + SRTP_RTCP_INDEX_BYTES];
        memcpy(aad, packet, SRTP_RTCP_HEADER_BYTES);
        srtp_put_be32(&aad[SRTP_RTCP_HEADER_BYTES], e_index);
        ret = mbedtls_gcm_auth_decrypt(&ctx->rtcp_gcm, body - SRTP_RTCP_HEADER_BYTES, iv, sizeof(iv), aad,
                                       sizeof(aad), tag, NEON_TLS_SRTP_TAG_BYTES, &packet[SRTP_RTCP_HEADER_BYTES],
                                       &packet[SRTP_RTCP_HEADER_BYTES]);
    } else {
        /* Unencrypted SRTCP: the whole packet and E-flag/index are AAD, nothing to decrypt. The index stays
         * after the packet until the tag check: move it next to the AAD. */
        uint8_t saved[NEON_TLS_SRTP_TAG_BYTES];
        memcpy(saved, tag, sizeof(saved));
        srtp_put_be32(&packet[body], e_index);
        ret = mbedtls_gcm_auth_decrypt(&ctx->rtcp_gcm, 0U, iv, sizeof(iv), packet, body + SRTP_RTCP_INDEX_BYTES,
                                       saved, NEON_TLS_SRTP_TAG_BYTES, NULL, NULL);
    }
    if (ret != 0) {
        ++ctx->auth_failures;
        return ret == MBEDTLS_ERR_GCM_AUTH_FAILED ? NEON_TLS_SRTP_ERR_AUTH : NEON_TLS_SRTP_ERR_CRYPTO;
    }
    *size = body;
    ++ctx->rtcp_packets;
    return NEON_TLS_SRTP_OK;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* RFC 3711 4.3.3 AES-CM PRF, key derivation rate 0: x = label at byte 7 XOR the master salt (12 bytes + 2 zero
 * bytes), keystream = AES_k(x || 0x0000), AES_k(x || 0x0001), ... */
static int srtp_kdf(const uint8_t *master_key, const uint8_t *master_salt, uint8_t label, uint8_t *out,
                    size_t out_bytes) {
    mbedtls_aes_context aes;
    uint8_t block[16];
    uint8_t stream[16];
    mbedtls_aes_init(&aes);
    int ret = mbedtls_aes_setkey_enc(&aes, master_key, 128U);
    memset(block, 0, sizeof(block));
    memcpy(block, master_salt, NEON_TLS_SRTP_SALT_BYTES);
    block[7] ^= label;
    for (size_t offset = 0U, counter = 0U; ret == 0 && offset < out_bytes; offset += 16U, ++counter) {
        block[14] = (uint8_t)(counter >> 8U);
        block[15] = (uint8_t)counter;
        ret = mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, block, stream);
        const size_t chunk = out_bytes - offset < 16U ? out_bytes - offset : 16U;
        memcpy(&out[offset], stream, chunk);
    }
    mbedtls_aes_free(&aes);
    mbedtls_platform_zeroize(stream, sizeof(stream));
    return ret;
}

static uint32_t srtp_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24U) | ((uint32_t)p[1] << 16U) | ((uint32_t)p[2] << 8U) | p[3];
}

static void srtp_put_be32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)(value >> 24U);
    p[1] = (uint8_t)(value >> 16U);
    p[2] = (uint8_t)(value >> 8U);
    p[3] = (uint8_t)value;
}

/* Fixed header, CSRCs and the header extension; 0 when the packet holds them. */
static int srtp_rtp_header_size(const uint8_t *packet, size_t size, size_t *header_size) {
    if (size < SRTP_RTP_HEADER_BYTES || (packet[0] >> 6) != 2U) {
        return -1;
    }
    size_t header = SRTP_RTP_HEADER_BYTES + 4U * (packet[0] & 0x0FU);
    if ((packet[0] & 0x10U) != 0U) {
        if (size < header + 4U) {
            return -1;
        }
        header += 4U + 4U * (((size_t)packet[header + 2U] << 8U) | packet[header + 3U]);
    }
    if (header > size) {
        return -1;
    }
    *header_size = header;
    return 0;
}

/* IV = (0x0000 || SSRC || high (4 bytes) || low (low_bytes, big-endian)) XOR salt. RTP: high = ROC, low = SEQ
 * (2 bytes). SRTCP: bytes 6..7 zero, low = index (4 bytes, top bit 0). */
static void srtp_iv(uint8_t iv[SRTP_IV_BYTES], const uint8_t salt[NEON_TLS_SRTP_SALT_BYTES], uint32_t ssrc,
                    uint32_t high, uint32_t low, uint32_t low_bytes) {
    memset(iv, 0, SRTP_IV_BYTES);
    srtp_put_be32(&iv[2], ssrc);
    if (low_bytes == 2U) {
        srtp_put_be32(&iv[6], high);
        iv[10] = (uint8_t)(low >> 8U);
        iv[11] = (uint8_t)low;
    } else {
        srtp_put_be32(&iv[8], low);
    }
    for (uint32_t i = 0U; i < SRTP_IV_BYTES; ++i) {
        iv[i] ^= salt[i];
    }
}
