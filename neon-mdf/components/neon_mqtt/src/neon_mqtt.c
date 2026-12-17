/**
 * @file    neon_mqtt.c
 * @brief   MQTT 3.1.1 client: coreMQTT v2.3.1 on a neon_tls session or an lwIP TCP socket, FreeRTOS.
 * @details See neon_mqtt.h. coreMQTT is not thread-safe: every call into it runs under the client's recursive
 *          mutex (the message callback may publish from inside neon_mqtt_process()). Transport receive waits at most
 *          NEON_MQTT_POLL_MS when nothing is buffered (coreMQTT then sees "no data"); coreMQTT keeps reading a
 *          packet it has started for up to MQTT_RECV_POLLING_TIMEOUT_MS between non-empty reads.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_mqtt.h"
#include "core_mqtt.h"
#include "neon_tls.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#include "fx1_fw.h"
#include "arch/cc.h"
#include <errno.h>
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include <stdarg.h>
#include <string.h>

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define MQTT_SUBACK_FAILURE 0x80U
#define MQTT_LOG_BYTES 160U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** coreMQTT's transport context. */
struct NetworkContext {
    neon_tls_handle_t *tls; /**< TLS session, or NULL for plain TCP */
    int socket;             /**< plain TCP socket, -1 when closed */
    uint32_t poll_ms;
};

struct neon_mqtt_s {
    MQTTContext_t context;
    TransportInterface_t transport;
    NetworkContext_t network;
    MQTTFixedBuffer_t buffer;
    MQTTPubAckInfo_t outgoing[NEON_MQTT_QOS1_IN_FLIGHT];
    MQTTPubAckInfo_t incoming[NEON_MQTT_QOS1_IN_FLIGHT];
    SemaphoreHandle_t lock;
    neon_mqtt_message_fn on_message;
    void *user;
    uint32_t timeout_ms;
    neon_mqtt_stats_t stats;
    /* network buffer follows */
};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static uint32_t mqtt_time_ms(void);
static int32_t mqtt_recv(NetworkContext_t *network, void *buffer, size_t bytes);
static int32_t mqtt_send(NetworkContext_t *network, const void *buffer, size_t bytes);
static void mqtt_event(MQTTContext_t *context, MQTTPacketInfo_t *packet, MQTTDeserializedInfo_t *info);
static neon_status_t mqtt_open_transport(neon_mqtt_t *client, const neon_mqtt_config_t *config);
static neon_status_t mqtt_tcp_connect(neon_mqtt_t *client, const char *host, uint16_t port);
static void mqtt_close_transport(neon_mqtt_t *client);
static void mqtt_free(neon_mqtt_t *client);
static neon_status_t mqtt_failed(neon_mqtt_t *client, MQTTStatus_t status);
static int mqtt_valid(const neon_mqtt_t *client);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
neon_status_t neon_mqtt_connect(neon_mqtt_t **client, const neon_mqtt_config_t *config, neon_mqtt_stats_t *stats) {
    if (stats != NULL) {
        memset(stats, 0, sizeof(*stats));
    }
    if (client == NULL || config == NULL || config->host == NULL || config->port == 0U ||
        config->client_id == NULL || config->client_id[0] == '\0' || strlen(config->client_id) > 0xFFFFU ||
        (config->will_topic != NULL && (config->will_topic[0] == '\0' || config->will_qos > 1U ||
                                        (config->will_payload == NULL && config->will_bytes != 0U))) ||
        (config->tls && !config->tls_verify_none && (config->ca == NULL || config->ca_size == 0U))) {
        return NEON_INVALID_PARAM;
    }
    *client = NULL;
    const uint32_t buffer_bytes = config->buffer_bytes != 0U ? config->buffer_bytes : NEON_MQTT_DEFAULT_BUFFER_BYTES;
    neon_mqtt_t *c = pvPortMalloc(sizeof(*c) + buffer_bytes);
    if (c == NULL) {
        return NEON_ERROR;
    }
    memset(c, 0, sizeof(*c));
    c->network.socket = -1;
    c->network.poll_ms = NEON_MQTT_POLL_MS;
    c->buffer.pBuffer = (uint8_t *)(c + 1);
    c->buffer.size = buffer_bytes;
    c->on_message = config->on_message;
    c->user = config->context;
    c->timeout_ms = config->timeout_ms != 0U ? config->timeout_ms : NEON_MQTT_DEFAULT_TIMEOUT_MS;
    c->lock = xSemaphoreCreateRecursiveMutex();
    if (c->lock == NULL) {
        vPortFree(c);
        return NEON_ERROR;
    }
    const uint64_t start = fx1_mtime();
    neon_status_t result = mqtt_open_transport(c, config);
    if (result == NEON_OK) {
        c->transport.pNetworkContext = &c->network;
        c->transport.recv = mqtt_recv;
        c->transport.send = mqtt_send;
        c->transport.writev = NULL;
        MQTTStatus_t status = MQTT_Init(&c->context, &c->transport, mqtt_time_ms, mqtt_event, &c->buffer);
        if (status == MQTTSuccess) {
            status = MQTT_InitStatefulQoS(&c->context, c->outgoing, NEON_MQTT_QOS1_IN_FLIGHT, c->incoming,
                                          NEON_MQTT_QOS1_IN_FLIGHT);
        }
        if (status == MQTTSuccess) {
            MQTTConnectInfo_t info;
            memset(&info, 0, sizeof(info));
            info.cleanSession = config->clean_session != 0U;
            info.keepAliveSeconds = config->keep_alive_s;
            info.pClientIdentifier = config->client_id;
            info.clientIdentifierLength = (uint16_t)strlen(config->client_id);
            if (config->username != NULL && config->username[0] != '\0') {
                info.pUserName = config->username;
                info.userNameLength = (uint16_t)strlen(config->username);
                if (config->password != NULL && config->password[0] != '\0') {
                    info.pPassword = config->password;
                    info.passwordLength = (uint16_t)strlen(config->password);
                }
            }
            MQTTPublishInfo_t will;
            memset(&will, 0, sizeof(will));
            if (config->will_topic != NULL) {
                will.qos = config->will_qos == 1U ? MQTTQoS1 : MQTTQoS0;
                will.retain = config->will_retain != 0U;
                will.pTopicName = config->will_topic;
                will.topicNameLength = (uint16_t)strlen(config->will_topic);
                will.pPayload = config->will_payload;
                will.payloadLength = config->will_bytes;
            }
            bool session_present = false;
            (void)xSemaphoreTakeRecursive(c->lock, portMAX_DELAY);
            status = MQTT_Connect(&c->context, &info, config->will_topic != NULL ? &will : NULL, c->timeout_ms,
                                  &session_present);
            (void)xSemaphoreGiveRecursive(c->lock);
        }
        if (status != MQTTSuccess) {
            c->stats.last_mqtt_status = (int32_t)status;
            result = status == MQTTRecvFailed || status == MQTTNoDataAvailable ? NEON_TIMEOUT : NEON_ERROR;
        }
    }
    c->stats.connect_ms = (uint32_t)((fx1_mtime() - start) / (FX1_MTIME_HZ / 1000U));
    if (result != NEON_OK) {
        if (stats != NULL) {
            *stats = c->stats;
        }
        mqtt_close_transport(c);
        mqtt_free(c);
        return result;
    }
    c->stats.connected = 1U;
    if (stats != NULL) {
        *stats = c->stats;
    }
    *client = c;
    return NEON_OK;
}

neon_status_t neon_mqtt_subscribe(neon_mqtt_t *client, const char *topic_filter, uint8_t qos) {
    if (!mqtt_valid(client) || topic_filter == NULL || topic_filter[0] == '\0' || strlen(topic_filter) > 0xFFFFU ||
        qos > 1U) {
        return NEON_INVALID_PARAM;
    }
    MQTTSubscribeInfo_t subscription;
    subscription.qos = qos == 1U ? MQTTQoS1 : MQTTQoS0;
    subscription.pTopicFilter = topic_filter;
    subscription.topicFilterLength = (uint16_t)strlen(topic_filter);
    (void)xSemaphoreTakeRecursive(client->lock, portMAX_DELAY);
    const MQTTStatus_t status =
        client->stats.connected ? MQTT_Subscribe(&client->context, &subscription, 1U, MQTT_GetPacketId(&client->context))
                                : MQTTSendFailed;
    (void)xSemaphoreGiveRecursive(client->lock);
    return status == MQTTSuccess ? NEON_OK : mqtt_failed(client, status);
}

neon_status_t neon_mqtt_publish(neon_mqtt_t *client, const char *topic, const void *payload, uint32_t payload_bytes,
                                uint8_t qos, uint8_t retain) {
    if (!mqtt_valid(client) || topic == NULL || topic[0] == '\0' || strlen(topic) > 0xFFFFU || qos > 1U ||
        (payload == NULL && payload_bytes != 0U)) {
        return NEON_INVALID_PARAM;
    }
    MQTTPublishInfo_t info;
    memset(&info, 0, sizeof(info));
    info.qos = qos == 1U ? MQTTQoS1 : MQTTQoS0;
    info.retain = retain != 0U;
    info.pTopicName = topic;
    info.topicNameLength = (uint16_t)strlen(topic);
    info.pPayload = payload;
    info.payloadLength = payload_bytes;
    (void)xSemaphoreTakeRecursive(client->lock, portMAX_DELAY);
    MQTTStatus_t status = MQTTSendFailed;
    if (client->stats.connected) {
        const uint16_t packet_id = qos == 1U ? MQTT_GetPacketId(&client->context) : 0U;
        status = MQTT_Publish(&client->context, &info, packet_id);
        if (status == MQTTSuccess) {
            ++client->stats.published;
            client->stats.published_bytes += payload_bytes;
        }
    }
    (void)xSemaphoreGiveRecursive(client->lock);
    if (status == MQTTNoMemory) { /* every QoS 1 record waits for its PUBACK */
        client->stats.last_mqtt_status = (int32_t)status;
        return NEON_BUSY;
    }
    return status == MQTTSuccess ? NEON_OK : mqtt_failed(client, status);
}

neon_status_t neon_mqtt_process(neon_mqtt_t *client, uint32_t duration_ms) {
    if (!mqtt_valid(client)) {
        return NEON_INVALID_PARAM;
    }
    const uint32_t start = mqtt_time_ms();
    do {
        (void)xSemaphoreTakeRecursive(client->lock, portMAX_DELAY);
        const MQTTStatus_t status = client->stats.connected ? MQTT_ProcessLoop(&client->context) : MQTTRecvFailed;
        (void)xSemaphoreGiveRecursive(client->lock);
        if (status != MQTTSuccess && status != MQTTNeedMoreBytes && status != MQTTNoDataAvailable) {
            return mqtt_failed(client, status);
        }
    } while ((uint32_t)(mqtt_time_ms() - start) < duration_ms);
    return NEON_OK;
}

uint32_t neon_mqtt_is_connected(const neon_mqtt_t *client) {
    return mqtt_valid(client) ? client->stats.connected : 0U;
}

neon_status_t neon_mqtt_disconnect(neon_mqtt_t *client) {
    if (!mqtt_valid(client)) {
        return NEON_INVALID_PARAM;
    }
    (void)xSemaphoreTakeRecursive(client->lock, portMAX_DELAY);
    if (client->stats.connected) {
        (void)MQTT_Disconnect(&client->context);
        client->stats.connected = 0U;
    }
    (void)xSemaphoreGiveRecursive(client->lock);
    mqtt_close_transport(client);
    mqtt_free(client);
    return NEON_OK;
}

neon_status_t neon_mqtt_abort(neon_mqtt_t *client) {
    if (!mqtt_valid(client)) {
        return NEON_INVALID_PARAM;
    }
    (void)xSemaphoreTakeRecursive(client->lock, portMAX_DELAY);
    client->stats.connected = 0U;
    (void)xSemaphoreGiveRecursive(client->lock);
    mqtt_close_transport(client);
    mqtt_free(client);
    return NEON_OK;
}

void neon_mqtt_get_stats(const neon_mqtt_t *client, neon_mqtt_stats_t *stats) {
    if (stats == NULL) {
        return;
    }
    if (mqtt_valid(client)) {
        *stats = client->stats;
    } else {
        memset(stats, 0, sizeof(*stats));
    }
}

/** coreMQTT LogError/LogWarn (port/core_mqtt_config.h). */
void neon_mqtt_port_log(const char *format, ...) {
    char line[MQTT_LOG_BYTES];
    int length = neon_net_port_snprintf(line, sizeof(line), "[coreMQTT] ");
    if (length < 0 || (size_t)length >= sizeof(line)) {
        length = 0;
    }
    va_list args;
    va_start(args, format);
    (void)neon_net_port_vsnprintf(&line[length], sizeof(line) - (size_t)length, format, args);
    va_end(args);
    fx1_puts(line);
    fx1_puts("\r\n");
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static uint32_t mqtt_time_ms(void) {
    return (uint32_t)(fx1_mtime() / (FX1_MTIME_HZ / 1000U));
}

/* > 0 bytes, 0 nothing within the poll, < 0 the connection is gone. */
static int32_t mqtt_recv(NetworkContext_t *network, void *buffer, size_t bytes) {
    if (bytes == 0U) {
        return 0;
    }
    if (network->tls != NULL) {
        uint32_t got = 0U;
        const neon_status_t status =
            neon_tls_read_timeout(network->tls, (uint8_t *)buffer, (uint32_t)bytes, &got, network->poll_ms);
        if (status == NEON_TIMEOUT) {
            return 0;
        }
        return status == NEON_OK && got != 0U ? (int32_t)got : -1;
    }
    if (network->socket < 0) {
        return -1;
    }
    const int received = lwip_recv(network->socket, buffer, bytes, 0);
    if (received > 0) {
        return received;
    }
    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return 0;
    }
    return -1;
}

static int32_t mqtt_send(NetworkContext_t *network, const void *buffer, size_t bytes) {
    if (network->tls != NULL) {
        uint32_t written = 0U;
        return neon_tls_write(network->tls, (const uint8_t *)buffer, (uint32_t)bytes, &written) == NEON_OK
                   ? (int32_t)written
                   : -1;
    }
    if (network->socket < 0) {
        return -1;
    }
    const int sent = lwip_send(network->socket, buffer, bytes, 0);
    if (sent >= 0) {
        return sent;
    }
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
}

/* coreMQTT's callback, under the client's lock (inside MQTT_ProcessLoop / MQTT_Connect). */
static void mqtt_event(MQTTContext_t *context, MQTTPacketInfo_t *packet, MQTTDeserializedInfo_t *info) {
    neon_mqtt_t *client = (neon_mqtt_t *)((uint8_t *)context - offsetof(neon_mqtt_t, context));
    const uint8_t type = packet->type & 0xF0U;
    if (type == MQTT_PACKET_TYPE_PUBLISH) {
        const MQTTPublishInfo_t *publish = info->pPublishInfo;
        if (publish == NULL) {
            return;
        }
        ++client->stats.received;
        client->stats.received_bytes += (uint32_t)publish->payloadLength;
        if (client->on_message != NULL) {
            client->on_message(client->user, publish->pTopicName, publish->topicNameLength,
                               (const uint8_t *)publish->pPayload, (uint32_t)publish->payloadLength,
                               publish->qos == MQTTQoS1 ? 1U : 0U, publish->retain ? 1U : 0U);
        }
    } else if (packet->type == MQTT_PACKET_TYPE_PUBACK) {
        ++client->stats.puback;
    } else if (packet->type == MQTT_PACKET_TYPE_SUBACK) {
        ++client->stats.suback;
        const uint8_t *codes = NULL;
        size_t count = 0U;
        if (MQTT_GetSubAckStatusCodes(packet, (uint8_t **)&codes, &count) == MQTTSuccess) {
            for (size_t i = 0U; i < count; ++i) {
                if (codes[i] == MQTT_SUBACK_FAILURE) {
                    ++client->stats.suback_refused;
                }
            }
        }
    }
}

static neon_status_t mqtt_open_transport(neon_mqtt_t *client, const neon_mqtt_config_t *config) {
    if (!config->tls) {
        return mqtt_tcp_connect(client, config->host, config->port);
    }
    neon_tls_config_t tls;
    (void)neon_tls_get_default_config(&tls);
    tls.verify = config->tls_verify_none ? NEON_TLS_VERIFY_NONE : NEON_TLS_VERIFY_REQUIRED;
    tls.ca = config->ca;
    tls.ca_size = config->ca_size;
    tls.server_name = config->server_name;
    tls.timeout_ms = client->timeout_ms;
    neon_status_t status = neon_tls_init(&client->network.tls);
    if (status != NEON_OK) {
        client->network.tls = NULL;
        return status;
    }
    status = neon_tls_set_config(client->network.tls, &tls);
    if (status == NEON_OK) {
        status = neon_tls_connect(client->network.tls, config->host, config->port);
    }
    if (status != NEON_OK) {
        neon_tls_error_t error;
        if (neon_tls_get_error(client->network.tls, &error) == NEON_OK) {
            client->stats.last_tls_error = error.mbedtls_error;
            client->stats.last_tls_verify = error.verify_flags;
            client->stats.last_socket_errno = error.socket_errno;
        }
    }
    return status;
}

/* Resolve (dotted IPv4 or DNS), then a non-blocking connect bounded by the timeout; receive polls, sends bounded. */
static neon_status_t mqtt_tcp_connect(neon_mqtt_t *client, const char *host, uint16_t port) {
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_len = sizeof(address);
    address.sin_family = AF_INET;
    address.sin_port = lwip_htons(port);
    if (lwip_inet_pton(AF_INET, host, &address.sin_addr) != 1) {
#if LWIP_DNS
        struct addrinfo hints;
        struct addrinfo *found = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (lwip_getaddrinfo(host, NULL, &hints, &found) != 0 || found == NULL) {
            client->stats.last_socket_errno = EHOSTUNREACH;
            return NEON_ERROR;
        }
        address.sin_addr = ((struct sockaddr_in *)found->ai_addr)->sin_addr;
        lwip_freeaddrinfo(found);
#else
        return NEON_INVALID_PARAM;
#endif
    }
    const int s = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) {
        client->stats.last_socket_errno = errno;
        return NEON_ERROR;
    }
    client->network.socket = s;
    (void)lwip_fcntl(s, F_SETFL, O_NONBLOCK);
    if (lwip_connect(s, (struct sockaddr *)&address, sizeof(address)) != 0 && errno != EINPROGRESS) {
        client->stats.last_socket_errno = errno;
        return NEON_ERROR;
    }
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(s, &writable);
    struct timeval wait = {.tv_sec = (time_t)(client->timeout_ms / 1000U),
                           .tv_usec = (suseconds_t)((client->timeout_ms % 1000U) * 1000U)};
    const int ready = lwip_select(s + 1, NULL, &writable, NULL, &wait);
    if (ready <= 0) {
        client->stats.last_socket_errno = ready == 0 ? ETIMEDOUT : errno;
        return ready == 0 ? NEON_TIMEOUT : NEON_ERROR;
    }
    int error = 0;
    socklen_t length = sizeof(error);
    if (lwip_getsockopt(s, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error != 0) {
        client->stats.last_socket_errno = error != 0 ? error : errno;
        return NEON_ERROR;
    }
    (void)lwip_fcntl(s, F_SETFL, 0);
    const struct timeval poll = {.tv_sec = 0, .tv_usec = (suseconds_t)(client->network.poll_ms * 1000U)};
    const struct timeval send = {.tv_sec = (time_t)(client->timeout_ms / 1000U),
                                 .tv_usec = (suseconds_t)((client->timeout_ms % 1000U) * 1000U)};
    const int one = 1;
    if (lwip_setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &poll, sizeof(poll)) != 0 ||
        lwip_setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &send, sizeof(send)) != 0) {
        client->stats.last_socket_errno = errno;
        return NEON_ERROR;
    }
    (void)lwip_setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return NEON_OK;
}

static void mqtt_close_transport(neon_mqtt_t *client) {
    if (client->network.tls != NULL) {
        (void)neon_tls_close(client->network.tls);
        (void)neon_tls_deinit(client->network.tls);
        client->network.tls = NULL;
    }
    if (client->network.socket >= 0) {
        (void)lwip_close(client->network.socket);
        client->network.socket = -1;
    }
}

static void mqtt_free(neon_mqtt_t *client) {
    if (client->lock != NULL) {
        vSemaphoreDelete(client->lock);
        client->lock = NULL;
    }
    vPortFree(client);
}

static neon_status_t mqtt_failed(neon_mqtt_t *client, MQTTStatus_t status) {
    client->stats.last_mqtt_status = (int32_t)status;
    client->stats.connected = 0U;
    return NEON_ERROR;
}

static int mqtt_valid(const neon_mqtt_t *client) {
    return client != NULL && client->lock != NULL;
}
