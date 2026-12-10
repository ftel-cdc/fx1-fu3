# NET_CAM_H264

Live camera to a host as **one H.264 RTP/UDP stream**, bare metal, on the fx1_v2_fpga camera image
(target `FX1_FPGA_CAM`, `neon-mdf/guide/FX1_FPGA.md`). The raw I420 stream is the separate example
`NET_CAM_STREAM`, whose ISP owner (`Src/cam_isp.c`, `Src/isp_port.c`, `Inc/cam_isp.h`) this example builds.

```text
IMX274 -> Xilinx CSI-2 RX -> FOX ISP CH0 (IQ profile + AEC/AWB, I420 1920x1080) -> DDR4 frame buffer
   -> pad to 1920x1088 (cam_pad.c, CPU) -> SISLAB H.264 -> NAL area -> h264enc_split (WA1, in place)
   -> RTP RFC 6184 (FU-A), :5004 (zero copy)
   two-stage pipeline: frame n+1 is padded while the encoder works on frame n
```

| Port | Payload | Content |
|---|---|---|
| `CONFIG_CAM_STREAM_H264_PORT` (5004) | RFC 6184, packetization-mode 1, PT 96, SSRC `FX1H` | main profile, CAVLC, 1920x1072 (ISP crop, default) or 1920x1080 (1088 coded, padded by the CPU), QP 28, I P I P (every I is an IDR, SPS/PPS sent again before each), up to 10 frames/s |

## How it runs

The camera image has **no PLIC and no timer**: one main loop owns everything and polls.

- ISP: `NET_CAM_STREAM/Src/cam_isp.c` (takeover, IQ profile, AEC/AWB, frame buffer pool; see that README).
- Pad (`Src/cam_pad.c`, copy loops in the ISRAM): the encoder has one input base and reads U at
  base + 1920 x 1088, V at U + 960 x 544; the ISP writes V right after U (960 x 540). The chroma planes move
  to their coded places and the last lines repeat (the SPS crops them). The work is a list of moves done in
  8 KiB slices (`cam_pad_start`, `cam_pad_step`).
- `CONFIG_CAM_STREAM_ISP_CROP_1072` (default): the ISP's CH0 crops 4 rows at the top and 4 at the bottom
  (`fx1_isp_backend` `ch0_crop_top/height`); Y (1072 rows), U and V (536 rows) are then exactly the encoder's
  planes and nothing is padded: the stream is 1920x1072 and the encoder alone sets the rate.
- The 3A worker (about 120 ms of CPU per run, about once per second) runs right after an encode starts
  (`cam_3a_gate`, `cam_3a_run`), so that it overlaps the encoder instead of delaying the end of an encode.
- Pipeline (padded 1080 modes): the main loop takes the newest ISP frame into the pad stage (at most `CONFIG_CAM_STREAM_FPS` per
  second) and pads it slice by slice; a padded frame goes to the encoder, and while the encoder works
  (BuuPQ's `neon_video` driver, polled through its yield hook) the hook also takes and pads the next frame.
  The frame buffer goes back to the ISP right after its encode.
- `CONFIG_CAM_STREAM_PAD_ONE_PLANE` (default) places the ISP's UV base so that V lands in place and only U
  moves: half the copy, so the whole pad fits in the encoder's run. Checked on the board: the ISP writes U and
  V exactly where expected (probe of the written ranges) and Y, U and V line up vertically (gradient
  correlation peaks at shift 0); the pad is byte-exact on the host. The two-plane pad stays selectable. `h264enc_split` turns each activation's
  chunk into NAL units in place and restores the 3 header bytes the encoder drops at some boundaries (WA1).
  Output alternates between two 8 MiB NAL areas (`0x81000000`); an area is reused only after the MAC has
  read its last packet (TX ticket).
- Every wait (padding, encoder register polls through the `neon_video` yield hook) runs `stream_service()`:
  lwIP poll (ARP, ping), ARP refresh of the receiver, the packetizer, the ISP owner, the NAL area release.

DDR4 map (`fx1/fx1_platform_fpga_camera.h`): reference frames `0x80000000` (16 MiB), NAL areas
`0x81000000`, frame buffers `0x90000000`, MAC rings and RTP headers `0xA0000000`.

## Build and run

```sh
cmake --preset FX1_FPGA_CAM
cmake --build --preset FX1_FPGA_CAM                      # build/FX1_FPGA_CAM/net_cam_h264.elf (~170 KB)
cmake --build --preset FX1_FPGA_CAM --target run-fpga    # load, stream 120 s, stop key, console log
```

Board, PDI and the takeover note are the same as for `NET_CAM_STREAM`. Committed `sdkconfig`: board
`172.27.54.12/26`, gateway `.10`, receiver `172.27.54.56`, port 5004, 10 frames/s ceiling, QP 28, one-plane
pad, no time limit.

Host test of the pad (both variants, several slice sizes, byte-exact against the coded layout):
`tests/host/run_host_test.sh` (also `scripts/env/verify.sh cam-pad-host` in the superproject).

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
[NET_CAM_H264] STAT t_s=34 captured=99 encoded=99 fps_x10=28 pad_ms=.. pad_hidden_ms=.. enc_ms=106
  h264_kbps=1034 idr=.. pkts=.. mac_tx=.. tx_err=0 mac_rx=.. unrouted=0 aborted=0 ring_full=0 isp_frames=518
  isp_drop=0 isp_stream_err=0 isp_fault=0 aec=.. .. short_lines=1 isp_damaged=1 pump_gap_ms=131 enc_err=0
  wa1_repaired=0 wa1_bad=0
```

`fps_x10` frames encoded per 10 s; per frame: `pad_ms` padding while the encoder is idle, `pad_hidden_ms`
padding inside the encoder's waits, `enc_ms` encode time, `enc_hw_ms` encoder active cycles (PERF_CYCLES at
190 MHz), `enc_memwait_pct` share of them waiting for memory, `split_ms`/`send_wait_ms`/`nal_wait_ms` NAL split
and waits, `frame_ms` real time per frame; per second: `isp_ms` ISP service, `isp_3a_ms` 3A worker; ISP fields as
in `NET_CAM_STREAM`; `wa1_repaired` encoder boundaries repaired; `log_drop` status characters dropped (the
status line goes out through a ring, `cam_log.c`, without holding the loop).

Exit (`FX1 APP EXIT <verdict>`, verdict `00005555` = clean stop, `(code << 16) | 3333` otherwise): code
`0x11` ISP takeover / profile; `0x12` network; `0x13` RTP stream; `0x14` H.264 encoder; `0x15` ISP fault
while streaming; `0x16` encoder errors or a stalled TX.

## Files

```text
NET_CAM_H264/
├── CMakeLists.txt, CMakePresets.json, Kconfig, sdkconfig
├── Inc/cam_pad.h, Src/cam_pad.c   # 1080 -> 1088 coded layout in place, in slices
├── tests/host/                    # host test of cam_pad.c
├── Inc/lwipopts_app.h
└── Src/main.c                     # pad, encode, split, stream, counters
```

Reused: `examples/NET_CAM_STREAM` (ISP owner), `examples/FX1_ISP_FPGA_UART` (3A, IQ profile),
`components/driver/video` (`neon_video`, `h264enc`, BuuPQ 6715a0f) plus `encode/h264enc_split.c`,
`components/neon_rtp/neon_rtp_stream.c`, `components/neon_net` (lwIP, NO_SYS).

## Notes

- Board runs 2026-12-10 (`frame_ms` per frame): sequential two-plane 2.8 frames/s (pad 184 ms, encode 106 ms);
  pipelined two-plane 3.7; pipelined one-plane 6.6 (151 ms: encode 107, pad 12 outside, CPU busy with the pad
  and the 3A worker); ISP crop 8.4 (117 ms); ISP crop + 3A alongside the encoder **9.2 frames/s** (107 ms: encode
  105 of which 104 ms encoder active cycles, `enc_hw_ms`), about 4 Mbit/s.
- The encoder's own time is the limit now: 104 ms for 1920x1072 whatever the frame type (I-only measured the
  same), about 33 % of it waiting for memory (`enc_memwait_pct`); 1080p tops out near 9.6 frames/s on this image.
- Bright lamps show a slight pink rim: highlight handling of the ISP (white-balance gains on clipped pixels),
  not the pad (planes line up); to be compared with the raw stream of `NET_CAM_STREAM`.
- A receiver that cannot display 1080p at the stream rate (e.g. ffplay over a remote X display) backs up:
  ffplay's queue fills (`vq=` ~1.7 MB) and `rtp_h264_rx.py` reports fewer AU/s while the board still sends
  6.6 frames/s. Scale the display down (`ffplay ... -vf scale=960:-2`) or check the rate with `rtp_h264_rx.py`
  alone.
