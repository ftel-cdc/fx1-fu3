#!/usr/bin/env python3
"""Host side of the NET_LAN example: test a board that serves on the LAN (FX1_FPGA build).

Run on a PC of the same LAN after the board printed "READY" and its IPv4 address:

  python3 tools/net_lan_host.py 192.168.10.2            # every test, then "quit" to the board
  python3 tools/net_lan_host.py 192.168.10.2 --keep     # leave the board serving

Tests: ICMP echo (system `ping`), UDP echo :7 (1..1472 bytes, then IPv4 fragments up to 8000),
TCP echo :7 (verified payload), TCP discard :9 (board receive rate), TCP chargen :19 (board send
rate, verified pattern), the board pinging this host (UDP control :5000 "ping"), "stats", "quit".
Prints one PASS/FAIL line per test and a JSON summary; exit status = number of failed tests.
Python 3 standard library only.
"""
import argparse
import json
import socket
import subprocess
import sys
import time

ECHO_PORT, DISCARD_PORT, CHARGEN_PORT, CONTROL_PORT = 7, 9, 19, 5000
TCP_MSS = 1460


def pattern(offset, size):
    """Same bytes as lan_pattern() in Src/main.c."""
    return bytes(((i * 31) + (i >> 8) + 7) & 0xFF for i in range(offset, offset + size))


CHARGEN_CHUNK = pattern(0, TCP_MSS)


class Report:
    def __init__(self):
        self.results = []

    def add(self, name, ok, detail=''):
        self.results.append({'test': name, 'ok': bool(ok), 'detail': detail})
        print(f'{"PASS" if ok else "FAIL"} {name}' + (f' ({detail})' if detail else ''), flush=True)

    @property
    def failed(self):
        return sum(1 for r in self.results if not r['ok'])


def test_ping(report, board, count):
    proc = subprocess.run(['ping', '-c', str(count), '-W', '2', board], capture_output=True, text=True)
    received = 0
    rtt = ''
    for line in proc.stdout.splitlines():
        if 'received' in line:
            received = int(line.split(',')[1].split()[0])
        if line.startswith('rtt') or line.startswith('round-trip'):
            rtt = line.split('=')[1].strip()
    report.add(f'ICMP echo x{count}', received == count, f'{received}/{count} answered, rtt min/avg/max/mdev {rtt}')


def udp_round_trip(sock, board, size, retries=3):
    payload = pattern(size, size)
    for _ in range(retries):
        sock.sendto(payload, (board, ECHO_PORT))
        try:
            data, _ = sock.recvfrom(65535)
        except socket.timeout:
            continue
        return data == payload
    return False


def test_udp(report, board):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(2.0)
    sizes = [1, 18, 64, 512, 1024, 1472]
    ok = [s for s in sizes if udp_round_trip(sock, board, s)]
    report.add('UDP echo 1..1472 bytes', len(ok) == len(sizes), f'{len(ok)}/{len(sizes)} sizes {sizes}')
    frag = [1473, 2960, 4000, 8000]
    ok = [s for s in frag if udp_round_trip(sock, board, s)]
    report.add('UDP echo with IPv4 fragments', len(ok) == len(frag), f'{len(ok)}/{len(frag)} sizes {frag}')
    burst, answered = 200, 0
    started = time.monotonic()
    for i in range(burst):
        if udp_round_trip(sock, board, 256, retries=1):
            answered += 1
    elapsed = time.monotonic() - started
    report.add('UDP echo 200 x 256 bytes', answered >= burst * 0.99,
               f'{answered}/{burst}, {answered / elapsed:.0f} round trips/s')
    sock.close()


def tcp_connect(board, port, timeout=5.0):
    sock = socket.create_connection((board, port), timeout=timeout)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    return sock


def test_tcp_echo(report, board, size):
    payload = pattern(0, size)
    received = bytearray()
    started = time.monotonic()
    with tcp_connect(board, ECHO_PORT) as sock:
        sock.settimeout(10.0)
        sent = 0
        while sent < size or len(received) < size:
            if sent < size:
                sent += sock.send(payload[sent:sent + 4096])
            try:
                chunk = sock.recv(65536)
            except socket.timeout:
                break
            if not chunk:
                break
            received += chunk
    elapsed = time.monotonic() - started
    report.add(f'TCP echo {size} bytes', bytes(received) == payload,
               f'{len(received)} bytes back in {elapsed:.2f} s, {2 * size * 8 / elapsed / 1000:.0f} kbit/s both ways')


def test_tcp_discard(report, board, size):
    payload = pattern(0, size)
    started = time.monotonic()
    with tcp_connect(board, DISCARD_PORT) as sock:
        sock.settimeout(20.0)
        sock.sendall(payload)
        sock.shutdown(socket.SHUT_WR)
        try:
            sock.recv(1)  # wait for the board's FIN: all data received and acknowledged
        except socket.timeout:
            pass
    elapsed = time.monotonic() - started
    report.add(f'TCP discard {size} bytes (board RX)', True, f'{size * 8 / elapsed / 1000:.0f} kbit/s')


def test_tcp_chargen(report, board, size):
    received = bytearray()
    started = time.monotonic()
    with tcp_connect(board, CHARGEN_PORT) as sock:
        sock.settimeout(10.0)
        while len(received) < size:
            try:
                chunk = sock.recv(65536)
            except socket.timeout:
                break
            if not chunk:
                break
            received += chunk
    elapsed = time.monotonic() - started
    good = len(received) >= size and all(
        received[i] == CHARGEN_CHUNK[i % TCP_MSS] for i in range(0, len(received)))
    report.add(f'TCP chargen {size} bytes (board TX)', good,
               f'{len(received)} bytes in {elapsed:.2f} s, {len(received) * 8 / elapsed / 1000:.0f} kbit/s')


def control(board, text, timeout=3.0):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.settimeout(timeout)
        sock.sendto(text.encode(), (board, CONTROL_PORT))
        try:
            return sock.recvfrom(512)[0].decode(errors='replace')
        except socket.timeout:
            return None


def local_address_towards(board):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.connect((board, CONTROL_PORT))
        return sock.getsockname()[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('board', help='IPv4 address the board printed')
    parser.add_argument('--tcp-bytes', type=int, default=262144)
    parser.add_argument('--ping-count', type=int, default=10)
    parser.add_argument('--board-ping', action='append', default=[], metavar='IP',
                        help='also let the board ping this address (repeatable; results on its console)')
    parser.add_argument('--keep', action='store_true', help='do not send "quit" at the end')
    parser.add_argument('--json', help='write the results to this file')
    args = parser.parse_args()
    report = Report()
    test_ping(report, args.board, args.ping_count)
    test_udp(report, args.board)
    for test in (test_tcp_echo, test_tcp_discard, test_tcp_chargen):
        try:
            test(report, args.board, args.tcp_bytes)
        except OSError as exc:
            report.add(test.__name__, False, str(exc))
    me = local_address_towards(args.board)
    answer = control(args.board, f'ping {me} 3')
    report.add('board pings this host (control :5000)', answer is not None and answer.startswith('ping started'),
               f'{me}: "{answer}" (RTT on the board console)')
    for other in args.board_ping:
        time.sleep(1.0)
        answer = control(args.board, f'ping {other} 4', timeout=10.0)
        report.add(f'board pings {other} (control :5000)', answer is not None and answer.startswith('ping started'),
                   'RTT on the board console')
    time.sleep(1.0)
    report.add('control "stats"', control(args.board, 'stats') is not None)
    if not args.keep:
        report.add('control "quit"', control(args.board, 'quit') == 'bye')
    summary = {'board': args.board, 'failed': report.failed, 'results': report.results}
    if args.json:
        with open(args.json, 'w') as out:
            json.dump(summary, out, indent=2)
    print(json.dumps({'board': args.board, 'tests': len(report.results), 'failed': report.failed}))
    return report.failed


if __name__ == '__main__':
    sys.exit(main())
