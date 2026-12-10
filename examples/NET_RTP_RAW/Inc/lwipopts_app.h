/**
 * @file    lwipopts_app.h
 * @brief   NET_RTP_RAW lwIP overrides (included first by neon_net's lwipopts.h).
 * @details The video goes around lwIP (neon_rtp builds its packets); lwIP only does ARP and, in the PHY
 *          loopback self test, receives the RTP packets for the check.
 */
#ifndef __NET_RTP_RAW_LWIPOPTS_APP_H__
#define __NET_RTP_RAW_LWIPOPTS_APP_H__

#define MEMP_NUM_UDP_PCB 4
#define LWIP_TCP_KEEPALIVE 0

#endif /* __NET_RTP_RAW_LWIPOPTS_APP_H__ */
