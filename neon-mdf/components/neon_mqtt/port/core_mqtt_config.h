/**
 * @file    core_mqtt_config.h
 * @brief   coreMQTT configuration of neon_mqtt (FX1, FreeRTOS + lwIP / neon_tls).
 */
#ifndef CORE_MQTT_CONFIG_H
#define CORE_MQTT_CONFIG_H

/* A packet arrives in TLS records / TCP segments: the gap between two non-empty reads of one packet may be long
 * on a loaded link (default 10 ms). */
#define MQTT_RECV_POLLING_TIMEOUT_MS (5000U)
#define MQTT_PINGRESP_TIMEOUT_MS (10000U)

/* Errors and warnings to the console (neon_net's formatter); info/debug compiled out. */
void neon_mqtt_port_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
#define LogError(message) neon_mqtt_port_log message
#define LogWarn(message) neon_mqtt_port_log message

#endif /* CORE_MQTT_CONFIG_H */
