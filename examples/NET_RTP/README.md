# NET_RTP: camera → H.264 → RTP/UDP on the FX1 FPGA

Bare-metal firmware for the CVA6 (RV32IMC) on the FX1 FPGA image `h264_uart_app_cam_eth` (VP1902 board). The firmware:
- takes the IMX274 camera over MIPI CSI-2;
- encodes 720p H.264 with the SISLAB encoder;
- sends the stream as RTP/UDP through the FTEL Ethernet MAC, by default to `172.27.54.10:5004`.

A UART0 command protocol configures and starts everything.

The firmware is the `cpu_h264_uart_app_cam_eth_v5.img` that was board-tested on 2026-12-02, split into modules. Its source is `FX1/hw/fpga_eth/fw/tests/cpu_h264_uart_app.c` built with `FX1_APP_DDR FX1_APP_CAMERA FX1_APP_ETH`, together with `fw/eth/`.

## Why it is not a neon-mdf CMake example

The neon-mdf target `FX1_FPGA` is the new FX1 platform: UART0 at `0x040E_0000` and an XMODEM monitor. This firmware runs on the FU3-based demo PDI, which has UART0 at `0x440D_0000` and its own BOOT copier at `0x0001_FF00`. So it builds with its own `Makefile`, startup and linker script.

From neon-mdf it uses only:
- the reference MAC driver `components/driver/eth/platform/fx1/reference/eth_drv.c`;
- the FX1 register headers.

neon-mdf also has a file named `fx1_eth.h`, so `Inc/` must stay first on the include path. The Makefile does this.

## Modules

```
boot/   startup.S      reset, trap, stack, main; BOOT copier (.copier at 0x0001_FF00)
        app.ld         ISRAM 64 KiB at 0x0001_0000, app ≤ 0xFF00, no .data
Inc/    board.h  uart.h  proto.h  h264enc.h  pattern.h  camera.h  commands.h  fx1_eth.h  fx1_nal.h
Src/    main.c  board.c  uart.c  proto.c  h264enc.c  pattern.c  camera.c
        cmd_system.c  cmd_encode.c  cmd_eth.c  stream.c  autostream.c  fx1_eth.c  fx1_nal.c
tools/  fx1_eth_stream_ctl.py  fx1_uart_test.py  fx1_rtsp_relay.py  vivado_program_pdi.tcl
        bin_to_readmemh.py  run_demo.sh  run_fu3_bench.sh  run_cam_bench.sh  fx1_app_load.py
        h264_jtag_stream.py (encode order for fx1_uart_test.py, copied from FX1 scripts/h264)
docs/   uart_protocol.md (UART commands)   network.md (subscribe, RTSP, plain UDP, autostream)
```

| Module | Role | UART commands |
|---|---|---|
| `main.c` | Boot banner, command loop, dispatch; polls Ethernet while idle | — |
| `board.c/.h` | Memory map, MMIO, `mcycle`, DDR calibration status, host-writable regions, `delay_us` | — |
| `uart.c/.h` | UART0 driver (16550-style, polled), text log helpers | — |
| `proto.c/.h` | Packets: `FX1C` request, `FX1R` response, `FX1N` frame; command, flag and error codes | — |
| `h264enc.c/.h` | SISLAB 2.4.0 register map, encode configuration, encoder init, one frame per activation | — |
| `pattern.c/.h` | Moving test pattern, bit-exact with `tools/fx1_uart_test.py` | — |
| `camera.c/.h` | IMX274 over I2C (`axi_iic`), MIPI CSI-2 RX, `v_demosaic`, I420 writer, slot capture | `CAM_INIT`, `CAM_STATUS`, `CAM_WB`, `CAM_RAW` |
| `cmd_system.c` | System and memory | `PING`, `INFO`, `BAUD`, `WRITE`, `READ`, `MEMTEST`, `BOOT` |
| `cmd_encode.c` | Encode configuration and runs (store mode or UART stream) | `CFG`, `PATTERN`, `START`, `DUMP` |
| `cmd_eth.c` | Ethernet setup; plain-UDP fixed destination (`ETH_CFG` flags bit 0) | `ETH_INIT`, `ETH_CFG`, `ETH_STATUS`, `ETH_TEST` |
| `stream.c` | Continuous encode → NAL split → RTP/UDP, 90 kHz timestamps, two NAL areas | `STREAM` |
| `autostream.c` | `make auto`: streams with no host if UART0 is silent for 2 s after boot | — |
| `fx1_eth.c/.h` | VSC8531 PHY, MAC (`eth_drv.c`), ARP/ICMP/UDP, RTP (RFC 6184, FU-A), zero-copy DMA (`ETH_DMA_AXI_CFG = 0x33`), PHY loopback self-test | — |
| `fx1_nal.c/.h` | NAL unit splitter with the SISLAB NAL boundary repair | — |

## Memory layout (DDR window at 0x8000_0000)

| Address | Content |
|---|---|
| `0x8000_0000` | REFM: encoder reference frames |
| `0x8100_0000` | NAL output (two areas for STREAM) |
| `0x8200_0000` | Camera frame slots (I420) |
| `0x9000_0000` | Store region (START in store mode) |
| `0xA000_0000` | Ethernet rings, headers and descriptors; RTP payload is read from the NAL areas (zero-copy) |
| `0x1000_0000` | SYSRAM: BOOT staging |
| `0xffe0_0000` | Camera control: CSI-2 RX, v_demosaic, axi_iic, camera registers |

## Build

```
make          # build/net_rtp.{elf,img,mem,dump,map}: .img = BOOT image, .mem = 64 KiB ISRAM init
make auto     # build/net_rtp_auto.*: plain UDP to AUTO_DEST_IP:AUTO_DEST_PORT without a host
```

`riscv-none-elf-gcc` is taken from `PATH`, otherwise from `/opt/riscv-tools/xpack-riscv-none-elf-gcc-14.2.0-3/bin`.

## camera_bringup images (`PLATFORM=cam`)

The same firmware also runs on the camera_bringup images `live-xilinx-isp-h264-eth` and `live-xilinx-isp-h264-eth-190mhz`. These images have:
- the Xilinx CSI-2 RX, `v_demosaic`, `v_csc` and an I420 writer;
- SISLAB H.264 2.5.4;
- the FTEL MAC.

One such PDI is `/home/shared/fx1_fpga/runs/h264_v2.5.4/h264_190mhz_board_test.pdi`.

```
make PLATFORM=cam        # build/cam/net_rtp.{elf,bin,dump,map}
make PLATFORM=cam auto   # build/cam/net_rtp_auto.*: 1080p camera, plain UDP, no host (AUTO_FPS_MILLI)
```

| | fu3 (default) | cam |
|---|---|---|
| UART0 | `0x440D_0000` | `0x040E_0000` |
| Firmware | BOOT image in ISRAM (copier at `0x0001_FF00`) | UART app at `0xC000_0000` (≤ 200 KiB), data at `0xC004_0000`. Loaded by the resident camera firmware (`load` XMODEM, `run app`); `EXIT` (0x14) returns to it |
| Staging and WRITE window | SYSRAM `0x1000_0000` | Shared SRAM `0xC008_0000`–`0xC03F_FFFF` |
| DDR status | `0xFFFF_F000` | None (the bus has no such window; `ddr_ready()` = 1) |
| Camera | `camera.c`: IMX274 720p/1080p over `axi_iic`, continuous writer ring at `0xFFE3_0000` | `camera_xv.c`: the resident firmware runs IMX274 1080p30. `CAM_INIT` writes the demosaic/CSC setup again, and `CAM_WB` scales the CSC matrix columns. The I420 writer at `0x0821_0200` fills two slots, `0x8200_0000` and `0x8240_0000`: one is encoded while the other captures the next frame. No B frames, width 1920 |
| Encode time | PERF counters (100 MHz encoder) | `mcycle` around the activation, because the encoder may run at 190 MHz; PERF is only logged |

The writer packs 1080 rows, with Cb at `+0x1F_A400`. The encoder codes 1088 rows (SPARA2 crop 4) and, per the SISLAB guide, reads Cb at `+W*1088`. `cam_frame()` therefore moves the chroma planes to the coded offsets in place and repeats row 1079. `CFG` flag `CFG_FLAG_CAM_NOFIX` (32, tool option `--cam-nofix`) skips the move. `fx1_uart_test.py` reports PSNR for Y, U and V, so both layouts can be compared on the board.

```
tools/fx1_app_load.py --detach                     # load build/cam/net_rtp.bin, leave it in command mode
tools/fx1_uart_test.py --res 1920x1080 --frames 60 --no-pace --modes ionly,ip --deliver store --baud 1562500
tools/fx1_eth_stream_ctl.py --no-boot --source camera --cam-mode 1080p --res 1920x1080 --fps 30 \
    --dest-ip 172.27.54.10 --dest-lock --baud 1562500
tools/run_cam_bench.sh                             # all of the above; PDI=<pdi> programs it first
```

`run_cam_bench.sh` stops if another process, possibly another user's terminal, holds UART0.

Since 2026-12-09 the `xilinx-isp-h264-eth-190mhz` profile builds the FX1_0312 reference platform instead (`camera_bringup/create_camera_platform.tcl`, `m_fpt_fx1_board_top.pdi`). Its ISRAM holds the default fu3 build of this firmware with a PLIC/timer wrapper (`camera_bringup/fw/net_rtp_build.mk`), so nothing is loaded. On that image, use:

```
PDI=<m_fpt_fx1_board_top.pdi> ENC_HZ=190e6 tools/run_fu3_bench.sh   # program, boot banner, pattern/camera 720p+1080p, ETH
```

`ENC_HZ` (`fx1_uart_test.py --enc-hz`) gives the clock of the encoder PERF counter. The fu3 build times each frame with that counter, so encode ms and encoder fps assume 100 MHz unless it is set. The `achieved fps` figure is taken from the CPU wall clock and needs no correction.

## Run

What is needed:
- The PDI `builds/20261201_210025_h264_uart_app_cam_eth_viv2025.1_40977ed-dirty/m_fpt_fx1_board_top.pdi` (in `/home/buupq/fx1_fpga`). Its ISRAM holds the camera app without Ethernet, which accepts `BOOT`.
- UART0 on `/dev/ttyUSB0`.
- The board's Ethernet (172.27.54.13) cabled to the receiving PC (172.27.54.10).

```
tools/run_demo.sh                                   # BOOT build/net_rtp.img and stream (PDI loaded)
PDI=<…>/m_fpt_fx1_board_top.pdi tools/run_demo.sh   # program the PDI first (replaces the shared board's image)
printf S > /dev/ttyUSB0                             # stop the stream
```

`run_demo.sh` BOOTs the firmware and sends `ETH_INIT`, `ETH_CFG` (fixed destination), `CAM_INIT` 720p, `CFG` 1280×720 10 fps IP and `STREAM`, then exits. The board keeps streaming. The log is written to `/home/buupq/fx1_fpga/logs/<ts>_eth_rtsp_stream.log`.

To check Ethernet without a PC, run the PHY loopback self-test:
```
tools/fx1_eth_stream_ctl.py --boot build/net_rtp.img --loopback 200 --loopback-only
```

On the receiving PC (`sudo ufw allow 5004/udp` if needed):
```
gst-launch-1.0 udpsrc port=5004 caps="application/x-rtp,media=video,encoding-name=H264,clock-rate=90000,payload=96" \
    ! rtph264depay ! h264parse ! avdec_h264 ! videoconvert ! autovideosink sync=false
```

## How the split was checked (2026-12-02)

1. The configuration was resolved first: `#ifdef FX1_APP_DDR / FX1_APP_CAMERA / FX1_APP_ETH` set, `FX1_HOST_TEST` cleared, `FX1_APP_AUTOSTREAM` kept as an option. The resulting single file built **byte-identical** to the v5 image (md5 `b21d7911…`).
2. That file was cut into the modules above by a script. Function bodies were copied unchanged. The only changes:
   - `static` dropped on symbols shared between modules;
   - type names given to the shared structs (`app_cfg_t`, `app_run_t`, `cam_t`, `cap_t`);
   - MMIO helpers and `read_cycles` moved to `board.h` as `static inline`.
3. Per-function object code was compared with inlining and IPA disabled: 64 of 67 functions are identical. The other three differ only in:
   - `uart_hex`: the name of a local constant table;
   - `serve_one`: the label numbers of its switch jump table;
   - `cmd_stream`: one store to `stream_host_stop`, now kept because `autostream.c` reads it.
4. With normal `-O2` the image is 33,793 bytes, against 35,589 for v5, because there is less inlining across modules.

**Board run on 2026-12-02, 15:12–15:15** (`build/net_rtp.img`, md5 `facd96b8…`, PDI md5 `5818b739…`). Logs are in `/home/buupq/fx1_fpga/logs/20261202_1512*`.
- PHY loopback self-test: 200/200 frames byte-exact.
- `CAM_INIT` 720p: I2C errors 0, 12 frames in 0.2 s.
- Plain UDP to 172.27.54.10:5004 from the first frame: 10.0 fps, about 3.6 Mbit/s, `txerr` 0. The stream was left running.

The tools in `tools/` are copies from `FX1/hw/fpga_eth/scripts`. Only their paths were changed: the `fx1_uart_test` import, the logs folder, and the default BOOT image `build/net_rtp.img`.
