# Neon network manager (`neon_net`)

One Ethernet interface on lwIP 2.2.1 over the `neon_eth` driver, on FreeRTOS
(default) or bare metal (`CONFIG_NEON_MDF_NET_NO_SYS`, see "Bare metal").
Include `neon_net.h`; use the lwIP socket (`lwip_*`), netconn or raw APIs for
traffic (bare metal: raw/altcp only).

```text
neon_net/
  neon_net.h                  public API (init/set_config/start/wait_ready/info/stats/stop/deinit)
  src/neon_net.c              manager: tcpip thread, ETH ownership, IRQ, link poll, IPv4 events
  src/neon_net_netif.c        lwIP netif on neon_eth (one copy each way, checksum offload)
  port/include/lwipopts.h     lwIP options from Kconfig; an app may add lwipopts_app.h
  port/include/arch/cc.h      compiler/platform glue (no C library needed)
  port/neon_net_port.c        LWIP_RAND, per-task errno, atoi, diagnostics, assert
  third_party/lwip/           lwIP STABLE-2_2_1_RELEASE, unmodified (see below)
```

## Build

```cmake
include(${NEON_MDF_PATH}/cmake/freertos.cmake)
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
neon_mdf_add_freertos(${NEON_MDF_TARGET} ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_net()                       # needs CONFIG_NEON_MDF_NET=y
target_link_libraries(app PRIVATE neon_mdf::net neon_mdf::freertos)
```

FX1 only; runs on the FPGA image (target `FX1_FPGA`: FU3 timer tick, Ethernet interrupt on the FU3
PLIC, `neon-mdf/guide/FX1_FPGA.md`). `FreeRTOSConfig.h` needs `configUSE_MUTEXES`,
`configUSE_RECURSIVE_MUTEXES` (lwIP's FreeRTOS port uses recursive mutexes), `configUSE_COUNTING_SEMAPHORES`,
`INCLUDE_vTaskSuspend`, `INCLUDE_vTaskDelay`, `INCLUDE_xTaskGetSchedulerState`,
32-bit ticks and a heap large enough for the tcpip thread (stack from Kconfig) and
the mailboxes. Set `configUSE_POSIX_ERRNO 1` so socket `errno` is per task.
`configMAX_PRIORITIES` must exceed `CONFIG_NEON_MDF_NET_TCPIP_PRIORITY`.

Kconfig (menu "FTEL FX1 network stack"): tcpip priority/stack, lwIP heap,
RX pbuf pool, TCP window, DHCP, DNS, link poll period, debug/statistics, and
`NEON_MDF_NET_LOOPBACK` (see Testing).

## Wall clock and SNTP (`neon_net_time.h`)

`CONFIG_NEON_MDF_NET_SNTP` builds lwIP's `apps/sntp` (poll mode, `SNTP_MAX_SERVERS` 2, server names through DNS,
responses checked against the request and corrected for the round trip). `neon_net_sntp_start(NULL, 0)` uses
`CONFIG_NEON_MDF_NET_SNTP_SERVER0/1` (default `pool.ntp.org`, `time.cloudflare.com`), every
`CONFIG_NEON_MDF_NET_SNTP_UPDATE_S`. The clock is an offset on `fx1_mtime()`: `neon_net_time_get()`,
`neon_net_time_unix()` (0 until set), `neon_net_time_wait()`, `neon_net_time_set()` (another source, e.g. the
console). Always built; only SNTP is optional. mbedTLS still does not check certificate dates
(`MBEDTLS_HAVE_TIME_DATE` off).

## Lifecycle

```c
neon_net_config_t config;
neon_net_get_default_config(&config);      /* neon_eth defaults, DHCP */
neon_net_init(&net, NEON_NET0);            /* starts tcpip once, acquires ETH0 */
neon_net_set_config(net, &config);         /* static IPv4, host name, MAC, PHY */
neon_net_register_callback(net, on_event, NULL);
neon_net_start(net);                       /* PHY autoneg, MAC/DMA, netif, DHCP */
neon_net_wait_ready(net, 10000U);          /* link up and IPv4 address */
...
neon_net_stop(net);                        /* netif removed, MAC stopped, ETH re-acquired */
neon_net_deinit(net);                      /* tcpip thread stays: lwIP has no deinit */
```

All calls are from FreeRTOS tasks on hart 0 after the scheduler started.

## Threading and ownership

`neon_eth` needs one serialized owner. Here that owner is **the lwIP core
lock** (`LWIP_TCPIP_CORE_LOCKING=1`): driver calls run in the tcpip thread
(timers, IRQ-scheduled service) or in a task that holds the lock (this API,
socket calls that reach `linkoutput`).

- PLIC source 6 (registered with `NEON_FX1_IRQ_Register`, priority 2):
  `neon_eth_irq_handler()` only, then one `tcpip_callbackmsg` posted from the
  ISR to run `neon_eth_process()` in the tcpip thread.
- `neon_eth_process()` returns its next poll interval (late DES0 write-back,
  error watch, idle 100 ms); it becomes an lwIP `sys_timeout`.
- RX frames are copied into `PBUF_POOL` buffers and queued with `tcpip_input`
  (`LWIP_TCPIP_CORE_LOCKING_INPUT=0`), so frames delivered while `linkoutput`
  reclaims a full ring never reenter the stack.
- TX copies the pbuf chain into one frame; on a full ring the service runs
  once and the frame is retried, else dropped (`tx_ring_full`).
- The PHY link is polled (`CONFIG_NEON_MDF_NET_LINK_POLL_MS`); on link up the
  MAC rate follows autonegotiation (`neon_eth_set_speed`) **before**
  `netif_set_link_up()`, which also starts DHCP.

Event callbacks run in the tcpip thread with the core lock held: no blocking,
no `neon_net_*` calls.

## lwIP configuration notes

- `ETH_PAD_SIZE 2`: IPv4 headers 4-byte aligned in pbufs.
- Data path: TX hands the pbuf chain to `neon_eth_transmit_segments`, which
  copies it straight into the DMA buffer; RX copies the frame from the DMA
  buffer into a `PBUF_POOL` pbuf inside the driver callback. One copy each way,
  by 32-bit words (frame and pbuf payload both 2 bytes past a word boundary).
- Checksums (`CONFIG_NEON_MDF_NET_CHECKSUM_OFFLOAD`, default y; per-netif control,
  `LWIP_CHECKSUM_CTRL_PER_NETIF`): the MAC inserts the IPv4 header and TCP
  checksums on transmit (it masks the fields while it computes, MAS 6.9) and
  checks them on receive (DES0 verdict, MAS 6.8); the netif drops a frame the
  MAC flags (`rx_checksum_errors`) and checks in software what the MAC did not
  verify (truncated or malformed frames). UDP and ICMP stay in software: the
  MAC skips IPv4 fragments (large UDP) and ICMP. A TCP segment carried in IPv4
  fragments (rare) reaches TCP unchecked. With the option off, software does
  every checksum and the MAC re-inserts the same values.
- `LWIP_COMPAT_SOCKETS 0`: use `lwip_socket()`, `lwip_connect()`, ... BSD-name
  macros clash with newlib headers and with struct members named `connect`.
- The FX1 image links no C library: `LWIP_NO_CTYPE_H`, own `atoi`,
  `__errno()` (FreeRTOS per-task errno), minimal printf for `LWIP_PLATFORM_DIAG`.
- `LWIP_RAND()` is a xorshift seeded from the MAC address and mtime —
  **not cryptographic** (TCP ISN, DNS IDs). Replace with a TRNG when FX1 has one.
- Assertions are on (`LWIP_PLATFORM_ASSERT` prints and calls `fx1_fail`).

## Testing

`examples/NET_LAN` serves ICMP/UDP/TCP tests on a real LAN on the FPGA board (`FX1_FPGA`, FreeRTOS
with the Ethernet interrupt by default, or bare metal); `examples/NET_MQTT` and `examples/NET_TLS`
(MQTT, HTTPS, MQTTS against EMQX over the raw API and altcp TLS) run on the same board. Results:
`neon-mdf/guide/FX1_FPGA.md` §7.

`examples/NET_Loopback` (VP, `--eth-peer loopback`) builds with
`CONFIG_NEON_MDF_NET_LOOPBACK=n`: traffic to the own address leaves through the
MAC/DMA/PHY and comes back from the line, so ARP, ICMP echo, UDP (with IPv4
fragmentation) and a TCP echo run over the real driver. The VP has no host
network (`vp_fx1/vp/doc/VP_FX1_V3.0/eth/README.md`, "Limits"): DHCP, LAN peers
and the Internet need the FPGA.

## Bare metal (`CONFIG_NEON_MDF_NET_NO_SYS=y`)

lwIP `NO_SYS=1`: no tcpip thread, sockets or netconn, no FreeRTOS and no
interrupt. The application's main loop is the single owner of the driver and
of lwIP and calls `neon_net_poll()` every few milliseconds:

```cmake
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
neon_mdf_add_net()                         # no neon_mdf_add_freertos()
target_link_libraries(app PRIVATE neon_mdf::net)
```

```c
neon_net_init(&net, NEON_NET0);            /* lwip_init() once, acquires ETH0 */
neon_net_set_config(net, &config);
neon_net_start(net);
neon_net_wait_ready(net, 45000U);          /* polls meanwhile */
for (;;) {
    neon_net_poll(net);                    /* driver service, RX to lwIP, lwIP timers */
    /* lwIP raw API (udp_*, tcp_*, raw_*) callbacks run inside neon_net_poll() */
}
```

- `neon_net_poll()` runs `neon_eth_process()` (RX ring, TX reclaim, error
  watch), then hands the frames that pass queued (16 at most) to
  `ethernet_input`, then `sys_check_timeouts()` (DHCP, ARP, TCP, link poll).
  Frames are never fed to lwIP from inside the driver callback, so lwIP may
  transmit from its callbacks.
- `sys_now()` comes from `fx1_mtime()` (CLINT on the VP, `mcycle` on
  `FX1_FPGA`) as accumulated 32-bit deltas: no 64-bit division; call
  `neon_net_poll()` (or anything calling `sys_now`) at least every 42 s.
- `neon_net_wait_ready()` polls; event callbacks run inside `neon_net_poll()`
  or `neon_net_start()`.
- Without interrupts the RX ring (16 frames) is drained only by the poll:
  while the loop blocks (for example printing many lines at 115200 baud), the
  MAC drops frames (`neon_eth_stats_t.mac_rx_dropped`).
- Code: about 30 KiB of lwIP (TCP, UDP, ICMP, raw, ARP, DHCP, IPv4 fragments)
  at `-Os`; see `examples/NET_LAN` (46 KiB image on `FX1_FPGA`).

## Third party

`third_party/lwip` is lwIP `STABLE-2_2_1_RELEASE` (commit
`77dcd25a72509eb83f72b033d219b1d40cd8eb95`, https://github.com/lwip-tcpip/lwip):
`src/` and `contrib/ports/freertos/` copied unmodified, with `COPYING`
(BSD-3-Clause) and `README`. It is excluded from clang-format. Its own
`src/Filelists.cmake` is not included because it writes into the source tree;
the source list is in `CMakeLists.txt`.
