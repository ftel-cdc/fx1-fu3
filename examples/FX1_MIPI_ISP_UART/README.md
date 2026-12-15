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
unchanged; no sensor readback or external MCLK generation is claimed.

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

VP1902 live uses the resident-style direct CSI Stream setup: IRQs and core off,
TPG off, DMA_CONTROL=0x10, PROTOCOL_CONFIG=3, metadata DT=0x12, 1920x1080,
Stream=2 and PHY_CONFIG=0x7D. Configure waits at most one second for an existing
reset to finish, but never requests `dphy_rst_req` or waits for LP-11. Start
writes Stream=3/core=1 and clears IRQ flags. Stop writes core=0/Stream=2 and
preserves PHY_CONFIG. HS clock and four applied lanes remain mandatory after
sensor stream-on. This board-specific path preserves xphy initialization;
it does not establish physical link correctness or follow the MAS PHY reset
sequence. TPG still uses the real CSI/PHY driver configure/start/confirm/stop
path. The obsolete MIPI_CLOCK_STOP_BYPASS option has been removed.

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

Boot defaults to Live: version -> XCLR reset/sensor prepare -> ISP ingress ready ->
CSI direct configure without D-PHY reset -> CSI start -> sensor stream-on -> HS/lane confirmation
(2 s deadline) -> native sensor controls. Step names and failure codes are printed.
Faults retain the command loop; `status`, `tpg`, `live` and `exit` remain available.

Commands: `help`, `status`, `snap`, `dump nv12`, `dump rgb`, `dump meta`, `tpg`,
`live`, `log on`, `log off`, `exit`.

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
- Host tests: `tests/init_tests.c`, `check_sensor_xml.py`, `mipi_tests.c`, `fx1_fw.h`.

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
