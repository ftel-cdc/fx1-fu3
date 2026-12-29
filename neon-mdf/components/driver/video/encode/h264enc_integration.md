# h264enc integration guide

This guide holds the details the short `README.md` leaves out: how to port the HAL, what the driver writes and in which order, the buffer and memory requirements, how to use the workarounds, and the measured numbers.

## 1. Contexts and state

| Struct | Owner | Content |
|---|---|---|
| `struct h264enc_hal` | caller | HAL functions and the HAL's `ctx` pointer |
| `struct h264enc_ctx` | caller | Driver state: configuration, sequence position, GOP iterator cache, enabled workarounds |
| `struct h264enc_wa1` | caller | WA1 stream assembler: held chunk, learned headers, counters |

The library has no static or global mutable state. This matters on FX1, because the startup code does not clear `.bss`.

The context moves through these states:

| State | Reached by | Notes |
|---|---|---|
| INIT | `h264enc_init` | |
| CONFIGURED | `h264enc_config` | |
| RUNNING | `h264enc_start` | |
| DONE | the final frame | |
| ERROR | a failed activation | Leave it with `h264enc_start` (a new sequence) or `h264enc_stop`. |

`h264enc_config` is refused while RUNNING. `h264enc_stop` works in any state after init.

## 2. HAL contract

| Function | Required | Semantics |
|---|---|---|
| `reg_rd` / `reg_wr` | yes | 32-bit access at a byte offset in the 64 KiB register window. Must be uncached and ordered (device memory). |
| `now_us` | yes | Monotonic microseconds; any epoch. Used for timeouts only. |
| `delay_us` | yes | `delay_us(0)` is called between polls: it may return at once (FX1) or yield. |
| `irq_arm` / `irq_wait` | only with `use_irq` | Arm before the activation. `irq_wait` returns 1 (seen), 0 (timeout) or < 0. The IRQ line is a **level** that stays high until STAT or STM_LEN is read; the driver reads STAT after every wake-up and re-arms. |
| `mem_zero` | yes | Clears REFM at `h264enc_start`. |
| `mem_wr` / `mem_rd` | no (apps) | Device-memory-safe copies by DMA address. |
| `barrier` | no | Orders CPU writes to DMA buffers before the next register write. Examples: `fence iorw,iorw` on FX1, `dsb sy` on AArch64. |

**Cache coherence: the encoder DMA is not coherent.**
- FX1: the CVA6 configuration has no cacheable region (`NrCachedRegionRules = 0`), so DMA buffers are plain memory for the CPU. If a future CPU configuration caches DDR, add a clean before the activation and an invalidate before reading the NAL data.
- Linux: the region must be `no-map` reserved memory, mapped `O_SYNC` (uncached). Copy it only with the HAL functions; plain `memcpy` can fault on device memory.

## 3. What the driver writes

The order is the board-proven one of FX1 `fw/tests/cpu_h264_uart_app.c`. The SISLAB guide's PERF handshake is added. The mock HAL test (`tests/h264enc_test_regseq.c`) checks this order.

**`h264enc_start`** writes, in order:
1. `SCON=0`
2. barrier
3. wait until `BUSY=0`
4. `SCON=0x80`
5. `SCON=0`
6. barrier
7. check `STAT==1` (steps 3 to 7 are WA2)
8. `PERF_STATUS=1`
9. clear 3 frames of REFM
10. barrier
11. `FMSIZE`, `DFCON`, `SPARA0=(qp<<21)|(1<<9)|(1<<8)|(N<<4)|M`, `SPARA1=(1<<25)|frames`, `SPARA2=(crop<<6)|slice_qp_delta`, `REFM`
12. barrier

**`h264enc_encode_frame`** does, for each activation:
1. Writes `CMB`, `NAL`, `SPARA1`.
2. Barrier.
3. Arms the IRQ (in IRQ mode).
4. Writes `SCON = ECE | GIE? | STOP?`.
5. Waits until `NORMAL` is set with `FMCNT == index + 2`. `ERROR` aborts the frame.
6. Writes `SCON=0`, then a barrier.
7. Waits until `BUSY=0`.
8. Reads `STM_LEN*4`, then runs the PERF handshake: poll until `PERF_STATUS.valid` and `ordinal == index + 1`, then read the 4 counters.

Notes on this sequence:
- The handshake matters because the completion can come before the deblocking retires, so `valid` alone may still describe the previous frame.
- A missing snapshot is not an error: `st.perf_valid` is then 0. The PERF block can miss an activation; its ordinal then stays behind until the next sequence. That frame waits 3 ms, the later ones expect the new ordinal.
- The only difference from the FX1 firmware is that `SPARA1` is also written before the first activation. It is the same value, and the guide asks for it on every activation.

**Frame order.** `h264enc_next_frame()` gives the encode-order entry: display index, type, and `final`.
- The closed GOP order is `encoding_order()` of FX1 `h264_jtag_stream.py`, the same as the RTL GOP counters.
- A sequence always ends on a reference frame.
- In frame-by-frame mode, the caller points CMB at the source frame of that display index.
- B frames need future source frames, so they cannot be used with a live source.

## 4. Buffers

| Buffer | Size | Alignment (checked / recommended) |
|---|---|---|
| CMB (source, I420) | `h264enc_frame_bytes()` = w·h·3/2 per frame; slot stride `h264enc_cmb_stride()` (4 KiB) | 16 B / 4 KiB |
| REFM | `h264enc_refm_bytes()` = 3 frames, cleared at every start | 16 B / 4 KiB |
| NAL (output per activation) | `h264enc_nal_cap_bytes()` = 4 frames + 1 KiB slack (WA3) | 4 B / 64 B |

All addresses are encoder DMA addresses, 32 bits wide.
- On FX1 they equal the CPU addresses: SYSRAM at `0x1000_0000` (2 MiB) and, on `FX1_DDR4` images, DDR at `0x8000_0000`. DDR access faults until the DDR is calibrated, and `H264ENC_FX1_F_DDR` checks that first.
- On the VP1902 under Linux, the SISLAB release requires DDR_LOW0, below 2 GB.

`nal_cap` tells the driver how big the NAL buffer is. The encoder itself does not know: it writes as much as it produces. `H264ENC_ERR_NAL_LEN` means the data did not fit, so memory after the buffer was overwritten.

Example layouts:

**FX1 UART app (DDR image)**

| Area | Address |
|---|---|
| REFM | `0x8000_0000` |
| STREAM scratch | `0x8100_0000` |
| CMB slots | `0x8200_0000` |
| Store | `0x9000_0000` |

The store holds a 16-byte table entry per frame, then the NAL data at a 64-byte-aligned address per frame.

**SDK self-test**

| Area | Address |
|---|---|
| REFM | `0x8000_0000` |
| Records | `0x8100_0000` |
| CMB | `0x8200_0000` |
| NAL store | `0x9000_0000` (each area at `h264enc_wa3_next_nal()`) |
| WA1 output | `0xA000_0000` |
| WA1 hold buffer | `0xB000_0000` |

**Linux example** (reserved region, default `0x7000_0000`, 256 MiB): the CMB slots, then REFM, then one reused NAL buffer.

## 5. Workarounds

- **WA1: stream repair.** Feed every chunk in activation order: `h264enc_wa1_push(wa, data, st.nal_bytes, fi.type)`.
  - Use type `'S'` for the first chunk of a later sequence.
  - The repaired stream comes out through the emit callback, one chunk late. `h264enc_wa1_finish()` emits the rest.
  - Copy mode: give a hold buffer of at least the largest chunk (`h264enc_wa1_hold_bytes(nal_cap)`). The chunk memory may then be reused at once. This is the Linux example, which copies the chunk out of device memory with `mem_rd` first.
  - Reference mode: pass `hold = NULL`, and keep each chunk unchanged until the next push. This fits FX1 store layouts and two alternating NAL buffers.
  - Counters: `repaired`, `bad` (must be 0 for a decodable stream), `trimmed` (a dangling next-slice fragment removed when a run stops without STOP), `needed` (the hold buffer was too small).
  - Flags: `H264ENC_WA1_F_REPAIR` and `H264ENC_WA1_F_TRIM`.
  - The behaviour is byte-identical to fpga_h264_linux `nal.c`, which was verified in co-simulation and on the board samples.
- **WA2: soft reset.** It is on by default. `h264enc_set_workarounds(ctx, mask)` turns it off for experiments.
- **WA3: NAL slack.**
  - Reused buffer: pass `nal_cap` of at least the largest chunk + `H264ENC_NAL_SLACK`. `st.flags & H264ENC_FRAME_SLACK_LOW` reports a frame that used the slack.
  - Stored chunks: place the next area at `h264enc_wa3_next_nal()`.
  - Never put live data right after a NAL area.
  - Overwriting the next, not yet written area, as FX1 store mode does, is harmless.
- **Compile-time switches.** `-DH264ENC_WA1_ENABLE=0` and `-DH264ENC_WA2_ENABLE=0` (`H264ENC_CFLAGS_NOWA`) remove the fixes. This is not recommended.

## 6. IRQ or polling

- FX1 routes no interrupt to the CPU, so it uses polling (`use_irq = 0`). A poll costs about 2 µs, against 2.4 ms per QCIF frame.
- On Linux, `use_irq = 1` with the UIO HAL (`uio_pdrv_genirq`, level-high in the device tree) frees the CPU while a frame is encoded.
- Either way, the timeout is `cfg.timeout_us` per frame (default 2 s). A B frame takes about 1.4 times as long as an I frame.

## 7. Freestanding builds

- Use `H264ENC_CFLAGS_FREESTANDING` (`-ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns`).
- Provide `memcpy`, `memset`, `memmove` and `memcmp`: GCC may emit calls to them. The FX1 examples use `examples/encode/h264enc_fx1_libc.c`.
- The core needs no libgcc helper. The examples link `-lgcc` only for their own 64-bit statistics.
- The FX1 HAL reads `mcycle` through `.insn`, so plain `-march=rv32imc` works (no `zicsr`).
- `.data` stays empty: the FX1 linker script asserts this.

## 8. Debug module

`h264enc_debug.h` prints through a callback, one line per call:

| Function | Purpose |
|---|---|
| `h264enc_strerror()`, `h264enc_cfg_reason_str()`, `h264enc_dbg_check_cfg()` | Error and configuration text |
| `h264enc_dbg_dump_regs()` | All 16 registers, decoded |
| `h264enc_dbg_print_cfg()`, `h264enc_dbg_print_stats()` | Configuration and per-frame statistics |
| `h264enc_dbg_scan_nal()` | NAL types, slice types, zeroed start codes (the WA1 signature) |
| `h264enc_dbg_boundary()` | Classifies one chunk boundary |
| `h264enc_dbg_nal_lastword()` | Finds the uncounted word after STM_LEN·4 (WA1) |
| `h264enc_dbg_nal_prefill()` / `h264enc_dbg_nal_overrun()` | Measure the WA3 overrun with a marker |
| `h264enc_dbg_snprintf()` | Small formatter. 32-bit `%d %u %x`; `%llu` for 64-bit. Not printf: it has no `l` and no float. |

`-DH264ENC_DEBUG=0` turns every function into an empty inline stub.

## 9. Measured numbers

All at 100 MHz and QP 28.

| Case | Cycles |
|---|---|
| QCIF I frame | 239 560 = 2419/MB (co-simulation); 2424/MB on the FX1 board with `mcycle` |
| CIF I | about 958 k |
| 720p I | about 8.73 M (11.5 fps) |
| 1080p I | about 5.1 fps |

- P frames cost 5–10 % less than I frames; B frames about 40–55 % more.
- Above about 50 cycles of read latency, every extra cycle costs about 35 cycles per macroblock (fpga_h264_linux `docs/clocking.md`).

## 10. Renaming for another codec

All public symbols use `h264enc_`; macros, enums and include guards use `H264ENC_`. File names use `h264enc_*`, both here and in `examples/encode`. `sed -e s/h264enc/h265enc/g -e s/H264ENC/H265ENC/g` on the contents, plus a file rename, gives a consistent tree. Register-level code then has to be adapted to the new IP.
