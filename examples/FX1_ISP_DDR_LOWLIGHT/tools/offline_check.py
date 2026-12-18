#!/usr/bin/env python3
"""Real RAW conversion + source-derived YUV/PNG decode smoke test (not ISP output)."""
from pathlib import Path
import json
import numpy as np
from PIL import Image
from upload_raw import convert_raw, DEFAULT_SOURCE, FILES, WIDTH, HEIGHT
from capture_ddr import decode_yuv
import zlib

out = Path(__file__).resolve().parents[1]/'build/offline'
out.mkdir(parents=True, exist_ok=True)
source = DEFAULT_SOURCE/FILES[0]
raw = convert_raw(source.read_bytes())
(out/'slot_0_right_u16le.raw').write_bytes(raw)
a = np.frombuffer(raw, dtype='<u2').reshape(HEIGHT, WIDTH).astype(np.float32)/4
# Simple 2x2 BGGR preview; no claim of running ISP/3A on this preview.
b, r = a[0::2, 0::2], a[1::2, 1::2]
g = (a[0::2, 1::2]+a[1::2, 0::2])/2
y = .299*r+.587*g+.114*b
u = -.168736*r-.331264*g+.5*b+128
v = .5*r-.418688*g-.081312*b+128
q = lambda p: np.clip(np.rint(p), 0, 255).astype(np.uint8).tobytes()
yuv = q(y.repeat(2, 0).repeat(2, 1))+q(u)+q(v)
(out/'source_preview.i420').write_bytes(yuv)
Image.fromarray(decode_yuv(yuv, WIDTH, HEIGHT)).save(out/'source_preview.png')
report = {'source': str(source), 'converted_bytes': len(raw), 'crc32': f'{zlib.crc32(raw):08x}',
          'minimum': int(np.frombuffer(raw, dtype='<u2').min()),
          'maximum': int(np.frombuffer(raw, dtype='<u2').max()),
          'i420_bytes': len(yuv), 'png_size': [WIDTH, HEIGHT],
          'preview_is_isp_output': False}
(out/'result.json').write_text(json.dumps(report, indent=2)+'\n')
print(json.dumps(report, indent=2))
