#!/usr/bin/env python3
"""Deep offline & hardware-contract verifier for VP1902 MDP2 (relocated CDG1) packages.

Verifies:
1. MDP2 header (128 B), payload CRC32, section bounds, 64-B alignments, source .cdg CRC32.
2. Exact 100% byte-for-byte preservation of all 65 CONST segments from source CDG1.
3. Exact relocation of EVERY CDP_BASES address from Q1 (0xC0xxxxxx/0xD0xxxxxx) into VP_MIRROR:
   - ZERO addresses in BRAM (0xC0000000..0xCFFFFFFF)
   - ZERO addresses in RESIDENT/CH2/WORK/ARCHIVE (0xD0000000..0xD17FFFFF)
   - ZERO addresses in VP DDR (0x80000000..0x8FFFFFFF)
   - 100% of addresses inside NCHW / OUT_REGION / NPU_WORK / MODEL / ARENA
4. Exact step override table coverage for dynamic NCHW input and 4-slot FIFO ring reg/cls outputs.
5. Full VP1902 509ede1/21666f4 hardware stream lint:
   - Exact 1 final-Cin launch per GEMM_GO..GVU_WAIT, 0 SAURIA_CLOSE, VP1902 platform_id=1
   - 0 Errata-1 >64 B GVU-bank COPY3 reads, 0 Errata-4 preload hazards
   - 0 CPU OP_TRANSPOSE, 0 CD_HOST_ROWSTACK, 0 CD_HOST_LUT8, 0 CDP_TRACE (default),
     and 0 CDP_HOST_FALLBACK (when postproc stripped)
   - Verified GVU LUT_DIRECT (kind=7) hardware Cast ops present
"""
import argparse
from pathlib import Path
import struct
import sys
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
import pack_vp1902_model as P


def parse_mdp2(pkg: bytes) -> dict:
    assert len(pkg) >= 128, f"MDP2 too short: {len(pkg)}"
    vals = struct.unpack_from("<32I", pkg, 0)
    (
        magic, ver, total_b, crc, flags, num_steps, num_frags, num_out,
        out0, out1, out2, out3,
        prog_off, prog_b, const_off, const_b, ppb_off, ppb_b,
        arena_b, stage_b, rowstk_b, pp_out_b, in_b, in_enc,
        dfc_w, src_crc, p_model, p_arena, p_stage, p_rowstk,
        ovr_off, n_ovr,
    ) = vals
    assert magic == P.PKG_MAGIC, f"bad magic 0x{magic:08x}"
    assert ver == P.PKG_VERSION, f"bad version {ver}"
    assert total_b == len(pkg), f"total_bytes {total_b} != file len {len(pkg)}"
    got_crc = zlib.crc32(pkg[16:]) & 0xFFFFFFFF
    assert got_crc == crc, f"payload CRC mismatch 0x{got_crc:08x} != 0x{crc:08x}"
    assert prog_off % 64 == 0 and prog_b % 4 == 0 and prog_off + prog_b <= total_b
    assert const_off % 64 == 0 and const_b % 64 == 0 and const_off + const_b <= total_b
    assert arena_b % 64 == 0 and rowstk_b % 64 == 0
    assert ovr_off + n_ovr * 8 <= prog_off

    overrides = []
    for i in range(n_ovr):
        si, sp, role, addend = struct.unpack_from("<HBBI", pkg, ovr_off + i * 8)
        overrides.append({"step_idx": si, "space_idx": sp, "role": role, "addend": addend})

    return {
        "flags": flags, "num_steps": num_steps, "num_frags": num_frags,
        "num_outputs": num_out, "output_bytes": [out0, out1, out2, out3][:num_out],
        "prog_offset": prog_off, "prog_bytes": prog_b,
        "const_offset": const_off, "const_bytes": const_b,
        "ppb_offset": ppb_off, "ppb_bytes": ppb_b,
        "arena_bytes": arena_b, "stage_bytes": stage_b, "rowstk_bytes": rowstk_b,
        "pp_out_bytes": pp_out_b, "input_bytes": in_b, "input_encoding": in_enc,
        "dfc_words": dfc_w, "source_crc": src_crc,
        "packed_model_base": p_model, "packed_arena_base": p_arena,
        "packed_stage_base": p_stage, "packed_rowstk_base": p_rowstk,
        "overrides": overrides,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--pkg", required=True, type=Path)
    ap.add_argument("--model", required=True, type=Path)
    args = ap.parse_args()

    pkg = args.pkg.read_bytes()
    meta = parse_mdp2(pkg)

    cdg_raw = args.model.read_bytes()
    assert (zlib.crc32(cdg_raw) & 0xFFFFFFFF) == meta["source_crc"], "source .cdg CRC32 mismatch"
    cdg = P.parse_cdg1(cdg_raw)

    # 1. Verify VP_MIRROR target bases
    assert meta["packed_model_base"] == P.DEFAULT_MODEL_BASE
    assert meta["packed_arena_base"] == P.DEFAULT_ARENA_BASE
    assert meta["packed_stage_base"] == P.DEFAULT_NPU_WORK_BASE
    assert meta["packed_rowstk_base"] == P.DEFAULT_NPU_WORK_BASE + meta["stage_bytes"]
    assert meta["arena_bytes"] <= P.DEFAULT_ARENA_SIZE
    assert meta["stage_bytes"] + meta["rowstk_bytes"] + meta["pp_out_bytes"] <= P.DEFAULT_NPU_WORK_SIZE
    assert meta["dfc_words"] == P.DFC_WORDS_509EDE1
    assert meta["input_bytes"] == 1228800 and meta["input_encoding"] == P.INPUT_ENC_INT8_M128
    assert meta["num_outputs"] == 2 and sorted(meta["output_bytes"]) == [16800, 537600]

    # 2. Verify 100% byte-for-byte preservation of all CONST segments from source CDG1
    io_ppb = [x for x in cdg["io"] if x["dir"] == 3]
    ppb_src = io_ppb[0]["addr"] if io_ppb else None
    const_segs = sorted([s for s in cdg["segments"][1:] if s["addr"] != ppb_src], key=lambda s: s["addr"])
    const_src_min = const_segs[0]["addr"]
    const_view = pkg[meta["const_offset"] : meta["const_offset"] + meta["const_bytes"]]
    for seg in const_segs:
        rel = seg["addr"] - const_src_min
        assert const_view[rel : rel + seg["bytes"]] == seg["data"], (
            f"CONST mismatch for source segment @0x{seg['addr']:08x}"
        )

    # 3. Hardware + VP_MIRROR memory-map lint on relocated stream
    words = list(struct.unpack_from(f"<{meta['prog_bytes'] // 4}I", pkg, meta["prog_offset"]))
    has_pp = bool(meta["flags"] & P.PKG_FLAG_HAS_POSTPROC)
    has_trace = bool(meta["flags"] & P.PKG_FLAG_HAS_TRACE)
    allowed_windows = [
        ("NCHW", P.DEFAULT_NCHW_BASE, P.DEFAULT_NCHW_BASE + 0x00800000),
        ("OUT_REGION", P.DEFAULT_OUT_BASE, P.DEFAULT_OUT_BASE + 0x02000000),
        ("NPU_WORK", P.DEFAULT_NPU_WORK_BASE, P.DEFAULT_NPU_WORK_BASE + P.DEFAULT_NPU_WORK_SIZE),
        ("MODEL", P.DEFAULT_MODEL_BASE, P.DEFAULT_MODEL_BASE + P.DEFAULT_MODEL_SIZE),
        ("ARENA", P.DEFAULT_ARENA_BASE, P.DEFAULT_ARENA_BASE + P.DEFAULT_ARENA_SIZE),
    ]
    lint = P.lint_relocated_stream(
        words,
        dfc_words=meta["dfc_words"],
        allowed_windows=allowed_windows,
        expect_no_trace=not has_trace,
        expect_no_host=not has_pp,
    )
    assert lint["steps"] == meta["num_steps"]
    assert lint["kinds"].get("7", 0) == 2, f"Expected 2 hardware GVU LUT_DIRECT steps, got {lint['kinds']}"
    assert lint["sauria_cfgs"] == 1620, f"Expected 1620 SAURIA launches, got {lint['sauria_cfgs']}"

    # 4. Verify ZERO forbidden Q1 BRAM / Resident DDR / VP DDR addresses in any CDP_BASES
    p = 0
    step_i = 0
    saw_in0_nchw = False
    saw_reg_out = False
    saw_cls_out = False
    while p < len(words):
        w = words[p]
        op = w & 0xFF
        b1 = (w >> 8) & 0xFF
        wl = P.cdp_rec_len(w)
        if op == P.CDP_BASES:
            k = 0
            for s in range(1, 7):
                if (b1 >> s) & 1:
                    addr = words[p + 1 + k]
                    k += 1
                    assert not (0xC0000000 <= addr < 0xD0000000), f"Q1 BRAM leak 0x{addr:08x} at step {step_i}"
                    assert not (0xD0000000 <= addr < 0xD1800000), f"Resident/CH2/WORK leak 0x{addr:08x} at step {step_i}"
                    assert not (0x80000000 <= addr < 0x90000000), f"VP DDR leak 0x{addr:08x} at step {step_i}"
                    if step_i == 0 and s == P.SPACE_IN0 and addr == P.DEFAULT_NCHW_BASE:
                        saw_in0_nchw = True
                    if s == P.SPACE_OUT and addr == P.DEFAULT_OUT_BASE + P.DEFAULT_OUT_REG_OFF:
                        saw_reg_out = True
                    if s == P.SPACE_OUT and addr == P.DEFAULT_OUT_BASE + P.DEFAULT_OUT_CLS_OFF:
                        saw_cls_out = True
            step_i += 1
        p += wl
    assert saw_in0_nchw, "Step 0 IN0 not relocated to 0xD1800000"
    assert saw_reg_out, "Final reg OUT not relocated to 0xD2000040"
    assert saw_cls_out, "Final cls OUT not relocated to 0xD2083440"

    # 5. Verify dynamic overrides cover INPUT, OUTPUT_0 (cls), OUTPUT_1 (reg)
    roles = {o["role"] for o in meta["overrides"]}
    assert {P.OVR_INPUT, P.OVR_OUTPUT_0, P.OVR_OUTPUT_1}.issubset(roles), f"Missing IO roles: {roles}"

    cpu_note = "0 CPU ops" if not lint["host_fallbacks"] else f"{sum(lint['host_fallbacks'].values())} host op(s)"
    print(
        f"PASS VP1902 MDP2 verification: {args.pkg}\n"
        f"  CRC32=OK, source .cdg CRC32=OK, {len(const_segs)}/65 CONST segments bit-exact ({meta['const_bytes']} B)\n"
        f"  VP_MIRROR memory map=100% CLEAN (0 Q1 BRAM 0xC0xxxxxx, 0 Resident/CH2 0xD0xxxxxx..0xD17FFFFF, 0 VP 0x80xxxxxx)\n"
        f"  steps={meta['num_steps']} frags={meta['num_frags']} kinds={lint['kinds']} sauria_cfgs={lint['sauria_cfgs']}\n"
        f"  hardware GVU LUT_DIRECT=2/2, host_fallbacks={lint['host_fallbacks']} ({cpu_note}), traces={lint['traces']}\n"
        f"  dynamic overrides={len(meta['overrides'])} (step0 IN0 -> 0xD1800000, reg -> 0xD2000040, cls -> 0xD2083440)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
