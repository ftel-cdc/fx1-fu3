#!/usr/bin/env python3
"""Load and run a NEON-MDF FX1_FPGA image through the fx1_v2_fpga UART monitor.

The board image (fx1_v2_fpga scripts/eth, PDI with the `eth>` console) loads an application over
XMODEM-CRC (128-byte blocks) at 0x00014000 (48 KiB at most) with `load` and calls it with `run app`.
A NEON-MDF FX1_FPGA application returns to the monitor when it ends, which prints
"FX1 APP EXIT <verdict>" (0x00005555 pass, (code << 16) | 0x3333 fail).

  fx1_fpga_uart.py --port /dev/ttyUSB0 info                 # monitor prompt and `info`
  fx1_fpga_uart.py --port /dev/ttyUSB0 run app.elf.bin       # load, run, print the console
  fx1_fpga_uart.py --port /dev/ttyUSB0 run app.elf.bin --until "FX1 APP EXIT" --log out.log

Exit status of `run`: 0 when the application returned the pass verdict, 1 on a fail verdict or a
timeout, 2 when the monitor did not answer, 3 when the upload failed. Needs pyserial only.
"""
import argparse
import re
import sys
import time

import serial

SOH, EOT, ACK, NAK, CAN, CRC_MODE = 0x01, 0x04, 0x06, 0x15, 0x18, ord('C')
BLOCK_BYTES = 128
APP_MAX_BYTES = 0xC000
PASS_VERDICT = 0x5555


def crc16_xmodem(data):
    crc = 0
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if crc & 0x8000 else (crc << 1)
            crc &= 0xFFFF
    return crc


class Console:
    def __init__(self, port, baud, echo, log):
        self.port = serial.Serial(port, baud, timeout=0.05, rtscts=False, dsrdtr=False, xonxoff=False)
        self.echo = echo
        self.log = log
        self.text = b''

    def read(self, seconds, until=None):
        """Collect output for `seconds` (extended while data flows) or until a marker appears."""
        start_len = len(self.text)
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            chunk = self.port.read(4096)
            if not chunk:
                continue
            self.text += chunk
            if self.echo:
                sys.stdout.write(chunk.decode('latin-1'))
                sys.stdout.flush()
            if self.log:
                self.log.write(chunk)
                self.log.flush()
            if until is not None and until.encode() in self.text[start_len:]:
                break
        return self.text[start_len:]

    def command(self, line, seconds=1.5, until='eth> '):
        self.port.write(line.encode() + b'\r')
        self.port.flush()
        return self.read(seconds, until)

    def prompt(self):
        """Wake the monitor; True when it shows `eth> `."""
        for _ in range(3):
            if b'eth> ' in self.command('', 1.0):
                return True
        return False

    def xmodem_send(self, image):
        """XMODEM-CRC sender for the monitor's receiver (uart_app_loader.h)."""
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:  # receiver announces CRC mode with 'C'
            byte = self.port.read(1)
            if byte and byte[0] == CRC_MODE:
                break
        else:
            return False
        blocks = [image[i:i + BLOCK_BYTES] for i in range(0, len(image), BLOCK_BYTES)]
        for number, payload in enumerate(blocks, start=1):
            payload = payload.ljust(BLOCK_BYTES, b'\x1a')
            frame = bytes([SOH, number & 0xFF, 0xFF - (number & 0xFF)]) + payload
            crc = crc16_xmodem(payload)
            frame += bytes([crc >> 8, crc & 0xFF])
            for _ in range(10):
                self.port.write(frame)
                self.port.flush()
                answer = self._wait_byte(3.0, (ACK, NAK, CAN))
                if answer == ACK:
                    break
                if answer == CAN:
                    return False
            else:
                return False
        for _ in range(10):
            self.port.write(bytes([EOT]))
            if self._wait_byte(3.0, (ACK, NAK)) == ACK:
                return True
        return False

    def _wait_byte(self, seconds, wanted):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            byte = self.port.read(1)
            if byte and byte[0] in wanted:
                return byte[0]
        return None


def run(console, args):
    image = open(args.image, 'rb').read()
    if not image or len(image) > APP_MAX_BYTES:
        print(f'[fx1_fpga] image is {len(image)} bytes; the monitor takes 1..{APP_MAX_BYTES}', file=sys.stderr)
        return 3
    if not console.prompt():
        print('[fx1_fpga] no `eth>` prompt: is the ETH PDI programmed and an application still running?',
              file=sys.stderr)
        return 2
    console.port.write(b'load\r')
    # Read the whole notice: its text "(Ctrl-A Ctrl-S in picocom)." holds capital Cs that are not
    # the receiver's CRC-mode 'C', which follows the line.
    if b'in picocom).' not in console.read(3.0, 'in picocom).'):
        print('[fx1_fpga] the monitor did not start XMODEM', file=sys.stderr)
        return 2
    started = time.monotonic()
    echo, console.echo = console.echo, False  # keep the protocol bytes off the terminal
    ok = console.xmodem_send(image)
    console.echo = echo
    print(f'\n[fx1_fpga] XMODEM {len(image)} bytes {"ok" if ok else "FAILED"} in {time.monotonic() - started:.1f} s')
    if not ok or b'LOAD OK' not in console.read(5.0, 'LOAD OK'):
        return 3
    console.read(0.3, 'eth> ')
    console.port.write(b'run app\r')
    output = console.read(args.timeout_s, args.until)
    match = re.search(rb'FX1 APP EXIT ([0-9a-fA-F]{8})', output)
    if match is None:
        print(f'\n[fx1_fpga] no "FX1 APP EXIT" within {args.timeout_s} s', file=sys.stderr)
        return 1
    console.read(0.5, 'eth> ')
    verdict = int(match.group(1), 16)
    passed = verdict == PASS_VERDICT
    print(f'\n[fx1_fpga] application verdict 0x{verdict:08x}: {"PASS" if passed else "FAIL"}')
    return 0 if passed else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--port', default='/dev/ttyUSB0', help='UART0 of the board')
    parser.add_argument('--baud', type=int, default=115200)
    parser.add_argument('--log', help='append the console output to this file')
    parser.add_argument('--quiet', action='store_true', help='do not echo the console')
    sub = parser.add_subparsers(dest='action', required=True)
    sub.add_parser('info', help='show the monitor prompt and `info`')
    run_parser = sub.add_parser('run', help='load an image (objcopy -O binary) and run it')
    run_parser.add_argument('image')
    run_parser.add_argument('--until', default='FX1 APP EXIT', help='stop capturing at this text')
    run_parser.add_argument('--timeout-s', type=float, default=600.0)
    args = parser.parse_args()
    log = None
    if args.log:
        import pathlib
        pathlib.Path(args.log).parent.mkdir(parents=True, exist_ok=True)
        log = open(args.log, 'ab')
    console = Console(args.port, args.baud, not args.quiet, log)
    if args.action == 'info':
        if not console.prompt():
            return 2
        console.command('info')
        return 0
    return run(console, args)


if __name__ == '__main__':
    sys.exit(main())
