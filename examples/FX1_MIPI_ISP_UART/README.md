# FX1 MIPI ISP UART

Bare-metal IMX274 Mode 3 -> MIPI CSI-2 MAS v1.4 Stream -> ISP v1.08.
RV32IMC soft-float, polling with MIE disabled; returns to the resident only after
sensor/CSI stop and ISP drain/recovery. Drivers and native archives are linked
from `neon-mdf`, with no driver copies or edits.

```sh
make -C examples/FX1_MIPI_ISP_UART all RISCV_PREFIX=/opt/riscv-tools/xpack-riscv-none-elf-gcc-14.2.0-3/bin/riscv-none-elf-
make -C examples/FX1_MIPI_ISP_UART test
```

Output: `build/native-200k/fx1_mipi_isp_uart.bin` and `.elf`, `.map`, `audit.json`.
`all` runs `check_mipi_isp.py` and `audit_layout.py`. `test` additionally compares
108 executed sensor writes and their delays against the reference XML, including
IIC failure propagation; it tests the real CSI/PHY drivers against a host register
fixture for Stream, Live/TPG/live, timeouts, lane adoption and cleanup. The XML
path can be supplied with `SENSOR_XML=...`; firmware builds do not read the SDK.
These checks do not execute the FPGA or establish physical link integrity.

## Addresses and timing

| Resource | Value |
| --- | --- |
| Entry / image limit | `0xC0000000` / 200 KiB |
| ISP (VP1902) | `ISP_BASE = 0x08210000` |
| CSI | `MIPI_CSI2_BASE = 0x08100000` (FTEL CSI-2, VP1902 PDI) |
| AXI IIC / sensor address | `0x08101000` / 7-bit `0x1A` |
| UART / CPU clock | `0x040E0000` / 100 MHz |
| Workspace | `0xD1000000..0xD1100000` |
| Stack top / reserved minimum | `0xC0080000` / 8 KiB |
| CH1 NV12 slots | `0xD2000000`, 4 x 4 MiB |
| NV12 archive | `0xD3000000` |
| CH2 RGB888 slots | `0xD3400000`, 4 x 2 MiB |
| RGB archive | `0xD3C00000` |
| Sensor timing mode 0 | HMAX=1080, VMAX=2220, SVR=0 |
| CSI payload | 1920x1080 RAW10 RGGB, four lanes at 1.44 Gbps/lane, unpacked16 |

The ISP, UART and IIC use the VP1902 FPGA mapping. CSI defaults to `0x08100000`, where the VP1902 PDI replaces the old Xilinx
CSI-2 RX with the FTEL controller. Override it for another PDI with
`make ... MIPI_CSI2_BASE=0x08140000u` (example address only). This variable sets
`FX1_MIPI_CSI2_BASE_OVERRIDE` for the application and CSI driver, the host fixture,
and the audit report. A build stamp invalidates objects when it changes; no clean
is needed. Without that compiler flag the driver still uses its original
`NEON_FX1_MIPI_CSI2_BASE` default. The resident
must have initialized DDR, IIC pinmux/clocks, sensor power/XCLR and the 24 MHz
sensor input clock before entering this image. There is no GPIO power-sequence
implementation in this application.

`src/imx274_init.c` derives its tables from `sensors/imx274/imx274_sensor.xml`
(source SHA256 in the file). Mode 3 uses `0x366B=0x1A`, `0x366C=0x19` (p.52).
The host test compares every I2C write directly against XML plus HMAX/VMAX/SVR
runtime overrides, and verifies GPIO reset independently without host MMIO.

Prepare first resets XCLR through `IMX274_GPIO_BASE=0x08102000`:
`7 -> 10 ms -> 6 -> 10 ms -> 7 -> 100 ms`, matching resident. It then writes
`0x3000=0x12`, PLL settings with >=10 ms after `0x310B=0`, resolution settings,
HMAX/VMAX/SVR and `0x30F4=1`. Stream-on follows XML exactly:
`0x3000=0 -> 0x303E=2 -> 7 ms -> 0x30F4=0`. No `0x3018` write is added.
SYS_MODE selects MIPI 1.44 Gbps; these commands do not prove physical LP-11.

The XML SHR=6462 is retained by prepare to match the requested XML sequence;
it exceeds VMAX=2220. Native sensor boot subsequently applies the package's
quantized exposure/gain. REGHOLD and ACK/delayed-feedback behavior remain
unchanged. Boot verifies clock mode through real I2C readback of `3A43`;
exposure/gain feedback still uses ACK plus frame delay. External MCLK is required.

Datasheet cross-check (printed page numbers):

| Setting | Result |
| --- | --- |
| PLRD1..5 = `00F0/02/9C/02/02` | Matches CSI-2 INCK=24 MHz, p.44; physical INCK must exist |
| Four lanes, RAW10, 1.44 Gbps/lane | Supported CSI-2 output, p.61 |
| Mode 3 pulse table | Corrected MDPLS13/14 as above, pp.51-52 |
| HMAX=1080, VMAX=2220, SVR=0 | Valid; minima 260/2219, about 30.03 fps, pp.49/63-64 |
| MDSEL4=`B1` | Mode 3 low bits `11` plus vertical crop enable `A0`, p.69 |
| Horizontal trim 0..3840 before 2x binning | 1920 pixels; step=24, HNUM=3864, p.72 |
| Vertical crop=7, position=5, Y_OUT=1080, WRITE_VSIZE=1088 | 1094-2x7=1080 plus 8 OB lines, pp.63/69-70 |
| SHR bounds | 8..VMAX-4 for Mode 3, p.74; XML startup value is replaced by native sensor controls |
| PGC <=1957, DGAIN codes 0..2 | Within sensor ranges, p.45; app caps digital gain at +12 dB |

VP1902 live follows Resident's `BOOT WARM CONTINUOUS` two-phase sequence.

Phase 1 primes the RX using Non-continuous Clock before the app starts ISP:

1. Reset/prepare IMX274 in standby, loading init/resolution/timing with `3A43=01`.
2. Disable CSI IRQs, core, Stream and TPG. Assert only `PHY_CONFIG=02` for 10 ms.
   Never use CSI `SOFT_RESET`: byte_clk may be off and soft reset needs HS clock.
3. Poll existing `RESET_IN_PROGRESS` (1 s timeout/UART service), then restore
   TPG=0, DMA=10, four lanes, metadata DT=12, 1920x1080, record ID=0,
   Stream=3, core=1 and PHY=7D; clear IRQs. Reload only data delay taps
   `80BC812C`/`80E08104`, with a 10 us commit guard.
4. Start the sensor (`3000=00`, `303E=02`, 7 ms, `30F4=00`). Non-continuous
   frame gaps provide LP-11 for T_INIT. Confirm `INIT_DONE`, HS clock and four
   applied lanes within 2 s, then log `MIPI_PHASE1_NONCONT OK`.

Phase 2 switches the initialized RX to Continuous Clock without resetting it:

1. Write `3000=12`, wait 100 ms, write `3A43=00`, read it back over I2C and
   require zero (`IMX274_REG3A43=00000000`). A write/read failure or mismatch
   blocks stream-on and reports `FAULT=FD08`; cleanup can still stop the sensor.
2. Clear CSI IRQs only. Keep core, Stream, PHY, XPHY PLL and calibration intact.
3. Start/configure ISP and wait for ingress readiness while the sensor is stopped.
4. Start the sensor again, confirm the same three link conditions within 2 s,
   and log `MIPI_PHASE2_CONTINUOUS OK`. Then enable normal native 3A processing.

Standby may leave lanes LP-00/Hi-Z on VP1902, so phase 1 does not require
`init_done` before sensor ON. Phase 2 preserves the initialization established
by phase 1. `mipi_configure(false)` now enables the live receiver;
`mipi_start()` then logs its state without rewriting an already running RX.
XPHY reset, PLL and calibration registers are never written by the live path.
Only the existing data delay taps are reloaded during phase 1. TPG and
`MIPI_KEEP_RESIDENT=1` retain their respective driver/inherited paths.

Stop puts the owned sensor in standby before cutting CSI; failed startup also
attempts sensor standby. `hssettle` first stops the owned sensor, refuses an
active HS clock, re-enables PHY=7D and clears IRQs. It allows `init_done=0` until
sensor resume and link confirmation. Invalid input or a lane-disable failure
still fails. In inherited live mode `hssettle` writes remain refused.

The current D-PHY driver has no confirmed timer CSR base (OPEN K3). The build
leaves `FX1_CSIDPHY_BASE` undefined: timer values are validated/computed, while the
hardware uses integration-tied timers documented for 1500 Mb/s. Operation at
1440 Mb/s must be verified against the target RTL/board; software does not invent
an address for the draft timer register map. `neon_phy_fx1.c` is also linked to
provide the PHY instance table.

Firmware uses the official `arch/.../Include/fx1_fw.h` directly. CSI/D-PHY need
only its inline word MMIO here, so no firmware shim, trap code, AMO lock or
interrupt implementation is needed. `tests/fx1_fw.h` is a host-only MMIO seam.

## Operation

Boot defaults to Live: non-continuous sensor prepare -> D-PHY digital reset ->
CSI enable -> sensor ON/phase 1 confirmation -> standby 100 ms -> Continuous
Clock write/readback -> IRQ clear -> ISP start/ingress ready -> sensor ON/phase 2
confirmation -> native sensor controls. Each confirmation has a 2 s deadline.
Faults retain the command loop; `status`, `tpg`, `live` and `exit` remain available.

Commands: `help`, `status`, `snap`, `dump nv12`, `dump rgb`, `dump meta`, `tpg`,
`live`, `log on`, `log off`, `exit`.

The main loop runs `dma_service()`, `native_drain()`, then `native_worker()`.
Both capture and native drains service DMA after each enabled engine read and
its statistics bookkeeping/copy, including empty, rejected and error results.
Optional AF also yields before AE/AWB. `MAX_DRAIN_US` remains a total-turn
measurement and may still exceed one frame; use `MAX_DMA_GAP_US` to measure the
uninterrupted interval between services. A single engine read is not subdivided.
UART (every 128 bytes), I2C and archive row-copy callbacks service DMA only;
they never enter the 3A worker or drain its statistics. The worker pins its
same-frame pair and candidate, servicing DMA between candidate copy/map, AE,
AWB, IQ and sensor writes. Enabled LSC yields every 128 coefficients; disabled
LSC skips coefficient extraction. Fresh framing events seen during those
callbacks quarantine the candidate before sensor/profile application.

CH2 release confirms W1C per bit, immediately grants FREE for cleared bits and
retries the remaining mask on the next DMA service, excluding held slots.
Snapshot keeps 3A paused through both archive copies and slot release, including
cleanup on capture failure. Default live output prints FPS once per second;
per-frame CH1/CH2 lines and detailed 3A logs require `log on`.

`status` includes `MAX_DMA_GAP_US`, `MAX_MAP_US`, `MAX_AE_US`, `MAX_AWB_US`,
`MAX_IQ_US`, `MAX_SENSOR_US`, `DMA_WAIT_FREE_EVENTS`, `EARLY_SOF_EVENTS` and
`CH2_RELEASE_PENDING`, alongside CH1/CH2 FREE/DONE. Timers use unsigned cycle
differences at 100 cycles/us and reset on pipeline startup. Map includes the
candidate copy; IQ/sensor elapsed times include their nested DMA callbacks.
Gap attribution also reports `MAX_DMA_GAP_SITE`, `MAX_DMA_GAP_FRAME`,
`WAIT_FREE_FIRST_FRAME` and `WAIT_FREE_FIRST_SITE`. Frame fields use the app's
CH1 output count (`APP_FRAMES`), sampled before the current poll's outputs.
Site codes: 1=main_loop, 2=ops_poll_inside_dma, 3=native_drain, 4=worker_map, 5=worker_ae, 6=worker_awb, 7=worker_iq, 8=worker_sensor, 9=worker_apply, 10=uart_cb, 11=snap.
A gap is attributed to the active work tag at the DMA entry that observes a new
maximum, rather than a hardware event timestamp. Poll temporarily uses site 2
and restores the calling work tag. The first wait-FREE site is the calling tag
if the bit was already set before poll, otherwise site 2. `MAX_POLL_US` measures
only backend poll; `MAX_DRAIN_US` measures the complete native drain turn,
including the DMA services between engine reads; `MAX_APPLY_US` sums
candidate validation/geometry and profile submission, excluding intervening DMA
service. UART callbacks preserve their surrounding work tag. Map now yields
at row 8; IQ also yields after frame setting, LSC setting, gamma and gain IQ.
Error counters record newly observed assertions across pre-poll/captured/post-poll
samples: a held sticky bit counts once until cleared; an acknowledged EARLY_SOF
can count again on a later poll. Multiple hardware events between samples cannot
be distinguished. There is no timing output in the DMA/3A hot path. On-board
measurements are still needed to verify the 10–20 ms DMA service-gap target.

`tpg`/`live` stop the old source and fully drain the ISP before starting a fresh
session. TPG uses RGGB vertical bars, hblank=200 cycles and vblank=45 lines;
LP-11/HS confirmation is not required by the driver for this internal source.
TPG works without sensor preparation or sensor control writes. Its IQ is held at
the decoded startup profile; snapshots/dumps remain available, while sensor
exposure/gain/CCT metadata are zero with status NOT_ATTEMPTED. Live retains the
sample's same-frame AEC/AWB, immutable IQ transactions and sensor feedback rules.

`status` prints ISP diagnostics, sensor timing and all 20 requested MIPI registers.
New sticky CSI error flags and ISP faults also print MIPI diagnostics in the
command loop, never inside binary UART service. CSI flags remain sticky for
inspection until reconfiguration. There is no standalone `neon_csi_recover()`.

## Files

- Build/config: `Makefile`, `.gitignore`, `config/profile.csrw`, `linker/native_app.ld`.
- App: `src/main.c`, `port.c`, `port.h`, `startup.S`, `mipi_link.c`, `mipi_link.h`,
  `imx274_init.c`, `imx274_init.h`, `imx274_control.c`, `imx274_control.h`.
- IQ/capture: `src/profile.c`, `native.c`, `native.h`, `native_bins.S`,
  `native_owner.inc`, `app_memory.h`, `image_layout.h`, `capture_meta.h`, `run_history.h`.
- Tools: `tools/generate_iq.py`, `check_mipi_isp.py`, `audit_layout.py`.
- Host tests: `tests/init_tests.c`, `check_sensor_xml.py`, `mipi_tests.c`, `read_tests.c`, `native_iq_tests.c`, `dma_tests.c`, `fx1_fw.h`.

Normal boot uses `MIPI_KEEP_RESIDENT ?= 0`. The optional resident handoff
experiment, built with `MIPI_KEEP_RESIDENT=1`, preserves the
sensor and MIPI configuration left by resident for `live`. The app skips sensor
prepare/stream-on and CSI configure/start/reset. Sensor exposure/gain control
remains enabled: AEC writes SHR/PGC/DGAIN over I2C; AWB and interpolated IQ
settings are applied through frame-bound ISP profiles.
It still configures the ISP and checks the existing live source, core/Stream
outputs, HS clock and four applied lanes without writing MIPI registers.
`MIPI_RESIDENT_READY OK` only confirms those states; compare frame/packet counters
and ISP output counters to establish actual image delivery. Resident geometry,
RAW10/unpacked16 and lane settings must already match the app. Sensor feedback uses the existing I2C-ACK plus frame-delay model, without
sensor readback. Resident HMAX/VMAX/SVR must match `IMX274_TIMING_MODE` for
exposure control to be correct. AE/AWB/IQ only run after matching retired frame
and statistics evidence; AF remains disabled by the packaged tuning. `tpg` still uses normal initialization; after switching to TPG,
restart resident live before attempting inherited `live` again. Build with
`MIPI_KEEP_RESIDENT=0` to restore the complete normal initialization path.
