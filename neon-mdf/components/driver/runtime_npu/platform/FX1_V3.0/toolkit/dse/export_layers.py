#!/usr/bin/env python3
"""export_layers.py (v2) -- layer list for sram_dse from compiled networks (PLAN_sram_dse_v2_transformer.md §3.2).

Per fragment of LOGGED/<run>/split (manifest.json order):
  op_*_matmul   -> one '@fc' row per top.MatMul of the fragment .mlir ([M][K] x [K][N]); its .nsm is NOT decoded,
                   so the row is the same whether the compiler routed the FC to HasNpuTop or to the native path
  op_*_fattention -> one '@attn' row (heads, NQ, L, D from top.FAttention) with the measured cycles
  other op_*.nsm  -> one v1 conv row per HAS_CONV2D instruction (unpadded input + PAD_*, flat layers one row)
  fragments without HAS_CONV2D (LayerNorm, Add, Mul, Sigmoid, ...) -> '@const' rows with the measured cycles
Measured cycles come from --metrics (graph_e2e per_op_metrics.csv, column 'npu_cycles (on-chip)'); without it
attention and constant rows get 0 cycles (a warning is printed): they do not move the optimum, only the totals.

Usage: export_layers.py --net yolov8m=LOGGED/sram_dse/yolov8m_built/split \
                        --net clip=LOGGED/v47enc/RE-FULL/new/split:12:LOGGED/v47enc/RE-FULL/new/per_op_metrics.csv \
                        -o SCRATCH/sram_dse/layers.txt
  --net name=split_dir[:mult[:metrics_csv]]   mult = repeat count (12 identical encoder layers)
"""
import argparse
import csv
import glob
import json
import os
import re
import struct
import sys

WS = os.environ.get('NEON_STUDIO_WORKSPACE', '/workspace/ai_software/fx1_vp')
sys.path.insert(0, os.path.join(WS, 'neon_studio/toolkit/python'))
from fx1_tools.nsm.constants import ENTRY_FMT, ENTRY_SIZE, HDR_FMT, HDR_SIZE, OP_HAS_CONV2D  # noqa: E402

INS_FMT = "<BBBB3I3I3H4H5I2i6Q"            # NeonHasConv2DInstr, 118 B (core/NPU_ISA.h)
assert struct.calcsize(INS_FMT) == 118


def has_instrs(path):
    d = open(path, 'rb').read()
    h = struct.unpack(HDR_FMT, d[:HDR_SIZE])
    nops, disp, qa = h[7], h[11], h[13]
    for i in range(nops):
        opc, ioff, _, _ = struct.unpack(ENTRY_FMT, d[disp + i * ENTRY_SIZE: disp + (i + 1) * ENTRY_SIZE])
        if opc == OP_HAS_CONV2D:
            yield struct.unpack(INS_FMT, d[qa + ioff: qa + ioff + 118])


def dims(s):
    return [int(x) for x in s.rstrip('x').split('x')]


def matmuls(mlir):
    """[(M, K, N)] of the top.MatMul ops: operand 0 [.., M, K], operand 1 [K, N] (weights)."""
    out = []
    for line in open(mlir):
        if 'top.MatMul"' not in line or '}> : (' not in line:
            continue
        t = re.findall(r'tensor<((?:\d+x)+)', line[line.index('}> : ('):])
        a, w = dims(t[0]), dims(t[1])
        m = 1
        for v in a[:-1]:
            m *= v
        if len(w) != 2 or w[0] != a[-1]:
            sys.exit(f"{mlir}: unexpected MatMul operand shapes {a} x {w}")
        out.append((m, w[0], w[1]))
    return out


def fattention(mlir):
    for line in open(mlir):
        if 'top.FAttention' in line:
            a = {k: int(v) for k, v in re.findall(r'\b(q_head|kv_head|mq|mk|dim|batch) = (\d+)', line)}
            return a['q_head'] * a.get('batch', 1), a['mq'], a['mk'], a['dim']
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--net', action='append', required=True, help='name=split_dir[:mult[:metrics_csv]]')
    ap.add_argument('-o', '--out', required=True)
    a = ap.parse_args()
    rows = []
    for spec in a.net:
        name, rest = spec.split('=', 1)
        parts = rest.split(':')
        d, mult = parts[0], (int(parts[1]) if len(parts) > 1 and parts[1] else 1)
        cyc = {}
        if len(parts) > 2:
            for r in csv.DictReader(open(parts[2])):
                v = r.get('npu_cycles (on-chip)', '')
                cyc[int(r['frag'])] = float(v) if v not in ('', 'None') else 0.0
        if not cyc:
            print(f"note: {name}: no metrics csv, attention / constant rows get 0 cycles")
        man = json.load(open(os.path.join(d, 'manifest.json')))
        n = {'conv': 0, 'fc': 0, 'attn': 0, 'const': 0}
        for f in man:
            frag, base = f['index'], os.path.splitext(f['file'])[0]
            mlir, nsm = os.path.join(d, base + '.mlir'), os.path.join(d, base + '.nsm')
            if f['op'] == 'top.MatMul':
                for (m, k, nn) in matmuls(mlir):
                    rows.append(f"@fc {name} {frag} {mult} {m} {k} {nn} 0")
                    n['fc'] += 1
                continue
            if f['op'] == 'top.FAttention':
                heads, nq, l, dd = fattention(mlir)
                if cyc and frag not in cyc:
                    print(f"warning: {name} frag {frag}: no measured cycles for attention, using 0")
                rows.append(f"@attn {name} {frag} {mult} {heads} {nq} {l} {dd} {cyc.get(frag, 0.0):.0f}")
                n['attn'] += 1
                continue
            k0 = n['conv']
            if os.path.exists(nsm):
                for ins in has_instrs(nsm):
                    (_, act, _flags, _iol, ic, ih, iw, oc, oh, ow, kh, kw, s, pt, pb, pl, pr, *_r) = ins
                    rows.append(f"{name} {frag} {ic} {ih} {iw} {oc} {oh} {ow} {kh} {kw} {s} {pt} {pl} {pb} {pr} "
                                f"{oc * oh * ow * ic * kh * kw} {int(act != 0)}")
                    n['conv'] += 1
            if n['conv'] == k0:
                if cyc and frag not in cyc:
                    print(f"warning: {name} frag {frag} ({f['op']}): no measured cycles, using 0")
                rows.append(f"@const {name} {frag} {mult} {cyc.get(frag, 0.0):.0f} {f['op']}")
                n['const'] += 1
        print(f"{name}: {len(man)} fragments x{mult}: {n['conv']} HAS_CONV2D, {n['fc']} fc, {n['attn']} attn, "
              f"{n['const']} const")
    with open(a.out, 'w') as fo:
        fo.write("# conv: net frag cin ih iw cout oh ow kh kw s pad_t pad_l pad_b pad_r macs act\n"
                 "# @fc net frag mult M K N act | @attn net frag mult heads NQ L D cycles | @const net frag mult cycles op\n")
        fo.write("\n".join(rows) + "\n")


if __name__ == '__main__':
    main()
