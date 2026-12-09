/**
 * @file    neon_tls_mbedtls_config_app.h
 * @brief   NET_TLS additions to Neon TLS's mbedTLS configuration (included last by
 *          neon_tls_mbedtls_config.h).
 * @details Remote servers (CONFIG_NET_TLS_REMOTE, the FPGA setup with EMQX): the example only runs
 *          TLS clients, so the server side of mbedTLS is left out (about 5 KiB of code, which the
 *          200 KiB executable window of the FX1_FPGA image needs). The self test keeps it for its
 *          built-in HTTPS server and MQTT broker.
 */
#ifndef __NET_TLS_MBEDTLS_CONFIG_APP_H__
#define __NET_TLS_MBEDTLS_CONFIG_APP_H__

#include "sdkconfig.h"

#if defined(CONFIG_NET_TLS_REMOTE)
#undef MBEDTLS_SSL_SRV_C
#endif

#endif /* __NET_TLS_MBEDTLS_CONFIG_APP_H__ */
