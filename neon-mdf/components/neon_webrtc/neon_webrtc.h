/**
 * @file    neon_webrtc.h
 * @brief   Neon WebRTC: publish one H.264 video track to a WHIP server (RFC 9725), e.g. MediaMTX, or to a peer that
 *          answers an offer carried by the application's own signaling (peer mode, with a data channel).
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
 *          (neon_webrtc_send_video_at() with the capture time of a live source, neon_webrtc_send_video_nalus()
 *          with NAL unit bounds already known), neon_webrtc_stop().
 *          Peer mode: neon_webrtc_peer_create() gathers candidates (host, plus a server-reflexive one per STUN or
 *          TURN server: libpeer patch 0011) and returns the full offer (no trickle ICE) for the application's
 *          signaling (MQTT, WebSocket, ...); neon_webrtc_peer_set_answer() starts ICE and DTLS. With
 *          config.datachannel the offer has an m=application section; once the SCTP association is up
 *          (NEON_WEBRTC_EVENT_CHANNELS_READY) the application opens its channel (neon_webrtc_channel_open(): reliable,
 *          ordered, odd stream IDs as the DTLS server) and exchanges text messages (NEON_WEBRTC_EVENT_CHANNEL_MESSAGE,
 *          neon_webrtc_channel_send(); internal SCTP with retransmission, libpeer patch 0012). Up to
 *          CONFIG_NEON_MDF_WEBRTC_MAX_SESSIONS sessions at once (one task each); every session encrypts its own SRTP.
 * @note    FreeRTOS tasks only (not ISR-safe). send_video() and the session task are serialized by a recursive mutex;
 *          event callbacks run in the session task with that mutex held: they may call neon_webrtc_channel_open/
 *          _send on the same session, must not block, and must copy event data they keep.
 *          Limits: relayed candidates of our own (TURN Allocate) are not used (a peer's relayed candidate is
 *          reachable), no trickle ICE, plain HTTP for WHIP (no HTTPS), video only.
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
#define NEON_WEBRTC_ICE_SERVERS_MAX 5U         /* STUN/TURN servers of a peer session */
#define NEON_WEBRTC_OFFER_MAX_BYTES 8192U      /* largest offer neon_webrtc_peer_create() writes (libpeer SDP buffer) */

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
    /* Optional (neon_net.h): UDP datagrams to an IPv4 peer go straight to this interface's Ethernet driver
     * (prebuilt Ethernet/IPv4/UDP header, UDP checksum 0, under LOCK_TCPIP_CORE) instead of lwIP's UDP/IP
     * output; lwIP keeps the socket for receiving, resolves the next hop (ARP) and sends whatever the fast path
     * cannot (next hop unknown, TX ring full). NULL: everything through lwIP. */
    struct neon_net_handle_s *net;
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
    uint32_t udp_sends;          /* UDP datagrams sent (all sessions since boot) */
    uint32_t udp_send_us;        /* time spent sending them (raw path or lwIP sendto()), microseconds (wraps) */
    uint32_t udp_raw_sends;      /* of them straight to the Ethernet driver (config.net) */
    uint32_t udp_raw_fallbacks;  /* of them through lwIP although config.net was set (no ARP entry, ring full) */
    uint32_t channel_received;   /* data channel messages received (peer mode) */
    uint32_t channel_sent;       /* data channel messages sent */
    uint32_t sctp_retransmissions; /* SCTP DATA chunks sent again */
    uint32_t sctp_drops;         /* SCTP DATA chunks given up or not kept for retransmission */
} neon_webrtc_stats_t;

/** Events of a peer session (neon_webrtc_peer_config_t.on_event). */
typedef enum {
    NEON_WEBRTC_EVENT_STATE = 0,          /* event.state changed (CHECKING, CONNECTED, FAILED, CLOSED) */
    NEON_WEBRTC_EVENT_CHANNELS_READY = 1, /* SCTP association up: neon_webrtc_channel_open() may be called */
    NEON_WEBRTC_EVENT_CHANNEL_MESSAGE = 2,/* event.data / size_bytes on channel event.stream_id (not NUL-terminated) */
    NEON_WEBRTC_EVENT_CHANNELS_CLOSED = 3,/* the peer closed the SCTP association */
    NEON_WEBRTC_EVENT_KEYFRAME = 4,       /* PLI or FIR from the peer */
} neon_webrtc_event_type_t;

typedef struct neon_webrtc_event_s {
    neon_webrtc_event_type_t type;
    neon_webrtc_state_t state;
    uint16_t stream_id;
    const uint8_t *data;
    uint32_t size_bytes;
} neon_webrtc_event_t;

/** One STUN or TURN server: "stun:host:port" or "turn:host:port" (TURN gives the server-reflexive address only). */
typedef struct neon_webrtc_ice_server_s {
    const char *url;
    const char *username;   /* TURN, NULL otherwise */
    const char *credential; /* TURN, NULL otherwise */
} neon_webrtc_ice_server_t;

/** One H.264 NAL unit for neon_webrtc_send_video_nalus(): header byte first, no start code, no trailing zeros. */
typedef struct neon_webrtc_nalu_s {
    const uint8_t *data;
    uint32_t size_bytes;
} neon_webrtc_nalu_t;

typedef struct neon_webrtc_session_s neon_webrtc_t;

/** Event callback of a peer session (session task, session mutex held). */
typedef void (*neon_webrtc_event_fn)(neon_webrtc_t *session, void *context, const neon_webrtc_event_t *event);

/** Peer-mode settings (the strings are copied). */
typedef struct neon_webrtc_peer_config_s {
    uint32_t video_fps;        /* RTP timestamp step 90000 / video_fps (1..120) when not stamped by the caller */
    uint32_t datachannel;      /* 1: m=application + SCTP data channels (text messages) */
    const neon_webrtc_ice_server_t *ice_servers;
    uint32_t ice_server_count; /* 0..NEON_WEBRTC_ICE_SERVERS_MAX */
    uint32_t task_priority;    /* session task; 0 = NEON_WEBRTC_DEFAULT_PRIORITY */
    uint32_t task_stack_words; /* session task; 0 = NEON_WEBRTC_DEFAULT_STACK_WORDS */
    struct neon_net_handle_s *net; /* raw UDP path, as neon_webrtc_config_t.net */
    neon_webrtc_event_fn on_event;
    void *context;
} neon_webrtc_peer_config_t;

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
 * @brief Peer mode: create a session, gather candidates and write the SDP offer (camera = offerer, ICE controlling,
 *        DTLS server: a=setup:passive) for the application's signaling.
 * @param[out] session Session handle.
 * @param[in] config Settings.
 * @param[out] offer Destination of the offer (NUL-terminated).
 * @param[in] offer_bytes Its size (NEON_WEBRTC_OFFER_MAX_BYTES is always enough).
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_BUSY (CONFIG_NEON_MDF_WEBRTC_MAX_SESSIONS sessions exist),
 *         NEON_NOT_SUPPORTED (datachannel without CONFIG_NEON_MDF_WEBRTC_DATACHANNEL) or NEON_ERROR.
 * @note Blocks while STUN/TURN servers answer (about 1.2 s per server that does not).
 */
neon_status_t neon_webrtc_peer_create(neon_webrtc_t **session, const neon_webrtc_peer_config_t *config, char *offer,
                                      uint32_t offer_bytes);
/**
 * @brief Make the DTLS identity (ECDSA P-256 key pair + self-signed certificate) that every session presents, ahead of
 *        the first session (libpeer patch 0015): offers then go out without seconds of key generation each.
 * @return NEON_OK (also without CONFIG_NEON_MDF_WEBRTC_SHARED_IDENTITY: nothing to do, a key pair per session) or
 *         NEON_ERROR (sessions then make their own key pair).
 * @note Call from the task that creates the sessions (not thread-safe), before or between sessions.
 */
neon_status_t neon_webrtc_prepare_identity(void);

/**
 * @brief Try an allocation on a TURN server (CONFIG_NEON_MDF_WEBRTC_TURN_CLIENT): a throwaway ICE agent gathers the
 *        host candidate and Allocates (long-term credentials), then deallocates. Blocks up to ~3 s.
 * @param[in] server turn:host:port with username and credential.
 * @param[out] relayed "a.b.c.d:port" of the relayed address on success (may be NULL).
 * @param[in] relayed_size Size of relayed.
 * @return NEON_OK allocated, NEON_ERROR refused or no answer, NEON_NOT_SUPPORTED without the TURN client.
 */
neon_status_t neon_webrtc_turn_probe(const neon_webrtc_ice_server_t *server, char *relayed, uint32_t relayed_size);
/**
 * @brief Peer mode: apply the peer's SDP answer (with its candidates); ICE and DTLS start in the session task.
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_BUSY (an answer was applied already).
 */
neon_status_t neon_webrtc_peer_set_answer(neon_webrtc_t *session, const char *answer);

/**
 * @brief Candidates the viewer sends after its answer (a=candidate lines, e.g. a trickling app's later answer), added
 *        while the session is still checking (libpeer patch 0023).
 * @param[in] session Peer session after neon_webrtc_peer_set_answer().
 * @param[in] sdp Text with a=candidate lines (other lines ignored).
 * @param[out] added New candidates (may be NULL).
 * @return NEON_OK, NEON_BUSY when not checking, NEON_INVALID_PARAM.
 */
neon_status_t neon_webrtc_peer_add_candidates(neon_webrtc_t *session, const char *sdp, uint32_t *added);
/**
 * @brief Open a reliable ordered data channel (DCEP OPEN) after NEON_WEBRTC_EVENT_CHANNELS_READY.
 * @param[out] stream_id Its SCTP stream ID (may be NULL).
 * @return NEON_OK, NEON_INVALID_PARAM (label 1..31 bytes) or NEON_ERROR (association not up).
 */
neon_status_t neon_webrtc_channel_open(neon_webrtc_t *session, const char *label, uint16_t *stream_id);
/**
 * @brief Send one text message on a data channel (a channel the application opened or the peer opened).
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_ERROR (association not up).
 */
neon_status_t neon_webrtc_channel_send(neon_webrtc_t *session, uint16_t stream_id, const char *text,
                                       uint32_t size_bytes);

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
 * @brief Send one H.264 access unit given as its NAL units (the caller knows their bounds, as after
 *        h264enc_split: libpeer does not scan for start codes), stamped with timestamp_90khz.
 * @param[in] session Connected session.
 * @param[in] units NAL units in decoding order (SPS/PPS before an IDR slice), CPU memory.
 * @param[in] count 1..64.
 * @param[in] timestamp_90khz RTP timestamp of the access unit (90 kHz media clock, wraps at 2^32).
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_ERROR (not connected, packetizer refused a unit).
 */
neon_status_t neon_webrtc_send_video_nalus(neon_webrtc_t *session, const neon_webrtc_nalu_t *units, uint32_t count,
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
 * @brief Close: DELETE the WHIP resource (WHIP sessions), stop the session task, free everything.
 * @param[in] session Session.
 * @return NEON_OK (also when the DELETE failed: the session is gone) or NEON_INVALID_PARAM.
 */
neon_status_t neon_webrtc_stop(neon_webrtc_t *session);

#ifdef __cplusplus
}
#endif

#endif /* __NEON_WEBRTC_H__ */
