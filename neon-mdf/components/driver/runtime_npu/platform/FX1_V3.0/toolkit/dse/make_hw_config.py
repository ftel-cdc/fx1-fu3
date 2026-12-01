#!/usr/bin/env python3
"""make_hw_config.py -- a hw_config directory for a candidate SRAM configuration (PLAN_sram_dse.md §4.4).

Copies FX1_acc.json / FX1_cpu.json / FX1_hw_map.json from the default directory and sets the SRAM-A/B/C sizes of
FX1_acc.json (bytes of ONE ping-pong buffer; rows of 32 B for A and B, 128 B for C). Compile against it with
  NEON_HW_CFG_DIR=<out> python3 SCRATCH/run_segment_e2e.py ...
Usage: make_hw_config.py --a 145408 --b 55296 --c 61440 -o SCRATCH/sram_dse/hwcfg_512opt
"""
import argparse
import json
import os
import shutil

WS = os.environ.get('NEON_STUDIO_WORKSPACE', '/workspace/ai_software/fx1_vp')
SRC = os.path.join(WS, 'neon_studio/device/VP_FX1_V2.0/toolkit/hw_config')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--a', type=int, required=True, help='SRAM-A bytes per buffer (multiple of 32)')
    ap.add_argument('--b', type=int, required=True, help='SRAM-B bytes per buffer (multiple of 32)')
    ap.add_argument('--c', type=int, required=True, help='SRAM-C bytes per buffer (multiple of 128)')
    ap.add_argument('-o', '--out', required=True)
    a = ap.parse_args()
    assert a.a % 32 == 0 and a.b % 32 == 0 and a.c % 128 == 0, 'whole SRAM rows only'
    os.makedirs(a.out, exist_ok=True)
    for f in ('FX1_cpu.json', 'FX1_hw_map.json'):
        shutil.copy(os.path.join(SRC, f), os.path.join(a.out, f))
    acc = json.load(open(os.path.join(SRC, 'FX1_acc.json')))
    ml = acc['memory_layout']
    for key, bank, row in (('#A_Buffer', a.a, 32), ('#B_Buffer', a.b, 32), ('#C_Buffer', a.c, 128)):
        ml[key].update(size=2 * bank, bank_size=bank, depth=2 * bank // row, bank_depth=bank // row)
        ml[key]['comment'] = f"{2 * bank / 1024:g} KiB ({bank / 1024:g} KiB per buffer), {row} B per row -- sram_dse candidate"
    acc['total_internal_sram_bytes'] = 2 * (a.a + a.b + a.c) + ml.get('#Scratch', {}).get('size', 0)
    acc['description'] = acc.get('description', '') + f" | SRAM DSE candidate A {a.a} B {a.b} C {a.c} bytes per buffer"
    json.dump(acc, open(os.path.join(a.out, 'FX1_acc.json'), 'w'), indent=4)
    print(f"wrote {a.out}: A {a.a} B {a.b} C {a.c} bytes per buffer, total {2 * (a.a + a.b + a.c) / 1024:g} KiB")


if __name__ == '__main__':
    main()

