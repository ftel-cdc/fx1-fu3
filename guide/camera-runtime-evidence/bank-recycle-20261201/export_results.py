"""Verify the completed VP replay and export its five independent DDR dumps.
Run from any directory; refuses to overwrite the image destination.
"""
from pathlib import Path
import hashlib
import json
import re
from PIL import Image

here = Path(__file__).resolve().parent
root = here.parents[3]
dumps = Path('/tmp/fx1-bank-recycle-vp')
log = (here / 'vp.log').read_text()
assert 'RESULT PASS' in log and '[PASS] A_ALGORITHM_REPLAY' in log
assert json.loads((here / 'vp-exit.json').read_text())['exit_code'] == 0
values = {}
for name, value in re.findall(r'\[h0\] (A_\w+) 0x([0-9a-fA-F]+)', log):
    values.setdefault(name, []).append(int(value, 16))
for prefix in ('A_OUTPUT', 'A_STATS'):
    assert values[prefix + '_FRAME'] == list(range(1, 6))
    assert values[prefix + '_PROFILE'] == list(range(7, 12))
assert values['A_AWB_POPULATIONS_VALID'] == [1] * 5
assert values['A_3A_FLAGS'] == [0x19] * 5
assert values['A_APPLY_ARMED_FOR_FRAME'] == [2, 3, 4, 5]
assert values['A_LOAD_RESIDENT'] == [1, 2, 1, 2, 1]
assert values['A_HW_SCALAR_UE'] == values['A_JSON_SCALAR_UE'] == [0x10c3ba] * 5
assert values['A_HW_SCALAR_OE'] == values['A_JSON_SCALAR_OE'] == [0] * 5
assert 'A_PROBE_UNSEALED_BANK' not in log
traffic = (dumps / 'traffic.txt').read_text()
for engine, total in [('IDMA', 40857600), ('ODMA', 30580110)]:
    line = next(line for line in traffic.splitlines() if line.startswith('ISP_' + engine + ' '))
    for field in ('read_errors', 'write_errors', 'outstanding'):
        assert re.search(r'\b' + field + r'=0\b', line), line
    field = 'read_bytes' if engine == 'IDMA' else 'write_bytes'
    assert re.search(r'\b' + field + '=' + str(total) + r'\b', line), line
(here / 'traffic.txt').write_text(traffic)
images = root / 'image/A_bank_recycle_20261201'
images.mkdir(exist_ok=False)
sha = lambda data: hashlib.sha256(data).hexdigest()
report = {
    'acceptance': 'SDK bank recycling through the real component; sequential VP replay with test-only residents 1/2. No FPGA/production acceptance.',
    'active_geometry': [2686, 1518], 'range': 'BT601 full', 'checks': values,
    'unseal_hook': False, 'frames': [],
    'remaining_probe_hooks': ['resident 1/2 constraint for known VP resident-0 rejection',
                              'owner copies leased statistics to diagnostic application; no automatic compute jobs'],
    'sha256': {},
}
for n in range(1, 6):
    y = (dumps / f'frame{n}_y.bin').read_bytes()
    uv = (dumps / f'frame{n}_uv.bin').read_bytes()
    assert len(y) == 2688 * 1518 and len(uv) == 2688 * 759
    yy = Image.frombytes('L', (2688, 1518), y).crop((0, 0, 2686, 1518))
    channels = [Image.frombytes('L', (1344, 759), uv[c::2]).crop((0, 0, 1343, 759))
                .resize((2686, 1518), Image.Resampling.NEAREST) for c in (0, 1)]
    png = images / f'frame_{n:02}.png'
    Image.merge('YCbCr', (yy, *channels)).convert('RGB').save(png)
    with Image.open(png) as im:
        assert im.size == (2686, 1518)
        im.verify()
    assert yy.getextrema()[0] != yy.getextrema()[1]
    report['frames'].append({'frame': n, 'profile': n + 6, 'resident': values['A_LOAD_RESIDENT'][n - 1],
                             'awb_valid_rois': values['A_AWB_VALID_ROIS'][n - 1],
                             'png': str(png.relative_to(root)), 'png_sha256': sha(png.read_bytes()),
                             'raw_planes_sha256': sha(y + uv), 'y_minmax': yy.getextrema()})
for name in ['CC/A_raw_2688x1520_5376.raw', 'CC/awb_ue_oe.json',
             'fx1-fu3/neon-mdf/components/neon_camera_runtime/algorithms/isp_3a/lib/fx1/libisp_3a.a']:
    report['sha256'][name] = sha((root / name).read_bytes())
report['sha256']['firmware.elf'] = sha(Path('/tmp/fx1-A-algorithms-build/fx1_a_algorithm_replay.elf').read_bytes())
(here / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
print('PASS 5 frame/statistics identities, 4 API ARMED, DMA error/outstanding checks, 5 PNGs:', images)
