# NET_MQTT

MQTT 3.1.1 over **plain TCP** to an EMQX broker from the FX1_FPGA board, while the TLS build of
`examples/NET_TLS` (~180 KiB) does not fit the 48 KiB application window of the current FPGA image.
Same source and Kconfig as `NET_TLS` (`../NET_TLS/Src/main.c`, `rsource "../NET_TLS/Kconfig"`),
built with `CONFIG_NEON_MDF_TLS=n`: no HTTPS, MQTT CONNECT, SUBSCRIBE QoS 1, PUBLISH QoS 1 x3 delivered
back, DISCONNECT. Image 42.8 KiB (`-Os`, no DHCP, no lwIP assertions, no IPv4 fragmentation).

Committed `sdkconfig` (lab setup 2026-11-30): static `172.27.54.12/26`, gateway `172.27.54.10`, DNS
`8.8.8.8`, broker `broker.emqx.io:1883`, topic `fx1/net_mqtt/<client id>`. The board needs a route to
the Internet on TCP 1883 and to the DNS server (the dev PC's company network only allows 443 through
its proxy).

```sh
cmake --preset FX1_FPGA
cmake --build --preset FX1_FPGA                     # build/FX1_FPGA/net_mqtt.elf.bin
cmake --build --preset FX1_FPGA --target run-fpga   # load + run through the UART monitor
```

Validation without a network: the same file with `NET_TLS_REMOTE=n` runs a minimal broker on its own
address; on the VP (`--eth-peer loopback`) 10/10 checks PASS (2026-11-30).

## Result on the board (2026-11-30)

fx1_v2_fpga ETH PDI `eth_bringup_3011_1440`, lab switch with Internet through `172.27.54.10`: 10/10 PASS.
DNS `broker.emqx.io` → 44.232.241.40, CONNECT 581 ms, SUBSCRIBE QoS 1, three PUBLISH QoS 1 acknowledged
and delivered back by the broker (207–441 ms), DISCONNECT, clean stop, verdict `0x00005555`.
