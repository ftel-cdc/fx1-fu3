# Neon MQTT (`neon_mqtt`)

MQTT 3.1.1 client for FreeRTOS tasks: coreMQTT v2.3.1 (MIT, AWS/FreeRTOS) over a `neon_tls` session (MQTTS) or an
lwIP TCP socket. Include `neon_mqtt.h`.

```text
neon_mqtt/
  neon_mqtt.h                 API: connect (TCP/TLS + CONNECT + CONNACK), subscribe, publish, process, disconnect/abort
  src/neon_mqtt.c             transport (neon_tls_read_timeout / lwIP socket), clock, network buffer, recursive mutex
  port/core_mqtt_config.h     coreMQTT configuration (receive gap, PINGRESP timeout, error logs)
  third_party/coreMQTT/       git submodule FreeRTOS/coreMQTT @ v2.3.1, unmodified
```

Why not lwIP's `apps/mqtt`: its will message is limited to 255 bytes (`will_msg_len` is a `u8_t`) and outgoing
messages go through a fixed ring (512 bytes here), while a camera's will may be a JSON status of several hundred
bytes and WebRTC signaling over MQTT carries SDP offers of several KiB.

## Build

```cmake
include(${NEON_MDF_PATH}/cmake/neon_mqtt.cmake)
neon_mdf_add_tls()
neon_mdf_add_mqtt()                      # CONFIG_NEON_MDF_MQTT=y (needs NEON_MDF_TLS, FreeRTOS)
target_link_libraries(app PRIVATE neon_mdf::mqtt)
```

```sh
git -C neon_mdf submodule update --init neon-mdf/components/neon_mqtt/third_party/coreMQTT
```

## Usage

```c
neon_mqtt_config_t c = {0};
c.host = "broker.example.com"; c.port = 8883; c.tls = 1; c.ca = ca_pem; c.ca_size = sizeof(ca_pem);
c.client_id = "cam-1"; c.username = "u"; c.password = "p"; c.keep_alive_s = 30; c.clean_session = 1;
c.will_topic = "cam/1/status"; c.will_payload = will; c.will_bytes = will_len; c.will_qos = 1; c.will_retain = 1;
c.buffer_bytes = 16384; c.on_message = on_message;      /* called inside process(), may publish */
neon_mqtt_connect(&client, &c, &stats);
neon_mqtt_subscribe(client, "cam/1/cmd", 1);
for (;;) {
    if (neon_mqtt_process(client, 50) != NEON_OK) break; /* lost: abort, connect again */
    neon_mqtt_publish(client, "cam/1/up", text, len, 1, 0);
}
neon_mqtt_disconnect(client);                           /* DISCONNECT: no will */
```

- One task runs `neon_mqtt_process()`; other tasks may publish (recursive mutex around coreMQTT). The callback runs
  with the mutex held: it may publish on the same client, not block long.
- Receive polls `NEON_MQTT_POLL_MS` (20 ms) when nothing is buffered (`neon_tls_read_timeout()`, added to
  `neon_tls` for this); coreMQTT keeps reading a started packet for up to 5 s between non-empty reads.
- QoS 0/1 (`NEON_MQTT_QOS1_IN_FLIGHT` records each way; incoming QoS 1 PUBLISH acknowledged by coreMQTT). Packets
  larger than `buffer_bytes` break the connection (coreMQTT cannot skip them).
- `neon_mqtt_abort()` closes without DISCONNECT (the broker publishes the will).
