#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generates fx1_layernorm_golden.h for the FX1 hwsim host test and freestanding self-test.

Contains:
- 512-entry Q15 recip_sqrt_lut
- Descriptor constants for the reference layer (H = 512)
- gamma: int8[512]
- precomputed bias: int32[512] (beta dequantized via s_b / s_out)
- 4 distributions (uniform, narrow +-8, very narrow +-1, constant row)
- bit-exact expected int8 outputs
"""
import argparse
import math
import os
import sys
import numpy as np

# Layer calibration constants from reference model
S_IN   = 0.0030747449491173029
Z_IN   = -92
S_VAR  = 4.6821392061247025e-06
Z_VAR  = -128
S_7    = 4.7213547986757476e-06
Z_7    = -128
S_DIV  = 0.12058018893003464
Z_DIV  = -56
S_W    = 0.026917887851595879
S_MUL  = 0.25443771481513977
Z_MUL  = -18
S_B    = 0.010988171212375164
S_OUT  = 0.25443771481513977
Z_OUT  = -22
EPS    = 3.9215684921600769e-08 * 255.0 # = 1.0e-5
H      = 512

def quantize_multiplier(m):
    q, e = math.frexp(m)
    qf = int(round(q * (1 << 31)))
    if qf == (1 << 31):
        qf //= 2
        e += 1
    return qf, e

def round_shift(x, s):
    x = int(x)
    if s <= 0:
        return x << (-s)
    half = 1 << (s - 1)
    return (x + half) >> s if x >= 0 else -(((-x) + half) >> s)

def clamp8(v):
    return -128 if v < -128 else (127 if v > 127 else v)

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--golden", default="../fx1_layernorm_golden.h", help="Path to output golden header")
    args = parser.parse_args()

    workspace = os.environ.get("WORKSPACE", os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../../../..")))
    npz_path = os.path.join(workspace, "LOGGED/transformer_encoder_layer_0/layernorm1.npz")
    if not os.path.exists(npz_path):
        # try relative
        rel = os.path.join(os.path.dirname(__file__), "../../../../../LOGGED/transformer_encoder_layer_0/layernorm1.npz")
        if os.path.exists(rel):
            npz_path = os.path.abspath(rel)

    z = np.load(npz_path)
    qw = z['text_model.encoder.layers.0.layer_norm1.weight_quantized'].astype(np.int8)
    qb = z['text_model.encoder.layers.0.layer_norm1.bias_quantized'].astype(np.int8)

    # 512-entry Q15 rsqrt LUT
    lut = []
    for a in range(512):
        dpp = (1.0 + float(a & 0xFF) / 256.0) * float(1 << (a >> 8))
        v = int(round(32768.0 / math.sqrt(dpp)))
        lut.append(32767 if v > 32767 else v)

    # Multipliers
    c = S_IN / (math.sqrt(S_7) * S_DIV)
    m0_div, e_div = quantize_multiplier(c / (float(H) * 32768.0))
    ts_div = 31 - e_div

    m0_mul, e_mul = quantize_multiplier(S_DIV * S_W / S_MUL)
    ts_mul = 31 - e_mul

    m0_bias, e_bias = quantize_multiplier(S_B / S_OUT)
    ts_bias = 31 - e_bias

    # Precomputed bias
    bias = [round_shift(int(qb[j]) * m0_bias, ts_bias) for j in range(H)]

    # Reference simulator row runner
    def run_row(row_in):
        sq = sum(int(x) for x in row_in)
        dj = [H * int(x) - sq for x in row_in]
        sd2 = sum(d * d for d in dj)
        hf = float(H)
        var = S_IN * S_IN * float(sd2) / (hf * hf * hf)
        q_var = clamp8(int(round(var / S_VAR)) + Z_VAR)
        vdq = S_VAR * float(q_var - Z_VAR)
        q7 = clamp8(int(round((vdq + EPS) / S_7)) + Z_7)
        u = q7 - Z_7
        if u <= 0:
            return [clamp8(Z_OUT) for _ in range(H)]
        clz = 32 - int(u).bit_length()
        e = 31 - clz
        parity = e & 1
        e_half = e >> 1
        raw = ((u << (16 - e)) & 0xFFFF) if e < 16 else ((u >> (e - 16)) & 0xFFFF)
        sub_idx = raw >> 8
        addr = (parity << 8) | sub_idx
        r = lut[addr]
        out = []
        for j in range(H):
            a = round_shift(dj[j] * r * m0_div, ts_div + e_half)
            q_div = clamp8(a + Z_DIV)
            a2 = round_shift((q_div - Z_DIV) * int(qw[j]) * m0_mul, ts_mul)
            q_mul = clamp8(a2 + Z_MUL)
            out.append(clamp8((q_mul - Z_MUL) + bias[j] + Z_OUT))
        return out

    # Generate 4 distributions x 2 rows = 8 rows total
    rng0 = np.random.default_rng(42)
    rng1 = np.random.default_rng(123)

    input_rows = []
    # 0, 1: uniform int8
    input_rows.append(rng0.integers(-128, 128, size=H, dtype=np.int8).tolist())
    input_rows.append(rng1.integers(-128, 128, size=H, dtype=np.int8).tolist())
    # 2, 3: narrow +-8 around Z_IN
    input_rows.append(np.clip(rng0.integers(-8, 9, size=H) + Z_IN, -128, 127).astype(np.int8).tolist())
    input_rows.append(np.clip(rng1.integers(-8, 9, size=H) + Z_IN, -128, 127).astype(np.int8).tolist())
    # 4, 5: very narrow +-1 around Z_IN
    input_rows.append(np.clip(rng0.integers(-1, 2, size=H) + Z_IN, -128, 127).astype(np.int8).tolist())
    input_rows.append(np.clip(rng1.integers(-1, 2, size=H) + Z_IN, -128, 127).astype(np.int8).tolist())
    # 6, 7: constant row (all Z_IN)
    input_rows.append([Z_IN] * H)
    input_rows.append([Z_IN] * H)

    output_rows = [run_row(r) for r in input_rows]

    # Emit C header
    out_dir = os.path.dirname(args.golden)
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)

    with open(args.golden, "w") as f:
        f.write("/* SPDX-License-Identifier: Apache-2.0\n")
        f.write(" * Automatically generated by tools/gen_layernorm_golden.py. Do not edit.\n")
        f.write(" */\n")
        f.write("#ifndef FX1_LAYERNORM_GOLDEN_H\n")
        f.write("#define FX1_LAYERNORM_GOLDEN_H\n\n")
        f.write('#include "fx1_layernorm_seq.h"\n')
        f.write("#include <stdint.h>\n\n")
        f.write(f"#define FX1_LN_GOLDEN_H          {H}\n")
        f.write(f"#define FX1_LN_GOLDEN_NUM_ROWS   {len(input_rows)}\n\n")

        # Descriptor
        f.write("static const fx1_layernorm_desc_t fx1_ln_golden_desc = {\n")
        f.write(f"    .outer_size        = {len(input_rows)},\n")
        f.write(f"    .axis_size         = {H},\n")
        f.write(f"    .s_in              = {S_IN:.17e},\n")
        f.write(f"    .s_var             = {S_VAR:.17e},\n")
        f.write(f"    .z_var             = {Z_VAR},\n")
        f.write(f"    .s_7               = {S_7:.17e},\n")
        f.write(f"    .z_7               = {Z_7},\n")
        f.write(f"    .eps               = {EPS:.17e},\n")
        f.write(f"    .m0_div            = {m0_div},\n")
        f.write(f"    .total_shift_div   = {ts_div},\n")
        f.write(f"    .z_div             = {Z_DIV},\n")
        f.write(f"    .m0_mul            = {m0_mul},\n")
        f.write(f"    .total_shift_mul   = {ts_mul},\n")
        f.write(f"    .z_mul             = {Z_MUL},\n")
        f.write(f"    .output_zero_point = {Z_OUT},\n")
        f.write("};\n\n")

        # recip_sqrt_lut
        f.write("static const uint16_t fx1_ln_golden_rsqrt_lut[512] = {\n")
        for i in range(0, 512, 16):
            f.write("    " + ", ".join(f"{lut[i+k]}" for k in range(16)) + ",\n")
        f.write("};\n\n")

        # gamma
        f.write(f"static const int8_t fx1_ln_golden_gamma[{H}] = {{\n")
        for i in range(0, H, 16):
            f.write("    " + ", ".join(f"{int(qw[i+k])}" for k in range(16)) + ",\n")
        f.write("};\n\n")

        # bias
        f.write(f"static const int32_t fx1_ln_golden_bias[{H}] = {{\n")
        for i in range(0, H, 16):
            f.write("    " + ", ".join(f"{int(bias[i+k])}" for k in range(16)) + ",\n")
        f.write("};\n\n")

        # input rows
        f.write(f"static const int8_t fx1_ln_golden_in[{len(input_rows)}][{H}] = {{\n")
        for r in range(len(input_rows)):
            f.write("    {\n")
            for i in range(0, H, 16):
                f.write("        " + ", ".join(f"{int(input_rows[r][i+k])}" for k in range(16)) + ",\n")
            f.write("    },\n")
        f.write("};\n\n")

        # output rows
        f.write(f"static const int8_t fx1_ln_golden_out[{len(output_rows)}][{H}] = {{\n")
        for r in range(len(output_rows)):
            f.write("    {\n")
            for i in range(0, H, 16):
                f.write("        " + ", ".join(f"{int(output_rows[r][i+k])}" for k in range(16)) + ",\n")
            f.write("    },\n")
        f.write("};\n\n")

        f.write("#endif /* FX1_LAYERNORM_GOLDEN_H */\n")

    print(f"Generated {args.golden} successfully.")

if __name__ == "__main__":
    main()
