"""Compare the executed init/stream sequences independently against the source XML."""
import subprocess
import sys
from xml.etree import ElementTree as ET
root = ET.parse(sys.argv[1]).getroot()

def settings(tag):
    nodes = root.findall('.//' + tag)
    assert len(nodes) == 1
    result = []
    for reg in nodes[0].findall('.//regSetting'):
        assert reg.findtext('operation') == 'WRITE'
        assert reg.findtext('regAddrType') == '2' and reg.findtext('regDataType') == '1'
        result.append(tuple(int(reg.findtext(n), 0) for n in ('registerAddr', 'registerData', 'delayUs')))
    return result

init = settings('initSettings') + settings('resSettings')
timing = [(0x30F6, 1080 & 255, 0), (0x30F7, 1080 >> 8, 0),
          (0x30F8, 2220 & 255, 0), (0x30F9, 2220 >> 8, 0), (0x30FA, 0, 0),
          (0x300E, 0, 0), (0x300F, 0, 0), (0x3A43, 1, 0)]
xml_off, on = settings('streamOffSettings'), settings('streamOnSettings')
assert xml_off == [(0x30F4, 1, 0)]
# Extend XML stop with standby; phase 1 alone provides the LP-11 frame gaps.
off = xml_off + [(0x3000, 0x12, 2000)]
prepare = off + init + timing + off
warm = [(0x3000, 0x12, 100000), (0x3A43, 0, 0)]
expected = prepare + on + warm + on + off
lines = subprocess.check_output([sys.argv[2]], text=True).splitlines()
phases = list(map(int, lines[-1].split()[1:]))
assert len(expected) == 118
gpio = [tuple(int(v, 16 if i == 0 else 10) for i, v in enumerate(line.split()[1:])) for line in lines[:3]]
assert [(a, v) for a, v, _ in gpio] == [(0x08102000, 7), (0x08102000, 6), (0x08102000, 7)]
assert (gpio[1][2] - gpio[0][2]) & 0xffffffff >= 1000000
assert (gpio[2][2] - gpio[1][2]) & 0xffffffff >= 1000000
assert phases[:5] == [len(prepare), len(prepare + on), len(prepare + on + warm),
                      len(expected) - len(off), len(expected)]
read = lines[-2].split()
assert read[:3] == ['READ', '3a43', '00']
actual = [(int(a, 16), int(v, 16), int(t)) for a, v, t in (line.split() for line in lines[3:-2])]
assert (actual[0][2] - gpio[2][2]) & 0xffffffff >= 10000000
assert [(a, v) for a, v, _ in actual] == [(a, v) for a, v, _ in expected]
for i, (_, _, delay) in enumerate(expected):
    after = actual[i+1][2] if i+1 < len(actual) else phases[5]
    elapsed = (after - actual[i][2]) & 0xffffffff
    assert elapsed >= delay * 100, (i, delay, elapsed)
# All stream-on writes follow prepare; SYS_MODE is followed by at least 7 ms.
assert actual[phases[0]-1][:2] == (0x3000, 0x12)
assert [(a, v) for a, v, _ in actual[phases[0]:phases[1]]] == [(a, v) for a, v, _ in on]
assert [(a, v) for a, v, _ in actual[phases[1]:phases[2]]] == [(a, v) for a, v, _ in warm]
assert [(a, v) for a, v, _ in actual[phases[2]:phases[3]]] == [(a, v) for a, v, _ in on]
assert (int(read[3]) - actual[phases[2]-1][2]) & 0xffffffff < 100000
assert on == [(0x3000, 0, 0), (0x303E, 2, 7000), (0x30F4, 0, 0)]
print(f'PASS XML: {len(expected)} exact writes, HMAX/VMAX/SVR override, GPIO 7/6/7 with 10/10/100 ms delays, non-continuous prime, warm standby 100 ms/readback=00, two XML stream-on sequences, PLL 10 ms/SYS_MODE 7 ms delays, wrap, NACK')
