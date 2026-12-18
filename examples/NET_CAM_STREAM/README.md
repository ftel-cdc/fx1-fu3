# NET_CAM_STREAM

Live camera to a host as **one raw I420 RTP/UDP stream**, **FreeRTOS**, on the fx1_v2_fpga camera image
**Profile 1** (target `FX1_FPGA_CAM`, `neon-mdf/guide/FX1_FPGA.md`). The H.264 stream is the separate example
`NET_CAM_H264`; both share this example's camera owner (`Src/cam_isp.c`, `Src/cam_mipi.c`), RTP task
(`Src/cam_tx.c`), console ring (`Src/cam_log.c`) and `Inc/FreeRTOSConfig.h`.

```text
IMX274 -> FOX D-PHY/CSI-2 -> FOX ISP v1.08 CH0 (IQ profile + AEC/AWB, I420 1920x1080) -> DDR4 frame buffer
                                                                                           |
                                                           RTP, RFC 4175 framing, :5006 <--+ (zero copy, rate-capped)
```

| Port | Payload | Content |
|---|---|---|
| `CONFIG_CAM_STREAM_RAW_PORT` (5006) | RFC 4175 framing, PT 96, SSRC `FX1I` | the frame exactly as the ISP wrote it: 1620 lines of 1920 bytes (Y 1080 lines, then U and V 960 x 540), 1-byte pgroups; ceiling 90 Mbit/s (the CPU reaches about 52) |

The RTP timestamp is the time the frame is taken (90 kHz). The payload is never copied: each packet is a header
from a ring in DMA memory plus a piece the MAC reads straight from the frame buffer (`neon_rtp_stream`,
`neon_eth_transmit_ref`).

## How it runs

Profile 1 has the FU3 PLIC (ISP 4, H.264 5, MAC 6, crypto 3/7/8/9) and the FU3 timer (1 kHz tick):

| Task | Priority | Work |
|---|---|---|
| `cam_isp` | 5 | ISP owner poll (backend observation, statistics, index release, frame hand-off); woken by the ISP interrupt (CH0 output done, errors), at most every 8 ms, 50 ms backstop (`CONFIG_CAM_STREAM_ISP_IRQ=n`: every 20 ms) |
| `tcpip` | 3 | lwIP and the Ethernet driver (neon_net), woken by the MAC interrupt |
| `cam_tx` | 2 | RTP packets to the MAC in batches of 32 under `LOCK_TCPIP_CORE()`; frame buffer back to the ISP once its last ticket retired; ARP refresh |
| `cam_raw` | 2 | whenever `cam_tx` is idle, the newest ISP frame becomes a job (`CONFIG_CAM_STREAM_RAW_INTERVAL_MS`) |
| `cam_3a` | 2 | 3A worker (statistics pair -> AEC/AWB -> IQ transaction, sensor exposure): about 100 ms of CPU per run, about once per second |
| `main` | 2 | start-up, console (UART ring drained 16 bytes at a time with the FIFOs on), one status line per second, stop |

Tasks of the same priority share the CPU round robin (1 ms slices). `cam_isp` and `cam_3a` serialize on one
recursive mutex (the ISP team's single-owner design): a poll waiting for a 3A run raises it to priority 5 until
it ends. The frame hand-off (`cam_wait_frame`, `cam_release`) only uses short critical sections.

- **Start-up** (`cam_open`, as `examples/FX1_MIPI_ISP_UART` with `MIPI_KEEP_RESIDENT=0`): IMX274 XCLR reset and
  Sony Mode 3 tables (`FX1_MIPI_ISP_UART/src/imx274_init.c`), ISP takeover and session (as
  `examples/FX1_ISP_FPGA_UART`: common soft reset and recovery, the neon_isp_session FX1 backend with the
  compiled IQ profile `config/profile.csrw` -> `iq_tables.h`, the native AEC/AWB loop), FOX CSI-2 receiver set-up
  (`cam_mipi.c`: AXI-Stream, RAW10 unpacked, 4 lanes, XPHY delay taps at the eye centres, no D-PHY reset),
  sensor stream on, HS clock and four lanes confirmed, first exposure. If the receiver then drops nearly every
  frame (seen once in ten board runs: `EARLY_SOF` on every ISP frame, no AEC), sensor and receiver are started
  again (`link_restarts`, at most twice).
- **Frame buffer pool**: the output DMA claims its four indices strictly in rotation order and waits at an index
  software still owns (ISP MAS, "Output DMA"); the live sensor stream cannot wait. Every retired index is
  therefore freed at once: the index of a frame the application keeps is first pointed at a spare buffer
  (`ODMA_Y/UV_ADDR`, seven 4 MiB buffers at `0x90000000`). Frames admitted before a `SHORT_LINE` event are never
  handed out.
- **Ethernet**: TX completions are coalesced (128 frames / 2 ms, `neon_eth_config_t.tx_coalesce_*`): `cam_tx`
  reclaims the ring itself, the interrupt only wakes the tcpip thread (about 40 per second instead of one per
  packet). The Ethernet TX path and the ISP owner run from the ISRAM (`fx1_fpga_fast.ld.inc`).

DDR4 map (`fx1/fx1_platform_fpga_camera.h`): frame buffers `0x90000000`, MAC rings, buffers and RTP headers
`0xA0000000` (`.eth_dma`: this image's MAC DMA reaches only the DDR4; descriptors are read back,
`ETH_DMA_AXI_CFG = 0x33`).

## Build and run

```sh
cmake --preset FX1_FPGA_CAM
cmake --build --preset FX1_FPGA_CAM                      # build/FX1_FPGA_CAM/net_cam_stream.elf (~180 KB)
cmake --build --preset FX1_FPGA_CAM --target run-fpga    # load, stream 120 s, stop key, console log
```

The board must carry a camera image Profile 1, now
`/home/shared/fx1_fpga/runs/profile1_1812/m_fpt_fx1_camera_board_top.pdi` (the same build also runs on
`profile1_crypto_1512`, and `profile1_crypto_1712` has the same camera path; its monitor answers
`CAMERA READY: ...` at 115200 Bd). The board is shared: load only when nobody else uses it. `run-fpga` sends a
key after `CAM_STREAM_RUN_S` seconds; any key on the console stops the stream, which then drains, stops the
sensor and the receiver, gives the ISP back and returns to the monitor (`FX1 APP EXIT`).

Committed `sdkconfig`: board `172.27.54.12/26`, gateway `.10`, receiver `172.27.54.56` (test PC on the lab
switch), port 5006, ceiling 90 Mbit/s, ISP interrupt on, no time limit, FreeRTOS (`NO_SYS` off).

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
[NET_CAM_STREAM] STAT t_s=15 raw_frames=33 fps_x10=19 raw_kbps=51914 pkts=70752 rtp_ms=925 lock_ms=3 tx_waits=0
  cpu_isp=56 cpu_3a=94 cpu_tcpip=35 cpu_tx=792 cpu_feed=1 cpu_main=19 cpu_idle=0 isp_polls=29 isp_irqs=29
  isp_ms=54 isp_3a_ms=108 isp_3a_runs=1 eth_irqs=41 mac_tx=70756 tx_err=0 mac_rx=35 send_err=0 unrouted=0
  aborted=0 stalls=0 ring_full=0 link_restarts=0 csi_frames=19959 csi_drop=3819 csi_crc=0 csi_ecc=0
  csi_abort=65535 isp_frames=510 isp_drop=0 isp_stream_err=0 isp_fault=0 aec=13 awb=13 iq_applied=12 luma=42
  cct=5000 exp_lines=2001 gain_q8=1252 framing=0 short_lines=0 isp_damaged=0 pump_gap_ms=117 heap_free=205792
  log_drop=0
[NET_CAM_STREAM] STACK_FREE_WORDS cam_isp=1841 cam_3a=3557 tcpip=879 cam_tx=789 cam_raw=897 main=3177
```

Per second: `fps_x10` raw frames per 10 s, `raw_kbps` payload rate, `rtp_ms` time in the packetizer (wall,
preemption included), `lock_ms` waiting for the lwIP core lock, `tx_waits` one-tick sleeps on a full ring or the
rate ceiling; `cpu_*` CPU share of each task in permille (FreeRTOS run-time counters, interrupts count for the
task they interrupt; `cpu_idle` the idle task); `isp_polls`/`isp_irqs` ISP polls and interrupts, `isp_ms` time
in polls, `isp_3a_ms`/`isp_3a_runs` 3A worker time (wall) and runs; `eth_irqs` MAC interrupts. Cumulative:
`csi_*` receiver counters (`csi_drop`/`csi_abort` also count the resident firmware's time, look at their change),
`isp_frames` outputs the ISP retired (30 per second), `aec`/`awb`/`iq_applied` 3A results and profiles applied,
`framing` framing events seen by the 3A guard, `short_lines`/`isp_damaged` output-DMA overflow events and frames
not handed out, `pump_gap_ms` longest time without an ISP poll, `heap_free` FreeRTOS heap, `log_drop` console
characters dropped. At the stop: stack left per task (words).

Exit (`FX1 APP EXIT <verdict>`, verdict `00005555` = clean stop, `(code << 16) | 3333` otherwise): code
`0x11` camera start-up (sensor, receiver, ISP takeover / profile); `0x12` network; `0x13` RTP stream; `0x14`
task; `0x15` ISP fault while streaming.

## Files

```text
NET_CAM_STREAM/
├── CMakeLists.txt, CMakePresets.json, Kconfig, sdkconfig
├── Inc/FreeRTOSConfig.h            # camera examples: 1 kHz FU3 tick, run-time statistics
├── Inc/cam_isp.h, Src/cam_isp.c    # camera owner: start-up, ISP session, buffer pool, 3A, cam_isp/cam_3a tasks
├── Inc/cam_mipi.h, Src/cam_mipi.c  # FOX CSI-2 receiver, live stream (FX1_MIPI_ISP_UART mipi_link.c)
├── Inc/cam_tx.h, Src/cam_tx.c      # cam_tx task: one RTP session, jobs, ticket retirement, ARP
├── Inc/cam_log.h, Src/cam_log.c    # console ring (every task), drained by the console
├── Src/isp_port.c                  # console helpers for FX1_ISP_FPGA_UART's 3A code
├── Inc/lwipopts_app.h
└── Src/main.c                      # raw stream: cam_raw task, console, status line
```

Reused: `examples/FX1_ISP_FPGA_UART` (`native.c`, `native_owner.inc`, `imx274_control.c`, `profile.c`,
`native_bins.S`, `config/profile.csrw`), `examples/FX1_MIPI_ISP_UART/src/imx274_init.c`,
`components/driver/isp/platform/fx1` (session backend, IRQ gate/rearm), `components/neon_camera_runtime/
algorithms/isp_3a` (3A/IQ archives), `components/neon_rtp/neon_rtp_stream.c`, `components/neon_net` (lwIP,
tcpip thread), `rtos/port/fx1` (FreeRTOS on the FU3 PLIC/timer).

## Notes

- The framing follows RFC 4175 but 1-byte pgroups over a planar buffer are not a standard sampling: use
  `rtp_raw_rx.py --format i420` (GStreamer `rtpvrawdepay` does not apply).
- Board runs 2026-12-16 (PDI `profile1_crypto_1512`): 1.9..2.1 frames/s at 52 Mbit/s, CPU-bound (`cam_tx` 79 %,
  3A 10 %, ISP 5 %, tcpip 3 %; about 170 µs of CPU per packet), no TX error, ISP 30 frames/s with AEC/AWB, no
  `SHORT_LINE`. The bare-metal build on PDI 1210 reached 2.7..2.8 frames/s (64 Mbit/s, sensor at 15 frames/s).
  The 100 Mbit/s link would carry about 3.7 frames/s. History and measurements: `docs/md/net/cam_dual_stream.md`
  (superproject).
- Board runs 2026-12-18 (PDI `profile1_1812`, same build): 2.1 frames/s at about 54 Mbit/s, `tx_err` 0,
  `isp_drop` 0. Received on the dev PC over its USB-Ethernet port (`-DNEON_MDF_SDKCONFIG` build): 123 complete
  1920x1080 frames in 60 s and one partial; the 27 lost packets all fell while `rtp_raw_rx.py` wrote its first PPM
  (numpy start-up), none afterwards.
- Reception on `172.27.54.56` was not checked from the build machine (other VLAN); see the 2026-12-18 run above.
