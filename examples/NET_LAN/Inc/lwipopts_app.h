/**
 * @file    lwipopts_app.h
 * @brief   NET_LAN lwIP overrides: pools for 4 TCP services/connections + 3 UDP PCBs.
 * @details Included first by neon_net's lwipopts.h. Memory pools live in .bss (FX1_FPGA: SYSRAM).
 *          The FPGA window (200 KiB since PDI eth_irq_timer_0912) leaves room for lwIP assertions and
 *          the TCP out-of-order queue.
 */
#ifndef __NET_LAN_LWIPOPTS_APP_H__
#define __NET_LAN_LWIPOPTS_APP_H__

#define MEMP_NUM_TCP_PCB 6
#define MEMP_NUM_TCP_PCB_LISTEN 3
#define MEMP_NUM_UDP_PCB 4
#define MEMP_NUM_RAW_PCB 2
#define LWIP_TCP_KEEPALIVE 0

#endif /* __NET_LAN_LWIPOPTS_APP_H__ */
