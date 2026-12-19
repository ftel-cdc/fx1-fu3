/**
 * @file    neon_tls_mbedtls_config.h
 * @brief   mbedTLS 3.6.8 configuration of the Neon TLS component (MBEDTLS_CONFIG_FILE).
 * @details TLS 1.2 client and server over lwIP sockets on FX1, software crypto:
 *          ECDHE-ECDSA/ECDHE-RSA with AES-GCM or ChaCha20-Poly1305, PSK for tests; X.509 with
 *          RSA and ECDSA (P-256, P-384), X25519. The FX1 image links no C library: memory goes to
 *          the FreeRTOS heap, snprintf to the lwIP port formatter, entropy to neon_tls_port.c.
 *          No time source yet: certificate validity dates are NOT checked (MBEDTLS_HAVE_TIME_DATE
 *          off) until SNTP/RTC time exists. An application may add `neon_tls_mbedtls_config_app.h`
 *          (included last) to adjust options.
 * @note    Hardware crypto (CONFIG_NEON_MDF_TLS_HW_CRYPTO, FX1 FPGA camera Profile 1): the NEON_TLS_HW_*
 *          switches below enable the "Neon:" hooks in gcm.h/gcm.c, chacha20.c, sha256.c and ecdsa.c, served
 *          by port/neon_tls_hw.c; software stays for every case the engines cannot take. The entropy source
 *          is still neon_tls_port.c (no TRNG).
 */
#ifndef __NEON_TLS_MBEDTLS_CONFIG_H__
#define __NEON_TLS_MBEDTLS_CONFIG_H__

/*==================================================================================================
*                                        PLATFORM / SYSTEM
==================================================================================================*/
#include <stdarg.h>
#include <stddef.h>

#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_PLATFORM_CALLOC_MACRO neon_tls_port_calloc
#define MBEDTLS_PLATFORM_FREE_MACRO neon_tls_port_free
#define MBEDTLS_PLATFORM_SNPRINTF_MACRO neon_net_port_snprintf
#define MBEDTLS_PLATFORM_VSNPRINTF_MACRO neon_net_port_vsnprintf
#define MBEDTLS_PLATFORM_PRINTF_MACRO neon_net_port_printf
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT
#define MBEDTLS_DEPRECATED_REMOVED

#include "neon_tls_port.h"

/* Hardware crypto hooks (port/neon_tls_hw.c). */
#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_AES_GCM)
#define NEON_TLS_HW_GCM
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_CHACHA20)
#define NEON_TLS_HW_CHACHA20
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_SHA256)
#define NEON_TLS_HW_SHA256
#endif
#if defined(CONFIG_NEON_MDF_TLS_HW_ECDSA)
#define NEON_TLS_HW_ECDSA
#endif
/* ECDHE key pairs made ahead by neon_tls_ecdhe_refill() (src/neon_tls_ecdhe.c); needs the non-restartable path */
#if defined(CONFIG_NEON_MDF_TLS_ECDHE_POOL)
#define MBEDTLS_ECDH_GEN_PUBLIC_ALT
#endif

/* WebRTC media (CONFIG_NEON_MDF_TLS_DTLS_SRTP): DTLS 1.2, DTLS-SRTP with the RFC 7714 AEAD profiles, self-signed
 * certificates for the SDP fingerprint. */
#if defined(CONFIG_NEON_MDF_TLS_DTLS_SRTP)
#define NEON_TLS_DTLS_SRTP_AEAD
#define MBEDTLS_SSL_PROTO_DTLS
#define MBEDTLS_SSL_DTLS_ANTI_REPLAY
#define MBEDTLS_SSL_DTLS_HELLO_VERIFY
#define MBEDTLS_SSL_DTLS_SRTP
#define MBEDTLS_SSL_COOKIE_C
#define MBEDTLS_X509_CREATE_C
#define MBEDTLS_X509_CRT_WRITE_C
#define MBEDTLS_PK_WRITE_C
#define MBEDTLS_PEM_WRITE_C
/* The peer's self-signed certificate is authenticated only by its SHA-256 against the SDP a=fingerprint, read
 * after the handshake with mbedtls_ssl_get_peer_cert(), which returns NULL unless the certificate is kept. */
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE
#endif
/* Same declarations as neon_net's arch/cc.h, without pulling lwIP into every mbedTLS source. */
int neon_net_port_snprintf(char *buffer, size_t size, const char *format, ...);
int neon_net_port_vsnprintf(char *buffer, size_t size, const char *format, va_list args);
void neon_net_port_printf(const char *format, ...);

/*==================================================================================================
*                                           CRYPTO PRIMITIVES
==================================================================================================*/
#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_AES_FEWER_TABLES
#define MBEDTLS_GCM_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_MD_C
/* SHA-1 only so that X.509 parsing accepts trust anchors self-signed with sha1WithRSAEncryption, such
 * as DigiCert Global Root CA (the CA EMQX publishes for broker.emqx.io): without it the parse fails
 * with MBEDTLS_ERR_X509_UNKNOWN_SIG_ALG. A root's own signature is never verified, and the default
 * verification profile (mbedtls_x509_crt_profile_default) still rejects SHA-1 in the chain; no TLS
 * 1.2 suite of this configuration uses SHA-1. */
#define MBEDTLS_SHA1_C
#if defined(CONFIG_NEON_MDF_WEBRTC_TURN_CLIENT)
/* TURN long-term credentials: key = MD5(username:realm:password) (RFC 8489 9.2.2, libpeer utils_get_md5()) */
#define MBEDTLS_MD5_C
#endif
#define MBEDTLS_SHA224_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C

#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECDSA_DETERMINISTIC
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21

#define MBEDTLS_ENTROPY_C
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_HMAC_DRBG_C

/*==================================================================================================
*                                       KEYS AND CERTIFICATES
==================================================================================================*/
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C

/*==================================================================================================
*                                                TLS
==================================================================================================*/
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_SRV_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_PSK_ENABLED
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_ALPN
#define MBEDTLS_SSL_MAX_FRAGMENT_LENGTH
#define MBEDTLS_SSL_ENCRYPT_THEN_MAC
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
/* Servers may send full 16 KiB records; outgoing records are kept small. */
#define MBEDTLS_SSL_IN_CONTENT_LEN 16384
#define MBEDTLS_SSL_OUT_CONTENT_LEN 4096
#define MBEDTLS_ERROR_C

/*==================================================================================================
*                                        APPLICATION OVERRIDES
==================================================================================================*/
#if defined(__has_include)
#if __has_include("neon_tls_mbedtls_config_app.h")
#include "neon_tls_mbedtls_config_app.h"
#endif
#endif

#endif /* __NEON_TLS_MBEDTLS_CONFIG_H__ */
