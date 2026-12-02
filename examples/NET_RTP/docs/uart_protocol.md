# H264 UART test app

The UART test app runs configurable H.264 encode tests on the board. You set the resolution, frame rate, duration, QP and input source on the host; the board encodes and sends the stream back over UART0.

The app has two parts:
- `fw/tests/cpu_h264_uart_app.c`, which runs on CVA6 and serves commands on UART0.
- `scripts/h264/fx1_uart_test.py`, the host tool that sends those commands.

The encoder always runs **I-only** (GOP M = N = 1), in SISLAB frame-by-frame mode with one frame per activation. This is the same register sequence as `cpu_h264_jtag_stream.c`.

## Quick start

```sh
cd FX1/hw/fpga && source config/env_fu3_base.sh
make cpu-h264-uart-app-fw                 # SYSRAM image firmware (up to CIF)
make cpu-h264-uart-app-ddr-fw             # DDR image firmware (up to 1920x1088)

# Board (image built with the app, see "Images"):
scripts/h264/run_h264_uart_test.sh run <builds/..._h264_uart_app_...> \
    --res 176x144 --fps 30 --duration 5 --baud 1562500
scripts/h264/fx1_uart_test.py --build <folder> --matrix 176x144:30:5,352x288:15:2 --baud 1562500
scripts/h264/fx1_uart_test.py --res 1280x720 --fps 5 --duration 10 --baud 1562500   # DDR image

# Without a board (host model on a pty):
make cpu-h264-uart-app-host-test          # DDR layout; H264_APP_HOST_DEFS= for SYSRAM
scripts/h264/fx1_uart_test.py --model --res 1280x720 --fps 5 --duration 10
```

### Common options

- `--res WxH` (or `qcif`, `cif`, `720p`, `1080p`).
  - Heights that are not a multiple of 16 are coded at the next multiple of 16, and SPS crop is set. For example, 1080 is coded as 1088 with a crop of 8 rows.
- `--fps`, `--duration`: the frame count is fps × duration. `--frames` overrides it.
- `--qp` (default 28) and `--dfcon` (default 1).
- `--source pattern|load|camera`:
  - `pattern` (default): the firmware generates a moving test pattern.
  - `load --input <video>`: ffmpeg scales the first `--slots` frames of the video to `--res`, and the tool writes them to the board over UART.
  - `camera`: reserved for the camera image.
  - In every case the source frames are looped for the whole duration.
- `--deliver store|stream`:
  - `store` (default): see "Delivery modes" below.
  - `stream`: sends each frame during the run.
- `--baud`: the UART rate for the test. The baud is 100e6 / (16 × divisor):
  - divisor 4 = 1,562,500 (recommended; about 150 KiB/s)
  - divisor 3 = 2,083,333 (unreliable on this board)
  - divisor 6 = 1,041,667
  - divisor 54 = 115,200, which is the boot rate
  - The tool always connects at 115200, switches with BAUD, and switches back at the end.
- `--no-pace`: encode back to back to measure the encoder's maximum frame rate.
- `--allow-late`: late frames do not fail the test.
- `--min-psnr`: minimum PSNR-Y to pass (default 30 dB).
- `--memtest ADDR:BYTES`: memory test before the cases, e.g. `0x80000000:0x4000000` for DDR.
- `--boot <.img>`: loads new firmware over UART and restarts it, so firmware changes need no new PDI.
- `--build <folder>`: records the build folder and PDI md5 in the log.

### Delivery modes

- **store** (default): the board encodes at the requested frame rate into board memory. After the run, DUMP reads the frames out over UART at whatever speed UART allows. UART speed never limits the frame rate.
  - SYSRAM image: the store is the ~0.9 MiB NAL region. That holds about 8 s of QCIF at QP 28, or about 2 s of CIF.
  - If the store fills, the run stops with STORE_FULL and the frames stored so far are still dumped.
  - DDR image: the store is 256 MiB.
- **stream**: each frame is sent right after it is encoded, so UART limits the frame rate. For example, 115200 baud is about 11 KB/s, which is fewer than 4 QCIF frames per second at QP 28.

## Board results (2026-11-27, `h264_uart_app_rxfix`)

**UART PING sweep**, 20 PINGs at each divisor, run through the CP2102N on `/dev/ttyUSB0`:

| Divisor | Baud | PINGs OK |
|---|---|---|
| 54 | 115,200 | 20/20 |
| 27 | 231,481 | 20/20 |
| 12 | 520,833 | 20/20 |
| 6 | 1,041,667 | 20/20 |
| 4 | 1,562,500 | 20/20 |
| 3 | 2,083,333 | 2/20 |
| 2 | 3,125,000 | 0/20 |

Use divisor 4.

**Encode runs** (I-only, QP 28, store mode, logs in `logs/old/20261127_1515*_uart_test_*`):

| Source | Case | Frames | PSNR-Y | Encoder capacity |
|---|---|---|---|---|
| pattern | QCIF 30 fps 5 s | 150/150 | 52.6 dB | 419 fps |
| pattern | CIF 15/30 fps 2 s | all frames | 51.7 dB | 104.5 fps |
| claire (`--source load`) | QCIF 30 fps 5 s | all frames | 40.9 dB | — |
| claire (`--source load`) | CIF 30 fps 1 s | all frames | 43.8 dB | — |

No frame was late in any run. DUMP runs at about 150 KiB/s.

### NAL repair

The SISLAB NAL packer bug occurs in every GOP mode. At some frame boundaries, the next start code and the first three NAL/slice-header bytes come out as zeros. The previous chunk then ends in zero bytes, and the next chunk starts at header byte 4.

`fx1_uart_test.py` restores start code + 3 bytes by frame type. In a closed GOP those bytes are constant, because frame_num restarts at every IDR:

| Frame type | Restored bytes |
|---|---|
| I (IDR) | `65 88 80` |
| P | `41 9a 00` |
| B | `01 9e 00` |

The same values are learned from the intact boundaries of the stream and cross-checked. A conflict, or a chunk that does not end in zeros, leaves the boundary `BAD`. Only zeros may follow the RBSP stop bit, so stripping them is safe.

- `--no-repair` turns the repair off.
- Repaired boundaries are listed in `frames.csv`, with the raw chunks kept in `stream_raw.h264`.
- In the board runs, 0–40 % of boundaries were repaired, depending on size and mode. After repair, every frame decoded at full PSNR.

### GOP modes (`--modes`)

| Mode | M / N | Encode order (frame-by-frame mode) |
|---|---|---|
| `ionly` | 1 / 1 | I I I … |
| `ip` | 2 / 2 | I P I P … |
| `ipb` | 4 / 2 | I P B P I … |
| `ipb8` | 8 / 2 | I P B P B P B P I … |
| `gopN` | N / 2 (`gop1` = 1 / 1) | One I every N frames, N = 1..15 |
| `gopfps` | fps / 2 | `gopN` with N = fps, at most 15 |

The RTL limits on the GOP:
- M (the I-to-I distance) is a 4-bit field, so M ≤ 15.
- For M > 1 it requires N = 2. Every GOP with M ≥ 3 therefore contains B frames, and there is no I P P P… GOP.
- For example, `gop10` in display order is I B P B P B P B P P.
- One I per second works up to 15 fps; at 30 fps, `gopfps` gives 2 I per second.
- B frames cost about 40–55 % more encoder cycles than I frames.
- **B frames are large on this encoder.** On the board (2026-11-30, camera 720p, `sdk/logs/20261130_222421_gop_camera_b_board_summary.log`) a frame took:
  - I: about 33 KB, 88 ms;
  - P: about 8 KB, 83 ms;
  - B: about 25 KB, 137 ms.

  B frames are about 3x the size of P frames, the opposite of the usual behaviour. A long GOP with many B frames may therefore not save bitrate. An I P P P GOP would be better, but the RTL does not support it.

Each case runs once per mode.
- For inter modes, the host writes the encode-order table (u16 display index per activation, `encoding_order()` as in `h264_jtag_stream.py`) to the staging area. CFG `flags` then carries M in bits 11:8 and N in bits 15:12, with bit 2 set to mark the table.
- The source frames loop over the slots by display index.
- At the end the log prints an "EVALUATION per frame type" table. For each of I, P and B it shows:
  - frames (= slice NALs)
  - average KB
  - encoder ms
  - repaired boundaries
  - NAL fail (boundaries that could not be repaired)
  - frames decoded below `--min-psnr`
  - frames not decoded
- Board results (DDR image) are in `logs/20261127_161701_uart_test_matrix.log` (pattern, QCIF–1080p × 4 modes) and `logs/20261127_162058_uart_test_matrix.log` (claire). All cases PASS with 0 NAL fail.

## Outputs

Each run writes `$FX1_LOGS_ROOT/<timestamp>_uart_test_<case>.log` (default `/home/buupq/fx1_fpga/logs`), with a sibling folder of the same name.

The log contains:
- a README block on how to rerun
- the build folder and PDI md5
- per-case JSON
- a SUMMARY table
- the final `RESULT: PASS|FAIL`

Files in the folder. A matrix run has one sub-folder per case, plus the shared `uart_text.log` and `uart_raw.bin`.

| File | Content |
|---|---|
| `stream.h264` | Annex-B stream, all frames |
| `frames.csv` | per frame: bytes, encoder cycles/ms, start/done time on the board, late flag, source slot |
| `psnr.csv` | PSNR-Y per decoded frame against the source frame |
| `summary.json` | case result (see the fields below) |
| `uart_text.log`, `uart_raw.bin` | the firmware's text lines and every received byte |
| `nal_<n>.bin.bug` | frames whose NAL does not start with a start code |

`summary.json` fields:
- frames
- KB/frame and bitrate
- `encoder_fps_capacity` (= 100 MHz / average encoder cycles)
- late frames
- achieved fps
- PSNR
- verdict

A case passes when all of the following hold:
- the START status is OK
- every frame was received with good checksums and start codes
- ffmpeg decodes the same number of frames
- PSNR-Y ≥ `--min-psnr`
- no frame was late, unless `--allow-late`

## Protocol

All integers are little-endian. `sum` is the 32-bit additive sum of every byte after the 4-byte magic.

```
host -> fw  "FX1C" cmd:u8 seq:u8 len:u16 payload[len] sum:u32
fw -> host  "FX1R" cmd:u8 seq:u8 len:u16 status:u32 data[len-4] sum:u32
fw -> host  "FX1N" 24:u16 0:u16 frame bytes enc_cycles t_start t_done flags  nal[bytes] sum:u32
```

Notes:
- Text lines (`LOG ...\r\n`) may appear between packets.
- Times in `FX1N` are mcycle >> 10 since START. One tick is 10.24 µs.
- `flags` bit 0 means the frame finished after the next frame's start time (late).
- In `FX1R`, `len` counts the status word.

| cmd | Name | Payload | Response data |
|---|---|---|---|
| 0x01 | PING | — | magic `FX1A` 0x41315846, version, clock Hz, flags (bit 0 = DDR) |
| 0x02 | INFO | — | flags, REFM addr/size, NAL addr/size, CMB addr/size, store addr/size, staging addr/size, max W, max H, timestamp shift |
| 0x03 | BAUD | divisor:u32 | divisor. The response goes out at the old rate; then the firmware switches. |
| 0x04 | CFG | see below | frame bytes, slot stride, CMB base, max slots, frame period cycles |
| 0x05 | PATTERN | — | cycles taken to generate the `slots` frames into CMB slots |
| 0x06 | START | — | frames done, NAL bytes, sum of encoder cycles (lo, hi), max cycles, late frames, wall time (ticks), store bytes used. STREAM sends one `FX1N` per frame before this response. |
| 0x07 | DUMP | first:u32 count:u32 | count. One `FX1N` per stored frame comes before this response. |
| 0x10 | WRITE | addr:u32 data[] | bytes. Data is written to SYSRAM or DDR while it is received. |
| 0x11 | READ | addr:u32 bytes:u32 (≤ 32768) | the memory |
| 0x12 | MEMTEST | addr:u32 bytes:u32 seed:u32 | errors, first bad address, bad value, write cycles, read cycles |
| 0x13 | BOOT | bytes:u32 sum:u32 | sum. The image must first be written to staging 0x1000_0000 with WRITE. |

CFG payload (28 bytes), in order:
- `width:u16`, `height:u16`: the coded size, a multiple of 16
- `fps_milli:u32`
- `frames:u32` (≤ 65535)
- `qp:u8`
- `source:u8`
- `deliver:u8`
- `slots:u8`
- `dfcon:u32`
- `spara2:u32`: crop in bits 16:6
- `flags:u32`: bit 0 = one LOG line per frame, bit 1 = no pacing

CFG validation:
- The size must fit the image layout.
- STREAM needs 4 × frame bytes of NAL scratch.
- STORE needs 16 × frames + 2 × frame bytes.
- If the size or slot count does not fit, CFG returns BAD_CFG with the maximum slot count and maximum size. The tool then retries with fewer slots.

Error codes are 0xdead08xx. The names are listed in `ERRORS` in `fx1_uart_test.py`.

### Pacing

Frame *i* starts no earlier than t0 + i × period. Each frame's start and done times are reported, so you can compare encoder time and deadline misses against the requested frame rate. Sending any byte to the board during START aborts the run after the current frame.

### Firmware reload (BOOT)

The top 256 bytes of ISRAM (0x0001_ff00, `fw/startup/cva6_h264_app.S`) hold a copier. Every app image links the same copier, and an app image never reaches that area.

The BOOT sequence:
1. The firmware checks the staged image's checksum.
2. It replies.
3. It jumps to the copier.
4. The copier copies the image into ISRAM, runs `fence.i`, and restarts at 0x0001_0000. The restarted firmware runs at 115200 baud.

`make cpu-h264-uart-app-fw` also writes `<name>.img`: the binary without the copier, which is what `--boot` sends.

## Images

Build each image with `FX1_UART_RX_FILTER_FIX=1 source config/env_fu3_base.sh`; see "FU3 UART RX bug" below.

| Image | Hardware | Firmware | Build |
|---|---|---|---|
| `h264_uart_app_rxfix` | JTAG + H264 (SYSRAM only) | `make cpu-h264-uart-app-fw` | `FX1_IMAGE=h264_uart_app_rxfix FX1_H264_FW_MEM=build/fw/cpu_h264_uart_app/cpu_h264_uart_app.mem vivado -mode batch -source scripts/h264/vivado_build_h264_jtag_stream.tcl -tclargs build/vivado/h264_uart_app_rxfix 6` |
| `h264_uart_app_ddr` | + PL DDR4 C2 (`FX1_DDR4`, `docs/address_map.md`) | `make cpu-h264-uart-app-ddr-fw` | `FX1_DDR4=1 FX1_IMAGE=h264_uart_app_ddr FX1_H264_FW_MEM=build/fw/cpu_h264_uart_app_ddr/cpu_h264_uart_app_ddr.mem vivado ... -tclargs build/vivado/h264_uart_app_ddr 4` |

Archive a build with:

```
FX1_IMAGE=<image> FX1_FW_DIR=<fw dir> FX1_BUILD_LOG=build/logs/vivado_<image>_build.log scripts/h264/run_h264_jtag_board.sh archive
```

On the DDR image:
- PING and INFO report flags = 3 (DDR image, calibrated). If DDR is not calibrated, the tool prints a warning and DDR commands return DDR_NOT_READY.
- Check the DDR first with `--memtest 0x80000000:0x4000000`.

## Memory layouts

| | SYSRAM image (default) | DDR image (`-DFX1_APP_DDR`) |
|---|---|---|
| BOOT staging | 0x1000_0000, 64 KiB | 0x1000_0000, 64 KiB |
| REFM | 0x1001_0000, 512 KiB | 0x8000_0000, 16 MiB |
| CMB slots | 0x1009_0000, 512 KiB (QCIF 12, CIF 3) | 0x8200_0000, 224 MiB (720p 160, 1080p 74) |
| NAL scratch (STREAM) | 0x1011_0000, 960 KiB | 0x8100_0000, 16 MiB |
| STORE | same region as the NAL scratch | 0x9000_0000, 256 MiB |
| Max size | 352x288 | 1920x1088 |

In both layouts:
- CMB slots are spaced at the frame size rounded up to 4 KiB.
- The store holds a table of 16 bytes per frame first, then the NAL data, with each frame aligned to 64 bytes.

## FU3 UART RX bug and the FPGA fix

`make cpu-uart-app-sim` found a receive bug in the FU3 UART IP. In `logical/m_fpt_uart_receiver.sv`, the majority-vote filter is cleared on every RX edge:

```
iFilterClear = iBaudStepD || iBaudCountClear || i_rx_fledge || i_rx_poedge
```

If a 1→0 bit boundary reaches the receiver just before the bit is captured (`iBaudStepD`), the 1 is lost, and every received bit becomes `bit[i] & bit[i+1]`. For example, "FX1C" `46 58 31 43` arrives as `02 08 10 01`.

Whether a byte is hit depends on the phase of its start edge relative to the UART's free-running baud tick:
- In simulation the host is clock-synchronous, so a whole packet is either all good or all bad.
- On the board the phase changes from byte to byte, so some bytes are corrupted at any baud rate.

`FX1_UART_RX_FILTER_FIX=1 source config/env_fu3_base.sh` builds an FPGA-only copy of the exported UART in `build/deps/uart_rxfix`. The copy removes the two edge terms; the filter is still cleared every bit. `UART_PATH` then points at it. The UART IP repository is unchanged, and the bug should be reported to the UART IP owner.

The UART app images should be built with this setting. With the fix, `make cpu-uart-app-sim` passes; without it, the sim stops at the second command.

## Tests

- **`make cpu-h264-uart-app-host-test`**: builds the firmware natively against a modelled bus: SYSRAM, DDR, UART on a pty, and a behavioural H264 with about 2490 cycles per macroblock that outputs fake NAL. `fx1_uart_test.py --model` starts the model and runs the full protocol, including BOOT, MEMTEST and matrices.
- **`make cpu-uart-app-sim`**: VCS with the real CVA6, bus and UART0 RTL, using firmware that boots at divisor 6. It checks:
  - banner, PING, INFO, MEMTEST, error paths
  - BAUD to divisor 3, then WRITE/READ of back-to-back bytes at 2.083 Mbaud through the polled RX path
  - BOOT through the copier
  - The H264 IP is the error stub here, so CFG and START are not run.
