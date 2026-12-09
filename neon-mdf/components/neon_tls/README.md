# Neon TLS (`neon_tls`)

TLS 1.2 sessions with mbedTLS 3.6.8 LTS over lwIP sockets of `neon_net`.
Include `neon_tls.h`.

```text
neon_tls/
  neon_tls.h                        public API (client connect / server accept, read/write/close)
  src/neon_tls.c                    sessions: handle pool, mbedTLS contexts, socket BIO with timeouts
  port/include/neon_tls_mbedtls_config.h   MBEDTLS_CONFIG_FILE (+ optional neon_tls_mbedtls_config_app.h)
  port/include/neon_tls_port.h      platform hooks (heap, entropy)
  port/neon_tls_port.c              FreeRTOS heap, entropy (weak hook), strchr/strstr
  third_party/mbedtls/              mbedTLS 3.6.8 include/ + library/, unmodified (see below)
```

## Build

```cmake
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
include(${NEON_MDF_PATH}/cmake/neon_tls.cmake)
neon_mdf_add_freertos(${NEON_MDF_TARGET} ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_net()
neon_mdf_add_tls()                       # needs CONFIG_NEON_MDF_TLS=y
target_link_libraries(app PRIVATE neon_mdf::tls neon_mdf::net neon_mdf::freertos)
```

Kconfig (menu "FTEL FX1 network stack"): `NEON_MDF_TLS`, `NEON_MDF_TLS_MAX_SESSIONS`
(static pool), `NEON_MDF_TLS_DEV_ENTROPY`.

Resources per live session: about 48 KiB of FreeRTOS heap at the peak of an ECDHE
handshake (16 KiB input record, 4 KiB output record, handshake/ECP state, parsed
certificates), measured on the VP with `TLS_Loopback`. TLS tasks need a deep
stack: 16 KiB (`4096` words) is used in `examples/TLS_Loopback`. The library adds
about 240 KiB of code.

## Usage

```c
neon_tls_config_t config;
neon_tls_get_default_config(&config);        /* client, verification required, 10 s */
config.ca = ca_pem;          config.ca_size = sizeof(ca_pem);   /* PEM size includes the NUL */
config.server_name = "broker.example.com";    /* SNI + certificate host name */
config.alpn = "mqtt";                          /* optional */
neon_tls_init(&tls);
neon_tls_set_config(tls, &config);            /* parses and copies certificates/keys */
neon_tls_connect(tls, "broker.example.com", 8883U);
neon_tls_write(tls, data, size, NULL);
neon_tls_read(tls, buffer, sizeof(buffer), &got);   /* got == 0: peer closed */
neon_tls_close(tls);                           /* close_notify; handle reusable */
neon_tls_deinit(tls);
```

Server role: `config.role = NEON_TLS_ROLE_SERVER`, `own_cert`/`own_key`, then
`neon_tls_accept(tls, listen_socket)`. Mutual TLS: `own_cert`/`own_key` on the
client, `verify = REQUIRED` + `ca` on the server. PSK: `psk`, `psk_size`,
`psk_identity` (PSK-only sessions offer only PSK suites).

Failures: `neon_tls_get_error()` gives the mbedTLS error code, the X.509 verify
flags (`MBEDTLS_X509_BADCERT_*`) and the socket errno.

## mbedTLS configuration

- TLS 1.2 only, client and server (an application may drop the server side with
  `#undef MBEDTLS_SSL_SRV_C` in `neon_tls_mbedtls_config_app.h`, as `examples/NET_TLS` does for its
  remote mode). Key exchanges ECDHE-ECDSA, ECDHE-RSA, PSK;
  AES-128/256-GCM and ChaCha20-Poly1305; SHA-224/256/384/512 (and SHA-1, only so that X.509 parses
  roots self-signed with sha1WithRSA such as DigiCert Global Root CA; the default verification
  profile rejects SHA-1 in a chain); curves P-256,
  P-384, X25519; RSA PKCS#1 v1.5/PSS verification and signing; X.509 parse/verify;
  SNI, ALPN, max fragment length, encrypt-then-MAC, extended master secret.
- Records: 16 KiB in (servers may send full records), 4 KiB out.
- No PSA crypto, no file system, no `net_sockets.c` (the BIO is in `neon_tls.c`).
- **No time source**: `MBEDTLS_HAVE_TIME(_DATE)` off, so certificate validity
  dates are not checked. Add it with SNTP/RTC before production.
- **Entropy**: `MBEDTLS_ENTROPY_HARDWARE_ALT` → `neon_tls_port_entropy()` (weak).
  `CONFIG_NEON_MDF_TLS_DEV_ENTROPY` supplies timer jitter: **predictable**, and on
  the VP fully deterministic; a warning is printed once. A board with a TRNG
  overrides `neon_tls_port_entropy()`.
- Hardware crypto: none yet (FX1 crypto documents pending). It would plug in
  through `MBEDTLS_*_ALT` options in the configuration and a TRNG entropy hook.
- The FX1 image links no C library: heap → `pvPortCalloc`/`vPortFree`,
  `snprintf`/`vsnprintf`/`printf` → the `neon_net` port formatter,
  `strchr`/`strstr` in `neon_tls_port.c`.

## Threading

One task uses a handle at a time; handles are independent (each owns its
entropy pool and CTR-DRBG; `MBEDTLS_THREADING_C` is off). Socket waits are
bounded by `timeout_ms`; a write timeout or fatal error leaves the session
`CLOSED` (call `close` before reuse).

## Testing

`examples/TLS_Loopback` runs a TLS server and client on the VP's own address
over the MAC/DMA/PHY line loopback: PSK session, certificate session
(RSA root → ECDSA P-256 server, ECDHE-ECDSA), host name mismatch and untrusted
root rejections, heap accounting.

## lwIP altcp TLS (raw API; bare metal and FreeRTOS)

The component always builds **lwIP's altcp TLS layer** (`lwip/altcp_tls.h`: `altcp_tls_create_config_client`,
`altcp_tls_new`, `altcp_tls_context`, server configs), used by raw-API code such as the lwIP MQTT
client (`CONFIG_NEON_MDF_NET_MQTT`) and HTTP client (`CONFIG_NEON_MDF_NET_HTTPC`). Bare metal has no
sockets, so `neon_tls.h` is built only with FreeRTOS. With FreeRTOS the altcp TLS code runs in the
tcpip thread (callbacks) or under `LOCK_TCPIP_CORE()` (application calls); the handshake runs in the
tcpip thread, so give it a deep stack (`CONFIG_NEON_MDF_NET_TCPIP_STACK_BYTES`, 16 KiB in
`examples/NET_TLS`).

```cmake
neon_mdf_add_net()      # bare metal or after neon_mdf_add_freertos()
neon_mdf_add_tls()      # mbedTLS + altcp TLS; lwipopts.h turns LWIP_ALTCP_TLS on
target_link_libraries(app PRIVATE neon_mdf::net neon_mdf::tls)
```

- `port/altcp_tls_mbedtls3.c` is lwIP 2.2.1 `src/apps/altcp_tls/altcp_tls_mbedtls.c` (BSD-3-Clause,
  written for mbedTLS 2.x; lwIP master has no 3.x version either) adapted to mbedTLS 3.6; every
  change carries a `Neon:` comment: removed 2.x headers, `MBEDTLS_ALLOW_PRIVATE_ACCESS` for
  `out_left`, `mbedtls_ssl_flush_output` declared, `mbedtls_pk_parse_key` with an RNG,
  `MBEDTLS_SSL_IN_CONTENT_LEN`, `mbedtls_ssl_get_max_out_record_payload`, session restore without
  the 2.x `start` field, and servers never request a client certificate.
- Clients verify the server: lwipopts.h sets `ALTCP_MBEDTLS_AUTHMODE` to
  `MBEDTLS_SSL_VERIFY_REQUIRED` (lwIP's default is OPTIONAL). The application must also set the
  server name, `mbedtls_ssl_set_hostname(altcp_tls_context(pcb), name)`, before the handshake
  (mbedTLS >= 3.6.3 fails a CA-verified handshake without it); see `examples/NET_TLS`.
- Heap: mbedTLS allocates from the lwIP heap in bare metal (`MEM_SIZE` =
  `CONFIG_NEON_MDF_NET_MEM_SIZE`), from the FreeRTOS heap otherwise; about 48 KiB per session at the
  ECDHE peak.
- Validation: `examples/NET_TLS` (HTTPS GET + MQTTS): on the FPGA board against assets.emqx.com and
  broker.emqx.io:8883, FreeRTOS, 14/14 (2026-12-09); on the VP against built-in servers, 13/13.

## Third party and support window

`third_party/mbedtls` is Mbed TLS 3.6.8 from the release archive
`mbedtls-3.6.8.tar.bz2` (SHA-256 `bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b`,
https://github.com/Mbed-TLS/mbedtls/releases/tag/mbedtls-3.6.8): `include/`,
`library/` (without its CMakeLists.txt/Makefile), `LICENSE` (Apache-2.0 OR
GPL-2.0-or-later), `README.md`, `ChangeLog`; no file modified. The 3.6 LTS branch
is supported until **March 2027** (`BRANCHES.md` upstream); the 4.x LTS removes
the legacy crypto and `*_ALT` APIs, so plan the migration before release.
