# Video codec drivers (`components/driver/video`)

```text
video/
  neon_video.h                Neon video driver API: encoder handle API, decoder declared (NOT_SUPPORTED)
  neon_video_device.h         instances NEON_VIDEO_ENC0 / NEON_VIDEO_DEC0, encoder windows from Kconfig
  platform/fx1/neon_video.c   FX1 backend: thin wrapper over h264enc + h264enc_hal_neon_fx1
  tests/host/                 host test of neon_video.c with a mock encoder HAL (make test)
  CMakeLists.txt              neon_mdf_h264enc (alias neon_mdf::h264enc), CONFIG_NEON_MDF_H264ENC;
                              neon_video.c into neon_mdf_driver, CONFIG_NEON_MDF_DRIVER_VIDEO
  Kconfig                     menu "FTEL FX1 video stack"
  encode/                     h264enc: driver for the SISLAB H.264 2.4.0 encoder (FX1 H.264 SDK)
    h264enc.[ch], h264enc_regs.h, h264enc_hal.h        core: config, start, encode_frame, GOP order
    h264enc_workaround.[ch]                              WA1 NAL repair, WA2 idle reset, WA3 NAL slack
    h264enc_debug.[ch]                                   error text, register dump, NAL scanner (optional)
    h264enc_hal_fx1.[ch]                                 HAL of the FX1 FPGA H.264 images (own startup)
    h264enc_hal_linux_uio.[ch]                           Linux UIO HAL (not built here: needs POSIX)
    h264enc_hal_neon_fx1.[ch]                            NEW: HAL on the Neon FX1 BSP (this repository)
    h264enc.mk, README.md, h264enc_integration.md        SDK build fragment and documentation
  decode/README.md            placeholder (no decoder yet)
```

## Neon video driver (`neon_video.h`)

The Neon-style API over `encode/`, presented like the other drivers (`uart/neon_uart.h`): a
caller-owned handle with driver-owned fields, `init` / `set_config` / `start` / `stop` / `deinit`,
`neon_status_t` results, the cause of the last failure in `neon_video_enc_get_error()`, and a
callback for the output. It does not duplicate the encoder logic: every call maps onto `h264enc_*`
(table below). The h264enc context, the Neon FX1 HAL and the WA1 assembler live in a static context
per instance in `platform/fx1/neon_video.c`, like the FU2 UART backend; `neon_video.h` does not
include any `h264enc` header.

- **Build**: `CONFIG_NEON_MDF_DRIVER_VIDEO=y` (menu "FTEL FX1 video stack"; it selects
  `CONFIG_NEON_MDF_H264ENC`). `platform/fx1/neon_video.c` is compiled into `neon_mdf_driver`, which
  then links `neon_mdf::h264enc`; the application only includes `"video/neon_video.h"`. FX1 family
  only. Size (riscv-none-elf-gcc 14.2, `-O2`, rv32imafc): 5.1 KiB of text, 536 bytes of `.bss`, plus
  h264enc; unused functions are dropped by `--gc-sections`.
- **Instance**: `NEON_VIDEO_ENC0`, registers at `NEON_VIDEO_ENC0_REG_BASE`
  (`CONFIG_NEON_MDF_H264ENC_REG_BASE`, default `0x0830_0000`), DMA offset
  `NEON_VIDEO_ENC0_DMA_BASE` (`CONFIG_NEON_MDF_H264ENC_DMA_BASE`). Addresses in the API are CPU
  addresses; the backend converts them and calls `fx1_dma_prepare()` / `fx1_dma_complete()` for the
  input and output of each frame.
- **Output**: with `neon_video_enc_register_callback()`, every frame goes through the WA1 repair and
  the callback receives the repaired Annex-B stream, one frame late (WA1 holds a chunk); the last
  frame of a sequence is delivered by its own encode call, an early end by `neon_video_enc_stop()`.
  `hold_buffer` (copy mode) lets one output buffer be reused; without it, alternate two output
  buffers. Without a callback the raw chunk stays at `output_addr` (`info.size_bytes`) and the WA1
  repair is the caller's job.
- **Buffers**: `neon_video_enc_calculate_buffers()` gives the I420 frame size and the 4 KiB stride,
  the reference area (3 frames, in the configuration), and the recommended output buffer (4 frames
  + 1 KiB WA3 slack). Input frames 16-byte aligned, reference 16-byte, output 4-byte (4 KiB / 4 KiB
  / 64 bytes recommended). Keep nothing live right after an output buffer (WA3).
- **Blocking**: polled by default. `encode_frame` waits up to `timeout_ms` (default 2 s);
  `yield_callback` (e.g. `vTaskDelay`) is called between register polls. Where the image routes the
  encoder interrupt (FX1 FPGA camera Profile 1, PLIC source 5), `irq_arm` + `irq_wait` (both set)
  switch the wait to SCON.GIE: the task sleeps in `irq_wait` (e.g. `ulTaskNotifyTake`) and the
  caller's PLIC handler reads STAT (offset 0x04, acknowledges the level line, SISLAB HW spec 4.4)
  and wakes it; the driver reads STAT again afterwards. One task owns the handle; nothing is
  ISR-safe. `neon_video_enc_start()` clears the reference area with the CPU (1920x1072 about
  1.6 s on the FPGA): run it at a background priority (examples/NET_CAM_H264).
- **Decoder**: `neon_video_dec_*` has the same handle pattern (`init`, `set_config`, `start`,
  `decode_frame`, `stop`, `deinit`) but no FX1 platform has a decoder: every call returns
  `NEON_NOT_SUPPORTED` and `neon_video_dec_get_state()` returns `NEON_VIDEO_DEC_STATE_RESET`.

### Call sequence

```c
#include "video/neon_video.h"

static uint8_t hold[256U * 1024U];                    /* largest frame (copy mode) */

static neon_status_t on_stream(void *context, const uint8_t *data, uint32_t size_bytes) {
    /* repaired Annex-B bytes, valid during the call: packetize, store, ... */
    return NEON_OK;
}

static void wait_tick(void *context, uint32_t delay_us) {
    vTaskDelay(1);                                     /* or NULL: busy-wait */
}

neon_video_enc_handle_t enc;
neon_video_enc_config_t config;
neon_video_enc_buffers_t buffers;
neon_video_enc_frame_order_t next;
neon_video_enc_frame_info_t info;

neon_video_enc_get_default_config(&config);           /* 1080p (1088 + crop 8), QP 28, I only */
config.width = 1280U;
config.height = 720U;
config.crop_bottom = 0U;
config.gop_m = NEON_VIDEO_ENC_GOP_IP_M;
config.gop_n = NEON_VIDEO_ENC_GOP_IP_N;
config.sequence_frames = 300U;                        /* the last one carries end-of-stream */
neon_video_enc_calculate_buffers(&config, &buffers);
config.reference_addr = REF_BASE;                     /* >= buffers.reference_size_bytes */
config.reference_size_bytes = buffers.reference_size_bytes;
config.hold_buffer = hold;
config.hold_size_bytes = sizeof(hold);
config.yield_callback = wait_tick;

neon_video_enc_init(&enc, NEON_VIDEO_ENC0);           /* no hardware access */
neon_video_enc_set_config(&enc, &config);             /* validates, no hardware access */
neon_video_enc_register_callback(&enc, on_stream, NULL);
neon_video_enc_start(&enc);                           /* WA2 reset, clears the reference area */
while (neon_video_enc_get_next_frame(&enc, &next) == NEON_OK) {
    uint32_t input = SLOT_BASE + slot_of(next.display_index) * buffers.frame_stride_bytes;
    if (neon_video_enc_encode_frame(&enc, input, OUT_BASE, buffers.output_size_bytes, &info) != NEON_OK) {
        /* neon_video_enc_get_error(&enc): HARDWARE/TIMEOUT/OUTPUT_SIZE leave ERROR -> start again */
        break;
    }
    /* info.order.frame_type, info.size_bytes, info.cycles, info.timestamp_90khz, info.flags */
}
neon_video_enc_stop(&enc);                            /* delivers what WA1 still holds */
neon_video_enc_deinit(&enc);
```

`get_next_frame` returns `NEON_ERROR` with `NEON_VIDEO_ERROR_SEQUENCE_DONE` after the last frame.
With B frames (`gop_m` > 2) the display order differs from the encode order: the source frame of
`next.display_index` must already exist (camera slots, as in the FX1 UART test app).

### Mapping onto `h264enc`

| `neon_video_*` | `h264enc_*` |
|---|---|
| `enc_get_default_config` | `h264enc_cfg_init(1920, 1080)` + fps 30, 65535 frames per sequence |
| `enc_calculate_buffers` | `h264enc_frame_bytes`, `_cmb_stride`, `_refm_bytes`, `_nal_cap_bytes`, `h264enc_wa1_hold_bytes` |
| `enc_init` | `h264enc_hal_neon_fx1_init(reg_base, dma_base)` + `h264enc_init` |
| `enc_set_config` | config -> `struct h264enc_cfg` (`crop_bottom / 2`, `H264ENC_DFCON(enable, alpha, beta)`, `timeout_ms * 1000`, `use_irq` = both `irq_arm`/`irq_wait` set), `h264enc_hal_neon_fx1_add_region(reference)`, `_set_yield`, `_set_irq`, `h264enc_config` |
| `enc_register_callback` | emit function of `h264enc_wa1_init` |
| `enc_start` | `h264enc_start(dma(reference_addr))` (WA2 reset inside) + `h264enc_wa1_init(hold, H264ENC_WA1_F_DEFAULT)` |
| `enc_get_next_frame` | `h264enc_next_frame` |
| `enc_get_frame_type` | `h264enc_frame_type` |
| `enc_encode_frame` | `h264enc_next_frame` (final flag), `fx1_dma_prepare`, `h264enc_encode_frame(dma(input), dma(output), size, final)`, `fx1_dma_complete`, `h264enc_wa1_push` (+ `h264enc_wa1_finish` after the last frame) |
| `enc_stop` / `enc_deinit` | `h264enc_wa1_finish` + `h264enc_stop` (only if a sequence was started) |
| `enc_get_stats` | `struct h264enc_frame_stats` totals + `struct h264enc_wa1` counters |
| `dec_*` | none: `NEON_NOT_SUPPORTED` |

Status of each `h264enc` error: `ERR_PARAM`, `ERR_CFG`, `ERR_ALIGN` -> `NEON_INVALID_PARAM`;
`ERR_TIMEOUT`, `ERR_BUSY_STUCK` -> `NEON_TIMEOUT`; `ERR_MEM` -> `NEON_NOT_MAPPED`; the others ->
`NEON_ERROR`. The cause is kept as `neon_video_error_t` (`neon_video_error_to_string()`);
`neon_video_status_to_string()` names a `neon_status_t`.

### Host test

```sh
make -C neon-mdf/components/driver/video/tests/host test       # gcc, -Wall -Wextra -Werror (+ strict on the wrapper)
make -C neon-mdf/components/driver/video/tests/host sanitize CC=clang   # ASan + UBSan
```

`neon_video.c` and the real `h264enc.c` / `h264enc_workaround.c` run against
`mock_h264enc_hal_neon_fx1.c`, which replaces the Neon FX1 HAL with a register model of the encoder
(soft reset, activations, completion, BUSY, STM_LEN, PERF). It writes made-up Annex-B chunks and can
reproduce the WA1 boundary bug, so the test checks that the callback output equals the stream a
bug-free encoder would give, plus the register values, GOP order (I/P and B), errors and states.
Buffers are mapped below 4 GiB (`MAP_32BIT`), so it needs Linux x86-64.

## Origin

`encode/` and `decode/` are a copy of the FX1 H.264 SDK tree `sdk/video` (workspace repository
`fx1_fpga`, commit `db4604a`, 2026-11-30). Every SDK file is unchanged (md5 identical); keep it that
way so that the SDK and this copy can be compared and updated with a plain copy. The SDK's own
documents (`encode/README.md`, `encode/h264enc_integration.md`) still refer to its examples and
paths (`sdk/examples/encode`); they are not part of this repository.

The SDK keeps its own naming and style: every file and symbol starts with `h264enc_`
(`sed s/h264enc/h265enc/g` gives a future H.265 driver), K&R function braces. This is the same
exception as the imported Ethernet reference core; `encode/` is listed in `.clang-format-ignore`.
The SISLAB IP itself (RTL, documents) is proprietary and is not in this repository: only our driver
for it is.

## Changes against the SDK

One file pair added, nothing edited:

| File | Why |
|---|---|
| `encode/h264enc_hal_neon_fx1.[ch]` | The SDK's `h264enc_hal_fx1.c` targets the FX1 FPGA H.264 firmware: fixed SYSRAM `0x1000_0000` and DDR4 `0x8000_0000..0xFFFF_EFFF` windows, a DDR status page at `0xFFFF_F000`, `mcycle` at a fixed 100 MHz and busy waits. On the Neon BSP the time base is `fx1_mtime()` at `FX1_MTIME_HZ` (CLINT 20 MHz on the VP, `mcycle` 100 MHz on `FX1_FPGA`), the memory map differs (VP DDR `0x8000_0000..0x9FFF_FFFF`, no status page) and a FreeRTOS task should sleep between register polls. The new HAL takes the register window, the CPU address of DMA address 0 and up to 4 DMA regions as parameters, uses `fx1_mtime()`, calls an optional yield hook from `delay_us()` and uses `fx1_mb()` as barrier. Polled by default; `h264enc_hal_neon_fx1_set_irq()` installs the caller's interrupt hooks (`neon_video_enc_config_t.irq_arm/irq_wait`) on an image that routes the encoder interrupt (FX1 FPGA camera Profile 1: PLIC source 5; the caller's handler reads STAT to lower the level line, examples/NET_CAM_H264). |

## Build

```cmake
# sdkconfig: CONFIG_NEON_MDF_H264ENC=y (menu "FTEL FX1 video stack")
target_link_libraries(app PRIVATE neon_mdf::h264enc)
```

- `CONFIG_NEON_MDF_H264ENC_DEBUG` (default y) builds `h264enc_debug.c`; n defines `H264ENC_DEBUG=0`
  (inline stubs).
- `CONFIG_NEON_MDF_H264ENC_REG_BASE` (default `0x08300000`, the VPU Config slot of the FX1 FPGA
  H.264 images) and `CONFIG_NEON_MDF_H264ENC_DMA_BASE` (default 0: the encoder DMA issues system
  addresses) are for the application to pass to `h264enc_hal_neon_fx1_init()`.
- FX1 family only. Both HALs are compiled; `--gc-sections` drops the unused one.
- Size (riscv-none-elf-gcc 14.2, `-O2`, rv32imafc): core 3.0 KiB, workarounds 2.4 KiB, Neon HAL
  0.9 KiB, debug 9.0 KiB of text.

```c
struct h264enc_hal hal;
struct h264enc_hal_neon_fx1 nf;
h264enc_hal_neon_fx1_init(&hal, &nf, CONFIG_NEON_MDF_H264ENC_REG_BASE, CONFIG_NEON_MDF_H264ENC_DMA_BASE);
h264enc_hal_neon_fx1_add_region(&nf, cmb_base, cmb_bytes);        /* CPU addresses */
h264enc_hal_neon_fx1_add_region(&nf, refm_base, refm_bytes);
h264enc_hal_neon_fx1_add_region(&nf, nal_base, nal_bytes);
h264enc_hal_neon_fx1_set_yield(&nf, sleep_fn, NULL);              /* e.g. vTaskDelay */
h264enc_init(&enc, &hal);                                          /* then as in encode/README.md */
```

Buffers are passed to the driver as DMA addresses (`h264enc_hal_neon_fx1_dma(&nf, cpu)`). Run every
chunk through `h264enc_wa1_*` before using the stream. `examples/NET_RTSP` (stream `/enc`) is the
user in this repository.

## Platforms

| Platform | Encoder |
|---|---|
| FX1 FPGA H.264 images (`FX1/hw/fpga`, `FX1_H264_REAL` + `FX1_DDR4`) | yes, registers `0x0830_0000`, DMA = CPU addresses, no IRQ, no CLINT/PLIC (so no FreeRTOS), firmware in the 64 KiB ISRAM |
| `FX1_FPGA` target (fx1_v2_fpga Ethernet image) | no encoder, no DDR |
| `FX1_FPGA_CAM` target (fx1_v2_fpga camera image `Xmipi_Fisp_Fh264_Feth_1210`: FOX ISP + H.264 2.5.4 at 190 MHz + MAC, DDR4 at `0x8000_0000`) | yes, same registers and DMA view; no PLIC/timer (bare metal); `examples/NET_CAM_H264` |
| `FX1` / `FX1_VP` (VP_FX1_V3.0) | no encoder model; `FX1_H264_H265_CSR_BASE` (`0x1102_0000`) and PLIC source 5 are reserved; accessing the window traps |

So today no platform has the encoder together with Ethernet and FreeRTOS; see
`examples/NET_RTSP/README.md`. The camera image has the encoder with Ethernet, bare metal.

## Zero-copy WA1 (`encode/h264enc_split.h`)

Added in the Neon tree (not in the SDK): `h264enc_split_chunk()` cuts one activation's raw output into
NAL units **in place** and restores the 3 header bytes WA1 loses as a `prefix`, deciding each boundary
from the chunk's own tail, so no chunk is held back and nothing is copied. Use it with
`neon_video_enc_encode_frame()` without an output callback when the stream goes out by DMA (RTP:
`components/neon_rtp/neon_rtp_stream.h`, `examples/NET_CAM_H264`). Port of fx1_v2_fpga
`camera_bringup/fw/net_rtp/fx1_nal.c` (board-tested by the FPGA team, 42 captures); the end-of-stream
NAL is dropped. On synthetic chunks (carry, broken/repaired, start-code boundary, end of stream) it gives
the same NAL units as `h264enc_wa1_*` in copy mode (2026-12-10).
