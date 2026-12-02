/**
 * @file    lwipopts_app.h
 * @brief   NET_TLS lwIP overrides: TCP window for 16 KiB TLS records, timers of the MQTT/HTTP clients.
 * @details Included first by neon_net's lwipopts.h. The lwIP heap (CONFIG_NEON_MDF_NET_MEM_SIZE) also
 *          holds mbedTLS (about 48 KiB per session at the peak of an ECDHE handshake); the self test runs
 *          a client and a server session at once.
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

#if defined(FX1_PLATFORM_FPGA) && !defined(FX1_FPGA_IMAGE_SYSRAM)
/* 48 KiB image window (examples/NET_MQTT on target FX1_FPGA): no lwIP assertions, no out-of-order
 * queue, no IPv4 fragmentation (MQTT segments stay below the MTU). */
#define LWIP_NOASSERT 1
#define TCP_QUEUE_OOSEQ 0
#define IP_FRAG 0
#define IP_REASSEMBLY 0
#endif

#endif /* __NET_TLS_LWIPOPTS_APP_H__ */
