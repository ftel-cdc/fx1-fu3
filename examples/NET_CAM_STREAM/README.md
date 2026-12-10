# NET_CAM_STREAM

Live camera to a host as **one raw I420 RTP/UDP stream**, bare metal, on the fx1_v2_fpga camera image
(target `FX1_FPGA_CAM`, `neon-mdf/guide/FX1_FPGA.md`). The H.264 stream is the separate example
`NET_CAM_H264`; both share this example's ISP owner (`Src/cam_isp.c`).

```text
IMX274 -> Xilinx CSI-2 RX -> FOX ISP CH0 (IQ profile + AEC/AWB, I420 1920x1080) -> DDR4 frame buffer
                                                                                     |
                                                     RTP, RFC 4175 framing, :5006 <--+ (zero copy, rate-capped)
```

| Port | Payload | Content |
|---|---|---|
| `CONFIG_CAM_STREAM_RAW_PORT` (5006) | RFC 4175 framing, PT 96, SSRC `FX1I` | the frame exactly as the ISP wrote it: 1620 lines of 1920 bytes (Y 1080 lines, then U and V 960 x 540), 1-byte pgroups; ceiling 90 Mbit/s (the CPU reaches about 62) |

The RTP timestamp is the send time (90 kHz). The payload is never copied: each packet is a header from a
ring in DMA memory plus a piece the MAC reads straight from the frame buffer (`neon_rtp_stream`,
`neon_eth_transmit_ref`).

## How it runs

The camera image has **no PLIC and no timer**: one main loop owns everything and polls.

- `Src/cam_isp.c` takes the ISP over as `examples/FX1_ISP_FPGA_UART` does (feature/isp_fx1, hieudt101):
  common soft reset and recovery, the neon_isp_session FX1 backend with the compiled IQ profile
  (`config/profile.csrw` -> `iq_tables.h`) and the native AEC/AWB loop writing the IMX274 exposure over AXI
  IIC. CH0 only (CH1/CH2 end in an AXI write error on this image).
- **Frame buffer pool**: the output DMA claims its four indices strictly in rotation order and waits at an
  index software still owns (ISP MAS, "Output DMA"); the live sensor stream cannot wait, so pixels would be
  lost (`SHORT_LINE`) and the ISP slowed to ~3 frames/s. Every retired index is therefore freed at once:
  the index of a frame the application keeps is first pointed at a spare buffer (`ODMA_Y/UV_ADDR`, seven
  4 MiB buffers at `0x90000000`). Frames admitted before a `SHORT_LINE` event are never handed out.
- `cam_service()` polls the ISP at most every 20 ms (a poll costs about 3 ms of CPU); console dumps keep the
  ISP served (`uart_service`). On this target the Ethernet TX path and the ISP poll path run from the ISRAM
  (`fx1_fpga_fast.ld.inc`), 2.3 times faster than from the SYSRAM.
- The main loop takes the newest frame whenever the previous one has left (and
  `CONFIG_CAM_STREAM_RAW_INTERVAL_MS` has passed); the buffer goes back once the MAC has read the frame's
  last packet (TX ticket). `stream_service()`: lwIP poll (ARP, ping), ARP refresh of the receiver, the
  packetizer, the ISP owner (`cam_service()`), the buffer release.

DDR4 map (`fx1/fx1_platform_fpga_camera.h`): frame buffers `0x90000000`, MAC rings, buffers and RTP headers
`0xA0000000` (`.eth_dma`: this image's MAC DMA reaches only the DDR4; descriptors are read back,
`ETH_DMA_AXI_CFG = 0x33`).

## Build and run

```sh
cmake --preset FX1_FPGA_CAM
cmake --build --preset FX1_FPGA_CAM                      # build/FX1_FPGA_CAM/net_cam_stream.elf (~160 KB)
cmake --build --preset FX1_FPGA_CAM --target run-fpga    # load, stream 120 s, stop key, console log
```

The board must carry the camera image
(`/home/shared/fx1_fpga/runs/Xmipi_Fisp_Fh264_Feth_1210/m_fpt_fx1_camera_board_top.pdi`; its monitor
answers `CAMERA READY: ...`). The board is shared: load only when nobody else uses it. After a run with
AEC/AWB the next ISP takeover may fail (exit `0x11`, `LSC_ERROR=2`, fault `0xF300`): program the PDI again
(reported to the ISP team). `run-fpga` sends a key after `CAM_STREAM_RUN_S` seconds; any key on the console
stops the stream, which then drains, gives the ISP back and returns to the monitor (`FX1 APP EXIT`).

Committed `sdkconfig`: board `172.27.54.12/26`, gateway `.10`, receiver `172.27.54.56` (test PC on the lab
switch), port 5006, ceiling 90 Mbit/s, no time limit.

## Watching on the host

The receiver must be on the board's LAN segment. Copy `neon-mdf/tools/rtp/` to it (Python 3, standard
library; ffplay to display). Step-by-step guide (build, PDI, run, stop, view): `guide/FX1_CAM_STREAM_QUICKSTART.md`.

```sh
./rtp_play_raw.sh                                          # the two lines below, shown at 960 pixels wide
python3 rtp_raw_rx.py --port 5006 --format i420 --width 1920 --height 1080 \
    --raw-out - | ffplay -f rawvideo -pixel_format yuv420p -video_size 1920x1080 -i -
python3 rtp_raw_rx.py --port 5006 --format i420 --width 1920 --height 1080 --partial \
    --raw-out - | ffplay -f rawvideo -pixel_format yuv420p -video_size 1920x1080 -i -   # also frames with lost packets
python3 rtp_raw_rx.py --port 5006 --format i420 --width 1920 --height 1080 --ppm-dir raw --count 10   # needs numpy
```

Linux receivers: `sudo sysctl -w net.core.rmem_max=33554432` (a raw frame arrives as a 3 MB burst).

## Console

```text
[NET_CAM_STREAM] bench ns ddr4 read=976          (once at start: cost of one access of each kind)
[NET_CAM_STREAM] STAT t_s=36 raw_frames=90 fps_x10=27 raw_kbps=62031 pkts=.. loops=361 rtp_ms=771 net_ms=29
  isp_ms=152 mac_tx=.. tx_err=0 mac_rx=.. send_err=0 unrouted=0 aborted=0 ring_full=0 isp_frames=545 isp_drop=0
  isp_stream_err=0 isp_fault=0 aec=.. awb=.. iq_applied=.. luma=.. cct=.. exp_lines=.. gain_q8=.. framing=0
  short_lines=1 isp_damaged=0 pump_gap_ms=172
```

`fps_x10` raw frames per 10 s; `loops` service loop passes and `rtp_ms`/`net_ms`/`isp_ms` time in the
packetizer, lwIP poll and ISP polls during the last second, `isp_3a_ms` the 3A worker's part of `isp_ms` (about
120 ms per run, about once per second); `log_drop` status characters dropped (the status line goes out through a
ring, `Src/cam_log.c`, without holding the loop); `isp_frames` outputs the ISP retired (~15 per
second); `aec`/`awb`/`iq_applied` 3A results and profiles applied; `short_lines` polls that saw an ISP input
`SHORT_LINE`; `isp_damaged` frames not handed out because of one; `pump_gap_ms` longest time without an ISP
poll.

Exit (`FX1 APP EXIT <verdict>`, verdict `00005555` = clean stop, `(code << 16) | 3333` otherwise): code
`0x11` ISP takeover / profile; `0x12` network; `0x13` RTP stream; `0x15` ISP fault while streaming.

## Files

```text
NET_CAM_STREAM/
├── CMakeLists.txt, CMakePresets.json, Kconfig, sdkconfig
├── Inc/cam_isp.h, Src/cam_isp.c   # ISP owner, frame buffer pool, 3A (also built by NET_CAM_H264)
├── Src/isp_port.c                 # console helpers for FX1_ISP_FPGA_UART's 3A code
├── Inc/lwipopts_app.h
└── Src/main.c                     # raw stream, stream_service(), counters
```

Reused: `examples/FX1_ISP_FPGA_UART` (`native.c`, `native_owner.inc`, `imx274_control.c`, `profile.c`,
`native_bins.S`, `config/profile.csrw`), `components/driver/isp/platform/fx1` (session backend),
`components/neon_camera_runtime/algorithms/isp_3a` (3A/IQ archives), `components/neon_rtp/neon_rtp_stream.c`,
`components/neon_net` (lwIP, NO_SYS).

## Notes

- The framing follows RFC 4175 but 1-byte pgroups over a planar buffer are not a standard sampling: use
  `rtp_raw_rx.py --format i420` (GStreamer `rtpvrawdepay` does not apply).
- Board runs 2026-12-10: 2.7 frames/s at 62 Mbit/s (CPU-bound, about 143 µs per packet), no TX error, ISP 15
  frames/s, 1 `SHORT_LINE` at start; 0.02 % packets lost at the `.56` receiver. The 100 Mbit/s link would carry
  about 3.7 frames/s. History and measurements: `docs/md/net/cam_dual_stream.md` (superproject).
