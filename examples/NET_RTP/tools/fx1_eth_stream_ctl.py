#!/usr/bin/python3
"""Board side of the FX1 Ethernet RTSP stream: drives the FX1 UART app over UART0.

Runs on the host with the board UART (hw-station-1); the RTSP relay runs on the
PC cabled to the board's Ethernet (scripts/eth/fx1_rtsp_relay.py, README_rtsp.md).

  1. connect (115200, then --baud), BOOT the streaming firmware
     cpu_h264_uart_app_cam_eth.img (unless the image already has Ethernet)
  2. ETH_INIT: VSC8531 RMII init, MAC init, link
  3. ETH_CFG: board IP/MAC, optional fixed destination (--dest-ip), MTU
  4. optional PHY loopback self-test (--loopback N, no partner needed) and
     ETH_TEST (--eth-test N): N UDP "FX1T" packets to the destination
  5. CFG (+ CAM_INIT/CAM_WB for the camera, PATTERN for the pattern source)
  6. STREAM until Ctrl-C or --duration; the firmware prints one "LOG STREAM"
     line per second (fps, kbit/s, packets, repaired boundaries, destination)
  7. ETH_STATUS

Without --dest-ip the board streams to the PC that subscribes (the relay sends
"FX1S" to UDP 5000 every second), so start the relay first or any time later.

Log: <logs-root>/<ts>_eth_rtsp_stream.log (+ folder with uart_raw.bin, uart_text.log),
header with the build folder and PDI md5. The PDI is not programmed here
(scripts/h264/vivado_program_pdi.tcl does that).

  fx1_eth_stream_ctl.py --build builds/<ts>_h264_uart_app_cam_eth_... --source camera --mode ip
  fx1_eth_stream_ctl.py --build ... --source pattern --res 1280x720 --fps 10 --duration 60
"""
from __future__ import annotations

import argparse
import hashlib
import os
import signal
import socket
import struct
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # NET_RTP/tools: fx1_uart_test.py is next to this file
import fx1_uart_test as u  # noqa: E402  (Port, App, constants)

CMD_ETH_INIT, CMD_ETH_CFG, CMD_STREAM, CMD_ETH_STATUS, CMD_ETH_TEST = 0x30, 0x31, 0x32, 0x33, 0x34
ETH_CFG_LOCK = 1   # ETH_CFG flags: fixed destination (plain UDP)
APP_FLAG_ETH = 8
u.ERRORS.update({
    0xdead0817: "ETH_NOT_UP (send ETH_INIT first)", 0xdead0818: "ETH_TX (transmit ring did not drain)",
    0xdead0901: "ETH_ID (no FTEL MAC at 0x0840_0000: image without FX1_ETH?)",
    0xdead0902: "ETH_MDIO (PHY does not answer on MDIO)", 0xdead0903: "ETH_PHY_ID (not a VSC8531)",
    0xdead0904: "ETH_PHY_RESET", 0xdead0905: "ETH_PHY_MODE (reg23 not RMII)",
    0xdead0906: "ETH_INIT (eth_init failed)", 0xdead0907: "ETH_NOT_UP", 0xdead0908: "ETH_TX_FULL",
    0xdead0909: "ETH_NO_DEST (no subscriber and no --dest-ip)", 0xdead090a: "ETH_ARP (destination did not answer ARP)",
    0xdead090b: "ETH_LEN", 0xdead090c: "ETH_TX_ERR", 0xdead090d: "ETH_CFG",
})
EX_ROOT = Path(__file__).resolve().parents[1]     # fx1-fu3/examples/NET_RTP
WORKSPACE = EX_ROOT.parents[2]                   # /home/buupq/fx1_fpga (logs/)


def ip_u32(text: str) -> int:
    return struct.unpack(">I", socket.inet_aton(text))[0] if text else 0


def ip_str(v: int) -> str:
    return socket.inet_ntoa(struct.pack(">I", v))


def send(port: u.Port, cmd: int, payload: bytes = b"") -> int:
    port.seq = (port.seq + 1) & 0xFF
    head = struct.pack("<BBH", cmd, port.seq, len(payload))
    port.write(b"FX1C" + head + payload + struct.pack("<I", (sum(head) + sum(payload)) & 0xFFFFFFFF))
    return port.seq


def wait_response(port: u.Port, cmd: int, seq: int, timeout: float):
    while True:
        pkt = port.next_packet(timeout)
        if pkt[0] == "R" and pkt[1] == cmd and pkt[2] == seq:
            return pkt[3], u.words(pkt[4])


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", default=os.environ.get("FX1_UART_DEV", "/dev/ttyUSB0"))
    ap.add_argument("--baud", type=int, default=1562500, help="UART rate after connect (divisor 4, board-verified)")
    ap.add_argument("--build", type=Path, help="builds/<...> folder of the programmed PDI (log header, BOOT image)")
    ap.add_argument("--boot", type=Path, help="streaming firmware .img (default: from --build, else build/fw)")
    ap.add_argument("--no-boot", action="store_true", help="use the firmware already running")
    ap.add_argument("--source", choices=["camera", "pattern"], default="camera")
    ap.add_argument("--cam-mode", choices=sorted(u.CAM_MODES), default="720p")
    ap.add_argument("--wb", default="1.36,1,1.39", help="camera white balance R,G,B")
    ap.add_argument("--bayer-phase", type=int, default=0)
    ap.add_argument("--res", default="1280x720")
    ap.add_argument("--fps", type=float, default=10.0)
    ap.add_argument("--qp", type=int, default=28)
    ap.add_argument("--mode", default="ip",
                    help="GOP: ionly, ip (I P I P), ibp (M=3: I B P), ipb (M=4: I B P P), ipb8, or gopN "
                         "(N = I-to-I distance 1..15; N >= 3 has B frames). B GOPs need firmware with B-frame STREAM "
                         "and --slots >= 16 for the camera")
    ap.add_argument("--seq-frames", type=int, default=30000, help="frames per encoder sequence (<= 32768)")
    ap.add_argument("--slots", type=int, default=8)
    ap.add_argument("--board-ip", default="172.27.54.13")
    ap.add_argument("--board-mac", default="", help="aa:bb:cc:dd:ee:ff (default firmware 02:46:58:31:00:13)")
    ap.add_argument("--dest-ip", default="", help="fixed destination (default: whoever subscribes)")
    ap.add_argument("--dest-port", type=int, default=5004)
    ap.add_argument("--dest-lock", action="store_true",
                    help="plain UDP: with --dest-ip the destination stays fixed (no subscribe, no 10 s timeout, "
                         "ARP retried every second); --dest-ip 255.255.255.255 broadcasts. Needs firmware v5")
    ap.add_argument("--detach", action="store_true",
                    help="start STREAM and exit, leaving the board streaming (stop it later with any UART byte)")
    ap.add_argument("--src-port", type=int, default=5004,
                    help="board's RTP source port; 5000 (the control port) lets the RTP pass a stateful "
                         "firewall on the PC as the reply to the relay's subscribe")
    ap.add_argument("--mtu", type=int, default=1400, help="RTP payload bytes per packet")
    ap.add_argument("--eth-test", type=int, default=0, help="send N UDP test packets before streaming")
    ap.add_argument("--loopback", type=int, default=0,
                    help="PHY near-end loopback self-test with N frames after ETH_INIT (no cable partner needed)")
    ap.add_argument("--loopback-size", type=int, default=1000, help="payload bytes of the loopback frames (64..1400)")
    ap.add_argument("--loopback-only", action="store_true", help="stop after the loopback test")
    ap.add_argument("--frames", type=int, default=0, help="stop after N frames (0 = no limit)")
    ap.add_argument("--duration", type=float, default=0, help="stop after N seconds (0 = Ctrl-C)")
    ap.add_argument("--status-ms", type=int, default=1000)
    ap.add_argument("--verbose-fw", action="store_true", help="one LOG line per frame")
    ap.add_argument("--enc-mhz", type=int, default=0,
                    help="encoder (PERF counter) clock in MHz, e.g. 190 or 200: the firmware logs encode "
                         "times with it (STREAM word 4; needs the encode-log firmware, 0 = not sent)")
    ap.add_argument("--cam-nofix", action="store_true",
                    help="cam platform: encode the writer's 1080-row slot without moving its chroma planes")
    ap.add_argument("--no-eth", action="store_true",
                    help="encode-only STREAM (flag bit 1): no ETH_INIT/ETH_CFG/ETH_STATUS, for PDIs without "
                         "Ethernet (needs the encode-only STREAM firmware)")
    ap.add_argument("--logs-root", type=Path, default=WORKSPACE / "logs")
    args = ap.parse_args()
    if args.no_eth and (args.dest_lock or args.loopback or args.eth_test or args.detach):
        ap.error("--no-eth excludes --dest-lock, --loopback, --eth-test and --detach")
    if args.dest_lock and not args.dest_ip:
        ap.error("--dest-lock needs --dest-ip (the PC that receives the UDP stream, or 255.255.255.255)")
    # SIGTERM (and SIGINT, ignored by a background job of a non-interactive shell)
    # stop the stream like Ctrl-C: the stop byte is sent and the result logged.
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, signal.default_int_handler)

    w, h = (int(v) for v in args.res.lower().split("x"))
    stamp = time.strftime("%Y%m%d_%H%M%S")
    base = args.logs_root / f"{stamp}_eth_rtsp_stream"
    base.mkdir(parents=True, exist_ok=True)
    log = open(str(base) + ".log", "a")

    def say(text: str) -> None:
        line = f"[{time.strftime('%H:%M:%S')}] {text}"
        print(line, flush=True)
        log.write(line + "\n")
        log.flush()

    say(f"=== FX1 Ethernet RTSP stream — {time.strftime('%Y-%m-%d %H:%M:%S')} on {os.uname().nodename} "
        f"as {os.environ.get('USER', '?')}")
    say(f"rerun: {' '.join(sys.argv)}")
    if args.build:
        pdis = sorted(args.build.glob("*.pdi"))
        md5 = hashlib.md5(pdis[0].read_bytes()).hexdigest() if pdis else "?"
        say(f"Build folder : {args.build}")
        say(f"PDI          : {pdis[0] if pdis else '?'} (md5 {md5})")
    else:
        say("Build folder : (not given; pass --build builds/<...> to record it)")
    boot = None
    if not args.no_boot:
        boot = args.boot
        if boot is None and args.build:
            imgs = sorted(args.build.glob("cpu_h264_uart_app_cam_eth*.img"))
            boot = imgs[0] if imgs else None
        if boot is None:
            boot = EX_ROOT / "build/net_rtp.img"   # make (NET_RTP/Makefile)
        say(f"BOOT image   : {boot} (md5 {hashlib.md5(boot.read_bytes()).hexdigest()})")
    say(f"Outputs      : {base}")

    port = u.Port(args.port, u.BOOT_BAUD, open(base / "uart_raw.bin", "wb"), open(base / "uart_text.log", "w"),
                  lambda line: say(line))
    app = u.App(port, say)
    rc = 0
    try:
        try:
            info = app.connect(u.BOOT_BAUD if boot else args.baud)
        except u.AppError:
            # a previous run left the firmware at --baud: connect there (BOOT works at any rate)
            info = app.connect(args.baud)
        if boot:
            app.boot(boot, info["staging"])
            info = app.connect(args.baud)
        if not args.no_eth and not info["flags"] & APP_FLAG_ETH:
            raise u.AppError("the running firmware has no Ethernet (flags 0x%x); BOOT cpu_h264_uart_app_cam_eth.img"
                             % info["flags"])
        if not info["ddr_calibrated"]:
            raise u.AppError("DDR not calibrated")

        # Ethernet (skipped by --no-eth: encode-only STREAM, nothing is sent)
        if args.no_eth:
            say("--no-eth: no ETH_INIT/ETH_CFG; STREAM encodes only (sizes and timing measured, no packets)")
        else:
            st, v = wait_response(port, CMD_ETH_INIT, send(port, CMD_ETH_INIT, struct.pack("<I", 5000)), 30)
            say("ETH_INIT: %s id=0x%08x buildcfg=0x%08x phy=0x%08x reg23=0x%04x bmsr=0x%04x aux=0x%04x link=%d"
                % (u.err_name(st) if st else "OK", *v[:7]))
            if st:
                raise u.AppError(f"ETH_INIT: {u.err_name(st)}")
            if not v[6]:
                say("WARNING: no Ethernet link (cable to the gateway PC, its card up?); streaming starts anyway")
            mac = bytes(int(x, 16) for x in args.board_mac.split(":")) if args.board_mac else bytes(6)
            cfg = struct.pack("<I6sHIHHHH", ip_u32(args.board_ip), mac, ETH_CFG_LOCK if args.dest_lock else 0,
                              ip_u32(args.dest_ip), args.dest_port, args.src_port, args.mtu, 0)
            st, v = wait_response(port, CMD_ETH_CFG, send(port, CMD_ETH_CFG, cfg), 10)
            locked = len(v) > 8 and v[8]
            if args.dest_lock and not locked:
                raise u.AppError("ETH_CFG: the running firmware has no fixed destination (BOOT firmware v5 or newer)")
            say(f"ETH_CFG: {u.err_name(st) if st else 'OK'} board {ip_str(v[0])}, destination "
                + (f"{ip_str(v[1])}:{v[2]} (MAC {'known' if v[3] else 'unknown, ARP retried every second'})"
                   + (", fixed: plain UDP, no subscribe or timeout" if locked else "") if v[1] else
                   "= the subscriber (start fx1_rtsp_relay.py on the gateway PC)") + f", MTU {v[5]}")
            if args.loopback:
                # PHY near-end loopback self-test: TX DMA (one and two descriptors, payload
                # from DDR), MAC, RMII, PHY and RX DMA without any cable partner.
                st, v = wait_response(port, CMD_ETH_TEST, send(port, CMD_ETH_TEST,
                                      struct.pack("<III", args.loopback, args.loopback_size, 1)), 60)
                k = dict(zip(["sent", "ok", "bad", "lost", "other", "tx_err", "desc_rb_err", "first_bad", "link"], v or []))
                say(f"LOOPBACK {args.loopback} x {args.loopback_size} B: {u.err_name(st) if st else 'PASS'} {k}")
                if args.loopback_only:
                    st, v = wait_response(port, CMD_ETH_STATUS, send(port, CMD_ETH_STATUS), 10)
                    say(f"ETH_STATUS words: {v}")
                    say(f"=== end, rc={1 if st or k.get('ok') != args.loopback else 0}")
                    return 1 if k.get("ok") != args.loopback else 0
            if args.eth_test:
                st, v = wait_response(port, CMD_ETH_TEST, send(port, CMD_ETH_TEST, struct.pack("<II", args.eth_test, 1000)), 30)
                say(f"ETH_TEST {args.eth_test} x 1000 B: {u.err_name(st) if st else 'OK'} sent={v[0] if v else 0}")

        # Encoder configuration and source
        gop_m, gop_n = (3, 2) if args.mode == "ibp" else u.gop_of(args.mode)
        if gop_m > 2 and args.source == "camera" and args.slots < 16:
            raise u.AppError("B GOPs with the camera need --slots 16 or more (frames wait for the next P)")
        flags = (u.CFG_FLAG_VERBOSE if args.verbose_fw else 0)
        if gop_m > 1:
            flags |= u.CFG_FLAG_ORDER | (gop_m << 8) | (gop_n << 12)   # STREAM does not use the order table
        seq = min(args.seq_frames, 32768 if gop_m > 1 else 65535)
        source = u.SOURCES[args.source]
        if args.source == "camera":
            if not info.get("camera"):
                raise u.AppError("this image has no camera")
            ci = app.cam_init(args.cam_mode, w, h, args.bayer_phase)
            say(f"CAM_INIT {args.cam_mode}: raw {ci['raw_w']}x{ci['raw_h']}, {ci['frames_0p2s']} frames in 0.2 s, "
                f"I2C errors {ci['i2c_errors']}")
            app.cam_wb(tuple(float(x) for x in args.wb.split(",")))
        # Coded height: a multiple of 16; the SPS crops the rest (1080 = 1088 - 2 * 4).
        coded_h = (h + 15) // 16 * 16
        flags |= u.CFG_FLAG_CAM_NOFIX if args.cam_nofix else 0
        cfgp = struct.pack("<HHIIBBBBIII", w, coded_h, round(args.fps * 1000), seq, args.qp, source, 0, args.slots, 1,
                           ((coded_h - h) // 2) << 6, flags)
        fb, stride, cmb, max_slots, period = app.ok(u.CMD_CFG, cfgp, what="CFG")
        say(f"CFG {w}x{coded_h} (shown {h} rows) {args.fps:g} fps QP {args.qp} GOP {args.mode} source {args.source} x{args.slots}, "
            f"sequence {seq} frames, frame {fb} B")
        if args.source == "pattern":
            cyc = app.ok(u.CMD_PATTERN, what="PATTERN", idle_timeout=120)[0]
            say(f"PATTERN: {args.slots} frames in {cyc / u.CPU_HZ:.2f} s")

        # Stream
        say("STREAM: Ctrl-C stops" + (f" (or after {args.duration:g} s)" if args.duration else ""))
        sflags = (1 if args.verbose_fw else 0) | (2 if args.no_eth else 0)
        spay = struct.pack("<III", args.frames, sflags, args.status_ms)
        if args.enc_mhz:
            spay += struct.pack("<I", args.enc_mhz)
        sseq = send(port, CMD_STREAM, spay)
        if args.detach:
            # Leave the board streaming: watch the first status lines, then exit
            # without sending anything (any byte on UART0 would stop the stream).
            t_end = time.monotonic() + 4.0
            while time.monotonic() < t_end:
                port.fill(0.2)
            port._text(bytes(port.buf))
            port.buf.clear()
            say("--detach: the board keeps streaming; any byte on UART0 stops it "
                "(for example fx1_eth_stream_ctl.py --no-boot, or a terminal)")
            say("=== end, rc=0 (stream left running)")
            return 0
        stopped = False
        # next_packet() waits on an idle timeout and the firmware prints a status
        # line every second, so the --duration stop is sent from a timer thread.
        timer = None
        if args.duration:
            def stop_stream():
                say(f"--duration {args.duration:g} s reached: stopping the stream")
                port.write(b"S")
            timer = threading.Timer(args.duration, stop_stream)
            timer.daemon = True
            timer.start()
        while True:
            try:
                pkt = port.next_packet(30.0)
                if pkt[0] == "R" and pkt[1] == CMD_STREAM and pkt[2] == sseq:
                    st, v = pkt[3], u.words(pkt[4])
                    break
            except KeyboardInterrupt:
                if not stopped:
                    say("Ctrl-C: stopping the stream")
                    port.write(b"S")
                    stopped = True
        if timer:
            timer.cancel()
        names = ["frames", "sent", "no_dest", "bytes", "rtp_pkts", "repaired", "bad", "late", "tx_errors",
                 "wall_ms", "max_enc_cycles", "sequences"]
        r = dict(zip(names, v))
        fps = r.get("frames", 0) / (r.get("wall_ms", 1) / 1000.0) if r.get("wall_ms") else 0.0
        say(f"STREAM end: {u.err_name(st) if st else 'OK'} {r}; {fps:.2f} fps, "
            f"{r.get('bytes', 0) * 8 / max(1, r.get('wall_ms', 1)):.0f} kbit/s average")
        if st:
            rc = 1
        if not args.no_eth:
            st, v = wait_response(port, CMD_ETH_STATUS, send(port, CMD_ETH_STATUS), 10)
            keys = ["up", "link", "rx", "tx", "rx_err", "tx_err", "rx_bad_csum", "arp_req", "arp_rep", "icmp_req", "udp",
                    "ctrl", "other", "rtp_pkts", "rtp_bytes", "rtp_nals", "tx_full_timeout", "dest_valid", "dest_ip",
                    "dest_port", "tx_stat", "rx_stat", "rx_drop", "desc_rb_err", "icmp_rep"]
            s = dict(zip(keys, v))
            if "dest_ip" in s:
                s["dest_ip"] = ip_str(s["dest_ip"])
            say(f"ETH_STATUS: {s}")
    except (u.AppError, TimeoutError, OSError) as error:
        say(f"ERROR: {error}")
        rc = 1
    say(f"=== end, rc={rc}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
