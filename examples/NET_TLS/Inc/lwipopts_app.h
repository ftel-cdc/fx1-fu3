/**
 * @file    lwipopts_app.h
 * @brief   NET_TLS lwIP overrides: TCP window for 16 KiB TLS records, timers of the MQTT/HTTP clients.
 * @details Included first by neon_net's lwipopts.h. Bare metal: the lwIP heap
 *          (CONFIG_NEON_MDF_NET_MEM_SIZE) also holds mbedTLS (about 48 KiB per session at the peak of an
 *          ECDHE handshake; the self test runs a client and a server session at once). FreeRTOS: mbedTLS
 *          uses the FreeRTOS heap (Inc/FreeRTOSConfig.h).
 */
#ifndef __NET_TLS_LWIPOPTS_APP_H__
#define __NET_TLS_LWIPOPTS_APP_H__

#define MEMP_NUM_TCP_PCB 8
#define MEMP_NUM_TCP_PCB_LISTEN 3
#define MEMP_NUM_UDP_PCB 4
#define MEMP_NUM_TCP_SEG 48
/* altcp TLS: one inner TCP pcb per TLS pcb. */
#define MEMP_NUM_ALTCP_PCB (2 * MEMP_NUM_TCP_PCB)
/* lwIP's internal timers + neon_net (2) + MQTT cyclic + HTTP client + DNS. */
#define MEMP_NUM_SYS_TIMEOUT (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 8)
#define LWIP_TCP_KEEPALIVE 0

#if defined(NET_TLS_DIAG)
/* Diagnostic build (-DNET_TLS_DIAG, too big for the FX1_FPGA window: use FX1_FPGA_SYSRAM): altcp TLS
 * (handshake error codes) and MQTT client traces on the console. */
#ifndef LWIP_DEBUG
#define LWIP_DEBUG 1
#endif
#define ALTCP_MBEDTLS_DEBUG LWIP_DBG_ON
#define MQTT_DEBUG LWIP_DBG_ON
#endif

#endif /* __NET_TLS_LWIPOPTS_APP_H__ */
