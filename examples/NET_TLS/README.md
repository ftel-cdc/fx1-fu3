# NET_TLS

Phase 1C TLS example: HTTPS GET and MQTT over TLS (MQTTS, one-way TLS as with EMQX) on bare-metal
lwIP (`CONFIG_NEON_MDF_NET_NO_SYS`), polled, no FreeRTOS:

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
| `NET_TLS_REMOTE=y` | defaults: MQTT `broker.emqx.io:8883` (EMQX public broker), HTTPS `https://assets.emqx.com/data/broker.emqx.io-ca.crt`, CA `certs/broker.emqx.io-ca.crt` (DigiCert Global Root CA, as published by EMQX), topic `fx1/net_tls/<client id>`; all in Kconfig | a board with Internet access and enough executable memory (`sdkconfig.FX1_FPGA_SYSRAM`) |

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
configuration covers it: ECDHE-RSA, AES-GCM, RSA-2048 PKCS#1 v1.5, wildcard SAN. The board needs a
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

Target `FX1_FPGA_SYSRAM` (`neon-mdf/guide/FX1_FPGA.md`): the image (192 844 bytes, remote mode,
`-Os`, RV32IMC; mbedTLS ~97 KiB, lwIP ~42 KiB) is linked at the shared SYSRAM `0xC0000000` and loaded
by the stage-2 loader `fx1_fpga_loader` through the UART monitor. Its configuration is
`sdkconfig.FX1_FPGA_SYSRAM` (remote mode with the defaults above; static `172.27.54.12/26`, gateway
`172.27.54.10`, DNS `8.8.8.8`, as `NET_MQTT`); `sdkconfig` stays the VP self test.

```sh
cmake --preset FX1_FPGA_SYSRAM
cmake --build --preset FX1_FPGA_SYSRAM --target run-fpga     # loader + image (about 18 s at 115200) + run
```

Status 2026-12-02, PDI `eth_0122_0212` (fx1_v2_fpga `a721f4b`, SYSRAM 4 MiB, DDR4 256 MiB): the image
loads and its CRC32 matches, then the loader's execute check traps with `mcause 1` and it returns to
the monitor (`FX1 APP EXIT 00053333`): the CVA6 of that image executes from its ISRAM only. TLS runs
on the board once the FPGA image lets the CPU execute from SYSRAM (CVA6 execute regions), with no
change here. Crypto measured on that CPU (code in ISRAM): RSA-2048 public 625 ms, ECDH P-256
400 + 1137 ms; an ECDHE-RSA handshake with EMQX needs about 4 s of computation from ISRAM, about
twice from SYSRAM, under EMQX's default 15 s handshake timeout.

The 48 KiB target `FX1_FPGA` cannot hold it: `cmake --preset FX1_FPGA` warns and the link stops at
the size ASSERT. MQTT without TLS on that target: `examples/NET_MQTT`.

## Limits (bring-up)

- Entropy: development timer jitter (`CONFIG_NEON_MDF_TLS_DEV_ENTROPY`), predictable — no TRNG
  documented for FX1 yet.
- No time source: certificate validity dates are not checked (`MBEDTLS_HAVE_TIME_DATE` off).
- lwIP heap (`CONFIG_NEON_MDF_NET_MEM_SIZE` 256 KiB here) also holds mbedTLS: about 48 KiB per
  session at the ECDHE peak; the self test runs a client and a server session at once.
