# NET_CAM_STREAM

Live camera to a host as **two RTP/UDP streams on two ports**, bare metal, on the fx1_v2_fpga camera
image (target `FX1_FPGA_CAM`, `neon-mdf/guide/FX1_FPGA.md`):

```text
IMX274 -> Xilinx CSI-2 RX -> FOX ISP CH0 (I420 1920x1080) -> DDR4 slot --+--> pad to 1920x1088 -> SISLAB H.264 -> NAL area
                                (set up by the resident firmware)        |                                        |
                                                                          |      h264enc_split (WA1, in place) <---+
                                                                          |                |
                                                    raw I420, rate-capped +                v
                                                    RTP RFC 4175 framing         RTP RFC 6184 (FU-A)
                                                    :5006 (zero copy)            :5004 (zero copy)
```

| Stream | Port | Payload | Content |
|---|---|---|---|
| H.264 | `CONFIG_CAM_STREAM_H264_PORT` (5004) | RFC 6184, packetization-mode 1, PT 96, SSRC `FX1H` | main profile, CAVLC, 1920x1088 coded and cropped to 1080, QP 28, I P I P (every I is an IDR, SPS/PPS sent again before each), up to 10 frames/s |
| raw | `CONFIG_CAM_STREAM_RAW_PORT` (5006) | RFC 4175 framing, PT 96, SSRC `FX1I` | the coded I420 frame the encoder read, as it lies in memory: 1632 lines of 1920 bytes (Y 1088 lines, then U, then V), 1-byte pgroups; ceiling 50 Mbit/s, i.e. about 2 frames/s |

Both streams carry the capture time as RTP timestamp (90 kHz), so a frame of one matches a picture of the
other. The payload is never copied: each packet is a header from a ring in DMA memory plus pieces that the
MAC reads straight from the NAL area or the slot (`neon_rtp_stream`, `neon_eth_transmit_ref`).

## How it runs

The camera image has **no PLIC and no timer**: one main loop owns everything and polls.

- The resident firmware (`camera_bringup/fw/camera_live_probe.c`) has already started the sensor and set up
  the ISP. `Src/cam_isp.c` only takes frames with that firmware's snapshot sequence (DMA recovery, CH0
  buffer, free, input enable until one input frame is admitted, CH0 done), into slots of
  `FX1_FPGA_FRAME_BUF_BASE` (`0x90000000`, 4 MiB each). On exit the CH0 buffers go back to the firmware.
- While frame *n* is padded and encoded, frame *n + 1* is captured into another slot. Padding (the U and V
  planes move up 8 lines' worth, the last lines repeat) is the CPU's job, as in the image's own stream app;
  it runs from the ISRAM (`.fast`).
- Encoder: BuuPQ's `neon_video` driver (`components/driver/video`), polled, without an output callback.
  `h264enc_split` turns each activation's chunk into NAL units in place and restores the 3 header bytes the
  encoder drops at some boundaries (WA1). Output alternates between two 8 MiB NAL areas (`0x81000000`); an
  area is reused only after the MAC has read its last packet (TX ticket).
- Every wait (ISP, padding, encoder register polls through the `neon_video` yield hook) runs
  `stream_service()`: lwIP poll (ARP, ping), ARP refresh of the receiver, the H.264 packetizer first, then
  the raw one, capture progress, release of NAL areas and of the raw slot by TX ticket.
- The raw stream takes the frame just encoded whenever it is idle (and `CONFIG_CAM_STREAM_RAW_INTERVAL_MS`
  has passed); the slot stays with the MAC until its last packet retired.

DDR4 map (`fx1/fx1_platform_fpga_camera.h`): reference frames `0x80000000` (16 MiB), NAL areas
`0x81000000`, slots `0x90000000`, MAC rings, buffers and RTP headers `0xA0000000` (`.eth_dma`: this image's
MAC DMA reaches only the DDR4; descriptors are read back before OWN, `ETH_DMA_AXI_CFG = 0x33`).

## Build and run

```sh
cmake --preset FX1_FPGA_CAM
cmake --build --preset FX1_FPGA_CAM                      # build/FX1_FPGA_CAM/net_cam_stream.elf (~70 KB)
cmake --build --preset FX1_FPGA_CAM --target run-fpga    # load, stream 120 s, stop key, console log
```

The board must carry the camera image
(`/home/shared/fx1_fpga/runs/Xmipi_Fisp_Fh264_Feth_1210/m_fpt_fx1_camera_board_top.pdi`; its monitor
answers `CAMERA READY: ...`). The board is shared: load only when nobody else uses it.
`run-fpga` sends a key after `CAM_STREAM_RUN_S` seconds (`cmake --preset FX1_FPGA_CAM
-DCAM_STREAM_RUN_S=600`); any key on the console stops the stream, which then drains, gives the ISP back
and returns to the monitor (`FX1 APP EXIT`).

Committed `sdkconfig`: board `172.27.54.12/26`, gateway `.10`, receiver `172.27.54.56` (test PC on the lab
switch), ports 5004/5006, 10 frames/s ceiling, QP 28, raw ceiling 50 Mbit/s, 4 slots, no time limit.

## Watching on the host

The receiver must be on the board's LAN segment. Copy `neon-mdf/tools/rtp/` to it (Python 3, standard
library; ffmpeg/ffplay, VLC or GStreamer to display).

```sh
# H.264 (port 5004)
python3 rtp_h264_rx.py --port 5004 --out cam.h264          # record + counters (AU/s, IDR, lost packets)
python3 rtp_h264_rx.py --port 5004 --out - | ffplay -fflags nobuffer -f h264 -i -
python3 rtp_h264_rx.py --port 5004 --write-sdp cam_h264.sdp && ffplay -protocol_whitelist file,udp,rtp -i cam_h264.sdp
gst-launch-1.0 udpsrc port=5004 caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H264,payload=96" \
    ! rtph264depay ! h264parse ! avdec_h264 ! videoconvert ! autovideosink sync=false

# raw I420 (port 5006): reassembled and cropped to 1920x1080
python3 rtp_raw_rx.py --port 5006 --format i420 --width 1920 --height 1088 --visible-height 1080 \
    --raw-out - | ffplay -f rawvideo -pixel_format yuv420p -video_size 1920x1080 -i -
python3 rtp_raw_rx.py --port 5006 --format i420 --width 1920 --height 1088 --visible-height 1080 \
    --ppm-dir raw --count 10                                 # PPM snapshots (needs numpy)
```

Linux receivers: `sudo sysctl -w net.core.rmem_max=33554432` (a raw frame arrives as a 3 MB burst at the
ceiling rate).

## Console

```text
[NET_CAM_STREAM] STAT t_s=12 captured=96 encoded=96 fps=8 pad_ms=.. enc_ms=.. h264_kbps=.. idr=48
  raw_frames=24 raw_kbps=49800 pkts=.. unrouted=0 aborted=0 ring_full=.. isp_err=0 isp_stream_err=0
  enc_err=0 wa1_repaired=.. wa1_bad=0
```

`fps` frames encoded in the last second; `pad_ms`/`enc_ms` per frame; `unrouted` jobs dropped while the
receiver's MAC was unknown (ARP); `ring_full` pump calls that found the TX ring full (normal under load);
`isp_stream_err` frames delivered with `ISP_STREAM_ERROR` set; `wa1_repaired` encoder boundaries repaired.

Exit (`FX1 APP EXIT <verdict>`, verdict `00005555` = clean stop, `(code << 16) | 3333` otherwise): code
`0x11` ISP not as the resident firmware leaves it (version, 1920x1080 live input); `0x12` network; `0x13`
RTP streams; `0x14` H.264 encoder; `0x15` five capture failures in a row; `0x16` encoder errors or a
stalled TX.

## Files

```text
NET_CAM_STREAM/
├── CMakeLists.txt, CMakePresets.json, Kconfig, sdkconfig
├── Inc/cam_isp.h, Src/cam_isp.c   # FOX ISP CH0 snapshot capture + padding (image-specific)
├── Inc/lwipopts_app.h
└── Src/main.c                     # pipeline, stream_service(), counters
```

Reused: `components/driver/video` (`neon_video`, `h264enc`, BuuPQ, fork branch `feature/test_rtsp`
6715a0f) plus `encode/h264enc_split.c` (port of fx1_v2_fpga `fw/net_rtp/fx1_nal.c`);
`components/neon_rtp/neon_rtp_stream.c`; `components/neon_net` (lwIP, NO_SYS).

## Notes

- The raw stream sends the frame the encoder used, after padding: lines 1080..1087 repeat line 1079 and
  the receiver crops them. Its framing follows RFC 4175 but 1-byte pgroups over a planar buffer are not a
  standard sampling: use `rtp_raw_rx.py --format i420` (GStreamer `rtpvrawdepay` does not apply).
- The ISP's RGB888 channel CH2 (640x360 through the resizer) would make a cheaper raw stream; on the
  previous camera image CH2's output DMA hung the ISP (BuuPQ, `examples/RTP_RAW_STREAM` README on
  `feature/test_rtsp`), so this version stays on the board-tested CH0 path.
- Results: the packetizer (`neon_rtp_stream`) passes its host test against GStreamer `rtph264depay` and
  `rtpvrawdepay` (byte-exact) and the 40 Mbit/s ceiling; `h264enc_split` gives the same NAL units as
  `h264enc_wa1` on synthetic chunks (carry, broken/repaired, start code, end of stream). Board run:
  pending.
