#!/usr/bin/env python3
"""Check VP DDR/CROP AEC/AWB readouts against the original Bayer RAW.

This is an offline diagnostic oracle. It never supplies statistics/controls to
firmware and does not implement AE, AWB selection or IQ algorithms.
"""
import argparse
import array
import hashlib
import json
from pathlib import Path
import re
import sys


def fields(log, key):
    return [int(x, 16) for x in re.findall(r'\[h0\] ' + key + r' (0x[0-9a-fA-F]+)', log)]


def reference(raw, width, height, input_format):
    data = raw.read_bytes()
    a = array.array('H')
    a.frombytes(data)
    if sys.byteorder != 'little':
        a.byteswap()
    if len(a) != width * height:
        raise ValueError('RAW dimensions do not match external geometry')
    if input_format == 'raw10-left':
        if any(v & 63 for v in a):
            raise ValueError('RAW10-left contains nonzero low bits')
        a = array.array('H', (v >> 4 for v in a))
    elif input_format == 'raw10':
        a = array.array('H', (v << 2 for v in a))
    if any(v > 4095 for v in a):
        raise ValueError('RAW12 value exceeds range')
    # BGGR CROP: shift one row/column to RGGB, truncate to an even raster.
    w, h = (width - 1) & ~1, (height - 1) & ~1
    total = ue = oe = 0
    histogram = [0] * 64
    for y in range(1, h + 1):
        for v in a[y * width + 1:y * width + w + 1]:
            total += v
            ue += v < 272
            oe += v > 4090
            histogram[v >> 6] += 1
    red = green = blue = 0
    for y in range(1, h + 1, 2):
        for x in range(1, w + 1, 2):
            n = y * width + x
            red += a[n]
            blue += a[n + width + 1]
            green += (a[n + 1] + a[n + width]) // 2
    return {'input_sha256': hashlib.sha256(data).hexdigest(), 'active': [w, h],
            'aec_count': w * h, 'aec_sum': total, 'aec_ue': ue, 'aec_oe': oe,
            'aec_histogram': histogram, 'awb_cells': w * h // 4,
            'awb_red': red, 'awb_green': green, 'awb_blue': blue}


def verify(result, raw, width=2688, height=1520, input_format='raw10-left'):
    log = (result / 'vp.log').read_text(errors='replace')
    expected = reference(raw, width, height, input_format)
    frames = fields(log, 'STAT_FRAME')
    names = ['PROFILE', 'AEC_CONTEXT', 'AWB_CONTEXT', 'WIDTH', 'HEIGHT', 'AEC_GRID',
             'AWB_GRID', 'AEC_SOURCE', 'AEC_DOMAIN', 'AEC_NATIVE_DEPTH', 'AEC_DROPS', 'AWB_DROPS', 'AWB_CELLS']
    scalars = {n.lower(): fields(log, 'STAT_' + n) for n in names}
    pairs = {'aec_count': 'AEC_COUNT', 'aec_sum': 'AEC_SUM', 'aec_ue': 'AEC_UE', 'aec_oe': 'AEC_OE',
             'awb_red': 'AWB_R', 'awb_green': 'AWB_G', 'awb_blue': 'AWB_B'}
    for name, prefix in pairs.items():
        low, high = fields(log, 'STAT_' + prefix + '_LO'), fields(log, 'STAT_' + prefix + '_HI')
        scalars[name] = [(hi << 32) | lo for lo, hi in zip(low, high)]
    if any(len(values) != len(frames) for values in scalars.values()):
        raise ValueError('Incomplete per-frame statistics log')
    records = []
    for i, frame in enumerate(frames):
        record = {'frame': frame, **{key: values[i] for key, values in scalars.items()}}
        record['raw_values_match'] = all(record[key] == expected[key] for key in pairs) and record['awb_cells'] == expected['awb_cells']
        record['identity_geometry_match'] = (record['profile'] == record['aec_context'] == record['awb_context'] == 7 and
            [record['width'], record['height']] == expected['active'] and
            record['aec_grid'] == record['awb_grid'] == 0x00100010 and
            [record['aec_source'], record['aec_domain'], record['aec_native_depth']] == [0, 1, 0])
        records.append(record)
    count = fields(log, 'COMPLETED_BEFORE_STOP')[-1]
    counters = {key: fields(log, key)[-1] for key in [
        'STATISTICS_SNAPSHOTS', 'STATISTICS_ERRORS', 'AEC_READ_RELEASED', 'AWB_READ_RELEASED',
        'STATISTICS_RUNTIME_COPIED', 'STATISTICS_RUNTIME_LOST', 'ALGORITHM_JOB_COMPUTED']}
    histogram_match = fields(log, 'STAT_AEC_HISTOGRAM') == expected['aec_histogram']
    passed = ('[fx1_soc] RESULT PASS' in log and fields(log, 'STATISTICS_CAPTURE_MASK') == [3] and
        fields(log, 'INPUT_POLICY_CROP') == [1] and frames == list(range(1, count + 1)) and
        counters['STATISTICS_SNAPSHOTS'] == counters['AEC_READ_RELEASED'] == counters['AWB_READ_RELEASED'] == count and
        counters['STATISTICS_RUNTIME_COPIED'] == 2 * count and
        counters['STATISTICS_ERRORS'] == counters['STATISTICS_RUNTIME_LOST'] == counters['ALGORITHM_JOB_COMPUTED'] == 0 and
        histogram_match and all(r['raw_values_match'] and r['identity_geometry_match'] and
        r['aec_drops'] == r['awb_drops'] == 0 for r in records))
    report = {'passed': passed, 'reference': expected, 'frames': records, 'counters': counters,
              'histogram_64_bins_match': histogram_match,
              'inflight_limit': fields(log, 'STATISTICS_INFLIGHT_LIMIT')[-1],
              'algorithm_dispatch': 'not run; no capture/effective-control evidence fabricated',
              'scope': 'scalar DDR/CROP image and AEC/AWB statistics; not full IQ or closed-loop AE/AWB'}
    (result / 'statistics.json').write_text(json.dumps(report, indent=2) + '\n')
    return report


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('result', type=Path)
    p.add_argument('raw', type=Path)
    a = p.parse_args()
    report = verify(a.result, a.raw)
    print(('PASS' if report['passed'] else 'FAIL') + ' statistics RAW oracle: ' + str(a.result / 'statistics.json'))
    sys.exit(0 if report['passed'] else 1)
