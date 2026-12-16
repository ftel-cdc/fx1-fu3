/**
 * @file    neon_tls_mbedtls_config_app.h
 * @brief   NET_CAM_WEBRTC: Neon TLS's mbedTLS configuration cut down to what WebRTC uses (included last by
 *          neon_tls_mbedtls_config.h).
 * @details The board is the DTLS 1.2 server of the media path (the WHIP offer says a=setup:passive) with an
 *          ECDSA P-256 certificate made per session; MediaMTX (pion) answers with an ECDSA P-256 certificate,
 *          ECDHE on P-256, TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256; STUN uses HMAC-SHA-1; WHIP is plain HTTP.
 *          Everything else of the shared configuration (TLS client, RSA, PSK, ChaCha20-Poly1305, SHA-384/512,
 *          P-384, X25519, SNI, ALPN, record size negotiation, deterministic ECDSA and its HMAC_DRBG, AES
 *          decryption: GCM only encrypts with the block cipher) is left out: the camera owner needs that code
 *          space in the 200 KiB executable window and the ISRAM.
 */
#ifndef __NET_CAM_WEBRTC_MBEDTLS_CONFIG_APP_H__
#define __NET_CAM_WEBRTC_MBEDTLS_CONFIG_APP_H__

#undef MBEDTLS_SSL_CLI_C
#undef MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#undef MBEDTLS_KEY_EXCHANGE_PSK_ENABLED
#undef MBEDTLS_RSA_C
#undef MBEDTLS_PKCS1_V15
#undef MBEDTLS_PKCS1_V21
#undef MBEDTLS_CHACHA20_C
#undef MBEDTLS_POLY1305_C
#undef MBEDTLS_CHACHAPOLY_C
#undef MBEDTLS_SHA384_C
#undef MBEDTLS_SHA512_C
#undef MBEDTLS_ECP_DP_SECP384R1_ENABLED
#undef MBEDTLS_ECP_DP_CURVE25519_ENABLED
#undef MBEDTLS_SSL_SERVER_NAME_INDICATION
#undef MBEDTLS_SSL_ALPN
#undef MBEDTLS_SSL_MAX_FRAGMENT_LENGTH
#undef MBEDTLS_SSL_ENCRYPT_THEN_MAC
#undef MBEDTLS_ECDSA_DETERMINISTIC
#undef MBEDTLS_HMAC_DRBG_C
#define MBEDTLS_BLOCK_CIPHER_NO_DECRYPT
/* SHA-256 (ISRAM) as a loop: only the handshake transcript and the certificate fingerprint use it. */
#define MBEDTLS_SHA256_SMALLER

#endif /* __NET_CAM_WEBRTC_MBEDTLS_CONFIG_APP_H__ */
