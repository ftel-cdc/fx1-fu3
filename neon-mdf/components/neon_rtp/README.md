# Neon RTP (`neon_rtp`)

Video over RTP/UDP with **zero copy**: the MAC reads the payload straight from DRAM
(`neon_eth_transmit_ref`). Two layers:

| Header | What | Context |
|---|---|---|
| `neon_rtp_stream.h` | RTP sessions with two packetizers: raw video frames (RFC 4175, any pgroup) and H.264 access units (RFC 6184, packetization-mode 1); polled, no OS | bare metal main loop (`NEON_MDF_NET_NO_SYS`) or a FreeRTOS task holding `LOCK_TCPIP_CORE()` |
| `neon_rtp.h` | ring of DRAM frame slots between a producer task and a streaming task that sends the newest frame (RGB 8 bit) through a `neon_rtp_stream` | FreeRTOS only |

```text
neon_rtp/
  neon_rtp_stream.h      sessions, raw/H.264 jobs, pump, route (ARP), status, counters
  src/neon_rtp_stream.c  packet planning (RFC 4175 line segments, RFC 6184 single/FU-A), header ring,
                         IPv4 checksum, token-bucket rate ceiling, lwIP ARP (neon_rtp_stream_resolve)
  neon_rtp.h             FreeRTOS slot ring: config, acquire/publish/cancel, start/stop, stats
  src/neon_rtp.c         slot ring and streaming task over neon_rtp_stream
  tests/host/            host test: packets over 127.0.0.1 to GStreamer/tools depacketizers
```

Users: `examples/NET_CAM_STREAM` (bare metal: camera raw I420), `examples/NET_CAM_H264` (bare metal: camera
H.264), `examples/NET_RTP_RAW` (FreeRTOS slot ring, RGB). Host receivers: `neon-mdf/tools/rtp/`.

## Build

```cmake
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
include(${NEON_MDF_PATH}/cmake/neon_rtp.cmake)
# FreeRTOS: include(freertos.cmake) and neon_mdf_add_freertos(...) first
neon_mdf_add_net()
neon_mdf_add_rtp()                       # needs CONFIG_NEON_MDF_RTP=y
target_link_libraries(app PRIVATE neon_mdf::rtp neon_mdf::net)
```

With `CONFIG_NEON_MDF_NET_NO_SYS` only `neon_rtp_stream.c` is built.

## Streams (`neon_rtp_stream.h`)

```c
neon_rtp_stream_config_t cfg;
neon_rtp_stream_get_default_config(&cfg);              /* port 5004, PT 96, 1460-byte payload */
/* cfg.destination_ip, ports, ssrc, max_rate_kbps (0: as fast as the ring drains) */
neon_rtp_stream_open(&s, &cfg);
neon_rtp_stream_resolve(s, neon_net_get_netif(net), sys_now());   /* every ~100 ms: ARP */
neon_rtp_stream_send_h264(s, units, count, ts90);      /* or neon_rtp_stream_send_raw(s, &frame, ts90) */
while (busy) neon_rtp_stream_pump(s, neon_net_get_eth(net), 16, &queued);   /* from the loop/waits */
/* the job's memory is free once neon_eth_tx_ticket_done(retired, status.last_ticket) */
```

- One job at a time per stream; `pump` queues packets until the job is done, the TX ring or the header
  ring is full, the rate ceiling holds, or `max_packets` went out, and returns at once otherwise. The
  cursor advances only when the driver took the packet.
- Packet = header piece (Ethernet 14 + IPv4 20 + UDP 8 + RTP 12 + payload headers, from a 32 x 128 B ring
  per stream in `.eth_dma`) + up to three pieces pointing into the job's memory, merged when contiguous.
  Pieces of at most 48 bytes are copied into the header (cached SPS/PPS, tails), so they need not be
  DMA-reachable.
- RFC 4175: line segments of whole pgroups (`pgroup_bytes`, `pgroup_pixels`), up to three per packet,
  never across a line; extended sequence number; marker on the frame's last packet. A planar buffer can
  be sent as 1-byte pgroups over lines of bytes (I420 in `NET_CAM_STREAM`; `rtp_raw_rx.py --format i420`).
- RFC 6184: a NAL unit up to 1460 bytes goes in one packet, a larger one in FU-A fragments; a unit is
  `prefix` bytes (restored header bytes, copied) + `data`; marker on the access unit's last packet.
- IPv4 header checksum computed here, UDP checksum 0 (allowed over IPv4): nothing depends on the MAC's
  transmit offload.
- Rate ceiling: token bucket of `max_rate_kbps`, at most 8 KiB saved up (a 32 KiB burst lost ~4 % of a
  raw stream at the lab switch, 8 KiB 0.02 %); refilled per packet with a Q24 bytes-per-tick multiply (a 64-bit
  division is a libgcc call on RV32: it cost tens of µs per packet on the FPGA camera image).
- Route: `neon_rtp_stream_resolve()` finds the next hop (receiver, or the gateway off the subnet) in
  lwIP's ARP cache, asks every 500 ms while unknown and every 10 s to refresh; a fixed
  `destination_mac` skips ARP. Without a route a job is dropped (`jobs_unrouted`).

## Slot ring (`neon_rtp.h`, FreeRTOS)

```text
 DRAM: slot 0 | slot 1 | ... | slot N-1      (one frame each, line_stride_bytes per line)

 FREE --acquire--> FILLING --publish--> READY --streaming task--> SENDING --MAC read it--> FREE
                                          |
                                          +-- replaced by a newer publish --> FREE
```

- **Producer** (camera/ISP task): `neon_rtp_acquire()` (free slot, or the READY frame not sent yet when
  every slot is busy), fill, `neon_rtp_publish(slot, neon_rtp_get_clock())`, or `neon_rtp_cancel()`. It
  never waits for the network.
- **Streaming task**: takes the newest READY frame (older ones are dropped: low latency), hands it to its
  `neon_rtp_stream` and pumps it eight packets per `LOCK_TCPIP_CORE()` hold; it sleeps a tick when the
  ring or the rate ceiling holds. A slot goes back to FREE once the driver's TX retirement counter passed
  its last packet.
- FreeRTOS objects: one queue of free slot indices, task notifications from publish, short critical
  sections for the slot states. N = 3 slots at least (filling, ready, sending); 4 to absorb jitter.
- 640-pixel RGB lines: 1452 bytes of pixels in most packets, 849 packets per 640 x 640 frame.

## Memory and cache

- Payload memory the MAC reaches, outside the heap: FPGA Ethernet image SYSRAM/DDR4
  (`FX1_FPGA_FRAME_BUF_BASE`); camera image DDR4 only (its `.eth_dma` is in DDR4 too).
- The producer of a buffer makes it visible to the MAC first (`fx1_dma_prepare(..., FX1_DMA_TO_DEVICE)`;
  `neon_rtp_publish()` does it for slots). On the FPGA images (no cache) these are fences.
- Ethernet driver ring: 64 descriptors on the FPGA (`FX1_ETH_RING`), up to 4 per packet.

## Receivers

- RGB (`NET_RTP_RAW`): `tools/rtp/rtp_raw_rx.py` (reassembly, ffplay pipe, PPM), or the SDP
  (`rtp_raw_rx.py --write-sdp`: `a=rtpmap:96 raw/90000`, `sampling=RGB; depth=8`) for ffmpeg builds whose
  `rtpdec_rfc4175.c` takes RGB, or GStreamer `rtpvrawdepay`.
- I420 (`NET_CAM_STREAM`): `rtp_raw_rx.py --format i420 --height 1080`.
- H.264: `tools/rtp/rtp_h264_rx.py` (Annex-B file/pipe, counters), its SDP for ffplay/VLC, or GStreamer
  `rtph264depay`.

## Host test

`tests/host/run_host_test.sh` builds `neon_rtp_stream.c` with the host compiler against a TX-ring model of
`neon_eth` that checks every frame (MACs, IPv4 length and checksum, UDP length) and sends it to
127.0.0.1; the rebuilt streams must equal what was sent, byte for byte:

| Step | Receiver | Result (2026-12-10) |
|---|---|---|
| raw RGB 640x360 x 5, padded lines | GStreamer `rtpvrawdepay` and `rtp_raw_rx.py` | PASS, PASS |
| raw I420 1920x1088 x 3 (1-byte pgroups) | `rtp_raw_rx.py --format i420 --raw-coded` | PASS |
| H.264: SPS/PPS/IDR 150 KB, prefix-restored P, 1460/1461-byte edges, prefix-only unit, short FU tail | GStreamer `rtph264depay` and `rtp_h264_rx.py` | PASS, PASS |
| rate ceiling 40 Mbit/s | measured | 40.2 Mbit/s |

## Limits

- One unicast receiver per stream; no RTCP; RTP timestamps from the caller.
- 100 Mbit/s RMII link: one 640 x 640 RGB888 frame is 1.2 MB (at most about 9 frames per second), one
  1920x1088 I420 frame 3.1 MB.
