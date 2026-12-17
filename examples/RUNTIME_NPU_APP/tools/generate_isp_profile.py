#!/usr/bin/env python3
"""Generate a baseline fx1_isp_profile_t initializer header from profile.csrw.

Matches the 1920x1080 RAW10 RGGB tuning schema used by FX1_ISP_FPGA_UART while
leaving statistics engines disabled (0) for CH2-only RGB888 NPU streaming.
"""
import argparse
import hashlib
from pathlib import Path


def parse_csrw(source: Path):
    values = {}
    for line_no, raw_line in enumerate(source.read_text().splitlines(), 1):
        fields = raw_line.split("#", 1)[0].split()
        if not fields:
            continue
        if len(fields) != 2:
            raise ValueError(f"{source}:{line_no}: malformed line")
        values.setdefault(fields[0], []).append(int(fields[1], 0))
    return values


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    v = parse_csrw(args.profile)

    def one(name: str) -> int:
        if name not in v:
            raise ValueError(f"{args.profile}: missing register {name}")
        return v[name][-1]

    def array(name: str, count: int) -> str:
        items = v.get(name, [])
        if len(items) != count:
            raise ValueError(f"{name}: expected {count} entries, got {len(items)}")
        return ",".join(f"{x}u" for x in items)

    mesh = one("LSC_MESH_NODES")
    nx = mesh & 0xFF
    ny = (mesh >> 8) & 0xFF
    if nx < 2 or ny < 2:
        raise ValueError(f"Invalid LSC mesh {nx}x{ny}")

    ccm = []
    for name in ("CRR", "CRG", "CRB", "CGR", "CGG", "CGB", "CBR", "CBG", "CBB"):
        val = one("CCM_" + name) & 0xFFF
        ccm.append(str(val - 4096 if (val & 0x800) else val))

    sha = hashlib.sha256(args.profile.read_bytes()).hexdigest()
    lsc_arr = array("LSC_COEF_DATA", nx * ny * 4)
    gamma_arr = array("GAMMA_LUT_DATA", 256)
    ee_arr = array("EE_LUT_WDATA", 192)
    cnf_eps = one("CNF_GF_EPS") if "CNF_GF_EPS" in v else 0xC8

    header = f"""/* Generated from {args.profile.name} (SHA256 {sha}). */
#ifndef RUNTIME_ISP_PROFILE_DATA_H
#define RUNTIME_ISP_PROFILE_DATA_H

#include <stdint.h>
#include <string.h>
#include "isp/platform/fx1/fx1_isp_profile.h"
#include "fx1_isp/fx1_isp_csr.h"

#define RUNTIME_ISP_PROFILE_SHA "{sha}"
#define RUNTIME_ISP_SENSOR_WIDTH 1920u
#define RUNTIME_ISP_SENSOR_HEIGHT 1080u

static const uint32_t runtime_isp_lsc_table[{nx * ny * 4}] = {{{lsc_arr}}};
static const uint16_t runtime_isp_gamma_table[256] = {{{gamma_arr}}};
static const uint16_t runtime_isp_ee_table[192] = {{{ee_arr}}};
static const int16_t runtime_isp_ccm_table[9] = {{{",".join(ccm)}}};

static inline void runtime_isp_build_baseline_profile(fx1_isp_profile_t *p)
{{
    memset(p, 0, sizeof(*p));
    p->abi = FX1_ISP_PROFILE_ABI;
    fx1_isp_iq_payload_t *q = &p->iq;
    q->input.width = RUNTIME_ISP_SENSOR_WIDTH;
    q->input.height = RUNTIME_ISP_SENSOR_HEIGHT;
    q->blc.enabled = {one("BLC_CTRL") & 1}u;
    q->blc.range_scale_enabled = {(one("BLC_GAIN_SEL") >> 8) & 1}u;
    q->blc.pedestal = {one("BLC_OFS_G0_DFT")}u;
    q->blc.scale_q16[0] = {one("BLC_SCALE_G0_R")}u;
    q->blc.scale_q16[1] = {one("BLC_SCALE_G0_GR")}u;
    q->blc.scale_q16[2] = {one("BLC_SCALE_G0_GB")}u;
    q->blc.scale_q16[3] = {one("BLC_SCALE_G0_B")}u;
    q->lsc.enabled = {one("LSC_CTRL") & 1}u;
    q->lsc.nx = {nx}u;
    q->lsc.ny = {ny}u;
    q->lsc.strength_q16 = {one("LSC_STRENGTH")}u;
    memcpy(q->lsc.gain_q18, runtime_isp_lsc_table, sizeof(runtime_isp_lsc_table));
    q->bpc.enabled = {one("BPC_CTRL") & 1}u;
    q->bpc.threshold[0] = {(one("BPC_THRESH") >> 16) & 0xFFFF}u;
    q->bpc.threshold[1] = {one("BPC_THRESH") & 0xFFFF}u;
    q->wb.enabled = {one("WB_CTRL") & 1}u;
    q->wb.gain_q8[0] = {one("WB_GAIN_R")}u;
    q->wb.gain_q8[1] = {one("WB_GAIN_G")}u;
    q->wb.gain_q8[2] = {one("WB_GAIN_B")}u;
    q->dg.enabled = {one("DG_CTRL") & 1}u;
    q->dg.gain_q8 = {one("DG_GAIN")}u;
    q->demosaic.width = RUNTIME_ISP_SENSOR_WIDTH;
    q->demosaic.height = RUNTIME_ISP_SENSOR_HEIGHT;
    q->ccm.enabled = {one("CCM_CTRL") & 1}u;
    q->ccm.updated = {(one("CCM_CTRL") >> 2) & 1}u;
    memcpy(q->ccm.matrix_q3_9, runtime_isp_ccm_table, sizeof(runtime_isp_ccm_table));
    q->gamma.enabled = {one("GAMMA_CTRL") & 1}u;
    memcpy(q->gamma.curve, runtime_isp_gamma_table, sizeof(runtime_isp_gamma_table));
    q->csc.standard = {one("CSC_CTRL")}u;
    q->csc.contrast_q8 = 256u;
    q->csc.chroma_matrix_q14[0] = 16384;
    q->csc.chroma_matrix_q14[3] = 16384;
    q->gtm.enabled = {one("GTM_CTRL") & 1}u;
    q->gtm.key_q8 = {one("GTM_KEY")}u;
    q->gtm.lwhite_q8 = {one("GTM_LWHITE")}u;
    q->gtm.roi_log2 = {one("GTM_ROI_LOG2")}u;
    q->cnf.enabled = {one("CNF_CTRL") & 1}u;
    q->cnf.updated = {(one("CNF_CTRL") >> 2) & 1}u;
    q->cnf.mas_valid = 1u;
    q->cnf.gf_eps = {cnf_eps}u;
    q->noise.enabled = {one("NR_2D_CTRL") & 1}u;
    q->noise.mode = FX1_ISP_TUNE_NR_CTRL_MODE_RESET;
    q->noise.median_enabled = FX1_ISP_TUNE_NR_CTRL_MEDIAN_EN_RESET;
    q->noise.variance_scale_q8 = FX1_ISP_TUNE_NR_SCALE_RESET;
    q->noise.variance_max = FX1_ISP_TUNE_NR_LIMITS_MAX_RESET;
    q->noise.blend_q8 = FX1_ISP_TUNE_NR_BLEND_RESET;
    q->noise.seed_variance = FX1_ISP_TUNE_NR_SEED_RESET;
    for (unsigned i = 0; i < 4u; ++i) q->noise.subband_scale_q8[i] = 256u;
    q->ee.enabled = {one("EE_CTRL") & 1}u;
    q->ee.alpha_q15 = {one("EE_ALPHA")}u;
    q->ee.beta_q15 = {one("EE_BETA")}u;
    q->ee.clamp_pos = {one("EE_CLAMP") & 0xFF}u;
    q->ee.clamp_neg = {(one("EE_CLAMP") >> 8) & 0xFF}u;
    memcpy(q->ee.luma_q15, runtime_isp_ee_table, 64u * sizeof(uint16_t));
    memcpy(q->ee.activity_q15, runtime_isp_ee_table + 64u, 64u * sizeof(uint16_t));
    memcpy(q->ee.contrast_pos_q15, runtime_isp_ee_table + 128u, 32u * sizeof(uint16_t));
    memcpy(q->ee.contrast_neg_q15, runtime_isp_ee_table + 160u, 32u * sizeof(uint16_t));
    q->resizer.input_width = RUNTIME_ISP_SENSOR_WIDTH;
    q->resizer.input_height = RUNTIME_ISP_SENSOR_HEIGHT;
    q->output.width = RUNTIME_ISP_SENSOR_WIDTH;
    q->output.height = RUNTIME_ISP_SENSOR_HEIGHT;
    /* Zero NV12 output strides for CH2-only RGB888 640x640 mode. */
    q->output.y_stride_bytes = 0u;
    q->output.uv_stride_bytes = 0u;
    p->statistics.engines = 0u;
    p->statistics.context = 0u;
}}

#endif
"""
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(header)
    print(f"Generated {args.output} from {args.profile} (LSC {nx}x{ny}, SHA256={sha[:12]})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
