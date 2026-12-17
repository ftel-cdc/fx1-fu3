/**
 * @file    neon_mqtt.h
 * @brief   Neon MQTT: MQTT 3.1.1 client (coreMQTT v2.3.1) over TLS (neon_tls) or plain TCP (lwIP sockets).
 * @details coreMQTT (components/neon_mqtt/third_party/coreMQTT, git submodule FreeRTOS/coreMQTT, MIT, unmodified)
 *          serializes and tracks the packets; this layer gives it a transport (neon_tls sessions or lwIP sockets,
 *          short receive polls), a millisecond clock, one network buffer and a recursive mutex, so that one task
 *          runs neon_mqtt_process() while other tasks publish.
 *          Lifecycle: neon_mqtt_connect() (TCP/TLS, CONNECT with an optional will of any size, CONNACK),
 *          neon_mqtt_subscribe(), neon_mqtt_publish() (QoS 0/1; QoS 1 acknowledgements are counted when
 *          neon_mqtt_process() receives them), neon_mqtt_process() (incoming PUBLISH to the callback, PUBACK for
 *          QoS 1 PUBLISH, keep-alive PINGREQ/PINGRESP), neon_mqtt_disconnect() (DISCONNECT: the broker drops the
 *          will) or neon_mqtt_abort() (no DISCONNECT: the broker publishes the will). Reconnecting is the
 *          application's: connect again after a failure.
 * @note    FreeRTOS tasks only (not ISR-safe). The message callback runs in the task that called
 *          neon_mqtt_process() (or neon_mqtt_publish()/subscribe(), which may receive), with the client's mutex
 *          held: it may publish on the same client, it must not block long. Incoming packets larger than
 *          buffer_bytes break the connection (coreMQTT cannot skip them).
 */
#ifndef __NEON_MQTT_H__
#define __NEON_MQTT_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stddef.h>
#include <stdint.h>
#include "neon_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define NEON_MQTT_DEFAULT_BUFFER_BYTES 8192U /* largest incoming MQTT packet when buffer_bytes is 0 */
#define NEON_MQTT_DEFAULT_TIMEOUT_MS 10000U  /* TCP/TLS connect and CONNACK when timeout_ms is 0 */
#define NEON_MQTT_POLL_MS 20U                /* receive poll of neon_mqtt_process() */
#define NEON_MQTT_QOS1_IN_FLIGHT 8U          /* QoS 1 PUBLISH awaiting PUBACK, each direction */

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct neon_mqtt_s neon_mqtt_t;

/**
 * @brief An application message (PUBLISH) arrived on a subscribed topic.
 * @param[in] context neon_mqtt_config_t.context.
 * @param[in] topic Topic name (not NUL-terminated), valid during the call.
 * @param[in] topic_bytes Length of topic.
 * @param[in] payload Payload (not NUL-terminated), valid during the call.
 * @param[in] payload_bytes Length of payload.
 * @param[in] qos 0 or 1 (QoS 1: PUBACK sent by the client).
 * @param[in] retain 1 for a retained message the broker delivers at subscription.
 */
typedef void (*neon_mqtt_message_fn)(void *context, const char *topic, uint32_t topic_bytes, const uint8_t *payload,
                                     uint32_t payload_bytes, uint8_t qos, uint8_t retain);

/** Connection settings (the strings and buffers are only read during neon_mqtt_connect()). */
typedef struct neon_mqtt_config_s {
    const char *host;           /**< Dotted IPv4 or DNS name. */
    uint16_t port;              /**< 8883 (TLS) or 1883 (TCP). */
    uint8_t tls;                /**< 1: TLS 1.2 through neon_tls (server verified against ca), 0: plain TCP. */
    uint8_t tls_verify_none;    /**< TLS without server authentication: tests only. */
    const uint8_t *ca;          /**< Trusted CA chain, PEM with its NUL counted in ca_size, or DER. */
    size_t ca_size;
    const char *server_name;    /**< TLS: SNI and certificate name; NULL: host. */
    const char *client_id;      /**< Required, 1..65535 bytes. */
    const char *username;       /**< NULL or "": none. */
    const char *password;       /**< NULL or "": none (only with a username). */
    uint16_t keep_alive_s;      /**< 0: no keep-alive. */
    uint8_t clean_session;
    const char *will_topic;     /**< NULL: no will. */
    const uint8_t *will_payload;
    uint32_t will_bytes;
    uint8_t will_qos;           /**< 0 or 1. */
    uint8_t will_retain;
    uint32_t buffer_bytes;      /**< Largest incoming packet; 0: NEON_MQTT_DEFAULT_BUFFER_BYTES. */
    uint32_t timeout_ms;        /**< TCP/TLS connect, handshake, CONNACK, each send; 0: default. */
    neon_mqtt_message_fn on_message;
    void *context;
} neon_mqtt_config_t;

/** Counters (neon_mqtt_get_stats). */
typedef struct neon_mqtt_stats_s {
    uint32_t connected;          /**< 1 while the session is up. */
    uint32_t published;          /**< PUBLISH sent. */
    uint32_t published_bytes;    /**< Their payload bytes. */
    uint32_t puback;             /**< PUBACK received for QoS 1 PUBLISH. */
    uint32_t received;           /**< PUBLISH received (callback calls). */
    uint32_t received_bytes;
    uint32_t suback;             /**< SUBACK received. */
    uint32_t suback_refused;     /**< SUBACK with the failure code (0x80). */
    int32_t last_mqtt_status;    /**< coreMQTT MQTTStatus_t of the last failure, 0 if none. */
    int32_t last_tls_error;      /**< neon_tls mbedTLS error of the last failure, 0 if none. */
    uint32_t last_tls_verify;    /**< X.509 verify flags of the last TLS handshake. */
    int32_t last_socket_errno;
    uint32_t connect_ms;         /**< Duration of the last neon_mqtt_connect() (TCP + TLS + CONNACK). */
} neon_mqtt_stats_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Open TCP (and TLS), send CONNECT with the will, wait for CONNACK.
 * @param[out] client Client handle (one allocation: handle + network buffer, FreeRTOS heap).
 * @param[in] config Settings.
 * @param[out] stats Optional: failure details when the call fails (may be NULL).
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_TIMEOUT, NEON_ERROR (DNS, TCP, TLS, CONNACK refused: see stats) or
 *         NEON_BUSY (no TLS session left in neon_tls's pool).
 */
neon_status_t neon_mqtt_connect(neon_mqtt_t **client, const neon_mqtt_config_t *config, neon_mqtt_stats_t *stats);
/**
 * @brief Send SUBSCRIBE for one topic filter (SUBACK is taken by neon_mqtt_process()).
 * @return NEON_OK, NEON_INVALID_PARAM or NEON_ERROR (connection lost).
 */
neon_status_t neon_mqtt_subscribe(neon_mqtt_t *client, const char *topic_filter, uint8_t qos);
/**
 * @brief Send PUBLISH (QoS 0 or 1).
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_BUSY (NEON_MQTT_QOS1_IN_FLIGHT QoS 1 PUBLISH unacknowledged) or
 *         NEON_ERROR (connection lost).
 */
neon_status_t neon_mqtt_publish(neon_mqtt_t *client, const char *topic, const void *payload, uint32_t payload_bytes,
                                uint8_t qos, uint8_t retain);
/**
 * @brief Receive and handle packets for about duration_ms (at least one pass), keep-alive included.
 * @return NEON_OK, NEON_ERROR (connection lost or keep-alive timeout: disconnect or abort, then connect again) or
 *         NEON_INVALID_PARAM.
 */
neon_status_t neon_mqtt_process(neon_mqtt_t *client, uint32_t duration_ms);
/** @brief 1 while the MQTT session is up. */
uint32_t neon_mqtt_is_connected(const neon_mqtt_t *client);
/**
 * @brief Send DISCONNECT (the broker discards the will), close the connection and free the client.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_mqtt_disconnect(neon_mqtt_t *client);
/**
 * @brief Close the connection without DISCONNECT (the broker publishes the will) and free the client.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_mqtt_abort(neon_mqtt_t *client);
/** @brief Copy the counters. */
void neon_mqtt_get_stats(const neon_mqtt_t *client, neon_mqtt_stats_t *stats);

#ifdef __cplusplus
}
#endif
#endif /* __NEON_MQTT_H__ */
