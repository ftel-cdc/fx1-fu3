/**
 * @file    neon_webrtc.c
 * @brief   WHIP publisher on libpeer: signaling over HTTP/1.1 (lwIP sockets), session task, statistics.
 * @details See neon_webrtc.h. libpeer is not thread-safe: the session task runs peer_connection_loop() and
 *          neon_webrtc_send_video() packetizes, both under one mutex. libpeer reports its state only through the
 *          oniceconnectionstatechange callback (it does not change pc->state without one).
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_webrtc.h"
#include "neon_webrtc_libpeer_port.h" /* lwIP socket names and IPv6 types for the libpeer headers */
#include <stddef.h>
#include <string.h>

#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#include "fx1_fw.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "arch/cc.h"

#include "agent.h"
#include "dtls_srtp.h"
#include "peer_connection.h"
#include "sctp.h"
#include "sdkconfig.h"
#if defined(CONFIG_NEON_MDF_TLS_HW_GCM_DMA)
#include "aes_gcm/neon_aes_gcm.h"
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define WEBRTC_HOST_BYTES 64U
#define WEBRTC_PATH_BYTES 160U
#define WEBRTC_TOKEN_BYTES 160U
#define WEBRTC_HTTP_BYTES 8192U       /* request header + response (SDP answers are 1..4 KiB) */
#define WEBRTC_REQUEST_HEAD_BYTES 512U
#define WEBRTC_NALUS_MAX 64U
#ifndef NEON_WEBRTC_LOOP_MS
#define NEON_WEBRTC_LOOP_MS 1U /* CONFIG_NEON_MDF_WEBRTC_LOOP_MS */
#endif
#define WEBRTC_LOOP_DELAY_TICKS (pdMS_TO_TICKS(NEON_WEBRTC_LOOP_MS) != 0U ? pdMS_TO_TICKS(NEON_WEBRTC_LOOP_MS) : 1U)
#ifndef NEON_WEBRTC_MAX_SESSIONS
#define NEON_WEBRTC_MAX_SESSIONS 1U /* CONFIG_NEON_MDF_WEBRTC_MAX_SESSIONS */
#endif
#define WEBRTC_ICE_URL_BYTES 128U
#define WEBRTC_ICE_CRED_BYTES 128U
#define WEBRTC_LOCK(s) (void)xSemaphoreTakeRecursive((s)->lock, portMAX_DELAY)
#define WEBRTC_UNLOCK(s) (void)xSemaphoreGiveRecursive((s)->lock)

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
struct neon_webrtc_session_s {
    uint32_t in_use;
    PeerConnection *pc;
    SemaphoreHandle_t lock; /* recursive: event callbacks run inside the loop and may send on a data channel */
    TaskHandle_t task;
    volatile uint32_t run;
    volatile uint32_t task_done;
    volatile neon_webrtc_state_t state;
    volatile uint32_t keyframe;
    neon_webrtc_stats_t stats;
    char host[WEBRTC_HOST_BYTES];
    uint16_t port;
    char path[WEBRTC_PATH_BYTES];
    char resource[WEBRTC_PATH_BYTES]; /* Location of the WHIP session */
    char token[WEBRTC_TOKEN_BYTES];
    uint32_t timeout_ms;
    uint64_t post_mtime;
    /* peer mode (neon_webrtc_peer_create) */
    neon_webrtc_event_fn on_event;
    void *context;
    uint16_t next_stream_id; /* DTLS server: odd stream IDs (RFC 8832 6) */
    char ice_urls[NEON_WEBRTC_ICE_SERVERS_MAX][WEBRTC_ICE_URL_BYTES];
    char ice_users[NEON_WEBRTC_ICE_SERVERS_MAX][WEBRTC_ICE_CRED_BYTES];
    char ice_credentials[NEON_WEBRTC_ICE_SERVERS_MAX][WEBRTC_ICE_CRED_BYTES];
};

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static neon_webrtc_t webrtc_sessions[NEON_WEBRTC_MAX_SESSIONS];
static neon_webrtc_stats_t webrtc_last_stats;
#if defined(CONFIG_NEON_MDF_TLS_HW_GCM_DMA)
/* Video RTP packets are built in the AES DMA window (libpeer patch 0010): SRTP protects them in place by DMA, without
 * the staging copy of neon_tls_hw (FX1 camera Profile 1 from PDI profile1_crypto_1712). */
/* WEBRTC_PACKET_HEADROOM bytes before each packet buffer: a relayed packet gets its TURN header there (patch 0022) */
#define WEBRTC_PACKET_HEADROOM 64U
static uint8_t webrtc_video_packets[NEON_WEBRTC_MAX_SESSIONS][WEBRTC_PACKET_HEADROOM + CONFIG_MTU + 128]
    NEON_AES_GCM_DMA_BUFFER;
#endif

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static int webrtc_parse_url(neon_webrtc_t *s, const char *url);
static int webrtc_http(neon_webrtc_t *s, const char *method, const char *path, const char *body, char *response,
                       uint32_t response_bytes, uint32_t *status, const char **response_body);
static int webrtc_header(const char *response, const char *name, char *value, uint32_t value_bytes);
static void webrtc_state_cb(PeerConnectionState state, void *user_data);
static void webrtc_keyframe_cb(void *user_data);
static void webrtc_task(void *argument);
static neon_status_t webrtc_send_video(neon_webrtc_t *session, const uint8_t *access_unit, uint32_t size_bytes,
                                       uint32_t stamped, uint32_t timestamp_90khz);
static void webrtc_update_srtp_stats(neon_webrtc_t *s);
static void webrtc_log(const char *text, const char *value);
static int webrtc_valid(const neon_webrtc_t *session);
static neon_webrtc_t *webrtc_alloc(void);
static void webrtc_emit(neon_webrtc_t *s, neon_webrtc_event_type_t type, uint16_t stream_id, const uint8_t *data,
                        uint32_t size_bytes);
static void webrtc_channel_open_cb(void *user_data);
static void webrtc_channel_close_cb(void *user_data);
static void webrtc_channel_message_cb(char *message, size_t length, void *user_data, uint16_t stream_id);
static neon_status_t webrtc_start_task(neon_webrtc_t *s, uint32_t priority, uint32_t stack_words);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
neon_status_t neon_webrtc_whip_start(neon_webrtc_t **session, const neon_webrtc_config_t *config) {
    if (session == NULL || config == NULL || config->whip_url == NULL || config->video_fps == 0U ||
        config->video_fps > 120U) {
        return NEON_INVALID_PARAM;
    }
    neon_webrtc_t *s = webrtc_alloc();
    if (s == NULL) {
        return NEON_BUSY;
    }
    if (webrtc_parse_url(s, config->whip_url) != 0) {
        s->in_use = 0U;
        return NEON_INVALID_PARAM;
    }
    if (config->bearer_token != NULL && config->bearer_token[0] != '\0') {
        if (strlen(config->bearer_token) >= sizeof(s->token)) {
            s->in_use = 0U;
            return NEON_INVALID_PARAM;
        }
        memcpy(s->token, config->bearer_token, strlen(config->bearer_token) + 1U);
    }
    s->timeout_ms = config->timeout_ms != 0U ? config->timeout_ms : NEON_WEBRTC_DEFAULT_TIMEOUT_MS;
    s->lock = xSemaphoreCreateRecursiveMutex();
    if (s->lock == NULL) {
        s->in_use = 0U;
        return NEON_ERROR;
    }

    PeerConfiguration pc_config;
    memset(&pc_config, 0, sizeof(pc_config));
    pc_config.video_codec = CODEC_H264;
    pc_config.audio_codec = CODEC_NONE;
    pc_config.datachannel = DATA_CHANNEL_NONE;
    pc_config.on_request_keyframe = webrtc_keyframe_cb;
    pc_config.user_data = s;
    s->pc = peer_connection_create(&pc_config);
    if (s->pc == NULL) {
        neon_webrtc_stop(s);
        return NEON_ERROR;
    }
#if defined(CONFIG_NEON_MDF_TLS_HW_GCM_DMA)
    (void)peer_connection_set_video_packet_buffer(s->pc, webrtc_video_packets[s - webrtc_sessions] + WEBRTC_PACKET_HEADROOM,
                                                  sizeof(webrtc_video_packets[0]) - WEBRTC_PACKET_HEADROOM);
#if defined(CONFIG_NEON_MDF_WEBRTC_TURN_CLIENT)
    (void)peer_connection_set_send_headroom(s->pc, webrtc_video_packets[s - webrtc_sessions],
                                            sizeof(webrtc_video_packets[0]));
#endif
#endif
    peer_connection_oniceconnectionstatechange(s->pc, webrtc_state_cb);
    peer_connection_set_video_frame_rate(s->pc, config->video_fps);
    neon_webrtc_port_set_raw(config->net); /* NULL: every datagram through lwIP */

    /* Offer: DTLS key pair + self-signed certificate (fingerprint), ICE credentials, host candidate. */
    s->state = NEON_WEBRTC_STATE_SIGNALING;
    const char *offer = peer_connection_create_offer(s->pc);
    if (offer == NULL || peer_connection_get_state(s->pc) == PEER_CONNECTION_FAILED) {
        neon_webrtc_stop(s);
        return NEON_ERROR;
    }
    char *response = pvPortMalloc(WEBRTC_HTTP_BYTES);
    if (response == NULL) {
        neon_webrtc_stop(s);
        return NEON_ERROR;
    }
    s->post_mtime = fx1_mtime();
    uint32_t status = 0U;
    const char *answer = NULL;
    const int http = webrtc_http(s, "POST", s->path, offer, response, WEBRTC_HTTP_BYTES, &status, &answer);
    s->stats.http_status = status;
    neon_status_t result = NEON_OK;
    if (http != 0) {
        result = http == -2 ? NEON_TIMEOUT : NEON_ERROR;
    } else if (status != 201U || answer == NULL || strstr(answer, "v=0") == NULL) {
        webrtc_log("WHIP POST refused, status/answer:", response);
        result = NEON_ERROR;
    } else {
        char location[WEBRTC_PATH_BYTES];
        if (webrtc_header(response, "location", location, sizeof(location)) == 0) {
            /* Absolute URL or path: keep the path part. */
            const char *path = location;
            if (strncmp(location, "http://", 7) == 0) {
                path = strchr(location + 7, '/');
            }
            if (path != NULL && strlen(path) < sizeof(s->resource)) {
                memcpy(s->resource, path, strlen(path) + 1U);
            }
        }
        peer_connection_set_remote_description(s->pc, answer, SDP_TYPE_ANSWER);
        s->state = NEON_WEBRTC_STATE_CHECKING;
    }
    vPortFree(response);
    if (result != NEON_OK) {
        neon_webrtc_stop(s);
        return result;
    }
    if (webrtc_start_task(s, config->task_priority, config->task_stack_words) != NEON_OK) {
        neon_webrtc_stop(s);
        return NEON_ERROR;
    }
    *session = s;
    return NEON_OK;
}

neon_status_t neon_webrtc_peer_create(neon_webrtc_t **session, const neon_webrtc_peer_config_t *config, char *offer,
                                      uint32_t offer_bytes) {
    if (session == NULL || config == NULL || offer == NULL || offer_bytes == 0U || config->video_fps == 0U ||
        config->video_fps > 120U || config->ice_server_count > NEON_WEBRTC_ICE_SERVERS_MAX ||
        (config->ice_server_count != 0U && config->ice_servers == NULL)) {
        return NEON_INVALID_PARAM;
    }
#if !defined(CONFIG_NEON_MDF_WEBRTC_DATACHANNEL)
    if (config->datachannel) {
        return NEON_NOT_SUPPORTED; /* built without libpeer's SCTP */
    }
#endif
    for (uint32_t i = 0U; i < config->ice_server_count; ++i) {
        const neon_webrtc_ice_server_t *server = &config->ice_servers[i];
        if (server->url == NULL || strlen(server->url) >= WEBRTC_ICE_URL_BYTES ||
            (strncmp(server->url, "stun:", 5) != 0 && strncmp(server->url, "turn:", 5) != 0) ||
            (server->username != NULL && strlen(server->username) >= WEBRTC_ICE_CRED_BYTES) ||
            (server->credential != NULL && strlen(server->credential) >= WEBRTC_ICE_CRED_BYTES)) {
            return NEON_INVALID_PARAM;
        }
    }
    *session = NULL;
    neon_webrtc_t *s = webrtc_alloc();
    if (s == NULL) {
        return NEON_BUSY;
    }
    s->lock = xSemaphoreCreateRecursiveMutex();
    if (s->lock == NULL) {
        s->in_use = 0U;
        return NEON_ERROR;
    }
    s->on_event = config->on_event;
    s->context = config->context;
    s->next_stream_id = 1U;

    PeerConfiguration pc_config;
    memset(&pc_config, 0, sizeof(pc_config));
    pc_config.video_codec = CODEC_H264;
#if defined(CONFIG_NEON_MDF_WEBRTC_PEER_AUDIO_PCMA)
    pc_config.audio_codec = CODEC_PCMA; /* offered for two-way-audio viewers; received audio is dropped */
#else
    pc_config.audio_codec = CODEC_NONE;
#endif
    pc_config.datachannel = config->datachannel ? DATA_CHANNEL_STRING : DATA_CHANNEL_NONE;
    pc_config.on_request_keyframe = webrtc_keyframe_cb;
    pc_config.user_data = s;
    for (uint32_t i = 0U; i < config->ice_server_count; ++i) {
        const neon_webrtc_ice_server_t *server = &config->ice_servers[i];
        memcpy(s->ice_urls[i], server->url, strlen(server->url) + 1U);
        pc_config.ice_servers[i].urls = s->ice_urls[i];
        if (server->username != NULL) {
            memcpy(s->ice_users[i], server->username, strlen(server->username) + 1U);
            pc_config.ice_servers[i].username = s->ice_users[i];
        }
        if (server->credential != NULL) {
            memcpy(s->ice_credentials[i], server->credential, strlen(server->credential) + 1U);
            pc_config.ice_servers[i].credential = s->ice_credentials[i];
        }
    }
    s->pc = peer_connection_create(&pc_config);
    if (s->pc == NULL) {
        neon_webrtc_stop(s);
        return NEON_ERROR;
    }
#if defined(CONFIG_NEON_MDF_TLS_HW_GCM_DMA)
    (void)peer_connection_set_video_packet_buffer(s->pc, webrtc_video_packets[s - webrtc_sessions] + WEBRTC_PACKET_HEADROOM,
                                                  sizeof(webrtc_video_packets[0]) - WEBRTC_PACKET_HEADROOM);
#if defined(CONFIG_NEON_MDF_WEBRTC_TURN_CLIENT)
    (void)peer_connection_set_send_headroom(s->pc, webrtc_video_packets[s - webrtc_sessions],
                                            sizeof(webrtc_video_packets[0]));
#endif
#endif
    peer_connection_oniceconnectionstatechange(s->pc, webrtc_state_cb);
    peer_connection_set_video_frame_rate(s->pc, config->video_fps);
    if (config->datachannel) {
        peer_connection_ondatachannel(s->pc, webrtc_channel_message_cb, webrtc_channel_open_cb,
                                      webrtc_channel_close_cb);
    }
    if (config->net != NULL) {
        neon_webrtc_port_set_raw(config->net);
    }
    /* Offer: DTLS key pair + self-signed certificate (fingerprint), ICE credentials, host candidate, then one
     * server-reflexive candidate per STUN/TURN server (blocking requests, libpeer patch 0011). */
    s->state = NEON_WEBRTC_STATE_SIGNALING;
    const char *local = peer_connection_create_offer(s->pc);
    if (local == NULL || peer_connection_get_state(s->pc) == PEER_CONNECTION_FAILED) {
        neon_webrtc_stop(s);
        return NEON_ERROR;
    }
    if (strlen(local) >= offer_bytes) {
        neon_webrtc_stop(s);
        return NEON_INVALID_PARAM;
    }
    memcpy(offer, local, strlen(local) + 1U);
    if (webrtc_start_task(s, config->task_priority, config->task_stack_words) != NEON_OK) {
        neon_webrtc_stop(s);
        return NEON_ERROR;
    }
    *session = s;
    return NEON_OK;
}

neon_status_t neon_webrtc_prepare_identity(void) {
    return dtls_srtp_identity_create() == 0 ? NEON_OK : NEON_ERROR;
}

neon_status_t neon_webrtc_turn_probe(const neon_webrtc_ice_server_t *server, char *relayed, uint32_t relayed_size) {
#if defined(CONFIG_NEON_MDF_WEBRTC_TURN_CLIENT)
    if (server == NULL || server->url == NULL || strncmp(server->url, "turn:", 5) != 0 || server->username == NULL ||
        server->credential == NULL) {
        return NEON_INVALID_PARAM;
    }
    Agent *agent = (Agent *)pvPortMalloc(sizeof(Agent));
    if (agent == NULL) {
        return NEON_ERROR;
    }
    memset(agent, 0, sizeof(*agent));
    neon_status_t status = NEON_ERROR;
    if (agent_create(agent) == 0) {
        agent_gather_candidate(agent, NULL, NULL, NULL);
        agent_gather_candidate(agent, server->url, server->username, server->credential);
        if (agent->turn.active) {
            status = NEON_OK;
            if (relayed != NULL && relayed_size > 0U) {
                char ip[ADDRSTRLEN];
                addr_to_string(&agent->turn.relayed, ip, sizeof(ip));
                (void)snprintf(relayed, relayed_size, "%s:%u", ip, (unsigned)agent->turn.relayed.port);
            }
        }
        agent_destroy(agent);
    }
    vPortFree(agent);
    return status;
#else
    (void)server;
    (void)relayed;
    (void)relayed_size;
    return NEON_NOT_SUPPORTED;
#endif
}

neon_status_t neon_webrtc_peer_set_answer(neon_webrtc_t *session, const char *answer) {
    if (!webrtc_valid(session) || answer == NULL || strstr(answer, "v=0") == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (session->state != NEON_WEBRTC_STATE_SIGNALING) {
        return NEON_BUSY;
    }
    WEBRTC_LOCK(session);
    session->post_mtime = fx1_mtime();
    peer_connection_set_remote_description(session->pc, answer, SDP_TYPE_ANSWER);
    if (session->state == NEON_WEBRTC_STATE_SIGNALING) {
        session->state = NEON_WEBRTC_STATE_CHECKING;
    }
    WEBRTC_UNLOCK(session);
    return NEON_OK;
}

neon_status_t neon_webrtc_peer_add_candidates(neon_webrtc_t *session, const char *sdp, uint32_t *added) {
    if (!webrtc_valid(session) || sdp == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (session->state != NEON_WEBRTC_STATE_CHECKING) {
        return NEON_BUSY;
    }
    WEBRTC_LOCK(session);
    const int count = peer_connection_add_remote_candidates(session->pc, sdp);
    WEBRTC_UNLOCK(session);
    if (added != NULL) {
        *added = count > 0 ? (uint32_t)count : 0U;
    }
    return count < 0 ? NEON_BUSY : NEON_OK;
}

neon_status_t neon_webrtc_channel_open(neon_webrtc_t *session, const char *label, uint16_t *stream_id) {
    if (!webrtc_valid(session) || label == NULL || label[0] == '\0' || strlen(label) > 31U) {
        return NEON_INVALID_PARAM;
    }
    WEBRTC_LOCK(session);
    const uint16_t sid = session->next_stream_id;
    const int ret = peer_connection_create_datachannel_sid(session->pc, DATA_CHANNEL_RELIABLE, 0U, 0U, (char *)label,
                                                           (char *)"", sid);
    if (ret >= 0) {
        session->next_stream_id = (uint16_t)(sid + 2U);
    }
    WEBRTC_UNLOCK(session);
    if (ret < 0) {
        return NEON_ERROR;
    }
    if (stream_id != NULL) {
        *stream_id = sid;
    }
    return NEON_OK;
}

neon_status_t neon_webrtc_channel_send(neon_webrtc_t *session, uint16_t stream_id, const char *text,
                                       uint32_t size_bytes) {
    if (!webrtc_valid(session) || (text == NULL && size_bytes != 0U)) {
        return NEON_INVALID_PARAM;
    }
    WEBRTC_LOCK(session);
    const int ret = peer_connection_datachannel_send_sid(session->pc, (char *)text, size_bytes, stream_id);
    if (ret >= 0) {
        ++session->stats.channel_sent;
    }
    WEBRTC_UNLOCK(session);
    return ret >= 0 ? NEON_OK : NEON_ERROR;
}

neon_status_t neon_webrtc_wait_connected(neon_webrtc_t *session, uint32_t timeout_ms) {
    if (!webrtc_valid(session)) {
        return NEON_INVALID_PARAM;
    }
    const TickType_t start = xTaskGetTickCount();
    while (session->state != NEON_WEBRTC_STATE_CONNECTED) {
        if (session->state == NEON_WEBRTC_STATE_FAILED || session->state == NEON_WEBRTC_STATE_CLOSED) {
            return NEON_ERROR;
        }
        if ((xTaskGetTickCount() - start) >= pdMS_TO_TICKS(timeout_ms)) {
            return NEON_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(10U));
    }
    return NEON_OK;
}

neon_status_t neon_webrtc_send_video(neon_webrtc_t *session, const uint8_t *access_unit, uint32_t size_bytes) {
    return webrtc_send_video(session, access_unit, size_bytes, 0U, 0U);
}

neon_status_t neon_webrtc_send_video_at(neon_webrtc_t *session, const uint8_t *access_unit, uint32_t size_bytes,
                                        uint32_t timestamp_90khz) {
    return webrtc_send_video(session, access_unit, size_bytes, 1U, timestamp_90khz);
}

neon_status_t neon_webrtc_send_video_nalus(neon_webrtc_t *session, const neon_webrtc_nalu_t *units, uint32_t count,
                                           uint32_t timestamp_90khz) {
    if (!webrtc_valid(session) || units == NULL || count == 0U ||
        count > WEBRTC_NALUS_MAX) {
        return NEON_INVALID_PARAM;
    }
    uint32_t size_bytes = 0U;
    for (uint32_t i = 0U; i < count; ++i) {
        if (units[i].data == NULL || units[i].size_bytes == 0U) {
            return NEON_INVALID_PARAM;
        }
        size_bytes += units[i].size_bytes;
    }
    if (session->state != NEON_WEBRTC_STATE_CONNECTED) {
        ++session->stats.frames_dropped;
        return NEON_ERROR;
    }
    WEBRTC_LOCK(session);
    peer_connection_set_video_timestamp(session->pc, timestamp_90khz);
    int ret = 0;
    for (uint32_t i = 0U; i < count && ret >= 0; ++i) {
        ret = peer_connection_send_video_nalu(session->pc, units[i].data, units[i].size_bytes); /* patch 0009 */
    }
    webrtc_update_srtp_stats(session);
    WEBRTC_UNLOCK(session);
    if (ret < 0) {
        ++session->stats.frames_dropped;
        return NEON_ERROR;
    }
    ++session->stats.frames_sent;
    session->stats.bytes_sent += size_bytes;
    return NEON_OK;
}

/* Packetize one access unit under the session lock; stamped: RTP timestamp given by the caller (patch 0008). */
static neon_status_t webrtc_send_video(neon_webrtc_t *session, const uint8_t *access_unit, uint32_t size_bytes,
                                       uint32_t stamped, uint32_t timestamp_90khz) {
    if (!webrtc_valid(session) || access_unit == NULL || size_bytes == 0U) {
        return NEON_INVALID_PARAM;
    }
    if (session->state != NEON_WEBRTC_STATE_CONNECTED) {
        ++session->stats.frames_dropped;
        return NEON_ERROR;
    }
    WEBRTC_LOCK(session);
    if (stamped != 0U) {
        peer_connection_set_video_timestamp(session->pc, timestamp_90khz);
    }
    const int ret = peer_connection_send_video(session->pc, access_unit, size_bytes);
    webrtc_update_srtp_stats(session);
    WEBRTC_UNLOCK(session);
    if (ret < 0) {
        ++session->stats.frames_dropped;
        return NEON_ERROR;
    }
    ++session->stats.frames_sent;
    session->stats.bytes_sent += size_bytes;
    return NEON_OK;
}

uint32_t neon_webrtc_take_keyframe_request(neon_webrtc_t *session) {
    if (!webrtc_valid(session)) {
        return 0U;
    }
    const uint32_t requested = session->keyframe;
    session->keyframe = 0U;
    return requested;
}

void neon_webrtc_get_stats(const neon_webrtc_t *session, neon_webrtc_stats_t *stats) {
    if (stats == NULL) {
        return;
    }
    if (webrtc_valid(session)) {
        *stats = session->stats;
        stats->state = session->state;
    } else {
        *stats = webrtc_last_stats;
    }
    uint64_t ticks = 0U;
    neon_webrtc_port_send_time(&stats->udp_sends, &ticks);
    stats->udp_send_us = (uint32_t)(ticks / (FX1_MTIME_HZ / 1000000U));
    neon_webrtc_port_raw_counts(&stats->udp_raw_sends, &stats->udp_raw_fallbacks);
}

neon_status_t neon_webrtc_stop(neon_webrtc_t *session) {
    if (!webrtc_valid(session)) {
        return NEON_INVALID_PARAM;
    }
    neon_webrtc_t *s = session;
    if (s->task != NULL) {
        s->run = 0U;
        for (uint32_t i = 0U; i < 500U && !s->task_done; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10U));
        }
    }
    if (s->resource[0] != '\0') {
        char *response = pvPortMalloc(1024U);
        if (response != NULL) {
            uint32_t status = 0U;
            const char *body = NULL;
            (void)webrtc_http(s, "DELETE", s->resource, NULL, response, 1024U, &status, &body);
            vPortFree(response);
        }
    }
    if (s->pc != NULL) {
        webrtc_update_srtp_stats(s);
        peer_connection_close(s->pc);
        peer_connection_destroy(s->pc);
        s->pc = NULL;
    }
    if (s->lock != NULL) {
        vSemaphoreDelete(s->lock);
        s->lock = NULL;
    }
    s->state = NEON_WEBRTC_STATE_CLOSED;
    s->stats.state = NEON_WEBRTC_STATE_CLOSED;
    webrtc_last_stats = s->stats;
    memset(s->token, 0, sizeof(s->token));
    memset(s->ice_credentials, 0, sizeof(s->ice_credentials));
    s->in_use = 0U;
    uint32_t left = 0U;
    for (uint32_t i = 0U; i < NEON_WEBRTC_MAX_SESSIONS; ++i) {
        left += webrtc_sessions[i].in_use;
    }
    if (left == 0U) {
        neon_webrtc_port_set_raw(NULL);
    }
    return NEON_OK;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static void webrtc_log(const char *text, const char *value) {
    fx1_puts("[webrtc] ");
    fx1_puts(text);
    if (value != NULL) {
        fx1_putc(' ');
        fx1_puts(value);
    }
    fx1_puts("\r\n");
}

/* http://host[:port]/path */
static int webrtc_parse_url(neon_webrtc_t *s, const char *url) {
    if (strncmp(url, "http://", 7) != 0) {
        return -1; /* HTTPS WHIP not supported yet */
    }
    const char *host = url + 7;
    const char *slash = strchr(host, '/');
    if (slash == NULL || strlen(slash) >= sizeof(s->path)) {
        return -1;
    }
    const char *colon = strchr(host, ':');
    const char *host_end = (colon != NULL && colon < slash) ? colon : slash;
    const size_t host_len = (size_t)(host_end - host);
    if (host_len == 0U || host_len >= sizeof(s->host)) {
        return -1;
    }
    memcpy(s->host, host, host_len);
    s->host[host_len] = '\0';
    s->port = 80U;
    if (colon != NULL && colon < slash) {
        uint32_t port = 0U;
        for (const char *p = colon + 1; p < slash; ++p) {
            if (*p < '0' || *p > '9') {
                return -1;
            }
            port = port * 10U + (uint32_t)(*p - '0');
        }
        if (port == 0U || port > 65535U) {
            return -1;
        }
        s->port = (uint16_t)port;
    }
    memcpy(s->path, slash, strlen(slash) + 1U);
    return 0;
}

/* One HTTP/1.1 exchange (Connection: close). Returns 0 with *status and *response_body set, -1 on a socket or
 * resolution error, -2 on a timeout. */
static int webrtc_http(neon_webrtc_t *s, const char *method, const char *path, const char *body, char *response,
                       uint32_t response_bytes, uint32_t *status, const char **response_body) {
    *status = 0U;
    *response_body = NULL;
    response[0] = '\0';
    struct sockaddr_in server;
    memset(&server, 0, sizeof(server));
    server.sin_family = AF_INET;
    server.sin_port = lwip_htons(s->port);
    if (lwip_inet_pton(AF_INET, s->host, &server.sin_addr) != 1) {
#if !LWIP_DNS
        webrtc_log("not an IPv4 address (no DNS in this build)", s->host);
        return -1;
#else
        struct addrinfo hints;
        struct addrinfo *result = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (lwip_getaddrinfo(s->host, NULL, &hints, &result) != 0 || result == NULL) {
            webrtc_log("cannot resolve", s->host);
            return -1;
        }
        server.sin_addr = ((struct sockaddr_in *)result->ai_addr)->sin_addr;
        lwip_freeaddrinfo(result);
#endif
    }
    const int sock = lwip_socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        return -1;
    }
    struct timeval timeout;
    timeout.tv_sec = (long)(s->timeout_ms / 1000U);
    timeout.tv_usec = (long)((s->timeout_ms % 1000U) * 1000U);
    (void)lwip_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)lwip_setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    if (lwip_connect(sock, (struct sockaddr *)&server, sizeof(server)) != 0) {
        webrtc_log("WHIP connect failed to", s->host);
        (void)lwip_close(sock);
        return -1;
    }
    const uint32_t body_len = body != NULL ? (uint32_t)strlen(body) : 0U;
    char head[WEBRTC_REQUEST_HEAD_BYTES];
    int head_len = neon_net_port_snprintf(head, sizeof(head),
                                          "%s %s HTTP/1.1\r\nHost: %s:%u\r\nUser-Agent: neon-webrtc\r\n"
                                          "Connection: close\r\n",
                                          method, path, s->host, (unsigned)s->port);
    if (body != NULL && head_len > 0 && (size_t)head_len < sizeof(head)) {
        head_len += neon_net_port_snprintf(&head[head_len], sizeof(head) - (size_t)head_len,
                                           "Content-Type: application/sdp\r\nAccept: application/sdp\r\n"
                                           "Content-Length: %u\r\n",
                                           (unsigned)body_len);
    }
    if (s->token[0] != '\0' && head_len > 0 && (size_t)head_len < sizeof(head)) {
        head_len += neon_net_port_snprintf(&head[head_len], sizeof(head) - (size_t)head_len,
                                           "Authorization: Bearer %s\r\n", s->token);
    }
    if (head_len > 0 && (size_t)head_len < sizeof(head) - 2U) {
        head[head_len++] = '\r';
        head[head_len++] = '\n';
    } else {
        (void)lwip_close(sock);
        return -1;
    }
    int ret = 0;
    const char *chunks[2] = {head, body};
    const uint32_t sizes[2] = {(uint32_t)head_len, body_len};
    for (uint32_t c = 0U; c < 2U && ret == 0; ++c) {
        uint32_t sent = 0U;
        while (sent < sizes[c]) {
            const int n = lwip_send(sock, chunks[c] + sent, sizes[c] - sent, 0);
            if (n <= 0) {
                ret = -1;
                break;
            }
            sent += (uint32_t)n;
        }
    }
    uint32_t received = 0U;
    while (ret == 0 && received < response_bytes - 1U) {
        const int n = lwip_recv(sock, response + received, response_bytes - 1U - received, 0);
        if (n > 0) {
            received += (uint32_t)n;
        } else {
            if (n < 0 && received == 0U) {
                ret = -2;
            }
            break;
        }
    }
    (void)lwip_close(sock);
    response[received] = '\0';
    if (ret != 0) {
        return ret;
    }
    if (received < 12U || strncmp(response, "HTTP/1.", 7) != 0) {
        return -1;
    }
    *status = (uint32_t)(response[9] - '0') * 100U + (uint32_t)(response[10] - '0') * 10U +
              (uint32_t)(response[11] - '0');
    const char *end = strstr(response, "\r\n\r\n");
    if (end != NULL) {
        *response_body = end + 4;
    }
    return 0;
}

/* Header value (name lower-case, matched case-insensitively), whitespace trimmed. */
static int webrtc_header(const char *response, const char *name, char *value, uint32_t value_bytes) {
    const size_t name_len = strlen(name);
    const char *end = strstr(response, "\r\n\r\n");
    for (const char *line = strstr(response, "\r\n"); line != NULL && (end == NULL || line < end);
         line = strstr(line + 2, "\r\n")) {
        const char *p = line + 2;
        size_t i = 0U;
        while (i < name_len && p[i] != '\0' && (p[i] | 0x20) == name[i]) {
            ++i;
        }
        if (i == name_len && p[i] == ':') {
            p += i + 1;
            while (*p == ' ') {
                ++p;
            }
            uint32_t n = 0U;
            while (p[n] != '\r' && p[n] != '\0' && n + 1U < value_bytes) {
                value[n] = p[n];
                ++n;
            }
            value[n] = '\0';
            return 0;
        }
    }
    return -1;
}

static void webrtc_state_cb(PeerConnectionState state, void *user_data) {
    neon_webrtc_t *s = (neon_webrtc_t *)user_data;
    webrtc_log("peer connection", peer_connection_state_to_string(state));
    switch (state) {
        case PEER_CONNECTION_CHECKING:
            s->state = NEON_WEBRTC_STATE_CHECKING;
            break;
        case PEER_CONNECTION_CONNECTED:
            s->stats.connect_ms = (uint32_t)((fx1_mtime() - s->post_mtime) / (FX1_MTIME_HZ / 1000U));
            s->state = NEON_WEBRTC_STATE_CONNECTED;
            break;
        case PEER_CONNECTION_FAILED:
            s->state = NEON_WEBRTC_STATE_FAILED;
            break;
        case PEER_CONNECTION_DISCONNECTED:
        case PEER_CONNECTION_CLOSED:
            s->state = NEON_WEBRTC_STATE_CLOSED;
            break;
        default:
            break;
    }
    webrtc_emit(s, NEON_WEBRTC_EVENT_STATE, 0U, NULL, 0U);
}

static void webrtc_keyframe_cb(void *user_data) {
    neon_webrtc_t *s = (neon_webrtc_t *)user_data;
    s->keyframe = 1U;
    ++s->stats.keyframe_requests;
    webrtc_emit(s, NEON_WEBRTC_EVENT_KEYFRAME, 0U, NULL, 0U);
}

/* SCTP association up (libpeer onopen, inside the loop): the application may open its data channel now. */
static void webrtc_channel_open_cb(void *user_data) {
    neon_webrtc_t *s = (neon_webrtc_t *)user_data;
    webrtc_emit(s, NEON_WEBRTC_EVENT_CHANNELS_READY, 0U, NULL, 0U);
}

static void webrtc_channel_close_cb(void *user_data) {
    neon_webrtc_t *s = (neon_webrtc_t *)user_data;
    webrtc_emit(s, NEON_WEBRTC_EVENT_CHANNELS_CLOSED, 0U, NULL, 0U);
}

static void webrtc_channel_message_cb(char *message, size_t length, void *user_data, uint16_t stream_id) {
    neon_webrtc_t *s = (neon_webrtc_t *)user_data;
    ++s->stats.channel_received;
    webrtc_emit(s, NEON_WEBRTC_EVENT_CHANNEL_MESSAGE, stream_id, (const uint8_t *)message, (uint32_t)length);
}

static void webrtc_emit(neon_webrtc_t *s, neon_webrtc_event_type_t type, uint16_t stream_id, const uint8_t *data,
                        uint32_t size_bytes) {
    if (s == NULL || s->on_event == NULL) {
        return;
    }
    neon_webrtc_event_t event;
    memset(&event, 0, sizeof(event));
    event.type = type;
    event.state = s->state;
    event.stream_id = stream_id;
    event.data = data;
    event.size_bytes = size_bytes;
    s->on_event(s, s->context, &event);
}

static int webrtc_valid(const neon_webrtc_t *session) {
    for (uint32_t i = 0U; i < NEON_WEBRTC_MAX_SESSIONS; ++i) {
        if (session == &webrtc_sessions[i]) {
            return session->in_use != 0U;
        }
    }
    return 0;
}

/* A free slot, cleared and marked in use (single caller at a time is the application's rule: create/stop are not
 * called concurrently from several tasks). */
static neon_webrtc_t *webrtc_alloc(void) {
    neon_webrtc_t *found = NULL;
    taskENTER_CRITICAL();
    for (uint32_t i = 0U; i < NEON_WEBRTC_MAX_SESSIONS; ++i) {
        if (!webrtc_sessions[i].in_use) {
            found = &webrtc_sessions[i];
            found->in_use = 1U;
            break;
        }
    }
    taskEXIT_CRITICAL();
    if (found != NULL) {
        memset((uint8_t *)found + sizeof(found->in_use), 0, sizeof(*found) - sizeof(found->in_use));
    }
    return found;
}

static neon_status_t webrtc_start_task(neon_webrtc_t *s, uint32_t priority, uint32_t stack_words) {
    s->run = 1U;
    const uint32_t stack = stack_words != 0U ? stack_words : NEON_WEBRTC_DEFAULT_STACK_WORDS;
    const uint32_t prio = priority != 0U ? priority : NEON_WEBRTC_DEFAULT_PRIORITY;
    if (xTaskCreate(webrtc_task, "webrtc", (configSTACK_DEPTH_TYPE)stack, s, prio, &s->task) != pdPASS) {
        s->run = 0U;
        s->task = NULL;
        return NEON_ERROR;
    }
    return NEON_OK;
}

static void webrtc_update_srtp_stats(neon_webrtc_t *s) {
    const DtlsSrtp *dtls = (const DtlsSrtp *)peer_connection_get_dtls_srtp(s->pc);
    if (dtls != NULL) {
        s->stats.srtp_packets = dtls->srtp_out.rtp_packets;
        s->stats.rtcp_packets = dtls->srtp_in.rtcp_packets;
        s->stats.srtp_auth_failures = dtls->srtp_in.auth_failures;
    }
    const Sctp *sctp = (const Sctp *)peer_connection_get_sctp(s->pc);
    if (sctp != NULL) {
        s->stats.sctp_retransmissions = sctp->rtx_count;
        s->stats.sctp_drops = sctp->rtx_drops;
    }
}

/* Session task: ICE checks, the DTLS-SRTP handshake (blocking inside peer_connection_loop()), then STUN answers
 * and incoming SRTCP. */
static void webrtc_task(void *argument) {
    neon_webrtc_t *s = (neon_webrtc_t *)argument;
    while (s->run) {
        WEBRTC_LOCK(s);
        (void)peer_connection_loop(s->pc);
        webrtc_update_srtp_stats(s);
        WEBRTC_UNLOCK(s);
        /* Every tick while ICE and DTLS run (connection time), CONFIG_NEON_MDF_WEBRTC_LOOP_MS once connected. */
        vTaskDelay(s->state == NEON_WEBRTC_STATE_CONNECTED ? WEBRTC_LOOP_DELAY_TICKS : 1U);
    }
    s->task_done = 1U;
    vTaskDelete(NULL);
}
