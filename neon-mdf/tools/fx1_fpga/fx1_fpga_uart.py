#!/usr/bin/env python3
"""Load and run a NEON-MDF FX1 FPGA image through the fx1_v2_fpga UART monitor.

The board image (fx1_v2_fpga scripts/eth, PDI with the `eth>` console) loads an application over
XMODEM-CRC (128-byte blocks) with `load` and calls it with `run app`: since fx1_v2_fpga ec6f44d
(PDI eth_irq_timer_0912) at 0xC0000000 in the shared SYSRAM, 200 KiB at most (the CVA6 executes
0xC0000000..0xC0031FFF). Older PDIs loaded 48 KiB at 0x00014000: use --app-base 0x14000 --app-max 49152.
A NEON-MDF FX1_FPGA application returns to the monitor when it ends, which prints
"FX1 APP EXIT <verdict>" (0x00005555 pass, (code << 16) | 0x3333 fail).

An image that is not one flat block of at most 200 KiB at the window (target FX1_FPGA_SYSRAM:
.text in the window, .rodata/.data above it) goes through the stage-2 loader
(arch/.../FX1/Source/fpga/fx1_fpga_loader.c, built as fx1_fpga_loader.elf): the monitor loads and
runs the loader, the loader receives the image (1 KiB chunks, CRC32), checks that the memory
executes and calls the image, which returns to the monitor itself.

  fx1_fpga_uart.py info                                  # monitor prompt and `info`
  fx1_fpga_uart.py run app.elf.bin                       # flat binary for the window
  fx1_fpga_uart.py run app.elf --log out.log             # ELF: the window decides the path
  fx1_fpga_uart.py run app.elf --loader fx1_fpga_loader.elf   # image beyond the window
  fx1_fpga_uart.py run app.elf --loader fx1_fpga_loader.elf --load-baud 1250000 --blob model.bin@0xA5000000
                                                         # data for the application (an NPU model), first and
                                                         # only when the DDR4 does not hold it yet
  fx1_fpga_uart.py run app.elf --stop-after-s 300        # streaming app: key after 300 s, wait for the exit
  fx1_fpga_uart.py run app.elf --detach-s 20             # streaming app: show 20 s, leave it running
  fx1_fpga_uart.py stop                                  # stop a running streaming app (one key)
  fx1_fpga_uart.py watch --seconds 60 [--key 3]          # console of a running app, after one key if given

The port defaults to $FX1_FPGA_UART, else the board's CP2102N under /dev/serial/by-id, else
/dev/ttyUSB0.

Exit status of `run`: 0 when the application returned the pass verdict (or is left running with
--detach-s), 1 on a fail verdict or a timeout, 2 when the monitor did not answer, 3 when the upload
failed, 4 when another process uses the port (the board is shared; --force overrides). `stop`: 0 on the
pass verdict, 1 otherwise. Needs pyserial only.
"""
import argparse
import glob
import os
import pathlib
import re
import struct
import sys
import time
import zlib

import serial

SOH, EOT, ACK, NAK, CAN, CRC_MODE = 0x01, 0x04, 0x06, 0x15, 0x18, ord('C')
BLOCK_BYTES = 128
APP_BASE = 0xC0000000      # monitor window, fx1_v2_fpga ec6f44d+ (scripts/eth/run_eth_bus_timing.sh)
APP_MAX_BYTES = 200 * 1024  # APP_MAX of that monitor
PASS_VERDICT = 0x5555
TIME_REQUEST = b'FX1 TIME?'  # application asks for the time of day (answered with T<UNIX seconds>)
LOADER_MAGIC = b'FX1L'
LOADER_CHUNK_BYTES = 1024
LOADER_MAGIC_SPEED = b'FX1S'
LOADER_MAGIC_BLOB = b'FX1B'
LOADER_BLOB_BLOCK_BYTES = 4096
MONITOR_BAUD = 115200
UART_CLOCK_STEP_HZ = 10_000_000
UART_CLOCK_HZ = 100_000_000  # clk_sys of a loader that does not print the monitor's divisor


def crc16_xmodem(data):
    crc = 0
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if crc & 0x8000 else (crc << 1)
            crc &= 0xFFFF
    return crc


def default_port():
    if os.environ.get('FX1_FPGA_UART'):
        return os.environ['FX1_FPGA_UART']
    ports = sorted(glob.glob('/dev/serial/by-id/*CP2102N*'))
    return ports[0] if ports else '/dev/ttyUSB0'


def port_users(port):
    """Other processes whose command line names the port (Linux /proc; best effort). The board is
    shared: another team's console or stream tool on its UART means it is in use."""
    names = {port, os.path.realpath(port)}
    users = []
    me = os.getpid()
    for entry in os.listdir('/proc') if os.path.isdir('/proc') else []:
        if not entry.isdigit() or int(entry) in (me, os.getppid()):
            continue
        try:
            with open(f'/proc/{entry}/cmdline', 'rb') as handle:
                args = handle.read().split(b'\0')
        except OSError:
            continue
        text = [arg.decode('latin-1') for arg in args if arg]
        if any(name in arg for arg in text for name in names) and 'fx1_fpga_uart.py' not in ' '.join(text):
            users.append(f'pid {entry}: {" ".join(text)[:160]}')
    return users


def load_image(path):
    """(address, bytes, entry) of an ELF (its PT_LOAD contents) or of a flat binary for APP_BASE."""
    data = pathlib.Path(path).read_bytes()
    if data[:4] != b'\x7fELF':
        return APP_BASE, data, APP_BASE
    if data[4] != 1 or data[5] != 1:
        raise ValueError(f'{path}: not a 32-bit little-endian ELF')
    entry, phoff = struct.unpack_from('<II', data, 0x18)
    phentsize, phnum = struct.unpack_from('<HH', data, 0x2A)
    segments = []
    for index in range(phnum):
        p_type, p_offset, _, p_paddr, p_filesz = struct.unpack_from('<IIIII', data, phoff + index * phentsize)
        if p_type == 1 and p_filesz:  # PT_LOAD with contents (NOLOAD sections have none)
            segments.append((p_paddr, data[p_offset:p_offset + p_filesz]))
    if not segments:
        raise ValueError(f'{path}: no loadable segment')
    base = min(address for address, _ in segments)
    end = max(address + len(content) for address, content in segments)
    image = bytearray(end - base)
    for address, content in segments:
        image[address - base:address - base + len(content)] = content
    return base, bytes(image), entry


def in_monitor_window(address, image, entry):
    return address == APP_BASE and entry == APP_BASE and 0 < len(image) <= APP_MAX_BYTES


class Console:
    def __init__(self, port, baud, echo, log):
        self.port = serial.Serial(port, baud, timeout=0.05, rtscts=False, dsrdtr=False, xonxoff=False)
        self.echo = echo
        self.log = log
        self.text = b''
        self.time_scan = 0
        self.clock_started = None
        self.clock_stopped = None

    def read(self, seconds, until=None, silence=0.0):
        """Collect output for `seconds`, until a marker (a str or a tuple of str) appears, or until `silence` seconds
        (when not 0) without output: then self.silent is set."""
        self.silent = False
        heard = time.monotonic()
        markers = (until,) if isinstance(until, str) else (until or ())
        start_len = len(self.text)
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            # What is there, at once: read(4096) would hold a marker back for the port's whole time-out, longer than
            # the stage-2 loader waits before it uses a new baud rate.
            chunk = self.port.read(max(1, self.port.in_waiting))
            if not chunk:
                if silence and time.monotonic() - heard > silence:
                    self.silent = True
                    break
                continue
            heard = time.monotonic()
            self.text += chunk
            if self.echo:
                sys.stdout.write(chunk.decode('latin-1'))
                sys.stdout.flush()
            if self.log:
                self.log.write(chunk)
                self.log.flush()
            self.answer_time()
            self.time_clock()
            if any(marker.encode() in self.text[start_len:] for marker in markers):
                break
        return self.text[start_len:]

    def answer_time(self):
        """An application without a time source (no route to SNTP) prints `FX1 TIME?`: answer `T<UNIX seconds>`."""
        found = self.text.find(TIME_REQUEST, self.time_scan)
        if found >= 0:
            self.time_scan = found + len(TIME_REQUEST)
            self.port.write(b'T%d\r' % int(time.time()))
            self.port.flush()

    def time_clock(self):
        """The probe marks a number of mcycle counts (`P clock_start`, `P clock_stop <cycles>`): the time between the
        marks gives clk_sys, which nothing on the board can measure itself."""
        now = time.monotonic()
        if self.clock_started is None:
            if b'P clock_start\r\n' in self.text:
                self.clock_started = now
        elif self.clock_stopped is None and b'P clock_stop' in self.text:
            self.clock_stopped = now
        if self.clock_stopped:
            count = re.search(rb'P clock_stop (\d+)\s', self.text)
            if count:
                elapsed = self.clock_stopped - self.clock_started
                print(f'[fx1_fpga] clk_sys {int(count.group(1)) / elapsed / 1e6:.2f} MHz '
                      f'({count.group(1).decode()} cycles in {elapsed:.3f} s)')
                self.clock_started, self.clock_stopped = float('inf'), 0.0  # once

    def command(self, line, seconds=1.5, until='eth> '):
        self.port.write(line.encode() + b'\r')
        self.port.flush()
        return self.read(seconds, until)

    def prompt(self):
        """Wake the monitor; True when it answers: `eth> ` (ETH image console) or `CAMERA READY` (camera
        images: the probe answers any unknown command with its ready line, an empty line with nothing)."""
        for _ in range(3):
            answer = self.command('help', 1.5, until=('eth> ', 'CAMERA READY'))
            if b'eth> ' in answer or b'CAMERA READY' in answer:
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


def monitor_load_and_start(console, image, what):
    """`load` (XMODEM) and `run app` on the monitor; 0 or an exit status."""
    if not console.prompt():
        print('[fx1_fpga] no monitor (`eth>` / `CAMERA READY`): is the PDI programmed, an application still running?',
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
    print(f'\n[fx1_fpga] XMODEM {what} {len(image)} bytes {"ok" if ok else "FAILED"} '
          f'in {time.monotonic() - started:.1f} s')
    if not ok or b'LOAD OK' not in console.read(5.0, 'LOAD OK'):
        return 3
    console.read(0.3, ('eth> ', 'CAMERA READY'))
    console.port.write(b'run app\r')
    return 0


def load_blobs(blobs):
    """[(path, address, bytes)] of the --blob FILE@ADDRESS arguments."""
    loaded = []
    for text in blobs:
        path, separator, address = text.rpartition('@')
        if not separator:
            raise ValueError(f'--blob {text}: FILE@ADDRESS wanted')
        loaded.append((path, int(address, 0), pathlib.Path(path).read_bytes()))
    return loaded


def loader_clock(text):
    """clk_sys of the board: the loader prints the divisor the monitor uses for 115200 Bd (54: 100 MHz, 43: 80 MHz)."""
    found = re.search(rb'FX1 LOADER UART divisor ([0-9a-f]{8})', text)
    if found is None:
        return UART_CLOCK_HZ
    return round(int(found.group(1), 16) * 16 * MONITOR_BAUD / UART_CLOCK_STEP_HZ) * UART_CLOCK_STEP_HZ


def loader_speed(console, baud, clock):
    """Move the loader and the port to `baud` ("FX1S"); stays at the monitor's rate when that does not work."""
    divisor = max(1, round(clock / 16 / baud))
    actual = round(clock / 16 / divisor)
    console.port.write(LOADER_MAGIC_SPEED + struct.pack('<I', divisor))
    console.port.flush()
    if b'OK\r\n' not in console.read(3.0, ('OK\r\n', 'ERR')):
        return False
    console.port.baudrate = actual
    echo, console.echo = console.echo, False  # noise at a rate that does not work
    works = b'FX1 LOADER READY' in console.read(1.5, 'FX1 LOADER READY')
    console.echo = echo
    if works:
        print(f'[fx1_fpga] loader at {actual} Bd')
        return True
    console.port.baudrate = MONITOR_BAUD  # the loader returns by itself after 3 s
    console.port.reset_input_buffer()
    console.read(5.0, 'FX1 LOADER READY')
    print(f'[fx1_fpga] {actual} Bd does not work on this link', file=sys.stderr)
    return False


def loader_send_blob(console, path, address, data):
    """Data into the DDR4 or SYSRAM ("FX1B"), skipped when it is already there. 0 or an exit status."""
    console.port.write(LOADER_MAGIC_BLOB + struct.pack('<III', address, len(data), zlib.crc32(data) & 0xFFFFFFFF))
    console.port.flush()
    answer = console.read(90.0, ('HAVE\r\n', 'SEND\r\n', 'ERR'))  # the loader reads the whole range first
    if b'HAVE\r\n' in answer:
        print(f'[fx1_fpga] {path}: already at 0x{address:08x} ({len(data)} bytes)')
        return 0
    if b'SEND\r\n' not in answer:
        print(f'[fx1_fpga] loader refused {path} at 0x{address:08x}+{len(data)}', file=sys.stderr)
        return 3
    started = time.monotonic()
    echo, console.echo = console.echo, False
    offset = retries = 0
    while offset < len(data):
        block = data[offset:offset + LOADER_BLOB_BLOCK_BYTES]
        console.port.write(block + struct.pack('<I', zlib.crc32(block) & 0xFFFFFFFF))
        console.port.flush()
        reply = console._wait_byte(10.0, (ord('.'), ord('!'), ord('E')))
        if reply == ord('.'):
            offset += len(block)
            if offset % (1024 * 1024) == 0:
                print(f'[fx1_fpga] {path}: {offset // 1024 // 1024} of {len(data) / 1024 / 1024:.1f} MiB, '
                      f'{time.monotonic() - started:.0f} s', flush=True)
        elif reply == ord('!'):
            retries += 1
        else:
            console.echo = echo
            print(f'\n[fx1_fpga] {path}: no acknowledgement after byte {offset}', file=sys.stderr)
            return 3
    console.echo = echo
    elapsed = time.monotonic() - started
    if b'CRC OK\r\n' not in console.read(90.0, ('CRC OK\r\n', 'ERR')):
        return 3
    print(f'[fx1_fpga] {path}: {len(data)} bytes at 0x{address:08x} in {elapsed:.1f} s '
          f'({len(data) / max(elapsed, 0.001) / 1024:.0f} KiB/s, {retries} blocks repeated)')
    return 0


def loader_send(console, address, image, entry, blobs=(), baud=MONITOR_BAUD):
    """Stage-2 loader protocol (fx1_fpga_loader.c); 0 when the loader starts the image."""
    greeting = console.read(5.0, 'FX1 LOADER READY')
    if b'FX1 LOADER READY' not in greeting:
        print('[fx1_fpga] the stage-2 loader did not start', file=sys.stderr)
        return 3
    clock = loader_clock(greeting)
    print(f'[fx1_fpga] clk_sys {clock // 1_000_000} MHz')
    console.read(0.2)
    try:
        while baud > MONITOR_BAUD and not loader_speed(console, baud, clock):
            baud //= 2  # which rates work depends on the board's USB-UART bridge and cable
        for path, blob_address, data in blobs:
            status = loader_send_blob(console, path, blob_address, data)
            if status:
                return status
        return loader_send_image(console, address, image, entry)
    finally:
        console.port.baudrate = MONITOR_BAUD  # the loader goes back before it leaves


def loader_send_image(console, address, image, entry):
    crc = zlib.crc32(image) & 0xFFFFFFFF
    console.port.write(LOADER_MAGIC + struct.pack('<IIII', address, len(image), entry, crc))
    answer = console.read(3.0, ('OK\r\n', 'ERR'))
    if b'OK\r\n' not in answer:
        print(f'[fx1_fpga] loader refused 0x{address:08x}+{len(image)} (entry 0x{entry:08x})', file=sys.stderr)
        return 3
    started = time.monotonic()
    echo, console.echo = console.echo, False
    for offset in range(0, len(image), LOADER_CHUNK_BYTES):
        console.port.write(image[offset:offset + LOADER_CHUNK_BYTES])
        if console._wait_byte(5.0, (ord('.'),)) is None:
            console.echo = echo
            print(f'\n[fx1_fpga] no acknowledgement after byte {offset}', file=sys.stderr)
            return 3
        if offset and offset % (64 * 1024) == 0:
            print(f'[fx1_fpga] {offset // 1024} KiB', flush=True)
    console.echo = echo
    elapsed = time.monotonic() - started
    print(f'[fx1_fpga] loader: {len(image)} bytes at 0x{address:08x} in {elapsed:.1f} s '
          f'({len(image) / max(elapsed, 0.001) / 1024:.1f} KiB/s), CRC32 0x{crc:08x}')
    answer = console.read(5.0, (f'GO {entry:08x}\r\n', 'ERR'))
    if b'GO ' not in answer:
        console.read(1.0, 'eth> ')
        return 1
    return 0


def run(console, args):
    try:
        address, image, entry = load_image(args.image)
        blobs = load_blobs(args.blob)
    except (OSError, ValueError) as error:
        print(f'[fx1_fpga] {error}', file=sys.stderr)
        return 3
    if in_monitor_window(address, image, entry) and not blobs:
        status = monitor_load_and_start(console, image, 'image')
    else:
        if not args.loader:
            print(f'[fx1_fpga] the image is at 0x{address:08x} ({len(image)} bytes), outside the monitor '
                  f'window 0x{APP_BASE:08x}+{APP_MAX_BYTES}: give --loader fx1_fpga_loader.elf', file=sys.stderr)
            return 3
        loader_address, loader, loader_entry = load_image(args.loader)
        if not in_monitor_window(loader_address, loader, loader_entry):
            print(f'[fx1_fpga] {args.loader} is not an image for the monitor window', file=sys.stderr)
            return 3
        status = monitor_load_and_start(console, loader, 'loader')
        if status == 0:
            status = loader_send(console, address, image, entry, blobs, args.load_baud)
    if status:
        return status
    if args.detach_s:
        # Leave a streaming application running: show its start, send nothing, stop with `stop` later.
        console.read(args.detach_s, args.until, args.silence_s)
        if console.silent:
            print(f'\n[fx1_fpga] no output for {args.silence_s:.0f} s: the application or the CPU hangs', file=sys.stderr)
            return 5
        if re.search(rb'FX1 APP EXIT ([0-9a-fA-F]{8})', console.text) is None:
            print(f'\n[fx1_fpga] detached after {args.detach_s} s: the application keeps running '
                  f'(stop it with: fx1_fpga_uart.py stop)', file=sys.stderr)
            return 0
        return verdict(console)
    if args.stop_after_s and args.stop_after_s < args.timeout_s:
        # Streaming applications run until a key: send one after --stop-after-s, then wait for the exit.
        output = console.read(args.stop_after_s, args.until)
        if args.until.encode() not in output:
            print(f'\n[fx1_fpga] {args.stop_after_s} s: sending a key to stop the application', file=sys.stderr)
            console.port.write(b'q')
            console.port.flush()
            console.read(args.timeout_s - args.stop_after_s, args.until)
    else:
        console.read(args.timeout_s, args.until)
    return verdict(console, args.timeout_s)


def stop(console, seconds):
    """Stop a running application: the streaming examples end on any key, drain and return to the monitor."""
    console.port.write(b'q')
    console.port.flush()
    console.read(seconds, 'FX1 APP EXIT')
    return verdict(console, seconds)


def watch(console, args):
    """Show (and log) the console of a running application; 0 when --until appeared or was not asked for."""
    if args.key:
        console.port.write(args.key[:1].encode('ascii'))
        console.port.flush()
    text = console.read(args.seconds, args.until)
    return 0 if not args.until or args.until.encode() in text else 1


def verdict(console, seconds=0.0):
    """Report the application's FX1 APP EXIT verdict: 0 on pass, 1 on fail or none."""
    match = re.search(rb'FX1 APP EXIT ([0-9a-fA-F]{8})', console.text)
    if match is None:
        print(f'\n[fx1_fpga] no "FX1 APP EXIT" within {seconds} s', file=sys.stderr)
        return 1
    if b'eth> ' not in console.text[match.end():] and b'CAMERA READY' not in console.text[match.end():]:
        console.read(1.0, ('eth> ', 'CAMERA READY'))
    value = int(match.group(1), 16)
    passed = value == PASS_VERDICT
    print(f'\n[fx1_fpga] application verdict 0x{value:08x}: {"PASS" if passed else "FAIL"}')
    return 0 if passed else 1


def main():
    global APP_BASE, APP_MAX_BYTES
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--port', default=default_port(), help='UART0 of the board (default: %(default)s)')
    parser.add_argument('--app-base', type=lambda text: int(text, 0), default=APP_BASE,
                        help='monitor load address (default 0x%(default)x)')
    parser.add_argument('--app-max', type=lambda text: int(text, 0), default=APP_MAX_BYTES,
                        help='largest image the monitor takes (default %(default)d)')
    parser.add_argument('--baud', type=int, default=115200)
    parser.add_argument('--log', help='append the console output to this file')
    parser.add_argument('--quiet', action='store_true', help='do not echo the console')
    parser.add_argument('--force', action='store_true', help='use the port even if another process names it')
    sub = parser.add_subparsers(dest='action', required=True)
    sub.add_parser('info', help='show the monitor prompt and `info`')
    run_parser = sub.add_parser('run', help='load an image (ELF, or objcopy -O binary for the window) and run it')
    run_parser.add_argument('image')
    run_parser.add_argument('--loader', help='stage-2 loader (fx1_fpga_loader.elf) for an image outside the '
                                             'monitor window')
    run_parser.add_argument('--blob', action='append', default=[], metavar='FILE@ADDRESS',
                            help='data to load before the image through the stage-2 loader, skipped when the memory '
                                 'already holds it (repeatable)')
    run_parser.add_argument('--load-baud', type=int, default=MONITOR_BAUD,
                            help='baud rate of the stage-2 loader while it receives (default %(default)s; '
                                 'clk_sys / 16 / n: 1250000, 625000, ...); applications keep 115200')
    run_parser.add_argument('--until', default='FX1 APP EXIT', help='stop capturing at this text')
    run_parser.add_argument('--timeout-s', type=float, default=600.0)
    run_parser.add_argument('--stop-after-s', type=float, default=0.0,
                            help='send a key (q) after this many seconds: stops a streaming application')
    run_parser.add_argument('--detach-s', type=float, default=0.0,
                            help='show the console this many seconds, then leave the application running')
    run_parser.add_argument('--silence-s', type=float, default=0.0,
                            help='with --detach-s: exit status 5 after this long without output (an application that '
                                 'reports regularly)')
    run_parser.add_argument('--log', default=argparse.SUPPRESS, help='same as the global --log')
    stop_parser = sub.add_parser('stop', help='send a key to a running streaming application, wait for its exit')
    stop_parser.add_argument('--timeout-s', type=float, default=30.0)
    watch_parser = sub.add_parser('watch', help='show the console of a running application, sending at most one key')
    watch_parser.add_argument('--seconds', type=float, default=60.0)
    watch_parser.add_argument('--key', help='one character to send first')
    watch_parser.add_argument('--until', help='stop at this text (exit status 1 when it does not appear)')
    watch_parser.add_argument('--log', default=argparse.SUPPRESS, help='same as the global --log')
    args = parser.parse_args()
    APP_BASE, APP_MAX_BYTES = args.app_base, args.app_max
    log = None
    if args.log:
        pathlib.Path(args.log).parent.mkdir(parents=True, exist_ok=True)
        log = open(args.log, 'ab')
    users = [] if args.force else port_users(args.port)
    if users:
        print(f'[fx1_fpga] {args.port} is in use (the board is shared; --force to override):', file=sys.stderr)
        for user in users:
            print(f'  {user}', file=sys.stderr)
        return 4
    console = Console(args.port, args.baud, not args.quiet, log)
    if args.action == 'info':
        if not console.prompt():
            return 2
        console.command('info')
        return 0
    if args.action == 'watch':
        return watch(console, args)
    if args.action == 'stop':
        return stop(console, args.timeout_s)
    return run(console, args)


if __name__ == '__main__':
    sys.exit(main())
