# h264enc: SISLAB H.264 encoder driver

Driver for the SISLAB H.264 2.4.0 hardware encoder (main profile, CAVLC, I420 in, Annex-B out) as used on the FX1 VP1902 FPGA board. It runs bare metal on the FX1 CVA6 (RV32, polled) and on Linux through UIO. The core has no malloc, no libc and no OS calls; all state lives in caller-allocated structs, and hardware access goes through a small HAL. Every file carries the `h264enc` prefix, so `sed s/h264enc/h265enc/g; s/H264ENC/H265ENC/g` gives a consistent tree for a future driver. Encoder cost is about 2420 cycles per macroblock (QCIF I frame: 2.4 ms at 100 MHz).

| File | Content |
|---|---|
| `h264enc.h` / `.c` | Public API: init, config (validated), start (WA2 soft reset, REFM clear), encode_frame (one activation: IRQ or polling, PERF snapshot), stop, GOP order, buffer sizes, error codes |
| `h264enc_regs.h` | Register offsets, bit fields, field macros |
| `h264enc_hal.h` | HAL ops: registers, time, optional IRQ, DMA memory, barrier |
| `h264enc_hal_fx1.h` / `.c` | FX1 bare metal: MMIO at 0x0830_0000, mcycle time, SYSRAM/DDR buffers |
| `h264enc_hal_linux_uio.h` / `.c` | Linux: `/dev/uioN` registers + IRQ, `/dev/mem` O_SYNC DMA region |
| `h264enc_workaround.h` / `.c` | Fixes for IP bugs: WA1 NAL repair, WA2 idle soft reset, WA3 NAL slack |
| `h264enc_debug.h` / `.c` | Checks only: error/config text, register decode and dump, NAL scanner, WA1/WA3 probes (`H264ENC_DEBUG=0` removes it) |
| `h264enc.mk` | Source lists and flags for other projects |
| `h264enc_integration.md` | Integration details: memory layout, HAL porting, sequence, PERF, IRQ vs polling |

Examples, tests, the FX1 board programs and their Makefile are in `../../examples/encode/`.

## Build

```sh
cd /home/buupq/fx1_fpga/sdk/examples/encode
make && make test          # host library + unit tests
make rv32                  # FX1 (riscv-none-elf-gcc, rv32imc, freestanding)
make aarch64               # Linux (UIO HAL + example)
make fx1-uart-app fx1-selftest   # FX1 BOOT images
```

In another project: `include .../sdk/video/encode/h264enc.mk`, then add `$(H264ENC_SRCS)` plus `$(H264ENC_HAL_FX1)` or `$(H264ENC_HAL_LINUX)` to the sources and `$(H264ENC_INC)` to `CFLAGS`.

## Usage

```c
h264enc_hal_fx1_init(&hal, &fx1, 0, 0, H264ENC_FX1_F_DDR);      /* or h264enc_hal_uio_open() */
h264enc_init(&enc, &hal);
h264enc_cfg_init(&cfg, 1280, 720);  cfg.frames = 60;  cfg.gop_m = cfg.gop_n = 2;   /* IP */
if (h264enc_config(&enc, &cfg)) return;                         /* h264enc_dbg_check_cfg() says why */
h264enc_wa1_init(&wa, hold, hold_cap, H264ENC_WA1_F_DEFAULT, emit, out);
h264enc_start(&enc, refm_addr);                                 /* 3 frames of REFM */
while (h264enc_next_frame(&enc, &fi) == H264ENC_OK) {
    h264enc_encode_frame(&enc, cmb_base + (fi.display % slots) * stride, nal, nal_cap, fi.final, &st);
    h264enc_wa1_push(&wa, nal_cpu_ptr, st.nal_bytes, fi.type);  /* repaired stream -> emit() */
    nal = h264enc_wa3_next_nal(nal, st.nal_bytes);              /* or reuse one buffer */
}
h264enc_wa1_finish(&wa);
h264enc_stop(&enc);
```

DMA addresses are 32-bit (below 4 GB; on the VP1902 under Linux, DDR_LOW0 below 2 GB). Sizes: `h264enc_refm_bytes()`, `h264enc_nal_cap_bytes()` (includes the WA3 slack), `h264enc_cmb_stride()`.

## Known issues (details in `h264enc_workaround.h`)

- **WA1 NAL packer bug**: when slice data ends inside a 32-bit word, the next start code + 3 header bytes are zeroed and STM_LEN is one word short (about 40 % of I frames, P and B too). Always pass the output through `h264enc_wa1_*`, which restores them.
- **WA2 soft reset**: `h264enc_start()` pulses the idle soft reset before each sequence, otherwise state leaks between sequences.
- **WA3 NAL DMA overrun**: in about 44 % of activations the DMA writes exactly 512 B past STM_LEN * 4, whether WA1 broke the activation or not (board self-test, 115 of 260, never more). Keep at least `H264ENC_NAL_SLACK` (1 KiB) free after every NAL area.
- `h264enc_debug.h`: `h264enc_strerror()`, `h264enc_dbg_dump_regs()`, `h264enc_dbg_scan_nal()` and the WA1/WA3 probes, via a print callback (no printf needed).

## Verification status (2026-11-30)

- Host unit tests (`make test`): WA1 is byte-identical on the 9 FX1 board samples, in copy and reference mode. It also gives the same output as the reference `nal.c` in 2736 differential runs. GOP order matches the FX1 golden data, and a mock HAL checks the register sequence against the board-proven FX1 order.
- Cross builds are `-Wall -Wextra -Werror` clean: rv32imc (riscv-none-elf-gcc 14.2), aarch64 (Vitis 2025.2 gcc; with `/usr/bin/aarch64-linux-gnu-gcc` only the core builds, because it has no libc).
- Without the board: the SDK port of the FX1 UART app gives the same results as the original firmware on the FX1 host model (21 cases). The self-test dry run replays recorded board chunks and all 6 cases PASS.
- RTL co-simulation passes: the SDK (IRQ mode) drove the encoder RTL in xsim, QCIF I-only. Its raw output is byte-identical to the FX1 board stream, and the WA1 output decodes 2/2 frames. Log: `/home/buupq/fpga_h264_linux/sim/runs/20261130_105335_sdk_h264enc_cosim/`.
- FPGA board: the images are built and archived in `/home/buupq/fx1_fpga/sdk/builds/`, but have not run on the board yet. The commands are in `../../examples/encode/README.md`; logs go to `/home/buupq/fx1_fpga/sdk/logs`.
