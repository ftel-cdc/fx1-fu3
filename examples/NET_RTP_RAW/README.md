# NET_RTP_RAW

Uncompressed video from DDR4 frame slots to a host over RTP (RFC 4175, RGB 8 bit, 640 x 640 by
default), zero copy, on FreeRTOS with the Ethernet interrupt (`neon-mdf/components/neon_rtp`).
Target `FX1_FPGA` (`neon-mdf/guide/FX1_FPGA.md`).

A **simulated camera** task stands in for the ISP: it takes a slot (`neon_rtp_acquire`), updates the
picture and publishes it (`neon_rtp_publish`) at `CONFIG_NET_RTP_FPS`. The picture: colour bars (top
half) and a red/green gradient (bottom half), drawn once per slot, then per frame a white 64 x 64 box
moving left and right and a 16-bit frame counter in the top-left corner (8 x 8 cells, MSB first,
white = 1).

| Phase | What |
|---|---|
| 1. self test (`CONFIG_NET_RTP_SELF_TEST`) | PHY loopback (no LAN): the board streams to its own address and receives through lwIP; checks the RTP sequence (no gap), the marker per frame, every RFC 4175 line header, every pixel against the slot, and that `CONFIG_NET_RTP_SELF_TEST_FRAMES` frames arrive complete (8 Mbit/s ceiling: the receive path compares every byte) |
| 2. streaming (`CONFIG_NET_RTP_STREAM_SECONDS`, 120 s) | link up on the LAN, ARP for `CONFIG_NET_RTP_DEST_IP`, the SDP printed on the console, frames at up to `CONFIG_NET_RTP_MAX_KBPS` (80 Mbit/s); counters every 5 s; `q` on the console ends it |

Committed `sdkconfig`: board `172.27.54.12/26`, gateway `.10`, receiver `172.27.54.56:5004` (the
test PC on the lab switch), 640 x 640, 5 frames/s (49 Mbit/s), 4 slots.

## Build and run

```sh
cmake --preset FX1_FPGA
cmake --build --preset FX1_FPGA                       # build/FX1_FPGA/net_rtp_raw.elf
cmake --build --preset FX1_FPGA --target run-fpga     # load + run, console log in build/FX1_FPGA/fpga/
```

## Watching on the host

The receiving host must be on the board's LAN segment (the dev PC is not: different VLAN). Copy
`neon-mdf/tools/rtp/` to it; Python 3 standard library only, ffmpeg/ffplay for display.

```sh
# 1. live view (any ffmpeg): rtp_raw_rx.py reassembles frames, ffplay shows raw RGB24
python3 rtp_raw_rx.py --raw-out - | ffplay -f rawvideo -pixel_format rgb24 -video_size 640x640 -framerate 5 -i -

# 2. record
python3 rtp_raw_rx.py --raw-out - | ffmpeg -f rawvideo -pixel_format rgb24 -video_size 640x640 \
    -framerate 5 -i - -c:v libx264 -pix_fmt yuv420p fx1.mp4

# 3. snapshots (PPM; ffmpeg -i frames/frame_000010.ppm frame.png, or any image viewer)
python3 rtp_raw_rx.py --ppm-dir frames --every 10 --count 50

# 4. counters only: complete/partial frames, lost packets, Mbit/s
python3 rtp_raw_rx.py --stats-only

# 5. ffmpeg depacketizes RFC 4175 itself (build with sampling=RGB support, recent ffmpeg)
python3 rtp_raw_rx.py --write-sdp fx1_rtp_raw.sdp
ffplay -protocol_whitelist file,udp,rtp -i fx1_rtp_raw.sdp
```

Linux host: the socket buffer limits bursts; `sudo sysctl -w net.core.rmem_max=33554432` lets
`rtp_raw_rx.py` take 32 MiB. Without the board, `rtp_raw_tx.py --to 127.0.0.1` sends the same
picture with the same packetization, to try the receiving side.

## ISP integration

Replace the body of `raw_camera_task()`:

```c
uint32_t slot; uint8_t *frame;
if (neon_rtp_acquire(rtp, 0U, &slot, &frame) == NEON_OK) {
    fx1_dma_prepare(frame, RAW_FRAME_BYTES, FX1_DMA_FROM_DEVICE);
    /* ISP job: output RGB888 640 x 640 at `frame`, line stride 640 * 3; wait for it */
    fx1_dma_complete(frame, RAW_FRAME_BYTES, FX1_DMA_FROM_DEVICE);
    if (isp_ok) neon_rtp_publish(rtp, slot, neon_rtp_get_clock());   /* capture time */
    else neon_rtp_cancel(rtp, slot);
}
```

Slots: `FX1_FPGA_FRAME_BUF_BASE` (DDR4), `CONFIG_NET_RTP_SLOTS` x 4 KiB-aligned frames. A line stride
larger than `width * 3` (ISP padding) is supported (`line_stride_bytes`): each line segment then goes
as its own DMA piece.

## Files

```text
NET_RTP_RAW/
├── CMakeLists.txt, CMakePresets.json, Kconfig, sdkconfig
├── Inc/FreeRTOSConfig.h, Inc/lwipopts_app.h
└── Src/main.c                  # simulated camera, self test receiver, streaming phase
neon-mdf/tools/rtp/
├── rtp_raw_rx.py               # host receiver: reassembly, ffplay pipe, PPM, SDP, counters
└── rtp_raw_tx.py               # host sender with the board's picture and packetization (no board)
```

The packetizer is `neon_rtp_stream.c` (shared with `examples/NET_CAM_STREAM`); its host test
(`neon-mdf/components/neon_rtp/tests/host/run_host_test.sh`) checks the RFC 4175 output against
GStreamer's `rtpvrawdepay` byte for byte.

## Results

Host tools (2026-12-09, dev PC, `rtp_raw_tx.py` -> `rtp_raw_rx.py` on 127.0.0.1): 12 frames sent,
849 packets per frame, 10 frames reassembled complete, 0 lost, 0 malformed, PPM content checked
(bars, gradient, counter decoded). Board: pending (the board was in use by another team).
