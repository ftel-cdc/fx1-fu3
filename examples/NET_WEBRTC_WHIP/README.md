# NET_WEBRTC_WHIP

Publishes an H.264 test pattern from the FX1 FPGA camera image Profile 1 to a MediaMTX server over WebRTC (WHIP).

- Video: the CPU draws colour bars, a moving white box and a 32-bit frame counter into one I420 frame in the DDR4
  (`FX1_FPGA_FRAME_BUF_BASE`); the SISLAB H.264 encoder (neon_video, 640x480 by default, I P I P: WebRTC receivers
  do not expect B pictures) codes it; `h264enc_split` repairs the NAL boundaries (WA1) and SPS/PPS go before every
  IDR picture.
- Transport: `neon_webrtc` (libpeer + patches): WHIP POST, ICE host candidates (controlling), DTLS 1.2 server with
  an ECDSA P-256 self-signed certificate, DTLS-SRTP `AEAD_AES_128_GCM`, SRTP on the FX1 AES-GCM engine.
- Every 5 s: frames, KiB sent, SRTP packets, SRTCP received/failed, PLI count, IDR count, AES-GCM engine
  encryptions/decryptions and software GCM calls. At the end (`CONFIG_NET_WEBRTC_SECONDS`, or a key on the console)
  the WHIP resource is deleted; PASS needs frames sent, AES-GCM engine encryptions and no engine error.

## Server (MediaMTX)

Default `CONFIG_NET_WEBRTC_WHIP_URL` = `http://192.168.54.1:8889/fx1/whip`: the dev PC on a direct link to the
board's FMC+ Ethernet port 1 (USB Ethernet adapter `enp128s20f0u2`, static `192.168.54.1/24`, firewalld zone `trusted`
for that interface only); the board is `192.168.54.12/24`, gateway `192.168.54.1`. MediaMTX v1.22.1 defaults fit
(WebRTC HTTP on 8889, ICE on UDP 8189); restrict the advertised candidates to the link
(`webrtcIPsFromInterfacesList: [enp128s20f0u2]`) and allow the board's software ECC more time
(`webrtcHandshakeTimeout: 30s`). Watch the stream at `http://192.168.54.1:8889/fx1`; the API
(`/v3/webrtcsessions/list`) shows the session counters.

## Build and run

```sh
. scripts/env/env.sh
git -C neon_mdf submodule update --init neon-mdf/components/neon_webrtc/third_party/libpeer
cd neon_mdf/examples/NET_WEBRTC_WHIP
cmake --preset FX1_FPGA_CAM_SYSRAM
cmake --build build/FX1_FPGA_CAM_SYSRAM
cmake --build build/FX1_FPGA_CAM_SYSRAM --target run-fpga   # board shared: ask before loading
```

Target `FX1_FPGA_CAM_SYSRAM`: the image (about 250 KiB) exceeds the monitor's 200 KiB executable window, so .text
(176 KiB) stays in the window and .rodata/.data/.fast load image go above it, through the stage-2 loader
(`run-fpga` passes `--loader`). Ethernet DMA memory stays in the DDR4 as for `FX1_FPGA_CAM`.

Kconfig (menu "NET_WEBRTC_WHIP example"): URL, bearer token, static address, width/height, fps, QP, GOP (1 or 2),
seconds, connection timeout. `CONFIG_NEON_MDF_WEBRTC_LOG_LEVEL` sets libpeer's log level.

## Status

2026-12-18, board (PDI `profile1_1812`, signature engine takes the digest; same link and MediaMTX): **PASS**. ECDSA of the
DTLS handshake on the engine: 2 signatures (own self-signed certificate, ServerKeyExchange) and 1 verification (pion's
CertificateVerify, ecdsa+SHA-384 as the first scheme of mbedTLS's CertificateRequest: the hook gives the engine the
leftmost 256 bits), 0 in software; ICE + DTLS-SRTP connected **3.47 s** after the start (4.74 s while that verification
still ran in software, 5.3 s on PDI 1512 with all ECC in software). 60 s: 910 frames, 0 dropped, 2275 SRTP packets
encrypted by the AES-GCM engine, 90 SRTCP decrypted, `gcm_sw=0`, `hw_err=0`; MediaMTX "stream is available and online,
1 track (H264)". The summary now prints the ECDSA engine/software counters.

2026-12-16, board (PDI `profile1_crypto_1512`, direct link to MediaMTX v1.22.1 on the dev PC): **PASS**.
Image 281472 B (loader 25 s at 11 KiB/s). WHIP offer/answer 1.4 s, ICE + DTLS-SRTP connected 5.3 s after the start
(ECC in software). 60 s run: 909 frames (15.2 fps), 0 dropped, 1203 KiB (~164 kbit/s), 2274 SRTP packets all
encrypted by the AES-GCM engine (`gcm_hw_enc=2274`), 88 SRTCP packets from pion decrypted by the engine with 0
authentication failures, 29 PLI, 455 IDR pictures (GOP 2), `gcm_sw=0`, `hw_err=0`, `FX1 APP EXIT 00005555`.
MediaMTX: "stream is available and online, 1 track (H264)", API at 10 s: 435 RTP packets received, 0 lost.
The picture itself was not decoded on the dev PC (no ffmpeg or browser there); open `http://192.168.54.1:8889/fx1`
during a run to watch it.

Four faults the host run could not show were found on the board and fixed:

1. `neon_eth` cold start after an image that exited without stopping the MAC (an error exit here) found the DMA
   still running and failed (`eth_init` `ETH_E_STATE`, "network did not come up"). `fx1_eth_start` now halts that DMA
   like a stop, then holds `ETH_CTRL` in reset before the cold init (counter `take_overs`).
2. The neon_net formatter ignored integer precision: libpeer's `snprintf(buf, 4, "%.2X:", b)` wrote `D` for 0x0D and
   cut the SDP `a=fingerprint` short; pion rejected the DTLS certificate (fatal alert). Fixed to C99 (checked
   against glibc on 784 cases).
3. The board mbedTLS configuration lacked `MBEDTLS_SSL_KEEP_PEER_CERTIFICATE`: the handshake finished but
   `mbedtls_ssl_get_peer_cert()` returned NULL ("no remote fingerprint"). Defined with `CONFIG_NEON_MDF_TLS_DTLS_SRTP`.
4. This example paced frames with `vTaskDelayUntil(&next, 0)`, a FreeRTOS assert.

The host test links glibc and the stock mbedTLS configuration, which is why 2 and 3 only showed on the board.
Host interop against MediaMTX v1.22.1 (pion): `components/neon_webrtc/tests/host/run_host_test.sh` builds the same
libpeer + patches + neon_tls_srtp + mbedTLS for Linux and publishes over WHIP: POST 201, ICE connected, DTLS (server,
HelloVerify) done, `AEAD_AES_128_GCM` negotiated, 80 SRTP packets sent, 10 SRTCP packets from pion authenticated, 3
PLI, DELETE 200; MediaMTX: "stream is available and online, 1 track (H264)" (it decrypted our SRTP). That run found
and fixed (patch 0007) libpeer's unseeded CTR_DRBG use in the DTLS server cookie setup. `neon_tls_srtp` also matches
libsrtp byte for byte (`components/neon_tls/tests/host/srtp`).
