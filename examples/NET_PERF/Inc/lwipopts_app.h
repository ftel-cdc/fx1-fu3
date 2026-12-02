/**
 * @file    lwipopts_app.h
 * @brief   NET_PERF lwIP overrides (bare metal): one listening and two connected TCP PCBs, no UDP app.
 * @details Included first by neon_net's lwipopts.h. Memory pools live in .bss (FX1_FPGA: SYSRAM).
 */
#ifndef __NET_PERF_LWIPOPTS_APP_H__
#define __NET_PERF_LWIPOPTS_APP_H__

#define MEMP_NUM_TCP_PCB 4
#define MEMP_NUM_TCP_PCB_LISTEN 1
#define MEMP_NUM_UDP_PCB 2
#define LWIP_TCP_KEEPALIVE 0

#if defined(FX1_PLATFORM_FPGA) && !defined(FX1_FPGA_IMAGE_SYSRAM)
/* 48 KiB ISRAM window of the monitor (fx1/fx1_platform_fpga.h): no lwIP assertions. */
#define LWIP_NOASSERT 1
#endif

#endif /* __NET_PERF_LWIPOPTS_APP_H__ */
