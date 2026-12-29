#!/usr/bin/env python3
"""Stage-2 loader protocol: fx1_fpga_uart.py's host side against the loader's C code on a pseudo terminal."""
import os
import pathlib
import subprocess
import sys
import time

here = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent))
import fx1_fpga_uart as tool  # noqa: E402

out = pathlib.Path(sys.argv[1])
blob = bytes((i * 31 + (i >> 11)) & 0xFF for i in range(300_001))
image = bytes((i * 17 + 5) & 0xFF for i in range(70_000))
failures = 0


def session(name, blobs, baud, damage, expected, divisor=54):
    """One loader run on a board whose monitor uses `divisor` (54: clk_sys 100 MHz, 43: 80 MHz); `expected` texts must
    appear on the tool's output, in the loader's log or as the status."""
    global failures
    path = out / 'pty'
    path.unlink(missing_ok=True) if sys.version_info >= (3, 8) else None
    log = open(out / 'loader.log', 'w+')
    subprocess.run([str(out / 'loader_host'), str(path), str(damage), str(divisor)], stderr=log, check=True, timeout=20)
    console = tool.Console(path.read_text(), tool.MONITOR_BAUD, False, None)
    started = time.monotonic()
    status = tool.loader_send(console, 0xB0000000, image, 0xB0000000, blobs, baud)
    time.sleep(0.4)
    log.seek(0)
    text = log.read() + f'status {status}'
    good = all(part in text for part in expected) and console.port.baudrate == tool.MONITOR_BAUD
    failures += not good
    print(f'{"PASS" if good else "FAIL"} {name} ({time.monotonic() - started:.1f} s): {" | ".join(text.split(chr(10)))}')
    console.port.close()


session('image only, monitor rate', [], tool.MONITOR_BAUD, 0, ['start b0000000', 'status 0'])
session('blob and image, fast', [('blob', 0xA5000000, blob)], 1_250_000, 0,
        ['divisor 5\n', 'divisor 54\n', 'start b0000000', 'status 0'])
session('80 MHz board: same rates, its own divisors', [('blob', 0xA5000000, blob)], 1_250_000, 0,
        ['divisor 4\n', 'divisor 43\n', 'start b0000000', 'status 0'], divisor=43)
session('80 MHz board, monitor rate', [], tool.MONITOR_BAUD, 0, ['start b0000000', 'status 0'], divisor=43)
session('damaged byte is repeated', [('blob', 0xA5000000, blob)], 1_250_000, 150_000, ['start b0000000', 'status 0'])
session('second blob is found in memory', [('blob', 0xA5000000, blob), ('again', 0xA5000000, blob)], 1_250_000, 0,
        ['start b0000000', 'status 0'])
session('address outside the memories', [('blob', 0x10000000, blob)], 1_250_000, 0, ['verdict 00023333', 'status 3'])
sys.exit(1 if failures else 0)
