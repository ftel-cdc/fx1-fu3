# RTP_RAW_STREAM: FOX ISP RGB888 → RFC 4175 RTP/UDP on the FX1 FPGA

A bare-metal UART app for the CVA6 (RV32IMC) on the camera_bringup image `xilinx-isp-h264-eth`. That image is the VP1902 board with Xilinx CSI-2 RX, FOX ISP v1.07, SISLAB H.264 and the FTEL Ethernet MAC.

The app does the following:
- takes frames from the FOX ISP **output channel CH2**: packed RGB888, 640×360;
- sends each frame uncompressed as **RFC 4175 RTP** (raw video, `sampling=RGB`, 8 bit) over UDP, by default to `172.27.54.10:5005`;
- prints one statistics line per second on UART0.

On this image the ISP RGB output works, but the NV12 (YUV420) path to the H.264 encoder does not yet. This example gets a live camera stream over Ethernet without depending on the NV12 path.

## Platform

| | |
|---|---|
| Tested PDI | `/home/shared/fx1_fpga/runs/xilinxmipi_isp_h264_eth/mipi_isp_h264_eth_board_test.pdi` (md5 `b655311295b864a241d816b18af5aa69`, top `m_fpt_fx1_camera_board_top`) |
| Resident firmware | camera_bringup `fw/camera_live_probe.c` with `FX1_CAMERA_UART_LOADER`. Its prompt is `CAMERA READY: snap \| dump thumb \| load \| run app \| help`. |
| UART0 | `0x040E_0000`, 115200 8N1, set up by the resident firmware |
| FOX ISP | `0x0821_0000`. The app uses CH2 and restores CH2, the DMA control and the output enables when it exits. |
| Ethernet MAC | `0x0840_0000`, RMII 100 Mbit/s. Board `172.27.54.13`, MAC `02:46:58:31:00:13`. |
| RGB buffers | `0x9100_0000` and `0x9110_0000` (two 691,200-byte frames, 1 MiB apart) |
| MAC DMA area | `0xA000_0000` (rings, headers, receive buffers) |
| App (default) | `0x0001_4000`, at most 48 KiB, data at `0x0100_4000` (`boot/app_48k.ld`) |
| App (`APP=200k`) | `0xC000_0000`, at most 200 KiB, data at `0xC004_0000` (`boot/app_200k.ld`), for the `live-xilinx-isp-200k*` images. Those print `UART app: 200 KiB at 0xC0000000` at boot. |

The resident firmware loads the app with `load`, using XMODEM-CRC with 128-byte blocks, and starts it with `run app`. When the app returns, the firmware prints `FX1 APP EXIT <code>` and configures its own ISP snapshot path again.

## Data path

```
IMX274 → CSI-2 RX → FOX ISP → CH2 resizer (preset 8: 640×360) → CH2 DMA → DDR 0x9100_0000 / 0x9110_0000
                                                                                 │ (no CPU copy)
           CPU builds Eth/IP/UDP + 20-byte RTP header ──► MAC TX descriptor 1    │
           MAC DMA reads 960 payload bytes from DDR ────► MAC TX descriptor 2 ◄──┘
```

The app uses two buffers. While frame *n* is being sent from one buffer, the ISP captures frame *n+1* into the other. A buffer is armed again only after the MAC has finished reading it. Each capture is a single ISP snapshot, using the same sequence as the resident `take_snapshot()` but on CH2:
1. DMA recovery reset;
2. W1C DONE and STREAM_ERROR;
3. write the address and set FREE = 1;
4. IDMA_EN until one input frame is admitted;
5. wait for CH2 DONE and the frame counter step.

## Stream format

| Field | Value |
|---|---|
| RTP | version 2, PT 96, 90 kHz timestamp from `mcycle`, SSRC `0x46583152`, marker on the last packet of a frame |
| Payload header | RFC 4175: extended sequence number (2 bytes), then one line header (length, F=0 + line, C=0 + offset) |
| Packet | 320 pixels = 960 bytes of one line. Two packets per line, 720 packets per video frame. Each Ethernet frame is 1026 bytes with FCS (1046 with preamble and gap). |
| Byte order | R, G, B as written by the ISP. The order is not documented: if red and blue look swapped, the ISP writes B, G, R. Use `--bgr` or `sampling=BGR`. |
| Bandwidth | About 6 Mbit per frame, so at most about **16 fps** on 100 Mbit/s. The app sends what the link carries; `cap_fps_milli` and `fps_milli` show the rates. |

## Modules

```
boot/   startup.S            entry from the resident run_app(): stack, .data/.bss, main, return
        app_48k.ld app_200k.ld
Inc/    board.h              addresses, destination, build options
        uart.h  isp_rgb.h  rtp_raw.h  fx1_eth.h
Src/    main.c               setup, double-buffered capture/send loop, LOG RAW lines
        isp_rgb.c            FOX ISP CH2 RGB888: open (geometry), arm, service, poll, close
        rtp_raw.c            RFC 4175 packetizer (zero copy: payload read by the MAC DMA)
        fx1_eth.c            MAC + VSC8531 RMII init, ARP/ICMP, UDP send from DDR (from NET_RTP, H.264 parts removed)
        uart.c
tools/  rtp_raw_recv.py      receiver for the gateway PC (stdlib only): stats, PPM/raw capture, live window
        fx1_app_load.py      hw-station-1: XMODEM load + run app + log (stdlib only, no pyserial)
        run_rtp_raw.sh       optional PDI programming, then fx1_app_load.py
        vivado_program_pdi.tcl
tests/  host_rtp_raw.c       packetizer on the host → UDP → receiver
        check_frames.py      bit-exact frame check
        fake_resident.py     resident firmware stand-in on a pty, for the loader test
```

From neon-mdf the app uses only the reference MAC driver `components/driver/eth/platform/fx1/reference/eth_drv.c` and the FX1 register headers. neon-mdf has its own `fx1_eth.h`, so `Inc/` must stay first on the include path; the Makefile does this.

## Build

Toolchain: xPack `riscv-none-elf-gcc` 14.2, found on `PATH` or in `/opt/riscv-tools`.

```
make                          build/rtp_raw_stream.bin           app at 0x0001_4000 (~19 KB)
make APP=200k                 build/200k/rtp_raw_stream.bin      app at 0xC000_0000
make RGB_MODE=crop            centred 640×360 crop (1:1 pixels) instead of the scaled full view
make DEST_IP=0xFFFFFFFFu      broadcast instead of 172.27.54.10 (no ARP needed)
make DEST_PORT=6000u          another destination port (default 5005)
make RAW_FRAMES=300u          stop after 300 sent frames (default 0: until a UART key)
make PKT_PIXELS=160u          pixels per packet (default 320, at most 484 for the 1514-byte MTU;
                              a line that does not divide evenly ends with a shorter packet)
```

## Tests without the board

```
make host-test     Src/rtp_raw.c on the host sends 5 pattern frames to 127.0.0.1:15005.
                   tools/rtp_raw_recv.py receives them, tests/check_frames.py compares
                   every pixel. The sequence number starts at 0xfff0 to cross the 16-bit wrap.
make loader-test   tools/fx1_app_load.py against tests/fake_resident.py on a pty:
                   prompt, XMODEM-CRC, LOAD OK, run app, 'q' after 2 s, FX1 APP EXIT.
                   The fake checks the received image byte for byte.
```

Results on 2026-12-07 (hw-station-1):
- `host-test`: **PASS**, 5/5 frames bit-exact, 3600 packets, 0 lost.
- `loader-test`: **PASS**, 152 blocks, image matches, exit code 0.
- GStreamer 1.22 check: `udpsrc ! rtpvrawdepay ! video/x-raw,format=RGB ! filesink` decoded 5/5 frames bit-exact. This shows the packets are standard RFC 4175.

## Running on the board

The board is shared. Make sure nobody else is using it before you program the PDI or run the app. Programming replaces the image that is loaded.

**1. Gateway PC (172.27.54.10, the PC cabled to the board).** Copy `tools/rtp_raw_recv.py` there (Python ≥ 3.6, standard library only):

```
sudo ufw allow 5005/udp                       # if ufw is active
sudo sysctl -w net.core.rmem_max=16777216     # optional: bigger socket buffer
python3 rtp_raw_recv.py                       # statistics every second
python3 rtp_raw_recv.py --view                # live window (python3-tk)
python3 rtp_raw_recv.py --save-dir frames --save-every 30
python3 rtp_raw_recv.py --raw-out cap.rgb --count 100
ffplay -f rawvideo -pixel_format rgb24 -video_size 640x360 cap.rgb
```

Or with GStreamer, without Python:

```
gst-launch-1.0 udpsrc port=5005 buffer-size=8000000 caps="application/x-rtp, media=(string)video, \
  clock-rate=(int)90000, encoding-name=(string)RAW, sampling=(string)RGB, depth=(string)8, \
  width=(string)640, height=(string)360, payload=(int)96" ! rtpvrawdepay ! videoconvert ! autovideosink sync=false
```

**2. hw-station-1 (UART `/dev/ttyUSB0`, JTAG).** Close picocom first; the loader takes an exclusive lock on the port.

```
# PDI already on the board (resident firmware at the CAMERA READY prompt):
PDI_LOG=/home/shared/fx1_fpga/runs/xilinxmipi_isp_h264_eth/mipi_isp_h264_eth_board_test.pdi \
  DURATION=60 tools/run_rtp_raw.sh

# Program the PDI first (Vivado 2025.1 on PATH, hw_server on 127.0.0.1:3121):
PDI=/home/shared/fx1_fpga/runs/xilinxmipi_isp_h264_eth/mipi_isp_h264_eth_board_test.pdi \
  DURATION=60 tools/run_rtp_raw.sh

# 200 KiB-app images: APP=200k (after make APP=200k)
```

Without `DURATION` the app runs until Ctrl-C. In both cases the loader sends `q`, which stops the app; the app restores the ISP and returns to the resident prompt. The log goes to `<workspace>/logs/<timestamp>_rtp_raw_stream.log`, with the md5 of the app and of the PDI in its header.

## UART output

```
LOG RTP_RAW_STREAM v1: FOX ISP CH2 RGB888 640x360 (scaled, preset 8) -> RFC 4175 RTP/UDP 172.27.54.13:5005 -> 172.27.54.10:5005 pkt_px=320 frames=0 (any UART key stops)
LOG ETH ...                                    link, PHY, MAC build configuration
LOG ETH destination ARP: resolved              ("no answer yet": retried every second; frames are then counted as skipped)
LOG ISP version=... width=... height=...       ISP state before the app changes it
LOG ISP geometry=... out_w=640 out_h=360 ...   CH2 set up
LOG RAW t_ms=... captured=... sent=... fps_milli=... cap_fps_milli=... kbps=... pkts=... tx_err=... tx_full=... skipped=... isp_err=... isp_in=... isp_out=... stream_err=... dest=1
...
LOG RAW stop (UART key)
LOG RAW end captured=... sent=... pkts=... tx_err=... last_tx_err=... isp_err=... tx_wait_timeout=... recoveries=... ret=...
FX1 APP EXIT 00000000
```

`fps_milli` is the rate of frames sent (×1000). `cap_fps_milli` is the rate of frames captured. `isp_in` and `isp_out` are the ISP input and CH2 frame counters.

Exit codes:

| Code | Meaning |
|---|---|
| `0` | Stopped by a key or after `RAW_FRAMES` |
| `dead0a01` | Not FOX ISP v1.07 |
| `dead0a02` | ISP DMA recovery did not finish |
| `dead0a03` | CH2 geometry not valid, or the output size is not 640×360 |
| `dead0a04` | No input frame within 2 s (camera or CSI not running) |
| `dead0a05` | No CH2 DONE within 2 s |
| `dead0a06` | DONE without a frame count step |
| `dead0a07` | Internal state error |

The `dead0a04`–`06` codes are reported only after 5 failures in a row; single failures are logged as `LOG RAW ISP error` and the capture is retried. Any other code comes from `fx1_eth_up()`: the Ethernet link or the MAC did not come up.

## Board result 2026-12-07: CH2 hangs on this PDI

All runs used the tested PDI above, with the 48 KiB app. Logs are in `<workspace>/logs/20261207_15*_rtp_raw_stream.log` and `20261207_160*`.

What works:
- Ethernet: link 100FD, ARP to 172.27.54.10 resolved.
- CH2 geometry: valid, 640×360 with preset 8 or with the crop.
- Input admission: one input frame is admitted per arm.

What fails is the **CH2 output DMA**:
- On the first arm after the PDI is programmed, CH2 starts the frame: `CH2_ODMA_BUF_FREE` is cleared.
- CH2 never retires it: `DMA_STAT=3` (busy), `COMMON_STATUS=5` (busy, error). `DMA_ERR` only has the STREAM bit, which comes from `INPUT_STREAM_ERR=LONG_LINE`; there is no AXI or alignment error. No `DONE` follows.
- From then on the ISP is wedged. Later arms never start (FREE stays 1), and even the resident firmware's CH0 `snap` fails. The DMA soft reset does not recover it; programming the PDI again does.

What has been tried, all with the same result:
- configuring with ISP_EN = 0 first, as the neon-mdf driver does (`RGB_CFG=idle`, the default), and with ISP_EN = 1 (`RGB_CFG=live`);
- CH2 alone, and CH0 + CH2 (`RGB_OUTPUTS=ch0ch2`), where CH0 does not start either;
- the resizer (preset 8) and the 640×360 crop with the resizer off (`RGB_MODE=crop`);
- DMA bursts of 64 beats and of 1 beat.

The ISP write master has 2 ID bits, and so does the path to the bus `npu` port. The hang needs an ILA on the ISP `m1` AW/W/B channels, or simulation of `isp_axi_top` with CH2 enabled.

This PDI feeds 1932-pixel lines, so it always reports `INPUT_STREAM_ERR=LONG_LINE`. It is also worth trying a `live-xilinx-isp-200k-crop` image, which crops the input to 1920×1080 in RTL; build it with `make APP=200k`.

When the app fails, it prints `LOG ISP DIAG` lines (control, DMA, IRQ, CH0/CH2 buffer state).

## Open points

- The byte order of the ISP RGB output (RGB or BGR) has not been checked on the board yet.
- The source of the tested PDI is not in the repository. The app base address (48 KiB at `0x0001_4000`, or 200 KiB at `0xC000_0000`) depends on the resident firmware built into the image. The boot banner shows which one it is.
- While the app runs, only CH2 is enabled (`OUTPUT_ENABLE = 4`): enabled ISP channels share backpressure, so CH0/CH1 must not block CH2. The previous setting is restored on exit.
