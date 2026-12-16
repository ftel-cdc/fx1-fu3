/**
 * @file    lwipopts_app.h
 * @brief   NET_WEBRTC_WHIP additions to neon_net's lwipopts.h: one UDP socket (ICE/DTLS/SRTP), WHIP over TCP.
 */
#ifndef __NET_WEBRTC_LWIPOPTS_APP_H__
#define __NET_WEBRTC_LWIPOPTS_APP_H__

#define MEMP_NUM_TCP_PCB 4
#define MEMP_NUM_UDP_PCB 6
#define MEMP_NUM_TCP_SEG 32
#define MEMP_NUM_SYS_TIMEOUT (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 8)
#define LWIP_TCP_KEEPALIVE 0

#endif /* __NET_WEBRTC_LWIPOPTS_APP_H__ */
