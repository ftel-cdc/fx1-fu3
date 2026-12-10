/**
 * @file    lwipopts_app.h
 * @brief   NET_CAM_STREAM lwIP overrides: the video goes around lwIP (neon_rtp_stream), lwIP only answers
 *          ARP and ping and resolves the receiver's MAC; small pools keep the image in the 200 KiB window.
 */
#ifndef __NET_CAM_STREAM_LWIPOPTS_APP_H__
#define __NET_CAM_STREAM_LWIPOPTS_APP_H__

#define MEMP_NUM_TCP_PCB 2
#define MEMP_NUM_TCP_PCB_LISTEN 1
#define MEMP_NUM_UDP_PCB 2
#define MEMP_NUM_RAW_PCB 1
#define LWIP_TCP_KEEPALIVE 0

#endif /* __NET_CAM_STREAM_LWIPOPTS_APP_H__ */
