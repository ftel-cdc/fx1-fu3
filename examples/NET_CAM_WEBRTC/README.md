# NET_CAM_WEBRTC

Live camera of the FX1 FPGA camera image **Profile 1** to a **MediaMTX** server over **WebRTC (WHIP)**, FreeRTOS,
every block of the pipeline in hardware where the image has one:

```text
IMX274 -> FOX D-PHY/CSI-2 (200 MHz) -> FOX ISP v1.08 CH0 (100 MHz; IQ profile + AEC/AWB, I420 cropped to 1920x1072)
   -> DDR4 frame buffer -> SISLAB H.264 (200 MHz, completion interrupt, I P I P) -> h264enc_split (WA1, in place)
   -> cam_whip: NAL units in SYSRAM -> neon_webrtc / libpeer: RTP RFC 6184 (FU-A, per NAL unit, no start-code scan)
   -> SRTP AEAD_AES_128_GCM on the AES-GCM engine (100 MHz) -> prebuilt Ethernet/IPv4/UDP header -> FTEL MAC (100 MHz)
      (lwIP keeps the socket for receiving, ARP, WHIP over TCP and the fallback)
   -> MediaMTX (WHIP, ICE + DTLS 1.2) -> browser (http://<mediamtx>:8889/<path>)
```

It joins the camera half of `NET_CAM_H264` (camera owner `cam_isp.c`/`cam_mipi.c` of `NET_CAM_STREAM`, encoder on
its interrupt, two NAL areas) with the WebRTC half of `NET_WEBRTC_WHIP` (`neon_webrtc`: libpeer + patches, DTLS-SRTP
on `neon_tls`, SRTP on the AES-GCM engine). PDI: `/home/shared/fx1_fpga/runs/profile1_crypto_1512/m_fpt_fx1_camera_board_top.pdi`.

## How it runs

Start-up: camera owner (sensor reset and tables, CSI-2 receiver, ISP takeover, IQ profile, 3A), static IPv4,
encoder task (clears its reference area, about 1.6 s, while the next steps run), WHIP POST of the SDP offer,
ICE + DTLS-SRTP (the board is the DTLS server, ECDSA P-256 certificate made per session); then frames.

| Task | Priority | Work |
|---|---|---|
| `cam_enc` | 5 | NAL area, newest ISP frame, capture timestamp, encode (sleeps on the encoder interrupt, PLIC source 5), frame back to the ISP, split, job to `cam_whip` |
| `cam_isp` | 4 | ISP owner poll on the ISP interrupt (as in `NET_CAM_STREAM`) |
| `tcpip` | 3 | lwIP and the Ethernet driver, woken by the MAC interrupt |
| `webrtc` | 3 | libpeer loop: ICE checks and consent, DTLS handshake, incoming SRTCP (PLI) |
| `cam_whip` | 2 | NAL units into SYSRAM (NAL area back to `cam_enc` at once), `neon_webrtc_send_video_nalus()`: RTP packets, one AES-GCM engine call each, UDP straight to the MAC driver |
| `cam_3a` | 2 | 3A worker (AEC/AWB, about 100 ms per run, about once per second) |
| `main` | 2 | start-up, console ring, one status line per second, stop |

- Video: 1920x1072, I P I P (every I is an IDR with SPS/PPS; WebRTC receivers expect no B pictures, so a PLI needs
  no action), QP `CONFIG_CAM_WEBRTC_QP` (32), at most `CONFIG_CAM_WEBRTC_FPS` (15; the encoder alone reaches about 10).
- RTP timestamps: the capture time of each frame (90 kHz from `mcycle`), passed with `neon_webrtc_send_video_nalus()`
  (libpeer patch 0008); the fixed `90000 / fps` step of `NET_WEBRTC_WHIP` would drift from real time at a camera rate.
- Send path: the NAL units go to libpeer one by one (patch 0009: no byte-by-byte start-code scan); with
  `CONFIG_CAM_WEBRTC_RAW_UDP` (default y) neon_webrtc gives every datagram to the peer (SRTP, STUN, DTLS) a prebuilt
  Ethernet/IPv4/UDP header (UDP checksum 0) and queues it with `neon_eth_transmit_segments()` under the lwIP core lock;
  lwIP sends what this path cannot (next-hop MAC unknown, TX ring full: counter `udp_lwip`).
- SRTP by DMA (PDI `profile1_crypto_1712` on, `CONFIG_NEON_MDF_TLS_HW_GCM_DMA`): libpeer builds each video RTP packet
  in a buffer of the AES DMA window (`.aes_dma`, DDR4 `0xA1000000`; libpeer patch 0010), so the AES-GCM engine's DMA
  encrypts it in place; payloads under 64 bytes go through the CPU data window (STAT `gcm_dma_inplace`,
  `gcm_dma_staged`, `gcm_dma_cpu`).
- Back-pressure: two NAL areas. `cam_enc` waits for a free one; `cam_whip` frees an area as soon as the access unit is
  copied, so the encoder codes the next frame while the previous one is being encrypted and sent. When the sender is
  slower than the encoder, frames are skipped at the ISP (newest frame wins), never queued.
- The largest NAL unit (the slice) is copied from the uncached DDR4 with aligned 32-bit loads and stores: the units
  start at a 0..3 byte pad chosen so that the slice's destination has its source's alignment.

## Memory, target `FX1_FPGA_CAM_DDR` (default, PDI `profile1_crypto_1712` on)

The image (322 KiB) lies in the executable DDR4 at `0xB0000000` (`Source/gcc/fx1_fpga_ddr.ld.S`):

| Region | Used | Content |
|---|---|---|
| DDR4 `0xB0000000` (image) | 321832 B | load image; in place: entry, cold code (~77 KB: mbedTLS handshake and X.509, lwIP TCP, STUN/SDP/ICE, ISP tuning-package decoder, `main`) |
| EXEC window `0xC0000000` (200 KiB) | 134924 B | warm `.text`, copied at start-up |
| ISRAM `.fast` (48 KiB) | 46800 B | as below |
| SYSRAM | 1.6 MiB | `.rodata`/`.data` (copied), `.bss` |
| DDR4 `0xA1000000` `.aes_dma` | 19904 B | video RTP packet (1428 B), GCM staging buffer (18432 B) |

The trims below stay (the image loads faster), but nothing is near a limit any more. PDI `profile1_crypto_1512` has
neither DDR execution nor the AES DMA: use `FX1_FPGA_CAM_SYSRAM` with `CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA` off there.

## Memory, target `FX1_FPGA_CAM_SYSRAM`

The image (about 312 KiB) is larger than the monitor's 200 KiB window and holds more code than the two executable
memories take together with the stock configuration, so the build trims what WebRTC does not use:

| Region | Used | Content |
|---|---|---|
| EXEC window `0xC0000000` (200 KiB) | 203020 B | `.text` |
| ISRAM `.fast` (48 KiB) | 46800 B | camera owner, ISP backend/statistics, `libisp_3a`, Ethernet TX path, mbedTLS `bignum_core` + SHA-256, `memcpy` |
| SYSRAM image above the window | 116784 B | `.rodata` (tuning binaries 29 KiB), `.data`, `.fast` load image |
| SYSRAM `.bss` | 1.6 MiB | FreeRTOS heap 512 KiB, access unit 512 KiB, lwIP heap 64 KiB, ISP workspace |

- `NEON_MDF_FX1_LINKER_DEFINES=FX1_FPGA_FAST_TLS_PK_IN_WINDOW` (CMakeLists.txt): the mbedTLS public-key code that only
  the DTLS handshake runs (bignum, ECP) stays in the window (`Source/gcc/fx1_fpga_fast.ld.inc`); the ISRAM goes to the
  code that runs every frame.
- `Inc/neon_tls_mbedtls_config_app.h`: no TLS client, RSA, PSK, ChaCha20-Poly1305, SHA-384/512, P-384, X25519, SNI,
  ALPN, deterministic ECDSA, AES decryption; SHA-256 as a loop. What stays: DTLS 1.2 server,
  ECDHE-ECDSA-AES128-GCM-SHA256 on P-256, X.509 write/parse, SHA-1 (STUN), DTLS-SRTP.
- `sdkconfig`: libpeer loop every 10 ms (`CONFIG_NEON_MDF_WEBRTC_LOOP_MS`), no DNS (the WHIP URL is an IPv4 address; `neon_webrtc` and the libpeer port handle `LWIP_DNS` 0), no
  SHA-256 / ECDSA engine hooks (the ECDSA engine re-hashes its input, `docs/md/crypto/fx1_crypto_drivers.md`).
  `Inc/lwipopts_app.h`: no IP fragmentation/reassembly.

## Server (MediaMTX)

As for `NET_WEBRTC_WHIP`: the dev PC on a direct link to the board's FMC+ Ethernet port 1 (USB Ethernet
`enp128s20f0u2`, `192.168.54.1/24`, firewalld zone `trusted` for that interface), board `192.168.54.12/24`.
MediaMTX v1.22.1 defaults fit (WebRTC HTTP 8889, ICE UDP 8189); set `webrtcIPsFromInterfacesList: [enp128s20f0u2]`
and `webrtcHandshakeTimeout: 30s` (ECC in software, from the window). Default WHIP URL:
`http://192.168.54.1:8889/fx1cam/whip`; watch `http://192.168.54.1:8889/fx1cam` in a browser.

## Build and run

```sh
. scripts/env/env.sh
git -C neon_mdf submodule update --init neon-mdf/components/neon_webrtc/third_party/libpeer
cd neon_mdf/examples/NET_CAM_WEBRTC
cmake --preset FX1_FPGA_CAM_DDR                            # PDI profile1_crypto_1712 on; FX1_FPGA_CAM_SYSRAM otherwise
cmake --build build/FX1_FPGA_CAM_DDR
cmake --build build/FX1_FPGA_CAM_DDR --target run-fpga      # board shared: ask before loading
```

`run-fpga` loads through the camera monitor and the stage-2 loader (about 30 s at 11 KiB/s), then sends the stop key
after `CAM_WEBRTC_RUN_S` (120 s; `cmake -DCAM_WEBRTC_RUN_S=...`): the stream stops, the WHIP session is deleted and the
verdict goes back to the monitor.

Kconfig (menu "NET_CAM_WEBRTC example"): WHIP URL and bearer token, static address, fps ceiling, QP, GOP (1 or 2),
seconds (0: until a key), connection timeout, `CAM_WEBRTC_RAW_UDP` (fast UDP path, default y), the benchmark mode
`CAM_WEBRTC_SYNTHETIC` (+ `CAM_WEBRTC_SYNTHETIC_SHIFT`), and the camera owner's options (`CAM_STREAM_ISP_IRQ`,
`CAM_STREAM_3A_TOLERATE_SHORT_LINES`).

### Benchmark without the camera

`CONFIG_CAM_WEBRTC_SYNTHETIC=y` (edit `sdkconfig` or menuconfig, then configure again): the camera owner is not
started; the CPU writes one 1920x1072 frame (luma `32 + ((x >> s) ^ (y >> s)) & 0x7F`, chroma gradients, about 4 s)
into the first frame buffer and the encoder codes it as I pictures only, so the send path carries a steady load
whatever the scene (shift 2: 31.8 KB per picture, 27 RTP packets). Measures the send path only (no ISP or 3A on the
CPU); the image is smaller (EXEC 164 KB) but the send path code sits where it does in the camera build.

## Console

One status line per second:

```text
[NET_CAM_WEBRTC] STAT t_s=.. captured=.. encoded=.. sent=.. fps_x10=.. enc_ms=.. enc_hw_ms=.. enc_memwait_pct=..
  enc_irqs=.. split_ms=.. nal_wait_ms=.. frame_wait_ms=.. copy_ms=.. send_ms=.. frame_ms=.. kbps=.. au_max=..
  srtp=.. srtp_per_s=.. pkt_us=.. gcm_us_pkt=.. udp_us_pkt=.. srtcp_in=.. srtcp_auth_fail=.. pli=.. idr=.. gcm_hw_enc=.. gcm_hw_dec=.. gcm_sw=.. hw_err=..
  cpu_isp=.. cpu_enc=.. cpu_3a=.. cpu_tcpip=.. cpu_webrtc=.. cpu_whip=.. cpu_main=.. cpu_idle=.. (permille)
  isp_*, eth_irqs, mac_tx, tx_err, mac_rx, send_err, submit_err, au_too_large, webrtc_drop, no_frame, csi_*, aec, awb,
  luma, cct, exp_lines, gain_q8, short_lines, isp_damaged, pump_gap_ms, enc_err, wa1_repaired, wa1_bad, heap_free,
  log_drop
```

Per frame: `copy_ms` access unit assembly (DDR4 -> SYSRAM), `send_ms` packetizing + SRTP on the engine + UDP,
`nal_wait_ms` the encoder waiting for the sender; `kbps` H.264 bytes handed to WebRTC. Per RTP packet (us): `pkt_us`
the whole send path (wall time), `gcm_us_pkt` inside the AES-GCM engine call (`neon_tls_hw` `hw_cycles`),
`udp_us_pkt` inside lwIP `sendto` (`neon_webrtc_stats_t.udp_send_us`).

Exit (`FX1 APP EXIT <verdict>`, `00005555` = PASS, `(code << 16) | 3333` otherwise): `0x20` FreeRTOS objects, `0x21`
camera start-up, `0x22` network, `0x23` WHIP offer/answer (HTTP status in the log), `0x24` ICE/DTLS-SRTP not connected,
`0x25` encoder start, `0x26` ISP fault, `0x27` encoder errors, `0x28` NAL area stuck with the sender, `0x29` peer
connection lost, `0x2A` verdict (no frame sent, SRTP not on the AES-GCM engine, or engine errors), `0x2B` no camera
frame for 5 s while streaming (sensor/CSI stream stalled; the ISP registers are dumped). Only `q` on the console stops
the stream (`fx1_fpga_uart.py` sends it): another tool opening the shared UART does not end it.

## Files

```text
NET_CAM_WEBRTC/
├── CMakeLists.txt, CMakePresets.json, Kconfig, sdkconfig
├── Inc/FreeRTOSConfig.h            # camera examples' configuration, 512 KiB heap
├── Inc/lwipopts_app.h, Inc/neon_tls_mbedtls_config_app.h
├── Inc/cam_whip.h, Src/cam_whip.c  # sender task: access unit assembly, neon_webrtc_send_video_at()
└── Src/main.c                      # start-up, cam_enc task (encoder interrupt, split, jobs), console, verdict
```

Reused: `examples/NET_CAM_STREAM` (camera owner, console ring), `examples/FX1_ISP_FPGA_UART` (3A, IQ profile),
`examples/FX1_MIPI_ISP_UART/src/imx274_init.c`, `components/driver/video` (`neon_video`, `h264enc_split`),
`components/neon_webrtc` (libpeer + patches 0001..0010), `components/neon_tls` (DTLS, SRTP, AES-GCM engine hooks),
`components/neon_net` (lwIP, tcpip thread).

## Status

2026-12-16: builds (`scripts/env/verify.sh neon-fpga-build`), the access unit assembly passes a host check (2625
alignment/prefix/SPS cases), libpeer patch 0008 passes the WebRTC host interop test against MediaMTX v1.22.1.
Board 2026-12-16 ~12:50 (PDI `profile1_crypto_1512` reprogrammed first, direct link to MediaMTX v1.22.1): the WebRTC
half works on the board: image through the stage-2 loader, WHIP POST 201 after 3161 ms (ECDSA key and certificate in
software), ICE + DTLS-SRTP `AEAD_AES_128_GCM` connected after 5889 ms; MediaMTX logged "peer connection established".
No video: the camera stream had stalled (CSI frame counter frozen, `isp_frames=0`, no ISP interrupt), MediaMTX closed
the session after 2 s without media ("deadline exceeded while waiting tracks"). `NET_CAM_H264`, unchanged since its
morning PASS, showed the same stall right after, so the cause is on the camera side of the board; minutes later another
team programmed its own image (`fx1>` monitor) and the runs stopped. Fixed from that run: only `q` stops the stream (a
foreign tool had opened the shared UART and ended it), the 5 s camera stall exit `0x2B`, and the libpeer loop period
once connected `CONFIG_NEON_MDF_WEBRTC_LOOP_MS=10` (at 1 ms the `webrtc` task took 308 permille of the CPU).
13:21-13:26, PDI programmed again: the monitor firmware itself got 25-line frames, then no MIPI start-of-transmission on
any lane (the sensor still answers I2C); `NET_CAM_H264` and this example (connected after 5.87 s, `webrtc` task 56
permille, exit `0x2B` with `ISP INPUT_FRAMES=0`) saw no camera frame. The board's MIPI link needs a power cycle or the
camera/FPGA team before a video run.

**Board PASS with video, 2026-12-16 13:37 (after a board power cycle), QP 32, 120 s:** connected after 6.77 s; 269
frames, 18 574 KiB, 15 191 SRTP packets all on the AES-GCM engine (`gcm_sw=0`, `hw_err=0`), 168 SRTCP in with 0
authentication failures, 56 PLI; 1.4-2.9 frames/s at about 1.0-1.5 Mbit/s; MediaMTX: H264 Main 1920x1072, 0 RTP
packets lost; read back over RTSP and decoded (PyAV): 72 frames in 20 s, 0 decode errors, the office scene as expected.
A 60 s run with the per-packet fields: 4-6.7 frames/s, about 165 RTP packets/s with the CPU saturated (`cpu_idle=0`):
per 1.2 KB packet 1.6 ms in the AES-GCM engine, 1.25 ms in lwIP `sendto`, the rest in libpeer and preemption (`pkt_us`
4-7 ms). QP 36 gave 5-7 frames/s but met the encoder's WA1 (30 chunks ending in 1-2 zero bytes) and 2 decode errors:
QP 32 stays the default. Faster paths (SRTP around lwIP like `neon_rtp_stream`, libpeer without the byte scan, cheaper
engine calls) are the next step; the executable memories are nearly full (EXEC 4.5 KB, ISRAM 2.3 KB left).

**Send path (a) raw UDP + (b) per NAL unit, 2026-12-17, benchmark mode (no camera: the camera link was down, an RTL
issue), I pictures of 31.8 KB (27 RTP packets), 75 s each:**

| | `CAM_WEBRTC_RAW_UDP=n` (lwIP) | `=y` (raw) |
|---|---|---|
| frames/s | 8.8 (send path bound, CPU idle 0) | **10.0** (encoder bound, 97 ms; CPU idle 9 %) |
| SRTP packets/s, bit rate | 237, 2.24 Mbit/s | 270, 2.55 Mbit/s |
| per packet: total / AES-GCM / UDP send | 3.72 / 1.58 / 1.35 ms | **2.67 / 1.52 / 0.42 ms** |
| send path per frame | 100 ms (+13 ms copy) | 71 ms (+14 ms copy) |

Both PASS (614 and 538 frames, all SRTP on the engine, 0 errors); MediaMTX 0 RTP lost, RTSP read-back decoded without
error (232 frames in 20 s). With camera-sized pictures (about 48 KB, 38 packets) the send path would take about
100 ms + 30 ms copy per frame: the AES-GCM engine call (1.5 ms per packet, 57 %) is the next cost to cut.

Expected limits from the earlier board runs: encoder about 10 frames/s at 1920x1072;
each RTP packet costs one AES-GCM engine call (about 8.8 Mbit/s for 4 KiB on `FX1_CRYPTO_TEST`) plus lwIP from
the window, so the bit rate (QP) sets the CPU load: start at QP 32 and read `cpu_idle`, `send_ms`, `fps_x10`.

**PDI `profile1_crypto_1712`, target `FX1_FPGA_CAM_DDR`, camera, 2026-12-17 14:02, QP 32, 120 s: PASS.** Image loaded
at `0xB0000000` in 28.6 s; WHIP 201 after 3.8 s, connected after 6.8 s; 967 frames encoded and sent (about 9.8
frames/s, encoder bound: 102 ms per picture), 41.5 MB, 34 494 SRTP packets (350/s, 3.5 Mbit/s), 157 SRTCP in, 0
authentication failures; AES-GCM: 34 495 engine encryptions, 33 487 of them by DMA in place, 0 staged, 1166 short ones
by the CPU, `gcm_sw=0`, `hw_err=0`. Per packet 1.9 ms in total, 0.30 ms AES-GCM (1.52 ms before), 0.62 ms UDP; CPU idle
6-13 %, `cam_whip` 62-70 %. CSI 0 CRC/ECC errors, ISP 0 drops: the camera no longer stalls after the application's
sensor restart (the PDI's CSI-to-ISP frame guard). MediaMTX: H264 track published, no RTP loss warning (no RTSP
read-back this time).

