# NET_LAN

Phase 1C LAN example: ICMP, UDP and TCP over `neon_net` (lwIP 2.2.1) and the `neon_eth` driver.
Default (`sdkconfig`): FreeRTOS, neon_net's tcpip thread owns the driver and is woken by the Ethernet
interrupt (FU3 PLIC on the FPGA image); the example's task drives the test and calls the lwIP raw API
under `LOCK_TCPIP_CORE()`. With `CONFIG_NEON_MDF_NET_NO_SYS=y` one polled main loop owns the network
(`neon_net_poll()`), no FreeRTOS, no interrupt.

| Service | Port | Purpose |
|---|---|---|
| ICMP echo | — | answered by lwIP |
| UDP echo | 7 | datagrams back to the sender, IPv4 fragments up to 8000 bytes |
| TCP echo | 7 | byte stream back (flow controlled) |
| TCP discard | 9 | board receive rate |
| TCP chargen | 19 | board send rate (one 1460-byte pattern again and again) |
| UDP control | 5000 | `stats`, `ping a.b.c.d [n]` (the board pings), `quit` |

## Targets

| Preset | Platform | What runs |
|---|---|---|
| `FX1` | VP (`fx1_soc --eth-peer loopback`) | self test against the own address through MAC, DMA and PHY: ARP, 3 pings, UDP 1..8000 bytes, TCP echo/discard/chargen 16 KiB, stop/deinit; 18 PASS checks, VP verdict (legacy; needs `CONFIG_NEON_MDF_NET_NO_SYS=y`) |
| `FX1_FPGA` | fx1_v2_fpga Ethernet image on the VP1902 board, FreeRTOS + Ethernet IRQ | DHCP (static fallback), ping the gateway, serve the host test until `quit`, `q` on the console or `CONFIG_NET_LAN_SERVE_SECONDS`; returns to the UART monitor |

## VP

```sh
cmake --preset FX1 -DNEON_FX1_VP_EXECUTABLE=/path/to/fx1_soc
cmake --build --preset FX1 --target run-vp     # build/FX1/vp/{platform.log,result.json}
```

## FPGA

Needs the PDI of `fx1_v2_fpga/scripts/eth` programmed (UART monitor prompt `eth>` on UART0,
115200 8N1) and the reworked Ethernet card port 1 (RMII) on a LAN.

```sh
cmake --preset FX1_FPGA
cmake --build --preset FX1_FPGA                         # build/FX1_FPGA/net_lan.elf.bin (74 KiB)
cmake --build --preset FX1_FPGA --target run-fpga       # upload (XMODEM) + run + console log
# or: neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py run build/FX1_FPGA/net_lan.elf
```

When the console prints `READY` and the address, run from a PC that reaches the board:

```sh
python3 tools/net_lan_host.py <board-ip>        # 10 tests, sends "quit" at the end
```

The image is linked at the monitor's window (SYSRAM `0xC0000000`, 200 KiB, executable); data,
lwIP pools, the FreeRTOS heap and the Ethernet rings follow in the shared SYSRAM; see
`neon-mdf/guide/FX1_FPGA.md`. The
application returns to the monitor (`FX1 APP EXIT 00005555` = pass), so the next image can be
loaded without resetting the board.

Kconfig (menu "NET_LAN example"): DHCP and its timeout (45 s by default: a switch port with
classic spanning tree forwards about 30 s after the link comes up), the static address, a peer
host pinged at start (`NET_LAN_PEER_IP`, for a segment without gateway), pings count, serve time,
and `NET_LAN_SNIFF_FRAMES` (prints source MAC/IP of the first received frames, for an unknown
segment).

The committed `sdkconfig` is the lab setup of 2026-11-30: no DHCP, static `172.27.54.12/26`,
gateway `172.27.54.10`, peer `172.27.54.56` (the test PC on the same switch; that switch is on
another VLAN than the dev PC, so the host test runs on the peer). For a LAN with DHCP set
`CONFIG_NET_LAN_DHCP=y`.

## Result on the board (2026-11-30)

fx1_v2_fpga `3e1abb3`, PDI `eth_bringup_3011_1440`, VSC8531 port 1 RMII 100 Mbps full duplex.

Run 1, DHCP (lease `172.30.38.52/24`), host = the dev PC in another routed subnet; the board
pinged the gateway 3/4 and the dev PC 3/3 (3 ms):

| Test (`tools/net_lan_host.py`) | Result |
|---|---|
| ICMP echo x10 | 10/10, RTT 0.7–27 ms (avg 4 ms) |
| UDP echo 1..1472 bytes / IPv4 fragments 1473..8000 | 6/6, 4/4 |
| UDP echo 200 x 256 bytes | 200/200, 429 round trips/s |
| TCP echo 256 KiB | verified, 4.4 Mbit/s each way |
| TCP discard 256 KiB (board RX) | 3.3–3.4 Mbit/s |
| TCP chargen 256 KiB (board TX) | verified, 5.0 Mbit/s |
| board pings the host, `stats`, `quit` | 3/3 pings (3 ms), PASS |

Run 2, static `172.27.54.20/26` on the lab switch, no gateway: the board pinged the peer
`172.27.54.56` 4/4 (3.0–3.5 ms), served until `q` on the console, stopped cleanly, verdict PASS.
Run 3, the committed static `172.27.54.12/26`: gateway `172.27.54.10` 4/4 and peer `.56` 4/4 (3.0–3.7 ms),
7/7 checks. The host test from the peer (`net_lan_host.py 172.27.54.12` on `.56`) is still to be run.

Run 4, 2026-12-02, PDI `eth_0122_0212` (fx1_v2_fpga `a721f4b`: SYSRAM 4 MiB, DDR4 256 MiB), same
setup: gateway 4/4 and peer 4/4 (3.0–3.6 ms), 7/7 checks. The dev PC (`172.27.54.11/26`, gateway
`.1`) is on another VLAN that reuses the same address range: ARP for `.12` and `.56` gets no answer
(the `.10` it sees there is another host), so the host test still has to run on `.56`.

Run 5, 2026-12-09, PDI `eth_irq_timer_0912` (fx1_v2_fpga `ea67093`: FU3 PLIC + timer), **FreeRTOS with
the Ethernet interrupt**: link 100 Mbps, gateway 4/4 and peer 4/4 (RTT shown about 1 ms: the task
sleeps one 1 ms tick per check), 13 frames each way, 0 errors, `q`, clean stop, 7/7 checks.

Board counters: 0 RX CRC errors, 0 descriptor errors, 0 lwIP buffer drops. The rate is bound by
the CPU (CVA6 without caches at 100 MHz, every instruction fetched over AXI; runs 1-3 still had
byte-wise copies and software checksums; the CPU cost per byte has since dropped about fourfold,
see `examples/NET_PERF`),
not by the MAC.

## Files

```text
NET_LAN/
├── CMakeLists.txt, CMakePresets.json, Kconfig, sdkconfig
├── Inc/lwipopts_app.h        # pool sizes
├── Inc/FreeRTOSConfig.h      # FreeRTOS (FPGA: FU3 timer tick 1 kHz)
├── Src/main.c                # services, VP self test, FPGA serve loop (FreeRTOS task or main loop)
├── run_vp.py                 # VP runner (requires every check and the VP verdict)
└── tools/net_lan_host.py     # host side of the LAN test (standard library only)
```
