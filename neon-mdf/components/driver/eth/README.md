# Neon Ethernet driver

Include `eth/neon_eth.h`. The public API has no RTOS, VP or reference-driver
headers. The FX1 backend is selected by family through `CMakeLists.txt`, with
`CONFIG_NEON_MDF_DRIVER_ETH` (default enabled). Other families have no backend.

```text
eth/
  neon_eth.h                         public API, opaque driver-owned handle
  CMakeLists.txt                     optional family dispatch
  platform/fx1/neon_eth.c             Neon API, single-instance ownership, live rate switch
  platform/common/neon_eth_phy.c      Clause 22 PHY layer (scan, VSC8531 RMII, autoneg), private
  platform/fx1/reference/             imported MAC/DMA implementation, private
```

The reference files are copied from `duyphan95z/fx1`, dev commit
`3b368050398947c420f6d5f4504700e92fa0fa9c`, directory
`sw/bootloader/sources/VP_FX1_V3.0/drivers/eth/`:
`eth_drv.[ch]` and `fx1_eth.[ch]` are unchanged except the two FPGA
adaptations listed under "FX1_FPGA" (the PHY and the live rate switch are
implemented outside them). Their names, comments and
format are retained under the convention's third-party-wrapper exception.
`reference/eth_regs.h` is a compatibility layer: it maps the original names
to the header generated from `mcu-description/devices/FX1.yaml`. None of these
sources is compiled from `VP/`; a source-only Neon checkout can build ELF.

The 91 register offsets, reset values and field masks were imported from that
commit's CSR workbook header. It does not specify register access semantics,
so YAML marks them `unknown`, rather than inventing RW/W1C rules. The generated
C header includes them; SVD deliberately omits unknown-access registers.
The reference driver implements the side effects required by MAS v1.0.7.

## Lifecycle

`init` acquires the sole ETH0 handle on hart 0 with the defaults of
`neon_eth_get_default_config()` (locally administered MAC `02:00:46:58:31:01`,
autonegotiation, PHY address scan). `set_config` replaces them before the first
`start`; start from the defaults so new fields keep sane values.
Register an RX callback, optionally `probe`, then `start` and `transmit`.

## PHY

The PHY belongs to this layer, not to the reference core (`cfg.phy_addr = -1`).
The first `start` finds it (fixed address or the lowest of 0..31 whose ID1 is not
0x0000/0xFFFF), then:

- Microchip VSC8531 (ID 0x0007/0x057x, FPGA FMC+ card): selects RMII through
  register 23[12:11] = 01 and a soft reset when it is still RGMII (managed mode);
  in unmanaged mode the strap already did it (`docs/md/fpga/eth_fmc02_rmii_rework.md`).
- autonegotiation: advertises 10/100 **full duplex only** (the MAC has no
  half-duplex path), drops 1000BASE-T advertisement on PHYs with extended status,
  restarts autonegotiation. The MAC starts at `speed_mbps`; the owner polls
  `neon_eth_get_link()` and applies the result with `neon_eth_set_speed()`,
  which follows MAS Table 9-7 while running (MAC enables off, MACs idle,
  `ETH_RMII_CFG`, enables on; DMA keeps running).
- forced rate or PHY loopback: BMCR written once, autonegotiation off.

`neon_eth_mdio_read/write` give raw Clause 22 access for board bring-up; BMCR
writes are refused while running. The VP PHY (ID 0x0007/0xC0F1 at MDIO 1)
models BMSR link/AN-complete and ANLPAR 0x45E1 with `--eth-peer loopback|partner`,
no link with `none`; the link does not change during a run.
`process` delivers RX and reclaims TX; call it within its returned polling
interval even when no IRQ arrives. Stop before deinit; after successful deinit
all saved pointers to that handle are invalid. A later init acquires the same
static storage. Reconfigure by stop/deinit/init, not by changing live rings.

TX copies 14..1514 bytes (DA through payload, no FCS) straight into the
descriptor's DMA buffer; the MAC zero-pads frames shorter than 60 bytes.
`neon_eth_transmit_segments` takes the frame in up to
`NEON_ETH_TX_SEGMENTS_MAX` pieces (a stack's buffer chain) and copies them one
after the other, so the stack needs no staging copy. The frame sits 2 bytes into
its buffer (`tx_lead`), like an lwIP frame (`ETH_PAD_SIZE` 2), so the copy goes
by 32-bit words; the DMA takes any byte offset (MAS 6.10.3). RX is zero copy:
the callback gets a pointer into the DMA receive buffer (after the DMA
barrier), borrowed until it returns, then the descriptor goes back to the DMA;
copy the frame to retain it. DES0 is supplied for error/checksum inspection
(`NEON_ETH_RX_STATUS_*`); error/truncated frames are not guaranteed valid
network packets. Callbacks must not reenter the driver.

Measured on the FPGA board (2026-12-02, `examples/NET_PERF`, TCP to the own
address over the PHY loopback, one CPU carrying both directions): byte copies
with a staging buffer each way 2.3 Mbit/s; word copies (BSP `memcpy`) 3.9;
no staging copy 6.4; plus MAC checksum offload in `neon_net` 9.4 Mbit/s.

One main loop or externally serialized task context owns every API except
`irq_handler`. The driver is not a multicore lock. For interrupts, the app owns
the trap/PLIC dispatch: invoke `neon_eth_irq_handler` for source 6 before PLIC
complete, then wake the owner to call `process`. Lifecycle calls preserve and
mask source 6 while they rewrite interrupt enables; they do not disable all
CPU interrupts during hardware waits. The API installs no RTOS task.

DMA uses its own MAC engine, not SYS_DMA. Rings and buffers reserve 68 KiB in
`.eth_dma` (NOLOAD, 4 KiB aligned) and use offsets from DDR base. DDR must be
initialized before start. The reference HAL retains FX1 DMA ownership/barrier
hooks; these do not establish cache coherency on real silicon.

TX completion interrupts can be coalesced (`neon_eth_config_t.tx_coalesce_frames`,
`tx_coalesce_us` -> `ETH_DMA_TX_COAL`: one TX_DONE per N frames, or the timer after the
last frame; 0 = every frame, the default; RX stays per frame). A sender that reclaims the
ring itself (`neon_eth_get_tx_retired`, the RTP streams) needs few TX interrupts. FPGA camera
image, raw RTP stream of 3 500..4 600 frames/s (2026-12-16, examples/NET_CAM_STREAM): every
frame 35 Mbit/s; 32 frames / 0.5 ms: about 245 interrupts/s (each wakes the tcpip thread: 11 %
of the CPU), 42 Mbit/s; 128 frames / 2 ms: about 40/s (tcpip thread 3 %).

A DONE interrupt can precede the descriptor's OWN write-back. The service
keeps polling and never reuses hardware-owned memory. Stop/recover have bounded
waits; a timeout retains ownership in FAULTED. Do not free/reset/reinitialize
that memory. `recover` retries quiescence and may restart the MAC.

`get_stats` also returns the MAC's RMON counters (frames on the line, CRC
errors, frames filtered or dropped for lack of a descriptor), useful to tell a
dead line from traffic for another station during board bring-up.

## FX1_FPGA (fx1_v2_fpga Ethernet image)

`neon-mdf/guide/FX1_FPGA.md`. Differences the driver handles:

- `ETH_DMA_BUILDCFG` = `0x29AC2406`: AXI data width 64 bits. `probe` and the
  reference `eth_init` accept width 32 or 64 (BUILDCFG[4:0] = 5 or 6) with
  every other field as `ETH_DRV_BUILDCFG`; MAS 6.10.3 lets the DMA take any
  buffer byte offset with either width (RX `rx_lead` 2 stays).
- The MAC's DMA issues system addresses: `fx1/fx1_platform_fpga.h` sets
  `FX1_ETH_DMA_BASE` 0 (IP offset = CPU address); `.eth_dma` lies in the
  shared SYSRAM `0xC0000000` (4 MiB since PDI `eth_0122_0212`; the window
  `FX1_ETH_DMA_SIZE` reaches the end of DDR4 `0xDFFFFFFF`, which the DMA
  reaches as well). The VP keeps DDR-relative offsets
  (`FX1_ETH_DMA_BASE` defaults to `FX1_DDR_BASE` in `reference/fx1_eth.c`).
- No PLIC: the lifecycle calls do not touch interrupt enables; the owner
  polls `process`.
- PHY: VSC8531-02 unmanaged (strapped RMII), MDIO address 0. Measured on the
  board: autonegotiation 100BASE-TX full duplex with a switch, 0 RX CRC errors.

Changes to the imported reference files (otherwise unchanged): the BUILDCFG
data-width check in `eth_drv.c` and `FX1_ETH_DMA_BASE/SIZE` in `fx1_eth.c`;
for the data path (marked "Neon"), `eth_cfg_t.tx_lead`, `eth_sendv`
(`eth_send` calls it with one piece), `eth_recv_peek`/`eth_recv_release`
(`eth_recv` is built on them), `fx1_eth_sendv`, the zero-copy receive loop of
`fx1_eth_service` (the 1.5 KiB `rx_buf` staging buffer is gone) and `memcpy`
in the HAL copies.

See [ETH_Loopback](../../../../examples/ETH_Loopback/README.md) for validation.
There is no TCP/IP stack, TAP/host networking or claim of silicon/throughput
validation. Fault recovery is retained from the reference core; the Neon
example currently validates normal lifecycle and delayed write-backs, not the
full reference fault-injection suite.
