/**
 * @file    lwipopts_app.h
 * @brief   NET_LAN lwIP overrides (bare metal): pools for 4 TCP services/connections + 3 UDP PCBs.
 * @details Included first by neon_net's lwipopts.h. Memory pools live in .bss (FX1_FPGA: SYSRAM).
 */
#ifndef __NET_LAN_LWIPOPTS_APP_H__
#define __NET_LAN_LWIPOPTS_APP_H__

#define MEMP_NUM_TCP_PCB 6
#define MEMP_NUM_TCP_PCB_LISTEN 3
#define MEMP_NUM_UDP_PCB 4
#define MEMP_NUM_RAW_PCB 2
#define LWIP_TCP_KEEPALIVE 0

#if defined(FX1_PLATFORM_FPGA) && !defined(FX1_FPGA_IMAGE_SYSRAM)
/* The FPGA image must fit the monitor's 48 KiB ISRAM window (fx1/fx1_platform_fpga.h): no lwIP
 * assertions (their __FILE__ strings alone are ~10 KiB) and no out-of-order queue (rare on a LAN). */
#define LWIP_NOASSERT 1
#define TCP_QUEUE_OOSEQ 0
#endif

#endif /* __NET_LAN_LWIPOPTS_APP_H__ */
