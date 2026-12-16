"""Audit resident entry, RAM/stack/workspace, embedded bins, native symbols."""
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

build = Path(sys.argv[1])
prefix = sys.argv[2]
elf = build / 'fx1_isp_ddr_lowlight.elf'
binary = elf.with_suffix('.bin')

def run(name, *args):
    return subprocess.check_output([prefix+name, *map(str, args)], text=True)

symbols = run('nm', elf)
addresses = {name: int(addr, 16) for addr, name in re.findall(r'^([0-9a-f]+)\s+\w\s+(\S+)$', symbols, re.M)}
assert addresses['_start'] == 0xc0000000
assert not run('nm', '-u', elf).strip()
size = binary.stat().st_size
assert 0 < size <= ((size+127)//128*128) <= 200*1024
assert addresses['__bss_end'] <= addresses['__stack_top'] - 8192
assert 0xd1000000 <= addresses['__work_start'] <= addresses['__work_end'] <= 0xd1100000
for name in ('isp_ae_update_for_mode_stateful', 'isp_awb_update_for_lux_stateful_debug',
             'isp_iq_frame_setting_with_triggers', 'isp_iq_lsc_setting',
             'isp_iq_gamma_setting', 'isp_iq_noise_setting', 'isp_iq_sharpness_setting',
             'isp_iq_bpc_setting', 'isp_iq_cnf_setting', 'isp_package_decode'):
    assert name in addresses, name
for name in ('sensor_apply', 'sensor_write_register', 'neon_csi', 'neon_phy'):
    assert name not in addresses, name
app = Path(__file__).resolve().parents[1]
package = app.parents[1] / 'neon-mdf/components/neon_camera_runtime/tuning/imx274'
data = binary.read_bytes()
for label, file in [('sensor', 'fpt.sensormodule.sony_imx274.bin'), ('tuning', 'fpt.tuned.sony_imx274.bin')]:
    lo, hi = addresses['native_'+label]-0xc0000000, addresses['native_'+label+'_end']-0xc0000000
    assert data[lo:hi] == (package/file).read_bytes()
header = run('readelf', '-h', elf)
assert re.search(r'Flags:\s+0x1\b', header), 'expected RV32 soft-float RVC'
report = {'binary_bytes': size, 'resident_limit_bytes': 200*1024,
          'sha256': hashlib.sha256(data).hexdigest(),
          'entry': hex(addresses['_start']),
          'workspace_bytes': addresses['__work_end']-addresses['__work_start'],
          'embedded_packages_identical': True, 'hardware_tested': False}
(build/'audit.json').write_text(json.dumps(report, indent=2)+'\n')
print(json.dumps(report, indent=2))
