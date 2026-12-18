# NET_CAM_H264

Live camera to a host as **one H.264 RTP/UDP stream**, **FreeRTOS**, on the fx1_v2_fpga camera image
**Profile 1** (target `FX1_FPGA_CAM`, `neon-mdf/guide/FX1_FPGA.md`). The raw I420 stream is the separate example
`NET_CAM_STREAM`, whose camera owner (`cam_isp.c`, `cam_mipi.c`), RTP task (`cam_tx.c`), console ring
(`cam_log.c`) and `Inc/FreeRTOSConfig.h` this example builds.

```text
IMX274 -> FOX D-PHY/CSI-2 -> FOX ISP v1.08 CH0 (IQ profile + AEC/AWB, I420 cropped to 1920x1072) -> DDR4 frame buffer
   -> SISLAB H.264 (200 MHz, completion interrupt) -> NAL area -> h264enc_split (WA1, in place)
   -> RTP RFC 6184 (FU-A), :5004 (zero copy)
```

| Port | Payload | Content |
|---|---|---|
| `CONFIG_CAM_STREAM_H264_PORT` (5004) | RFC 6184, packetization-mode 1, PT 96, SSRC `FX1H` | main profile, CAVLC, 1920x1072, QP 28, I P I P (every I is an IDR, SPS/PPS sent again before each), up to `CONFIG_CAM_STREAM_FPS` (15; the encoder reaches about 10) |

## How it runs

| Task | Priority | Work |
|---|---|---|
| `cam_enc` | 5 | NAL area, newest ISP frame, encode (sleeps on the encoder interrupt, PLIC source 5), frame back to the ISP, split, access unit to `cam_tx` |
| `cam_isp` | 4 | ISP owner poll, woken by the ISP interrupt (as in `NET_CAM_STREAM`) |
| `tcpip` | 3 | lwIP and the Ethernet driver, woken by the MAC interrupt |
| `cam_tx` | 2 | RTP packets to the MAC; a NAL area goes back to `cam_enc` once the MAC read its last packet (ticket) |
| `cam_3a` | 2 | 3A worker (about 100 ms of CPU per run, about once per second): runs while the encoder works |
| `main` | 2 | start-up, console, one status line per second, stop |

- ISP: `NET_CAM_STREAM/Src/cam_isp.c` (sensor and receiver start-up, takeover, IQ profile, AEC/AWB, frame buffer
  pool, tasks; see that README). `CONFIG_CAM_STREAM_ISP_CROP_1072` (always on here): the ISP's CH0 crops 4 rows at
  the top and 4 at the bottom (`fx1_isp_backend` `ch0_crop_top/height`); Y (1072 rows), U and V (536 rows) are
  exactly the encoder's planes, nothing is padded by the CPU.
- Encoder: BuuPQ's `neon_video` driver with the interrupt hooks `irq_arm`/`irq_wait` (`neon_video_enc_config_t`):
  `cam_enc` sleeps in `ulTaskNotifyTake`; the PLIC handler reads STAT (acknowledges the level line, SISLAB HW spec
  4.4) and wakes it; the driver reads STAT again. Without the interrupt (registration failed) the driver polls with
  a one-tick sleep between reads. `neon_video_enc_start()` clears the reference area with the CPU (about 1.6 s):
  `cam_enc` runs it at the background priority so that the ISP keeps being served.
- `cam_enc` is above `cam_isp`: a 3A run holds the ISP owner lock for about 100 ms and inherits `cam_isp`'s
  priority while `cam_isp` waits for it; the encoder's completion must still start the next frame at once (with
  `cam_enc` below, every second with a 3A run lost one frame: 8.9 instead of 9.9 frames/s).
- `h264enc_split` turns each activation's chunk into NAL units in place and restores the 3 header bytes the encoder
  drops at some boundaries (WA1). Output goes to one of two 8 MiB NAL areas (`0x81000000`); an area is encoded into
  again only after the MAC has read its last packet (counting semaphore + busy mask).

DDR4 map (`fx1/fx1_platform_fpga_camera.h`): reference frames `0x80000000` (16 MiB), NAL areas
`0x81000000`, frame buffers `0x90000000`, MAC rings and RTP headers `0xA0000000`.

## Build and run

```sh
cmake --preset FX1_FPGA_CAM
cmake --build --preset FX1_FPGA_CAM                      # build/FX1_FPGA_CAM/net_cam_h264.elf (~190 KB)
cmake --build --preset FX1_FPGA_CAM --target run-fpga    # load, stream 120 s, stop key, console log
```

Board and PDI are the same as for `NET_CAM_STREAM` (now `profile1_1812`). Committed `sdkconfig`: board
`172.27.54.12/26`, gateway `.10`, receiver `172.27.54.56`, port 5004, 15 frames/s ceiling, QP 28, GOP I P, ISP
interrupt on, no time limit, FreeRTOS.

## Watching on the host

Step-by-step guide (build, PDI, run, stop, view): `guide/FX1_CAM_STREAM_QUICKSTART.md`.

```sh
./rtp_play_h264.sh                                         # in neon-mdf/tools/rtp: shown at 960 pixels wide
python3 rtp_h264_rx.py --port 5004 --out - | \
    ffplay -fflags nobuffer -flags low_delay -probesize 200000 -analyzeduration 0 -framerate 30 -f h264 -i -
python3 rtp_h264_rx.py --port 5004 --out cam.h264          # record + counters (AU/s, IDR, lost packets)
python3 rtp_h264_rx.py --port 5004 --write-sdp cam_h264.sdp && ffplay -protocol_whitelist file,udp,rtp -i cam_h264.sdp
gst-launch-1.0 udpsrc port=5004 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H264,payload=96" \
    ! rtph264depay ! h264parse ! avdec_h264 ! videoconvert ! autovideosink sync=false
```

## Console

```text
[NET_CAM_H264] STAT t_s=25 captured=241 encoded=240 fps_x10=99 enc_ms=103 enc_hw_ms=103 enc_memwait_pct=37
  enc_irqs=10 split_ms=0 nal_wait_ms=0 frame_wait_ms=0 frame_ms=100 h264_kbps=4226 rtp_ms=63 cpu_isp=56 cpu_enc=5
  cpu_3a=100 cpu_tcpip=10 cpu_tx=65 cpu_main=22 cpu_idle=725 isp_polls=30 isp_irqs=29 isp_ms=53 isp_3a_ms=101
  isp_3a_runs=1 idr=.. pkts=.. eth_irqs=15 .. link_restarts=0 csi_frames=.. isp_frames=.. aec=.. awb=..
  pump_gap_ms=101 enc_err=0 wa1_repaired=0 wa1_bad=0 heap_free=201424 log_drop=0
```

Per frame: `enc_ms` encode call (wall), `enc_hw_ms` encoder active cycles (PERF_CYCLES at
`FX1_FPGA_H264_CLOCK_HZ`, 200 MHz), `enc_memwait_pct` share of them waiting for memory, `split_ms`, `nal_wait_ms`
(NAL area still with the MAC), `frame_wait_ms` (no new ISP frame), `frame_ms` real time per frame; per second:
`enc_irqs` encoder interrupts, `rtp_ms` packetizer, `cpu_*` CPU per task in permille, ISP, CSI and 3A fields as in
`NET_CAM_STREAM`; `wa1_repaired`/`wa1_bad` encoder boundaries repaired / left broken. At the stop: stack left per
task and the STAT word the last interrupt read (`h264_stat`).

Exit (`FX1 APP EXIT <verdict>`, verdict `00005555` = clean stop, `(code << 16) | 3333` otherwise): code
`0x11` camera start-up; `0x12` network; `0x13` RTP stream; `0x14` H.264 encoder or task; `0x15` ISP fault while
streaming; `0x16` encoder errors; `0x17` NAL area stuck with the MAC (TX stalled).

## Files

```text
NET_CAM_H264/
├── CMakeLists.txt, CMakePresets.json, Kconfig, sdkconfig
├── Inc/lwipopts_app.h
└── Src/main.c                     # cam_enc task (encoder interrupt), split, NAL areas, console, status line
```

Reused: `examples/NET_CAM_STREAM` (camera owner, RTP task, console ring, FreeRTOS configuration),
`examples/FX1_ISP_FPGA_UART` (3A, IQ profile), `examples/FX1_MIPI_ISP_UART/src/imx274_init.c`,
`components/driver/video` (`neon_video`, `h264enc`, BuuPQ 6715a0f; interrupt hooks) plus
`encode/h264enc_split.c`, `components/neon_rtp/neon_rtp_stream.c`, `components/neon_net` (lwIP, tcpip thread).

## Notes

- Board runs 2026-12-16 (PDI `profile1_crypto_1512`, encoder at 200 MHz): **9.4..9.9 frames/s**, about 4.2 Mbit/s,
  encoder-bound (`enc_ms` = `enc_hw_ms` = 103 ms per 1920x1072 frame, 37 % of it waiting for memory), one encoder
  interrupt per frame, CPU idle 72..85 % (the 3A worker, about 100 ms per second, runs while the encoder works).
  The bare-metal build on PDI 1210 (encoder at 190 MHz, polled) reached 9.2 frames/s with the CPU busy.
- Board runs 2026-12-18 (PDI `profile1_1812`, same build): 9.6..9.7 frames/s on average over a 120 s run and five
  30 s runs without reloading the PDI, about 5.0 Mbit/s (scene-dependent), CPU idle 75 %, `link_restarts` 0,
  `isp_drop` 0. Received on the dev PC over its USB-Ethernet port (board `192.168.54.12/24`, receiver
  `192.168.54.1`, built with `-DNEON_MDF_SDKCONFIG`): 1119 access units in 120 s, no packet lost, the recorded
  stream decodes without error.
- The 1080-row modes of the bare-metal build (CPU pad to 1088 rows, `cam_pad.c`) are gone: the ISP crop is the
  only mode (git history before 2026-12-16 for the pad).
- Bright lamps showed a slight pink rim on PDI 1210: highlight handling of the ISP (white-balance gains on clipped
  pixels).
- A receiver that cannot display 1080p at the stream rate (e.g. ffplay over a remote X display) backs up: ffplay's
  queue fills and `rtp_h264_rx.py` reports fewer AU/s than the board sends. Scale the display down
  (`ffplay ... -vf scale=960:-2`) or check the rate with `rtp_h264_rx.py` alone.
- Reception on `172.27.54.56` was not checked from the build machine (other VLAN); see the 2026-12-18 run above.
