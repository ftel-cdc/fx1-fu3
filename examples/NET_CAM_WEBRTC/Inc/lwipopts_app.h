/**
 * @file    lwipopts_app.h
 * @brief   NET_CAM_WEBRTC additions to neon_net's lwipopts.h: one UDP socket (ICE, DTLS, SRTP/SRTCP), WHIP over
 *          one TCP connection at a time.
 * @details No IP fragmentation or reassembly: RTP packets stay under the MTU (libpeer CONFIG_MTU), the SDP answer
 *          comes over TCP; the code goes to the camera owner (executable window).
 */
#ifndef __NET_CAM_WEBRTC_LWIPOPTS_APP_H__
#define __NET_CAM_WEBRTC_LWIPOPTS_APP_H__

#define MEMP_NUM_TCP_PCB 4
#define MEMP_NUM_UDP_PCB 6
#define MEMP_NUM_TCP_SEG 32
#define MEMP_NUM_SYS_TIMEOUT (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 8)
#define LWIP_TCP_KEEPALIVE 0
#define IP_REASSEMBLY 0
#define IP_FRAG 0

#endif /* __NET_CAM_WEBRTC_LWIPOPTS_APP_H__ */
