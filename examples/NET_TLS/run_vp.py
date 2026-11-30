#!/usr/bin/env python3
"""Run NET_TLS on the VP line loopback (self test: HTTPS + MQTTS); require every check and the VP verdict."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--vp', type=Path, required=True)
parser.add_argument('--elf', type=Path, required=True)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--sim-timeout-ms', type=int, default=300000)
parser.add_argument('--host-timeout-s', type=int, default=1800)
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
result = {'status': 'FAIL'}
try:
    if not args.vp.is_file():
        raise ValueError('Select -DNEON_FX1_VP_EXECUTABLE=/path/to/fx1_soc (VP dev with ETH)')
    command = [str(args.vp.resolve()), '--fw', str(args.elf.resolve()),
               '--eth-peer', 'loopback', '--timeout-ms', str(args.sim_timeout_ms)]
    result['command'] = command
    proc = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, timeout=args.host_timeout_s, check=False)
    (args.output / 'platform.log').write_text(proc.stdout)
    result['exit_code'] = proc.returncode
    checks = re.findall(r'\[NET_TLS\] PASS (\d+) ', proc.stdout)
    total = re.search(r'\[NET_TLS\] SUMMARY checks=(\d+)', proc.stdout)
    failed = re.search(r'\[NET_TLS\] SUMMARY failed=(\d+)', proc.stdout)
    if (proc.returncode != 0 or '[fx1_soc] RESULT PASS' not in proc.stdout or total is None
            or failed is None or failed[1] != '0' or '[NET_TLS] FAIL' in proc.stdout):
        raise ValueError('Firmware or VP failed; see platform.log')
    count = int(total[1])
    if count < 12 or list(map(int, checks)) != list(range(1, count + 1)):
        raise ValueError('Incomplete firmware checks')
    result.update(status='PASS', checks=count,
                  transfers=re.findall(r'\[NET_TLS\] ((HTTPS .+|MQTT.+))', proc.stdout))
except subprocess.TimeoutExpired as exc:
    output = exc.stdout or b''
    (args.output / 'platform.log').write_text(output.decode(errors='replace') if isinstance(output, bytes) else output)
    result['error'] = f'VP exceeded {args.host_timeout_s} seconds of host time'
except (OSError, ValueError) as exc:
    result['error'] = str(exc)
(args.output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
print(json.dumps(result, indent=2))
sys.exit(0 if result['status'] == 'PASS' else 1)
