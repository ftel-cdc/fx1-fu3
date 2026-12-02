# FX1 camera → H.264 → Ethernet → RTSP

The board encodes camera frames with the SISLAB H.264 encoder and sends them as RTP over its Ethernet port (FMC02, VSC8531, 100 Mbit/s). A small relay on the PC connected to that port turns the RTP stream into an RTSP server that VLC, ffplay or any NVR can open.

```
IMX274 → CSI-2 → demosaic → writer → DDR → SISLAB H.264 → MAC → RJ45
                                                              │ RTP/UDP
                         gateway PC: fx1_rtsp_relay.py  ◄─────┘
                         rtsp://<gateway PC>:8554/fx1  ──► VLC / ffplay
```

## Addresses and ports

| What | Address / port | Notes |
|---|---|---|
| Board | **172.27.54.13**, MAC 02:46:58:31:00:13 | Change with `fx1_eth_stream_ctl.py --board-ip/--board-mac`. |
| Board control | UDP **5000** on the board | Receives the relay's subscribe packets ("FX1S"). |
| RTP into the PC | UDP **5004** on the gateway PC | H.264 RTP, payload type 96. |
| RTSP | TCP **8554** on the gateway PC | Path `/fx1`. Any path works. |
| RTP to UDP viewers | UDP 6970/6971 from the gateway PC | Only for viewers that ask for RTSP over UDP. |

The board does not need to know the PC's address. Once a second the relay sends `FX1S` to `172.27.54.13:5000`; the board then streams to the sender's IP, MAC and port. If the relay stops (`FX1X`, or 10 s without a subscribe), the board stops sending; the encoder keeps running.

## Gateway PC (the PC cabled to the board)

1. The card connected to the board must be in 172.27.54.0/26 together with the board, for example 172.27.54.10 or .12. On 2026-12-01 the board saw this PC as 172.27.54.10.
   - Check the card: `ip -4 addr`
   - Check that the board answers: `ping 172.27.54.13`
   - If another card of this PC (the office LAN) is in the same subnet, send the board's traffic through the cabled card, here `eth1`:
     ```
     sudo ip route add 172.27.54.13/32 dev eth1
     ```
2. Python 3.6 or newer. The relay uses the standard library only.
3. Firewall:
   - Allow UDP 5004 in.
   - If viewers on other machines will watch, also allow TCP 8554 in.
   - For example: `sudo ufw allow 5004/udp; sudo ufw allow 8554/tcp`.
4. Copy `fx1_rtsp_relay.py` to the PC and start it:
   ```
   python3 fx1_rtsp_relay.py --board-ip 172.27.54.13
   ```
   Every second it prints one line, for example:
   ```
   t=12s fps=10.0 kbps=2650 pkts=1234 lost=0 reorder=0 frames=120 viewers=1 board streaming 1280x720 frames=130
   ```
   Output goes to `fx1_relay_<timestamp>/`: `relay.log` and `stream.h264` (the received stream, playable with `ffplay stream.h264`).
5. Watch the stream:
   - On the gateway PC: `ffplay -rtsp_transport tcp rtsp://127.0.0.1:8554/fx1`
   - From another machine: VLC → Media → Open Network Stream → `rtsp://<gateway PC IP>:8554/fx1`. In Preferences → Input/Codecs, select "RTP over RTSP (TCP)" if UDP is blocked.
6. Send `relay.log` back, so it can be kept with the board-run log in `logs/`.

Self-test without a board, on any PC: `python3 fx1_rtsp_relay.py --model some.h264 --loop`, then open `rtsp://127.0.0.1:8554/fx1`. This was checked on hw-station-1 on 2026-12-01 (`logs/20261201_165534_rtsp_relay_model_test.log`): TCP and UDP viewers decoded every frame and the relay counted 0 lost packets.

## Board side (hw-station-1, UART0)

1. Program the PDI `builds/<ts>_h264_uart_app_cam_eth_*`. Programming replaces whatever is loaded on the shared board.
2. Run:
   ```
   cd FX1/hw/fpga_eth && FX1_UART_RX_FILTER_FIX=1 source config/env_fu3_base.sh
   scripts/eth/fx1_eth_stream_ctl.py --build /home/buupq/fx1_fpga/builds/<ts>_h264_uart_app_cam_eth_... \
       --source camera --cam-mode 720p --res 1280x720 --fps 10 --mode ip
   ```
   The script:
   - loads the streaming firmware with BOOT (`cpu_h264_uart_app_cam_eth.img`);
   - sends ETH_INIT (PHY + MAC, link), ETH_CFG and CFG, plus CAM_INIT/CAM_WB for the camera;
   - sends STREAM, which runs until Ctrl-C or `--duration`.

   The firmware prints `LOG STREAM` once a second with fps, kbit/s, packets, repaired NAL boundaries and the destination. The log is `logs/<ts>_eth_rtsp_stream.log`.
3. Useful options:
   - `--source pattern` uses the built-in moving test pattern instead of the camera.
   - `--mode ionly` makes every frame an IDR. That is about 3x the bitrate of `ip`.
   - `--eth-test 100` sends 100 UDP test packets first; the relay prints `ETH_TEST packet #...`.
   - `--dest-ip 172.27.54.10` streams to a fixed PC without waiting for a subscribe, resolving its MAC by ARP.

## Plain UDP mode (firmware v5): no subscribe, no timeout, no host

By default the board streams only to a PC that subscribes, and stops 10 s after the last subscribe. In plain UDP mode the destination is fixed instead, like an ordinary UDP camera:
- The board sends RTP/UDP to `<dest-ip>:5004` all the time. Subscribes and unsubscribes do not change the destination; the board still answers them with its status.
- Nothing times out. If the PC does not answer ARP, the board asks again every second and starts sending as soon as it answers.
- `--dest-ip 255.255.255.255` broadcasts on the cable, without ARP.

Two ways to use it:

1. **From hw-station-1, then leave it running.** `--detach` starts STREAM and exits; the board keeps streaming until a byte arrives on UART0.
   ```
   scripts/eth/fx1_eth_stream_ctl.py --build <build> --boot <build>/cpu_h264_uart_app_cam_eth_v5.img \
       --source camera --cam-mode 720p --mode ip --dest-ip 172.27.54.10 --dest-lock --detach
   ```
2. **With no host at all.** `make cpu-h264-uart-app-cam-eth-auto-fw` builds `cpu_h264_uart_app_cam_eth_auto` with `FX1_APP_AUTOSTREAM`.
   - Change the destination with `FX1_AUTO_DEST_IP=0x...u` and `FX1_AUTO_DEST_PORT=...u`; the default is 172.27.54.10:5004.
   - If nothing arrives on UART0 within 2 s of the boot, the firmware itself runs CAM_INIT 720p (the test pattern if the camera fails), ETH_INIT, the fixed destination, CFG 1280x720 10 fps IP and STREAM. A stream that stops on an error starts again after a second.
   - Any UART byte returns it to command mode.
   - To start streaming right after the PDI is programmed, put it in the ISRAM of a PDI: build with `FX1_H264_FW_MEM=<...>/cpu_h264_uart_app_cam_eth_auto.mem`.
   - Loaded with `--boot`, it stays in command mode, because the BOOT handshake counts as a host.

On the receiving PC, any program that listens on UDP 5004 gets the RTP stream.
- `fx1_rtsp_relay.py --board-ip 172.27.54.13` works unchanged; its subscribes are only answered.
- `fx1_rtsp_relay.py --no-subscribe` sends nothing to the board.

## What the firmware does (fw/eth)

- **`fx1_eth.c`**
  - Drives the MAC through the fx1-fu3 reference driver `eth_drv.c` and the VSC8531 RMII setup.
  - Handles ARP, ping, the control port and RTP (RFC 6184: single NAL units or FU-A at 1400 bytes).
  - RTP payload is not copied: every packet is two DMA descriptors. One holds the headers built by the CPU; the other points at the encoder's NAL buffer in DDR.
- **`fx1_nal.c`**
  - Splits each encoder activation into NAL units as soon as it is encoded.
  - Repairs the SISLAB NAL boundary bug (the SDK's WA1, with no extra frame of latency).
  - Checked on 40 board captures: `make nal-host-test`.
- **Stream properties**
  - SPS and PPS are sent again before every IDR, so a viewer can join at any time.
  - The RTP timestamp is the 90 kHz capture time.
  - IPv4 header checksums are computed in software; the UDP checksum is 0.
- **Simulation:** `make eth-sim` runs CVA6, the MAC and a loopback PHY model, and checks MDIO, ARP, ICMP, subscribe and byte-exact RTP.
