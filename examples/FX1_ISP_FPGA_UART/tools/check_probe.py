"""Audit the independent probe only; never rewrites native audit/artifacts."""
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

build = Path(sys.argv[1]).resolve()
prefix = sys.argv[2]
elf = build / 'imx274_probe.elf'
binary = build / 'imx274_probe.bin'


def run(tool, *args):
    return subprocess.check_output([prefix + tool, *map(str, args)], text=True)


header = run('readelf', '-h', elf)
assert 'ELF32' in header and 'RISC-V' in header
assert re.search(r'Entry point address:\s+0xc0000000\b', header), 'entry'
flags = int(re.search(r'Flags:\s+(0x[0-9a-f]+)', header)[1], 16)
assert flags & 1 and not flags & 6, 'RVC / soft-float ABI'
arch = re.findall(r'Tag_RISCV_arch:\s*"([^"]+)"', run('readelf', '-A', elf))
assert len(arch) == 1 and arch[0].startswith('rv32i')
extensions = {re.match(r'[a-z]+', item)[0] for item in arch[0].split('_')[1:]}
assert {'m', 'c', 'zicsr', 'zifencei'} <= extensions
assert extensions <= {'m', 'c', 'zicsr', 'zifencei', 'zmmul'}, arch
ops = re.findall(r'^\s*[0-9a-f]+:\s+(\S+)', run('objdump', '-d', '--no-show-raw-insn', elf), re.M)
assert ops and not any(re.match(
    r'(?:c\.)?(?:f(?:l[wdq]|s[wdq]|add|sub|mul|div|sqrt|sgnj|min|max|cvt|mv|eq|lt|le|class)|amo|lr\.|sc\.)', op)
    for op in ops), 'FPU/atomic instruction'
assert not run('nm', '-u', elf).strip(), 'undefined symbols'
symbols = run('nm', elf)
for name in ('_start', 'main', 'sensor_read_register', 'probe_decode_timing', 'uart_put'):
    assert re.search(r'\bT ' + name + r'$', symbols, re.M), name
assert not re.search(r'\b(?:fx1_isp_\w+|neon_isp_\w+|isp_\w+|sensor_write_register|sensor_apply|native_init)$', symbols, re.M), 'unexpected ISP/sensor writer'
inputs = re.findall(r'^LOAD (.+)$', (build / 'imx274_probe.map').read_text(), re.M)
expected = {str(build / name) for name in ('probe_main.o', 'probe_iic.o', 'probe_port.o', 'probe_startup.o')}
assert expected <= set(inputs)
assert all(item in expected or item.endswith('/libgcc.a') for item in inputs), inputs
addr = {name: int(value, 16) for value, name in re.findall(r'^([0-9a-f]+)\s+[\w?]\s+(\S+)$', symbols, re.M)}
assert addr['__bss_end'] <= addr['__stack_top'] - 8192
assert addr['__work_start'] == addr['__work_end'], 'probe needs no workspace'
image = binary.read_bytes()
assert 0 < len(image) <= ((len(image) + 127) // 128 * 128) <= 200 * 1024
report = {'path': str(binary), 'bytes': len(image), 'sha256': hashlib.sha256(image).hexdigest(),
          'entry': '0xc0000000', 'isa': arch[0], 'fpu_atomic': False, 'link_inputs': inputs}
(build / 'probe_audit.json').write_text(json.dumps(report, indent=2) + '\n')
print('PASS probe: entry/ABI/ISA/instructions/size/stack, no ISP or sensor writer linked')
print(json.dumps(report, indent=2))
print('picocom (--send-cmd sx): enter load, Ctrl-A Ctrl-S, send ' + str(binary) + ', wait LOAD OK, then run app.')
print('Probe returns 0 to resident; expect CAMERA READY. It does not initialize UART or sensor/ISP.')
