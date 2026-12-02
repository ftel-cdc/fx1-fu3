# NET_PERF

TCP throughput of `neon_net` (lwIP 2.2.1, bare metal) and `neon_eth` with no network around the
board: one TCP sink and one TCP source in the same image talk to the own IPv4 address
(`192.168.77.2/24`), and every segment and ACK leaves through the driver, the DMA and the MAC and
comes back from a loopback. One CPU therefore carries the send and the receive path of the stack,
and the figure measures the cost of the stack, the driver and the MAC per byte.

| Preset | Loopback | Sizes (`sdkconfig*`) |
|---|---|---|
| `FX1_FPGA` | PHY loopback of the board's VSC8531 (`config.eth.phy_loopback`, 100 Mbps forced); the line and the LAN are not used | checked 64 KiB, timed 1 MiB (`sdkconfig`) |
| `FX1` (VP) | `fx1_soc --eth-peer loopback` | checked 16 KiB, timed 64 KiB (`sdkconfig.FX1`); VP times are simulated, not a figure for the hardware |

Checks: init, link up, sink listening, a transfer whose every byte the sink compares with the
pattern sent, a timed transfer (the sink does not read the data), stop, deinit; then the driver
counters (`rx_checksum_errors` counts frames the MAC's checksum check rejected).

```sh
cmake --preset FX1_FPGA && cmake --build --preset FX1_FPGA --target run-fpga   # board
cmake --preset FX1 -DNEON_FX1_VP_EXECUTABLE=/path/to/fx1_soc
cmake --build --preset FX1 --target run-vp                                      # VP
```

## Results on the board (2026-12-02)

fx1_v2_fpga `a721f4b`, PDI `eth_0122_0212`, CVA6 100 MHz without caches, image in ISRAM, data in
SYSRAM. Timed transfer 1 MiB, every run with 0 bad bytes in the checked 64 KiB and 0 driver errors.

| Data path | 1 MiB | Throughput | vs. start |
|---|---|---|---|
| start: byte copies, a staging copy each way (DMA buffer ↔ driver buffer ↔ pbuf), software checksums | 3680 ms | 2279 kbit/s | 1.0 |
| + word copies (BSP `memcpy`/`memset`, Ethernet HAL) | 2156 ms | 3890 kbit/s | 1.7 |
| + no staging copy (zero-copy RX callback, TX pbuf chain straight into the DMA buffer) | 1315 ms | 6379 kbit/s | 2.8 |
| + MAC checksum offload for IPv4 header and TCP (`CONFIG_NEON_MDF_NET_CHECKSUM_OFFLOAD`) | 891 ms | 9414 kbit/s | 4.1 |

The same image after the changes: `NET_MQTT` 10/10 with `broker.emqx.io` (the broker accepts the
checksums the MAC inserts), `NET_LAN` gateway/peer pings 8/8, `rx_checksum_errors` 0.

What is left is mostly instruction fetch (no I-cache, about 9 cycles per instruction from ISRAM)
and lwIP's own work; next steps on the hardware side are the ETH interrupt (no busy polling) and an
I-cache (`docs/md/fpga/fpga_request_freertos.md` in the workspace).

## Files

```text
NET_PERF/
├── CMakeLists.txt, CMakePresets.json, Kconfig
├── sdkconfig            # board: 1 MiB timed, 64 KiB checked, no DHCP/DNS, TCP window 8 MSS
├── sdkconfig.FX1        # VP: 64 KiB timed, 16 KiB checked
├── Inc/lwipopts_app.h   # pools; FX1_FPGA: no lwIP asserts (48 KiB window)
├── Src/main.c
└── run_vp.py            # VP runner (every check and the VP verdict)
```
