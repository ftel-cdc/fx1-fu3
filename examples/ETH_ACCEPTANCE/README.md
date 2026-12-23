# ETH_ACCEPTANCE

Acceptance test of the FTEL Ethernet MAC (RTL v1.0.7) on the FPGA board against the five rows of the "Target
Specification 2026" table. Bare metal, driver `neon_eth`; the result is one terminal screen (120 columns) with every
check, its measured value and the verdict per row. Step-by-step guide (Vietnamese): `guide/FX1_ETH_ACCEPTANCE.md`.

| Preset | FPGA image | Monitor |
|---|---|---|
| `FX1_FPGA_CAM` | camera image Profile 1 (`profile1_1812`) | `CAMERA READY` |
| `FX1_FPGA` | Ethernet image (`eth_irq_timer_0912`) | `eth>` |

```sh
cmake --preset FX1_FPGA_CAM && cmake --build --preset FX1_FPGA_CAM
cmake --build --preset FX1_FPGA_CAM --target run-fpga     # board shared: ask before loading
```

## Checks

| Row | IDs | How |
|---|---|---|
| 1 Ethernet MAC standard | 1.1-1.7 | PHY loopback: mode, every frame size 64-1518 B compared byte by byte, padding, FCS octets and errors in the RMON counters, station address; gap and line rate from the RMON transmit counter and the 100 MHz clock (frames queued while TX_EN = 0, no CPU in the measured burst; mean of 8 or 64 bursts) |
| 2 PHY interface | 2.1-2.4 | VSC8531 register 23 (RMII), bit rate and clock from two frame sizes, random data |
| 3 PHY management | 3.1-3.6 | PHY ID, MDC (difference between three dividers, so the software time cancels), register write/read back, absent addresses, auto-negotiation and link loss with the partner |
| 4 Host / packet interface | 4.1-4.6 | register patterns, bus error on a hole of the map, scatter-gather DMA, PLIC interrupt |
| 5 Operation mode | 5.1-5.9 | pings of 64/512/1518 B with a real host, wrong FCS, unicast/broadcast/multicast filter, new station address, length limits, oversize TX, RX overload |

Verdicts: `PASS`, `FAIL`, `NOT RUN` (nothing to verify with, e.g. no cable) and `DEVIATION`: the IP works but is built
differently from the specification text (no MII, no APB, no AXI4-Stream host port). Deviations never count as passed.
The monitor gets `0x5555` only when nothing failed and nothing was left out.

**Wrong FCS (5.2).** The MAC always appends a correct FCS. The test sends a frame that carries a preamble run, an SFD
and an inner frame; RX_EN is cleared and set during the run, so the receiver locks on the inner frame and takes the
FCS of the outer one. Four tuning bytes make that FCS right or wrong for the same inner frame (`Src/acc_errors.c`).

## Configuration (`sdkconfig`)

`CONFIG_ETH_ACC_OWN_IP_A/PEER_IP_A` and `_B`: two networks, the peer that answers ARP is used.
`CONFIG_ETH_ACC_PINGS`, `_STRESS_FRAMES`, `_LINK_TIMEOUT_MS`, `_PEER_TIMEOUT_MS`, `_COLOR`.

## Results

Board run 2026-12-23, PDI `profile1_1812`, target `FX1_FPGA_CAM`, port 1 cabled to the USB-Ethernet adapter of the
development PC: 32 checks, 29 passed, 0 failed, 0 not run, 3 deviations (2.4 MII, 4.5 APB, 4.6 AXI4-Stream), run time
21 s, `FX1 APP EXIT 00005555`. Gap 12.01 bytes, bit rate 100.000 Mbit/s, MDC 2.50 MHz, 300/300 pings. Report:
`guide/images/eth_acceptance_report.png`. Target `FX1_FPGA` (Ethernet image) is built but has not run on the board.
