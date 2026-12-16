/**
 * @file    neon_webrtc.h
 * @brief   Neon WebRTC: publish one H.264 video track to a WHIP server (RFC 9725), e.g. MediaMTX.
 * @details Stack: libpeer (components/neon_webrtc/third_party/libpeer + patches/) for the ICE agent (host
 *          candidates, connectivity checks as the controlling agent, STUN answers), the DTLS-SRTP handshake (as
 *          DTLS server: the offer carries a=setup:passive, MediaMTX/pion answers active) and the H.264 RTP
 *          packetizer (RFC 6184, FU-A); neon_tls for DTLS 1.2 and SRTP AEAD_AES_128_GCM (RFC 7714) on the FX1
 *          AES-GCM engine (CONFIG_NEON_MDF_TLS_HW_AES_GCM); WHIP signaling over HTTP/1.1 here: POST of the SDP
 *          offer (Content-Type application/sdp), 201 Created with the answer and the session resource
 *          (Location), DELETE of that resource at stop.
 *
 *          Lifecycle: neon_webrtc_whip_start() (offer, POST, answer; a session task then runs ICE, DTLS and the
 *          incoming RTCP), neon_webrtc_wait_connected(), neon_webrtc_send_video() per access unit
 *          (neon_webrtc_send_video_at() with the capture time of a live source), neon_webrtc_stop(). One
 *          session at a time.
 * @note    FreeRTOS tasks only (not ISR-safe). send_video() and the session task are serialized by a mutex.
 *          Bring-up limits: no TURN/STUN servers (host candidates on the LAN), no trickle ICE, plain HTTP for
 *          WHIP (no HTTPS), video only.
 */
#ifndef __NEON_WEBRTC_H__
#define __NEON_WEBRTC_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stdint.h>

#include "neon_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define NEON_WEBRTC_DEFAULT_TIMEOUT_MS 10000U   /* WHIP HTTP exchange when timeout_ms is 0 */
#define NEON_WEBRTC_DEFAULT_STACK_WORDS 4096U   /* session task (DTLS handshake, ECDHE) */
#define NEON_WEBRTC_DEFAULT_PRIORITY 3U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum {
    NEON_WEBRTC_STATE_IDLE = 0,
    NEON_WEBRTC_STATE_SIGNALING = 1, /* WHIP POST in progress */
    NEON_WEBRTC_STATE_CHECKING = 2,  /* ICE checks / DTLS handshake */
    NEON_WEBRTC_STATE_CONNECTED = 3, /* SRTP keys ready: media flows */
    NEON_WEBRTC_STATE_FAILED = 4,
    NEON_WEBRTC_STATE_CLOSED = 5,
} neon_webrtc_state_t;

typedef struct neon_webrtc_config_s {
    const char *whip_url;     /* http://host[:port]/path/whip (host: IPv4 or DNS name) */
    const char *bearer_token; /* Authorization: Bearer <token>; NULL or "": none */
    uint32_t video_fps;       /* RTP timestamp step 90000 / video_fps (1..120) */
    uint32_t timeout_ms;      /* WHIP HTTP exchange; 0 = NEON_WEBRTC_DEFAULT_TIMEOUT_MS */
    uint32_t task_priority;   /* session task; 0 = NEON_WEBRTC_DEFAULT_PRIORITY */
    uint32_t task_stack_words;/* session task; 0 = NEON_WEBRTC_DEFAULT_STACK_WORDS */
} neon_webrtc_config_t;

typedef struct neon_webrtc_stats_s {
    neon_webrtc_state_t state;
    uint32_t http_status;        /* WHIP POST answer status (201 expected) */
    uint32_t frames_sent;        /* access units given to the packetizer */
    uint32_t bytes_sent;         /* access unit bytes */
    uint32_t frames_dropped;     /* send_video() calls before the connection or rejected */
    uint32_t srtp_packets;       /* SRTP packets protected */
    uint32_t rtcp_packets;       /* SRTCP packets received and authenticated */
    uint32_t srtp_auth_failures; /* SRTCP packets that failed authentication */
    uint32_t keyframe_requests;  /* PLI/FIR from the server */
    uint32_t connect_ms;         /* from the POST to CONNECTED */
    uint32_t udp_sends;          /* UDP datagrams handed to lwIP (all sessions since boot) */
    uint32_t udp_send_us;        /* time in lwIP sendto() for them, microseconds (wraps) */
} neon_webrtc_stats_t;

typedef struct neon_webrtc_session_s neon_webrtc_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Create the peer connection and offer, POST it to the WHIP endpoint, apply the answer and start the
 *        session task.
 * @param[out] session Session handle.
 * @param[in] config Configuration (the strings are copied).
 * @return NEON_OK, NEON_INVALID_PARAM (configuration, URL), NEON_BUSY (a session exists), NEON_ERROR (memory,
 *         HTTP status other than 201, no SDP answer: see neon_webrtc_get_stats()) or NEON_TIMEOUT.
 */
neon_status_t neon_webrtc_whip_start(neon_webrtc_t **session, const neon_webrtc_config_t *config);

/**
 * @brief Wait until the media path is up (ICE + DTLS-SRTP) or failed.
 * @param[in] session Session.
 * @param[in] timeout_ms Wait limit.
 * @return NEON_OK (CONNECTED), NEON_ERROR (failed/closed) or NEON_TIMEOUT.
 */
neon_status_t neon_webrtc_wait_connected(neon_webrtc_t *session, uint32_t timeout_ms);

/**
 * @brief Send one H.264 access unit (Annex-B start codes; SPS/PPS before IDR frames): RTP, SRTP, UDP.
 * @param[in] session Connected session.
 * @param[in] access_unit Annex-B bytes.
 * @param[in] size_bytes Size.
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_ERROR (not connected).
 */
neon_status_t neon_webrtc_send_video(neon_webrtc_t *session, const uint8_t *access_unit, uint32_t size_bytes);

/**
 * @brief Send one H.264 access unit as neon_webrtc_send_video(), stamped with the given RTP timestamp instead of
 *        the fixed 90000 / video_fps step (a live source passes its capture time).
 * @param[in] session Connected session.
 * @param[in] access_unit Annex-B bytes.
 * @param[in] size_bytes Size.
 * @param[in] timestamp_90khz RTP timestamp of this access unit (90 kHz media clock, wraps at 2^32).
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_ERROR (not connected).
 */
neon_status_t neon_webrtc_send_video_at(neon_webrtc_t *session, const uint8_t *access_unit, uint32_t size_bytes,
                                        uint32_t timestamp_90khz);

/**
 * @brief Read and clear the "keyframe requested" flag (PLI/FIR from the server).
 * @param[in] session Session.
 * @return 1 when the server asked for a keyframe since the last call.
 */
uint32_t neon_webrtc_take_keyframe_request(neon_webrtc_t *session);

/**
 * @brief Copy the counters.
 * @param[in] session Session (NULL: the last session's counters).
 * @param[out] stats Destination.
 */
void neon_webrtc_get_stats(const neon_webrtc_t *session, neon_webrtc_stats_t *stats);

/**
 * @brief Close: DELETE the WHIP resource, stop the session task, free everything.
 * @param[in] session Session.
 * @return NEON_OK (also when the DELETE failed: the session is gone) or NEON_INVALID_PARAM.
 */
neon_status_t neon_webrtc_stop(neon_webrtc_t *session);

#ifdef __cplusplus
}
#endif

#endif /* __NEON_WEBRTC_H__ */
