# NET_TLS

Phase 1C TLS example: HTTPS GET and MQTT over TLS (MQTTS, one-way TLS as with EMQX) on lwIP:

- FreeRTOS (FPGA, `sdkconfig.FX1_FPGA`): neon_net's tcpip thread owns the Ethernet driver (MAC
  interrupt on the FU3 PLIC) and runs the TLS handshakes; the example's task calls the lwIP raw API
  under `LOCK_TCPIP_CORE()` and sleeps while it waits. Bare metal (`CONFIG_NEON_MDF_NET_NO_SYS`, the
  VP self test `sdkconfig`): one polled main loop.

- TLS: lwIP's altcp TLS layer ported to mbedTLS 3.6.8 LTS (`neon-mdf/components/neon_tls`,
  `port/altcp_tls_mbedtls3.c`), TLS 1.2, software crypto.
- Clients: lwIP HTTP client (`apps/http/http_client.c`) and MQTT 3.1.1 client (`apps/mqtt/mqtt.c`).
- One-way TLS: the client verifies the server chain against the configured CA
  (`MBEDTLS_SSL_VERIFY_REQUIRED`) and the server name (`mbedtls_ssl_set_hostname`, set through
  `altcp_tls_context()`; mbedTLS 3.6 refuses a CA-verified handshake without a name). No client
  certificate.

| Step | Check |
|---|---|
| HTTPS GET `https://<host><path>` | handshake, chain + name verified, status 200, body |
| MQTTS CONNECT | handshake, CONNACK accepted |
| SUBSCRIBE `fx1/net_tls` QoS 1 | SUBACK |
| PUBLISH x3 QoS 1 | PUBACK, the own message delivered back by the broker |
| DISCONNECT, stop, deinit | — |

## Modes

| Kconfig | Servers | Where |
|---|---|---|
| default (self test) | built into the example on its own address: a minimal HTTPS server (:443) and a minimal MQTT 3.1.1 broker (:8883, CONNECT/SUBSCRIBE/PUBLISH/PINGREQ/DISCONNECT, one client) with the TEST ONLY PKI of `Src/test_pki.c` (root RSA-2048 → server ECDSA P-256 `fx1-tls.test`) | VP `--eth-peer loopback`: every byte through MAC, DMA, PHY and back |
| `NET_TLS_REMOTE=y` | defaults: MQTT `broker.emqx.io:8883` (EMQX public broker), HTTPS `https://assets.emqx.com/data/broker.emqx.io-ca.crt`, CA `certs/broker.emqx.io-ca.crt` (DigiCert Global Root CA, as published by EMQX), topic `fx1/net_tls/<client id>`; all in Kconfig | the FPGA board with Internet access (`sdkconfig.FX1_FPGA`, same in `sdkconfig.FX1_FPGA_SYSRAM`) |

```sh
cmake --preset FX1 -DNEON_FX1_VP_EXECUTABLE=/path/to/fx1_soc
cmake --build --preset FX1 --target run-vp       # build/FX1/vp/{platform.log,result.json}
```

### EMQX public broker

Checked 2026-11-30 from the dev PC through the company HTTPS proxy (port 443 only; 1883/8883 are
blocked there): `broker.emqx.io` presents `*.emqx.io` (RSA-2048) ← RapidSSL TLS RSA CA G1 ←
DigiCert Global Root G2 cross-signed by DigiCert Global Root CA, which is
`certs/broker.emqx.io-ca.crt` (SHA-256 fingerprint `43:48:A0:E9:...:C7:01:61`, valid until
2031-11-10); `assets.emqx.com` chains to the same root through GeoTrust TLS RSA CA G1. The
configuration covers it: ECDHE-RSA, AES-GCM, RSA-2048 PKCS#1 v1.5, wildcard SAN. That root is
self-signed with sha1WithRSAEncryption: mbedTLS parses it only with `MBEDTLS_SHA1_C` (on in Neon TLS;
the root's own signature is never checked and the default profile still rejects SHA-1 in a chain).
The HTTPS request goes by name (`httpc_get_file_dns`): the CDN of `assets.emqx.com` answers 403 when
the `Host` header is an address. The board needs a
direct route to TCP 8883 and a DNS server (`NET_TLS_DNS_SERVER` with a static address); set the
address settings for its LAN.

### Lab EMQX

`tools/make_broker_cert.sh <dir> <broker-name> [broker-ip]` makes a local test CA and an ECDSA
P-256 broker certificate (SAN DNS + IP). Configure the EMQX `ssl:default` listener (8883) with
`cacertfile/certfile/keyfile` from `<dir>` and `verify = verify_none` (one-way TLS); copy
`<dir>/ca.pem` into `certs/`, set `NET_TLS_REMOTE=y`, `NET_TLS_CA_FILE`, `NET_TLS_MQTT_HOST`
(name with a DNS record, or the IPv4 in the SAN) and the network settings. For a public broker
put its root CA in `certs/`.

## Result on the VP (2026-11-30)

VP_FX1_V3.0 `8aafae0`, self test: 13/13 PASS. HTTPS GET 6.9 s and MQTTS CONNECT 6.8 s of simulated
time, each an ECDHE-ECDSA handshake with both ends on hart 0 (RSA-2048 signature of the CA,
ECDSA P-256 server key, ECDHE P-256); PUBLISH round trip 5–6 ms. VP times are not a prediction for
the FPGA or silicon (VP: instructions fetched from DDR, no cache, about 1 MIPS of host).

## FPGA

Target `FX1_FPGA` (`neon-mdf/guide/FX1_FPGA.md`), FreeRTOS, `sdkconfig.FX1_FPGA` (remote mode with the
defaults above; static `172.27.54.12/26`, gateway `172.27.54.10`, DNS `8.8.8.8`; tcpip thread stack
16 KiB for the handshakes; mbedTLS on the FreeRTOS heap, `Inc/FreeRTOSConfig.h` 512 KiB). The image
(194 KiB, `-Os -msave-restore`, RV32IMC, no TLS server side: `Inc/neon_tls_mbedtls_config_app.h`)
fits the monitor's 200 KiB executable window; the mbedTLS public-key arithmetic and SHA-256 run from
the ISRAM (`.fast`, 28 KiB).

```sh
cmake --preset FX1_FPGA
cmake --build --preset FX1_FPGA --target run-fpga     # XMODEM about 24 s at 115200, then the run
```

Result 2026-12-09, PDI `eth_irq_timer_0912` (fx1_v2_fpga `ea67093`), lab switch with Internet through
`172.27.54.10`: **14/14 PASS**. HTTPS GET `https://assets.emqx.com/data/broker.emqx.io-ca.crt`: chain
and name verified, status 200, 1338 bytes, 3.98 s. MQTTS `broker.emqx.io:8883` (34.243.217.54):
CONNECT accepted in 4.79 s, SUBSCRIBE QoS 1, three PUBLISH QoS 1 acknowledged and delivered back
(0.21–0.42 s), DISCONNECT, clean stop, verdict `0x00005555`.

On the way: with the crypto running from the SYSRAM window (7.4 cycles per instruction against 3.2
in the ISRAM) the handshake took about 6.9 s and the broker closed the TCP connection before it
ended (lwIP `ERR_ABRT` in the MQTT client); the `.fast` ISRAM section brought it to 4.8 s.

`FX1_FPGA_SYSRAM` (image beyond the window, `.text` in it, through the stage-2 loader) builds the
same application; `-DCMAKE_C_FLAGS=-DNET_TLS_DIAG` adds the altcp TLS and MQTT traces of lwIP (too
big for `FX1_FPGA`).

### FPGA camera image Profile 1: hardware crypto (`FX1_FPGA_CAM`)

PDI `profile1_crypto_1512` (fx1_v2_fpga `d5a3461`) has the MAC and four crypto engines. `sdkconfig.FX1_FPGA_CAM`
= `sdkconfig.FX1_FPGA` plus `CONFIG_NEON_MDF_TLS_HW_CRYPTO` (all four hooks, `components/neon_tls/README.md`
"Hardware crypto") and DHCP off (static address; the 4.8 KiB give room for the drivers: image 202 312 of
204 800 bytes). Ciphersuites per session (`NET_TLS_HTTPS_SUITES_*`, `NET_TLS_MQTT_SUITES_*`): the HTTPS
session offers only ECDHE ChaCha20-Poly1305-SHA256 (assets.emqx.com accepts it) and the MQTTS session only
ECDHE AES-128-GCM-SHA256, so both engines carry records; the default list would let EMQX pick AES-256-GCM,
which the AES-128-only engine cannot run.

After each session the example prints the negotiated suite and the counters of `neon_tls_hw_get_stats()`
(`gcm_enc_hw`, `gcm_dec_hw`, `gcm_sw`, `chacha_blocks_hw/sw`, `sha256_hw/sw`, `ecdsa_verify_hw/sw`,
`hw_errors`, `hw_ms`) and checks: the suite is one the engines run, AES-128-GCM records were encrypted and
decrypted on the engine with no software GCM (MQTTS), every ChaCha20 block came from the engine (HTTPS), no
engine error. ECDSA verification stays in software on this IP (it re-hashes its input,
`examples/FX1_CRYPTO_TEST/README.md`); the servers' chains are RSA anyway.

```sh
cmake --preset FX1_FPGA_CAM
cmake --build build/FX1_FPGA_CAM --target run-fpga   # direct load (no stage-2 loader); board shared
```

Result 2026-12-16, PDI `profile1_crypto_1512`, lab switch with Internet through `172.27.54.10`, image 202 456 B
(XMODEM 24.3 s): **20/20 PASS**, verdict `0x00005555`.

| Session | Suite | Time | Engine counters |
|---|---|---|---|
| HTTPS GET assets.emqx.com (200, 1338 B, chain and name verified) | ECDHE-RSA-CHACHA20-POLY1305-SHA256 | 3.93 s | 45 ChaCha20 blocks on the engine, 0 in software; 4 SHA-256 one-shot on the engine |
| MQTTS broker.emqx.io:8883 (CONNECT, SUBSCRIBE QoS 1, 3 PUBLISH QoS 1 echoed in 0.21-0.46 s, DISCONNECT) | ECDHE-RSA-AES-128-GCM-SHA256 | CONNECT 4.80 s | 9 GCM encryptions + 9 decryptions (436 B) on the engine, 0 software GCM; 4 SHA-256 one-shot on the engine |

No engine error; engine time 8-9 ms per session. The handshake times equal the software-only run of 2026-12-09
(3.98 s, 4.79 s): they are spent in RSA verification and ECDHE, which run in software (no engine for them;
the ECDSA engine re-hashes its input and the servers' chains are RSA). The SHA-256 hook covers the one-shot
`mbedtls_sha256()` only; the streaming transcript hash of the handshake stays in software and is not counted.

## Limits (bring-up)

- Entropy: development timer jitter (`CONFIG_NEON_MDF_TLS_DEV_ENTROPY`), predictable — no TRNG
  documented for FX1 yet.
- No time source: certificate validity dates are not checked (`MBEDTLS_HAVE_TIME_DATE` off).
- Heap: about 48 KiB per session at the ECDHE peak. FreeRTOS: the FreeRTOS heap; bare metal: the
  lwIP heap (`CONFIG_NEON_MDF_NET_MEM_SIZE`, 256 KiB in the self test, which runs a client and a
  server session at once).
