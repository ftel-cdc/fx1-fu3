/* Host build of the WebRTC path (tests/host): mbedTLS 3.6 default configuration + DTLS-SRTP + the Neon AEAD profile. */
#include "mbedtls/mbedtls_config.h"
#define MBEDTLS_SSL_DTLS_SRTP
#define NEON_TLS_DTLS_SRTP_AEAD
