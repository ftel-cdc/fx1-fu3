#!/usr/bin/env python3
"""Relocate a VP1902 whole-graph CDG1 model (.cdg) into a VP_MIRROR PL DDR4 MDP2 package.

Reads a compiler-produced CDG1 whole-graph image (default:
examples/RUNTIME_NPU_APP/models/yolov8n_full_integer_quant.cdg) whose original addresses
targeted Q1's standalone BRAM (0xC0000000) + DDR (0xD0000000), and relocates EVERY segment
and EVERY CDP_BASES address cleanly into the unified ISP+NPU VP_MIRROR PL DDR4 map:
  - MODEL (BLOB) : 0xDC000000..0xDEFFFFFF (48 MiB) -> MDP2 header + PROG stream + CONST (+ optional PPB)
  - ARENA        : 0xDF000000..0xDFFFFFFF (16 MiB) -> 3,276,800 B intermediate tensor arena
  - NPU_WORK     : 0xD8000000..0xDBFFFFFF (64 MiB) -> STAGE (0xD8000000) + ROWSTK (0xD8040000) + PP/scratch
  - NCHW Input   : 0xD1800000..0xD1FFFFFF ( 8 MiB) -> step 0 IN0 (overridable at runtime)
  - OUT Ring     : 0xD2000000..0xD3FFFFFF (32 MiB) -> 4 x 8 MiB FIFO slots (reg +0x40, cls +0x83440)

Zero Q1 BRAM (0xC0xxxxxx) or resident DDR (0xD0xxxxxx) addresses remain in the output package.
By default strips all CDP_TRACE records (saving ~15-25 s of uncached DDR CPU hashing) and
strips the trailing CPU yolov8_pp step so inference executes 100% on NPU hardware with
0 CPU fallback ops (pass --keep-postproc / --keep-trace to retain them).
"""
from __future__ import annotations  # Python 3.9 (the lab machines) parses the X | None hints

import argparse
import json
from pathlib import Path
import struct
import sys
import zlib

# ---- MDP2 output format constants (must match vp1902/Vp1902ModelPkg.h) ----
PKG_MAGIC = 0x3250444D  # "MDP2"
PKG_VERSION = 2
PKG_MAX_OUTPUTS = 4
PKG_FLAG_HAS_POSTPROC = 1 << 0
PKG_FLAG_HAS_TRACE = 1 << 1
PKG_FLAG_GVU_LONG_READ = 1 << 3
CDG_FLAG_GVU_LONG_READ = 1 << 3
VBANK2_READ_MAX_LONG = 32768
DFC_RD_WORDS = (40, 30, 72, 94)  # DF_OPCODE, V2_BTT, GVU 0x0C, OPGEN TDMA_ROW_BYTES
INPUT_ENC_UINT8 = 1
INPUT_ENC_INT8_M128 = 2

OVR_INPUT = 1
OVR_OUTPUT_0 = 2
OVR_OUTPUT_1 = 3
OVR_OUTPUT_2 = 4
OVR_OUTPUT_3 = 5
OVR_PP_OUT = 6

# ---- Default VP_MIRROR PL DDR4 bases (all configurable via CLI; never hardcoded to Q1!) ----
DEFAULT_MODEL_BASE = 0xDC000000
DEFAULT_MODEL_SIZE = 0x03000000
DEFAULT_ARENA_BASE = 0xDF000000
DEFAULT_ARENA_SIZE = 0x01000000
DEFAULT_NPU_WORK_BASE = 0xD8000000
DEFAULT_NPU_WORK_SIZE = 0x04000000
DEFAULT_NCHW_BASE = 0xD1800000
DEFAULT_OUT_BASE = 0xD2000000
DEFAULT_OUT_REG_OFF = 0x00000040
DEFAULT_OUT_CLS_OFF = 0x00083440

# ---- CDG1 input format (matches Q1 fx1_tools/cdgraph/image.py) ----
CDG1_MAGIC = b"CDG1"
CDG1_VERSION = 1
CDG1_HDR_FMT = "<4sHH13I32s4x"
CDG1_SEG_FMT = "<4I"
CDG1_STEP_FMT = "<IBBHIII7I"
CDG1_FRAG_FMT = "<4I"
CDG1_IO_FMT = "<4I"

# ---- CpuDirect v7 stream opcodes (matches CpuDirectProgram.h) ----
CDP_MAGIC = 0x31504443  # "CDP1"
CDP_HEADER = 0x00
CDP_SAURIA_CFG = 0x01
CDP_SAURIA_WAIT = 0x02
CDP_SAURIA_CLOSE = 0x03
CDP_DMA_1D = 0x10
CDP_PAD2D = 0x11
CDP_COPY3 = 0x12
CDP_UPSAMPLE = 0x13
CDP_GVU_LUT_RST = 0x20
CDP_GVU_GEMM_GO = 0x21
CDP_GVU_WAIT = 0x22
CDP_GVU_REGS = 0x23
CDP_HOST_FALLBACK = 0x30
CDP_DFC_LOAD = 0x41
CDP_DFC_START = 0x42
CDP_DFC_WAIT = 0x43
CDP_BASES = 0x44
CDP_TRACE = 0x45
CDP_END = 0xFF

CD_HOST_ADD2 = 1
CD_HOST_UPSAMPLE2X = 2
CD_HOST_ROWSTACK = 3
CD_HOST_LUT8 = 4
CD_HOST_PP_YOLOV8 = 5

SPACE_LOCAL = 0
SPACE_CONST = 1
SPACE_STAGE = 2
SPACE_IN0 = 3
SPACE_IN1 = 4
SPACE_OUT = 5
SPACE_ROWSTK = 6

CD_KIND_GRAPH = 6
CD_KIND_LUT_DIRECT = 7

DFC_WORDS_509EDE1 = 113
# Exact DFC shadow word indices holding DMA data addresses (verified against Q5 fpga/dfc.py):
#   18=START_A (0x058), 19=START_B (0x05C), 20=START_C (0x060),
#   35=SB_START (0x09C), 36=V0_START (0x0A0), 37=V1_START (0x0A4), 38=V2_START (0x0A8).
# Never touch non-address words (e.g. SAURIA packing masks word[54]=0xd0c0b0a0, GVU bias word[79]).
DFC_ADDR_WORDS = frozenset((18, 19, 20, 35, 36, 37, 38))
VBANK2_READ_MAX = 64
VP1902_PLATFORM_ID = 1


def align_up(v: int, a: int = 64) -> int:
    return (v + a - 1) & ~(a - 1)


def cdp_rec_len(w0: int) -> int:
    op = w0 & 0xFF
    b1 = (w0 >> 8) & 0xFF
    if op == CDP_HEADER:
        return 4
    if op == CDP_SAURIA_CFG:
        return 30
    if op in (CDP_SAURIA_WAIT, CDP_SAURIA_CLOSE, CDP_GVU_GEMM_GO, CDP_GVU_WAIT,
              CDP_DFC_START, CDP_DFC_WAIT, CDP_END):
        return 1
    if op == CDP_DMA_1D:
        return 4
    if op == CDP_PAD2D:
        return 11
    if op == CDP_COPY3:
        return 12
    if op == CDP_UPSAMPLE:
        return 6
    if op == CDP_GVU_LUT_RST:
        return 3
    if op == CDP_GVU_REGS:
        return 1 + 2 * b1
    if op == CDP_DFC_LOAD:
        mode = (w0 >> 24) & 0xFF
        n = (w0 >> 16) & 0xFF
        if mode == 0:
            return 1 + b1 + n
        if mode == 1 and b1 == 0:
            return 1 + 2 * n
        return 0
    if op == CDP_BASES:
        return 0 if (b1 & 0x81) else (1 + bin(b1).count("1"))
    if op == CDP_TRACE:
        return 4
    if op == CDP_HOST_FALLBACK:
        return {
            CD_HOST_ADD2: 14,
            CD_HOST_UPSAMPLE2X: 6,
            CD_HOST_ROWSTACK: 13,
            CD_HOST_LUT8: 5,
            CD_HOST_PP_YOLOV8: 6,
        }.get(b1, 0)
    return 0


def parse_cdg1(data: bytes) -> dict:
    if len(data) < 96 or data[:4] != CDG1_MAGIC:
        raise ValueError("Input file is not a CDG1 whole-graph image (.cdg)")
    vals = struct.unpack_from(CDG1_HDR_FMT, data, 0)
    keys = (
        "magic", "version", "flags", "dfc_words", "n_seg", "n_steps", "n_frags", "n_io",
        "stream_addr", "stream_bytes", "trace_addr", "trace_slots",
        "bram_bytes", "ddr_bytes", "arena_bytes", "reserved", "model",
    )
    h = dict(zip(keys, vals))
    if h["version"] != CDG1_VERSION:
        raise ValueError(f"Unsupported CDG1 version {h['version']} (expected {CDG1_VERSION})")
    h["model"] = h["model"].rstrip(b"\x00").decode("ascii", errors="replace")

    p = 96
    segs = []
    for _ in range(h["n_seg"]):
        adr, n, off, crc = struct.unpack_from(CDG1_SEG_FMT, data, p)
        payload = data[off : off + n]
        if len(payload) != n or (zlib.crc32(payload) & 0xFFFFFFFF) != crc:
            raise ValueError(f"CDG1 segment @0x{adr:08x} CRC mismatch")
        segs.append({"addr": adr, "bytes": n, "off": off, "crc": crc, "data": payload})
        p += 16
    h["segments"] = segs

    steps = []
    for _ in range(h["n_steps"]):
        sv = struct.unpack_from(CDG1_STEP_FMT, data, p)
        steps.append({
            "stream_word": sv[0], "kind": sv[1], "flags": sv[2], "frag": sv[3],
            "src": sv[4], "prog_off": sv[5], "prog_words": sv[6], "sp": list(sv[7:14]),
        })
        p += 48
    h["steps"] = steps

    frags = []
    for _ in range(h["n_frags"]):
        fv = struct.unpack_from(CDG1_FRAG_FMT, data, p)
        frags.append({"src": fv[0], "out_addr": fv[1], "out_bytes": fv[2], "last_step": fv[3]})
        p += 16
    h["frags"] = frags

    io = []
    for _ in range(h["n_io"]):
        iv = struct.unpack_from(CDG1_IO_FMT, data, p)
        io.append({"dir": iv[0], "index": iv[1], "addr": iv[2], "bytes": iv[3]})
        p += 16
    h["io"] = io
    return h


def split_stream_by_steps(words: tuple[int, ...], steps: list[dict]):
    """Split a whole-graph stream into outer header (words[0..4)) and per-step word lists."""
    if len(words) < 5 or (words[0] & 0xFF) != CDP_HEADER or words[1] != CDP_MAGIC:
        raise ValueError("Missing outer CDP_HEADER in CDG1 stream")
    if steps[0]["stream_word"] != 4:
        raise ValueError(f"Unexpected first step offset {steps[0]['stream_word']} (expected 4)")
    outer_hdr = list(words[:4])
    step_slices = []
    for idx, st in enumerate(steps):
        w0 = st["stream_word"]
        w1 = steps[idx + 1]["stream_word"] if idx + 1 < len(steps) else len(words)
        # Strip trailing CDP_END from the last step slice; we re-append CDP_END cleanly.
        sl = list(words[w0:w1])
        if idx == len(steps) - 1 and sl and (sl[-1] & 0xFF) == CDP_END:
            sl.pop()
        if not sl or (sl[0] & 0xFF) != CDP_BASES:
            raise ValueError(f"Step {idx} does not begin with CDP_BASES")
        step_slices.append(sl)
    return outer_hdr, step_slices


def step_contains_host_kind(step_words: list[int], target_host_kind: int) -> bool:
    p = 0
    while p < len(step_words):
        w = step_words[p]
        wl = cdp_rec_len(w)
        if wl <= 0 or p + wl > len(step_words):
            raise ValueError(f"Malformed record at local word {p}: 0x{w:08x}")
        if (w & 0xFF) == CDP_HOST_FALLBACK and ((w >> 8) & 0xFF) == target_host_kind:
            return True
        p += wl
    return False


def scan_max_rowstk_bytes(step_slices: list[list[int]]) -> int:
    """Compute exact peak ROWSTK byte footprint across all PAD2D / COPY3 / HOST_ROWSTACK records."""
    max_end = 0
    for sl in step_slices:
        p = 0
        while p < len(sl):
            w = sl[p]
            op = w & 0xFF
            b2 = (w >> 16) & 0xFF
            wl = cdp_rec_len(w)
            a = sl[p + 1 : p + wl]
            if op == CDP_PAD2D and b2 == SPACE_ROWSTK:
                n1 = (a[2] >> 16) & 0xFFFF
                n2 = a[3] & 0xFFFF
                ws1 = struct.unpack("<i", struct.pack("<I", a[5]))[0]
                ws2 = struct.unpack("<i", struct.pack("<I", a[7]))[0]
                pad_t = (a[8] >> 16) & 0xFF
                pad_b = (a[8] >> 24) & 0xFF
                full_row = a[9]
                span = ((n2 - 1) * ws2 if n2 else 0) + ((pad_t + n1 + pad_b - 1) * ws1 + full_row if (pad_t + n1 + pad_b) else 0)
                max_end = max(max_end, a[1] + span)
            elif op == CDP_COPY3 and b2 == SPACE_ROWSTK:
                n0 = a[2] & 0xFFFF
                n1 = (a[2] >> 16) & 0xFFFF
                n2 = a[3] & 0xFFFF
                rb = a[4]
                ws0 = struct.unpack("<i", struct.pack("<I", a[6]))[0]
                ws1 = struct.unpack("<i", struct.pack("<I", a[8]))[0]
                ws2 = struct.unpack("<i", struct.pack("<I", a[10]))[0]
                if n0 and n1 and n2:
                    span = (n2 - 1) * ws2 + (n1 - 1) * ws1 + (n0 - 1) * ws0 + rb
                    max_end = max(max_end, a[1] + span)
            elif op == CDP_HOST_FALLBACK and ((w >> 8) & 0xFF) == CD_HOST_ROWSTACK:
                C, J, rlen = a[0], a[7], a[10]
                max_end = max(max_end, C * J * rlen)
            p += wl
    return align_up(max_end, 64)


def lint_relocated_stream(
    words: list[int],
    dfc_words: int,
    allowed_windows: list[tuple[str, int, int]],
    expect_no_trace: bool,
    expect_no_host: bool,
    gvu_read_max: int = VBANK2_READ_MAX,
) -> dict:
    """Strict VP1902 hardware + VP_MIRROR memory-map linter over the whole-graph stream."""
    stats = {
        "total_words": len(words),
        "steps": 0,
        "kinds": {},
        "sauria_cfgs": 0,
        "dma_1d": 0,
        "pad2d": 0,
        "copy3": 0,
        "upsample": 0,
        "gvu_regs": 0,
        "dfc_loads": 0,
        "dfc_starts": 0,
        "dfc_addr_checks": 0,
        "max_gvu_read_bytes": 0,
        "host_fallbacks": {},
        "traces": 0,
    }
    if len(words) < 5 or (words[0] & 0xFF) != CDP_HEADER or words[1] != CDP_MAGIC:
        raise AssertionError("Bad outer CDP_HEADER")
    if words[2] != len(words):
        raise AssertionError(f"Outer header total_words={words[2]} != actual {len(words)}")

    def check_bus_addr(step_i: int, sp_i: int, addr: int):
        if addr == 0:
            return
        for _name, lo, hi in allowed_windows:
            if lo <= addr < hi:
                return
        raise AssertionError(
            f"MEMORY MAP VIOLATION at step {step_i} sp[{sp_i}]=0x{addr:08x} "
            f"(outside VP_MIRROR windows!)"
        )

    open_gvu = False
    finals = 0
    dfc_loaded = False
    dfc_running = False
    dfc_shadow = [0] * dfc_words
    cur_bases = [0] * 7
    cur_kind = CD_KIND_GRAPH
    saw_end = False
    p = 0
    while p < len(words):
        w = words[p]
        op = w & 0xFF
        b1 = (w >> 8) & 0xFF
        b2 = (w >> 16) & 0xFF
        b3 = (w >> 24) & 0xFF
        wl = cdp_rec_len(w)
        if wl <= 0 or p + wl > len(words):
            raise AssertionError(f"Malformed record at word {p}: 0x{w:08x}")
        a = words[p + 1 : p + wl]

        if op == CDP_SAURIA_CLOSE:
            raise AssertionError(f"Forbidden CDP_SAURIA_CLOSE at word {p}")
        elif op == CDP_HEADER:
            if a[0] != CDP_MAGIC:
                raise AssertionError(f"Inner CDP_HEADER bad magic at word {p}")
            if cur_kind in (0, 2, CD_KIND_LUT_DIRECT) and (a[2] & 0xFF) != VP1902_PLATFORM_ID:
                raise AssertionError(f"Step kind {cur_kind} missing VP1902 platform_id=1 at word {p}")
        elif op == CDP_BASES:
            if open_gvu:
                raise AssertionError(f"CDP_BASES inside open GVU window at word {p}")
            cur_kind = b2
            stats["kinds"][str(cur_kind)] = stats["kinds"].get(str(cur_kind), 0) + 1
            k = 0
            for s in range(1, 7):
                if (b1 >> s) & 1:
                    check_bus_addr(stats["steps"], s, a[k])
                    cur_bases[s] = a[k]
                    k += 1
            stats["steps"] += 1
        elif op == CDP_GVU_GEMM_GO:
            if open_gvu:
                raise AssertionError(f"Nested CDP_GVU_GEMM_GO at word {p}")
            open_gvu = True
            finals = 0
        elif op == CDP_SAURIA_CFG:
            stats["sauria_cfgs"] += 1
            out4 = a[28]
            incntlim = a[0] & 0x3FFFF
            preload = (out4 >> 15) & 1
            if preload and 3 <= incntlim <= 6:
                raise AssertionError(f"Errata-4 preload hazard (incntlim={incntlim}) at word {p}")
            if (out4 >> 18) & 1:
                finals += 1
                if not open_gvu or finals > 1:
                    raise AssertionError(f"Bad final-Cin launch at word {p}")
        elif op == CDP_GVU_WAIT:
            if not open_gvu or finals != 1:
                raise AssertionError(f"Bad CDP_GVU_WAIT (open={open_gvu}, finals={finals}) at word {p}")
            open_gvu = False
        elif op == CDP_DMA_1D:
            stats["dma_1d"] += 1
        elif op == CDP_PAD2D:
            stats["pad2d"] += 1
        elif op == CDP_COPY3:
            stats["copy3"] += 1
            if b1 == SPACE_LOCAL and 0x100000 <= a[0] < 0x180000:
                if a[4] > stats["max_gvu_read_bytes"]:
                    stats["max_gvu_read_bytes"] = a[4]
                if a[4] > gvu_read_max:
                    raise AssertionError(
                        f"COPY3 GVU-bank row_b={a[4]} > gvu_read_max={gvu_read_max} at word {p}"
                    )
        elif op == CDP_UPSAMPLE:
            stats["upsample"] += 1
        elif op == CDP_GVU_REGS:
            stats["gvu_regs"] += 1
        elif op == CDP_DFC_LOAD:
            stats["dfc_loads"] += 1
            patch = b3 != 0
            if patch and not dfc_loaded:
                raise AssertionError(f"DFC patch before image load at word {p}")
            if not patch and b2 != dfc_words:
                raise AssertionError(f"DFC image words={b2} != {dfc_words} at word {p}")
            if patch:
                for k in range(b2):
                    key = a[2 * k]
                    idx = key & 0xFF
                    sp = (key >> 8) & 0xFF
                    if idx >= dfc_words:
                        raise AssertionError(f"DFC patch idx={idx} >= {dfc_words} at word {p}")
                    val = a[2 * k + 1]
                    dfc_shadow[idx] = val if sp == 0 else ((cur_bases[sp] + val) & 0xFFFFFFFF)
            else:
                relocs = {}
                for r in range(b1):
                    key = a[r]
                    relocs[key & 0xFF] = (key >> 8) & 0xFF
                img_w = a[b1 : b1 + b2]
                for idx in range(b2):
                    val = img_w[idx]
                    sp = relocs.get(idx, 0)
                    dfc_shadow[idx] = val if sp == 0 else ((cur_bases[sp] + val) & 0xFFFFFFFF)
            dfc_loaded = True
        elif op == CDP_DFC_START:
            stats["dfc_starts"] += 1
            if not dfc_loaded or dfc_running:
                raise AssertionError(f"Invalid CDP_DFC_START at word {p}")
            for idx in sorted(DFC_ADDR_WORDS):
                if idx < dfc_words:
                    v = dfc_shadow[idx]
                    if v >= 0x00200000:
                        check_bus_addr(stats["steps"], 100 + idx, v)
                        stats["dfc_addr_checks"] += 1
            if max(DFC_RD_WORDS) < dfc_words:
                df_op = dfc_shadow[DFC_RD_WORDS[0]]
                v2_btt = dfc_shadow[DFC_RD_WORDS[1]]
                gvu_0c = dfc_shadow[DFC_RD_WORDS[2]]
                row_b = dfc_shadow[DFC_RD_WORDS[3]]
                dfc_rd = v2_btt if df_op != 0 else (row_b if (gvu_0c & 0x80) else 0)
                if dfc_rd > stats["max_gvu_read_bytes"]:
                    stats["max_gvu_read_bytes"] = dfc_rd
                if dfc_rd > gvu_read_max:
                    raise AssertionError(
                        f"DFC job GVU-bank read={dfc_rd} B > gvu_read_max={gvu_read_max} at word {p}"
                    )
            dfc_running = True
        elif op == CDP_DFC_WAIT:
            if not dfc_running:
                raise AssertionError(f"Invalid CDP_DFC_WAIT at word {p}")
            dfc_running = False
        elif op == CDP_HOST_FALLBACK:
            stats["host_fallbacks"][str(b1)] = stats["host_fallbacks"].get(str(b1), 0) + 1
            if expect_no_host:
                raise AssertionError(f"Unexpected CDP_HOST_FALLBACK kind={b1} at word {p}")
        elif op == CDP_TRACE:
            stats["traces"] += 1
            if expect_no_trace:
                raise AssertionError(f"Unexpected CDP_TRACE at word {p}")
        elif op == CDP_END:
            if open_gvu or dfc_running:
                raise AssertionError(f"Unclosed GVU/DFC at CDP_END word {p}")
            saw_end = True
            p += wl
            break

        if dfc_running and op not in (CDP_DFC_START, CDP_DFC_LOAD, CDP_DFC_WAIT):
            raise AssertionError(f"Forbidden op 0x{op:02x} while DFC running at word {p}")
        p += wl

    if not saw_end or p != len(words):
        raise AssertionError(f"Stream did not terminate cleanly with CDP_END (p={p}/{len(words)})")
    return stats


def pack_cdg_to_mdp2(
    cdg_path: Path,
    out_path: Path,
    summary_path: Path | None,
    model_base: int = DEFAULT_MODEL_BASE,
    model_size: int = DEFAULT_MODEL_SIZE,
    arena_base: int = DEFAULT_ARENA_BASE,
    arena_size: int = DEFAULT_ARENA_SIZE,
    npu_work_base: int = DEFAULT_NPU_WORK_BASE,
    npu_work_size: int = DEFAULT_NPU_WORK_SIZE,
    nchw_base: int = DEFAULT_NCHW_BASE,
    out_base: int = DEFAULT_OUT_BASE,
    keep_postproc: bool = False,
    keep_trace: bool = False,
) -> dict:
    raw = cdg_path.read_bytes()
    src_crc32 = zlib.crc32(raw) & 0xFFFFFFFF
    img = parse_cdg1(raw)

    segs = img["segments"]
    steps = img["steps"]
    frags = img["frags"]
    io_list = img["io"]

    if not segs or segs[0]["addr"] != img["stream_addr"] or segs[0]["bytes"] != img["stream_bytes"]:
        raise ValueError("CDG1 seg 0 does not match stream_addr/stream_bytes")

    io_in = sorted([x for x in io_list if x["dir"] == 0], key=lambda x: x["index"])
    io_out = sorted([x for x in io_list if x["dir"] == 1], key=lambda x: x["index"])
    io_pp_out = [x for x in io_list if x["dir"] == 2]
    io_ppb = [x for x in io_list if x["dir"] == 3]

    if len(io_in) != 1 or not (1 <= len(io_out) <= PKG_MAX_OUTPUTS):
        raise ValueError(f"Unexpected CDG1 IO counts: in={len(io_in)} out={len(io_out)}")

    in_src_addr = io_in[0]["addr"]
    in_bytes = io_in[0]["bytes"]
    ppb_src_addr = io_ppb[0]["addr"] if io_ppb else None
    pp_out_src_addr = io_pp_out[0]["addr"] if io_pp_out else None

    # Split non-PROG segments into optional PPB segment and contiguous CONST segments
    ppb_seg = None
    const_segs = []
    for s in segs[1:]:
        if ppb_src_addr is not None and s["addr"] == ppb_src_addr:
            ppb_seg = s
        else:
            const_segs.append(s)
    if not const_segs:
        raise ValueError("CDG1 image has no CONST segments")

    const_segs.sort(key=lambda s: s["addr"])
    for a, b in zip(const_segs, const_segs[1:]):
        if a["addr"] + a["bytes"] > b["addr"]:
            raise ValueError(f"Overlapping CONST segments 0x{a['addr']:08x} and 0x{b['addr']:08x}")
    const_src_min = const_segs[0]["addr"]
    const_src_max = const_segs[-1]["addr"] + const_segs[-1]["bytes"]
    const_span = align_up(const_src_max - const_src_min, 64)
    const_blob = bytearray(const_span)
    for s in const_segs:
        rel = s["addr"] - const_src_min
        const_blob[rel : rel + s["bytes"]] = s["data"]

    # Split stream by step boundaries
    prog_bytes_raw = segs[0]["data"]
    if len(prog_bytes_raw) % 4 != 0:
        raise ValueError("CDG1 PROG stream not 4-byte aligned")
    orig_words = struct.unpack(f"<{len(prog_bytes_raw) // 4}I", prog_bytes_raw)
    outer_hdr, step_slices = split_stream_by_steps(orig_words, steps)

    # Detect trailing YOLOv8 postproc step(s) (CD_HOST_PP_YOLOV8)
    pp_step_indices = [
        i for i, sl in enumerate(step_slices) if step_contains_host_kind(sl, CD_HOST_PP_YOLOV8)
    ]
    if pp_step_indices and not keep_postproc:
        if pp_step_indices != list(range(pp_step_indices[0], len(steps))):
            raise ValueError(f"CD_HOST_PP_YOLOV8 steps {pp_step_indices} are not strictly trailing")
        kept_step_count = pp_step_indices[0]
        has_postproc = False
    else:
        kept_step_count = len(steps)
        has_postproc = bool(pp_step_indices) and keep_postproc

    kept_steps = steps[:kept_step_count]
    kept_slices = step_slices[:kept_step_count]
    kept_frags = max(st["frag"] for st in kept_steps) + 1

    # Auto-discover source STAGE, ROWSTK, and ARENA bases from kept steps
    stage_addrs = [st["sp"][SPACE_STAGE] for st in kept_steps if st["sp"][SPACE_STAGE] != 0]
    rowstk_addrs = [st["sp"][SPACE_ROWSTK] for st in kept_steps if st["sp"][SPACE_ROWSTK] != 0]
    arena_addrs = [
        st["sp"][sp]
        for st in kept_steps
        for sp in (SPACE_IN0, SPACE_IN1, SPACE_OUT)
        if st["sp"][sp] != 0 and (pp_out_src_addr is None or st["sp"][sp] != pp_out_src_addr)
    ]
    if not stage_addrs or not arena_addrs:
        raise ValueError("Failed to auto-discover STAGE/ARENA source bases from CDG1 steps")
    stage_src_min = min(stage_addrs)
    rowstk_src_min = min(rowstk_addrs) if rowstk_addrs else 0
    arena_src_min = min(arena_addrs)
    arena_bytes = align_up(img["arena_bytes"], 64)
    stage_bytes = 262144
    rowstk_bytes = scan_max_rowstk_bytes(kept_slices)
    if (rowstk_addrs and rowstk_src_min >= 0xD0000000 and const_src_min > rowstk_src_min
            and (const_src_min - rowstk_src_min) <= 0x01000000):
        rowstk_bytes = max(rowstk_bytes, align_up(const_src_min - rowstk_src_min, 64))
    pp_out_bytes = align_up(io_pp_out[0]["bytes"], 64) if (has_postproc and io_pp_out) else 0
    ppb_bytes = len(ppb_seg["data"]) if (has_postproc and ppb_seg is not None) else 0

    if max(arena_addrs) >= arena_src_min + arena_bytes:
        raise ValueError(f"Arena address 0x{max(arena_addrs):08x} exceeds arena_bytes={arena_bytes}")
    if arena_bytes > arena_size:
        raise ValueError(f"Arena {arena_bytes} B exceeds target ARENA window {arena_size} B")

    stage_dst_base = npu_work_base
    rowstk_dst_base = stage_dst_base + stage_bytes
    pp_out_dst_base = rowstk_dst_base + rowstk_bytes
    if stage_bytes + rowstk_bytes + pp_out_bytes > npu_work_size:
        raise ValueError(f"NPU_WORK requirement {stage_bytes + rowstk_bytes + pp_out_bytes} > {npu_work_size}")

    # Identify dynamic IO roles per step:
    # 1. Input step(s): all reads of in_src_addr before the first write to in_src_addr
    # 2. Final output k producer step(s): steps belonging to the last fragment writing io_out[k]
    # 3. Postproc consumer step (if kept): reads cls/reg, writes PP_OUT
    role_map: dict[tuple[int, int], tuple[int, int]] = {}  # (step_idx, sp_idx) -> (role, default_bus_addr)

    for si, st in enumerate(kept_steps):
        for sp_i in (SPACE_IN0, SPACE_IN1):
            if st["sp"][sp_i] == in_src_addr:
                role_map[(si, sp_i)] = (OVR_INPUT, nchw_base)
        if st["sp"][SPACE_OUT] == in_src_addr:
            break  # arena slot reused from here onward

    out_role_ids = [OVR_OUTPUT_0, OVR_OUTPUT_1, OVR_OUTPUT_2, OVR_OUTPUT_3]
    default_out_addrs = []
    next_fallback_off = 0x40
    for k, o in enumerate(io_out):
        if o["bytes"] == 537600:
            default_out_addrs.append(out_base + DEFAULT_OUT_REG_OFF)
        elif o["bytes"] == 16800:
            default_out_addrs.append(out_base + DEFAULT_OUT_CLS_OFF)
        else:
            default_out_addrs.append(out_base + next_fallback_off)
            next_fallback_off += align_up(o["bytes"], 64)

    for k, o in enumerate(io_out):
        # Find last fragment whose output matches io_out[k]
        cand_frags = [
            fi for fi, fr in enumerate(frags)
            if fi < kept_frags and fr["out_addr"] == o["addr"] and fr["out_bytes"] == o["bytes"]
        ]
        if not cand_frags:
            raise ValueError(f"Cannot locate final producer fragment for output {k} (0x{o['addr']:08x}, {o['bytes']} B)")
        final_fi = cand_frags[-1]
        prod_steps = [si for si, st in enumerate(kept_steps) if st["frag"] == final_fi]
        if not prod_steps:
            raise ValueError(f"Output {k} final fragment {final_fi} has no steps")
        for si in prod_steps:
            if kept_steps[si]["sp"][SPACE_OUT] != o["addr"]:
                raise ValueError(f"Output {k} step {si} sp[OUT]=0x{kept_steps[si]['sp'][SPACE_OUT]:08x} != 0x{o['addr']:08x}")
            role_map[(si, SPACE_OUT)] = (out_role_ids[k], default_out_addrs[k])
        # Verify no later non-postproc step overwrites or reads this output buffer
        last_prod = max(prod_steps)
        for si in range(last_prod + 1, kept_step_count):
            if si in pp_step_indices:
                continue
            st = kept_steps[si]
            for sp_i in (SPACE_IN0, SPACE_IN1, SPACE_OUT):
                a = st["sp"][sp_i]
                if o["addr"] <= a < o["addr"] + o["bytes"]:
                    raise ValueError(
                        f"Output {k} buffer 0x{o['addr']:08x} touched after final producer at step {si} sp[{sp_i}]=0x{a:08x}"
                    )

    if has_postproc:
        for si in pp_step_indices:
            st = kept_steps[si]
            for sp_i in (SPACE_IN0, SPACE_IN1):
                for k, o in enumerate(io_out):
                    if st["sp"][sp_i] == o["addr"]:
                        role_map[(si, sp_i)] = (out_role_ids[k], default_out_addrs[k])
            if pp_out_src_addr is not None and st["sp"][SPACE_OUT] == pp_out_src_addr:
                role_map[(si, SPACE_OUT)] = (OVR_PP_OUT, pp_out_dst_base)

    # Build sorted Vp1902StepOverride list
    overrides = []
    for (si, sp_i) in sorted(role_map.keys()):
        role_id, _def_addr = role_map[(si, sp_i)]
        overrides.append((si, sp_i, role_id, 0))

    # Compute exact package section offsets (64-B aligned) before relocating CONST/PPB addresses
    hdr_bytes = 128
    overrides_offset = hdr_bytes
    overrides_bytes = len(overrides) * 8
    prog_offset = align_up(overrides_offset + overrides_bytes, 64)

    # First pass to count relocated PROG words (stripping CDP_TRACE unless --keep-trace)
    def relocate_dfc_addr(orig_a: int, const_dst_base: int, ppb_dst_base: int, step_i: int, word_idx: int) -> int:
        if orig_a == 0 or orig_a < 0x00200000:
            return orig_a
        if stage_src_min <= orig_a < stage_src_min + stage_bytes:
            return stage_dst_base + (orig_a - stage_src_min)
        if arena_src_min <= orig_a < arena_src_min + arena_bytes:
            return arena_base + (orig_a - arena_src_min)
        if rowstk_bytes > 0 and rowstk_src_min <= orig_a < rowstk_src_min + rowstk_bytes:
            return rowstk_dst_base + (orig_a - rowstk_src_min)
        if const_src_min <= orig_a < const_src_max:
            return const_dst_base + (orig_a - const_src_min)
        if ppb_src_addr is not None and has_postproc and ppb_src_addr <= orig_a < ppb_src_addr + ppb_bytes:
            return ppb_dst_base + (orig_a - ppb_src_addr)
        raise ValueError(
            f"Step {step_i} DFC shadow word[{word_idx}]=0x{orig_a:08x} outside known Q1 STAGE/ARENA/ROWSTK/CONST ranges"
        )

    # Guard: ensure no dynamically-overridden IO step runs a DFC job that consumes/produces a
    # dynamically-overridden IO address (runtime override hooks patch CDP_BASES, not DFC shadows).
    ovr_steps = {si for (si, _sp) in role_map.keys()}
    pre_dfc_shadow = [0] * img["dfc_words"]
    for si, sl in enumerate(kept_slices):
        p = 0
        while p < len(sl):
            w = sl[p]
            op = w & 0xFF
            b1 = (w >> 8) & 0xFF
            b2 = (w >> 16) & 0xFF
            b3 = (w >> 24) & 0xFF
            wl = cdp_rec_len(w)
            a = sl[p + 1 : p + wl]
            if op == CDP_DFC_LOAD:
                if b3 == 0:
                    for idx in range(b2):
                        pre_dfc_shadow[idx] = a[b1 + idx]
                else:
                    for k in range(b2):
                        idx = a[2 * k] & 0xFF
                        if ((a[2 * k] >> 8) & 0xFF) == 0:
                            pre_dfc_shadow[idx] = a[2 * k + 1]
            elif op == CDP_DFC_START and si in ovr_steps:
                if si == 0:
                    for idx in sorted(DFC_ADDR_WORDS):
                        if pre_dfc_shadow[idx] == in_src_addr:
                            raise ValueError(f"Step 0 DFC START word[{idx}] directly references dynamic IN0")
                else:
                    raise ValueError(
                        f"Dynamically overridden IO step {si} contains CDP_DFC_START; "
                        f"runtime override hook cannot patch baked DFC shadow addresses"
                    )
            p += wl

    def rewrite_prog(const_dst_base: int, ppb_dst_base: int) -> list[int]:
        out_w = list(outer_hdr)
        for si, sl in enumerate(kept_slices):
            p = 0
            while p < len(sl):
                w = sl[p]
                op = w & 0xFF
                b1 = (w >> 8) & 0xFF
                b2 = (w >> 16) & 0xFF
                b3 = (w >> 24) & 0xFF
                wl = cdp_rec_len(w)
                if wl <= 0 or p + wl > len(sl):
                    raise ValueError(f"Malformed record in step {si} at local word {p}")
                if op == CDP_TRACE and not keep_trace:
                    p += wl
                    continue
                if op == CDP_BASES:
                    out_w.append(w)
                    k = 0
                    for sp_i in range(1, 7):
                        if not ((b1 >> sp_i) & 1):
                            continue
                        orig_a = sl[p + 1 + k]
                        k += 1
                        if orig_a == 0:
                            reloc_a = 0
                        elif (si, sp_i) in role_map:
                            reloc_a = role_map[(si, sp_i)][1]
                        elif sp_i == SPACE_CONST:
                            if ppb_src_addr is not None and orig_a == ppb_src_addr:
                                if not has_postproc:
                                    raise ValueError(f"Unexpected PPB ref at step {si} when postproc stripped")
                                reloc_a = ppb_dst_base
                            elif const_src_min <= orig_a < const_src_max:
                                reloc_a = const_dst_base + (orig_a - const_src_min)
                            else:
                                raise ValueError(f"Step {si} CONST addr 0x{orig_a:08x} outside CONST range")
                        elif sp_i == SPACE_STAGE:
                            reloc_a = stage_dst_base + (orig_a - stage_src_min)
                        elif sp_i == SPACE_ROWSTK:
                            reloc_a = rowstk_dst_base + (orig_a - rowstk_src_min)
                        elif sp_i in (SPACE_IN0, SPACE_IN1, SPACE_OUT):
                            if arena_src_min <= orig_a < arena_src_min + arena_bytes:
                                reloc_a = arena_base + (orig_a - arena_src_min)
                            else:
                                raise ValueError(f"Step {si} sp[{sp_i}]=0x{orig_a:08x} outside ARENA range")
                        else:
                            raise ValueError(f"Unexpected space {sp_i}")
                        out_w.append(reloc_a)
                elif op == CDP_DFC_LOAD:
                    out_w.append(w)
                    a = sl[p + 1 : p + wl]
                    if b3 == 0:
                        # Mode 0 (full shadow image): [b1 relocs] [b2 shadow words]
                        reloc_idxs = set()
                        for r in range(b1):
                            reloc_idxs.add(a[r] & 0xFF)
                            out_w.append(a[r])
                        img_w = a[b1 : b1 + b2]
                        for idx in range(b2):
                            val = img_w[idx]
                            if idx in DFC_ADDR_WORDS and idx not in reloc_idxs:
                                val = relocate_dfc_addr(val, const_dst_base, ppb_dst_base, si, idx)
                            out_w.append(val)
                    else:
                        # Mode 1 (patch): [b2 pairs of (idx | sp<<8, val)]
                        for k in range(b2):
                            key = a[2 * k]
                            val = a[2 * k + 1]
                            idx = key & 0xFF
                            sp = (key >> 8) & 0xFF
                            if sp == 0 and idx in DFC_ADDR_WORDS:
                                val = relocate_dfc_addr(val, const_dst_base, ppb_dst_base, si, idx)
                            out_w.append(key)
                            out_w.append(val)
                else:
                    out_w.extend(sl[p : p + wl])
                p += wl
        out_w.append(CDP_END)
        out_w[2] = len(out_w)
        return out_w

    # Pass 1 with dummy bases to get exact prog_bytes, then compute exact const_offset & ppb_offset
    probe_words = rewrite_prog(model_base, model_base)
    prog_bytes = len(probe_words) * 4
    const_offset = align_up(prog_offset + prog_bytes, 64)
    ppb_offset = align_up(const_offset + len(const_blob), 64) if ppb_bytes else 0
    total_bytes = align_up(ppb_offset + ppb_bytes, 64) if ppb_bytes else (const_offset + len(const_blob))
    if total_bytes > model_size:
        raise ValueError(f"Packed MDP2 size {total_bytes} B exceeds MODEL window {model_size} B")

    const_dst_base = model_base + const_offset
    ppb_dst_base = (model_base + ppb_offset) if ppb_bytes else 0
    final_words = rewrite_prog(const_dst_base, ppb_dst_base)
    assert len(final_words) * 4 == prog_bytes

    # Strict hardware + VP_MIRROR memory-map lint on the final relocated stream
    allowed_windows = [
        ("NCHW", nchw_base, nchw_base + 0x00800000),
        ("OUT_REGION", out_base, out_base + 0x02000000),
        ("NPU_WORK", npu_work_base, npu_work_base + npu_work_size),
        ("MODEL", model_base, model_base + model_size),
        ("ARENA", arena_base, arena_base + arena_size),
    ]
    cdg_long_read = bool(img["flags"] & CDG_FLAG_GVU_LONG_READ)
    gvu_read_max = VBANK2_READ_MAX_LONG if cdg_long_read else VBANK2_READ_MAX
    lint_stats = lint_relocated_stream(
        final_words,
        dfc_words=img["dfc_words"],
        allowed_windows=allowed_windows,
        expect_no_trace=not keep_trace,
        expect_no_host=not has_postproc,
        gvu_read_max=gvu_read_max,
    )
    needs_gvu_long_read = cdg_long_read or (lint_stats["max_gvu_read_bytes"] > VBANK2_READ_MAX)

    # Assemble binary MDP2 package
    pkg = bytearray(total_bytes)
    for idx, (si, sp_i, role_id, addend) in enumerate(overrides):
        struct.pack_into("<HBBI", pkg, overrides_offset + idx * 8, si, sp_i, role_id, addend)
    struct.pack_into(f"<{len(final_words)}I", pkg, prog_offset, *final_words)
    pkg[const_offset : const_offset + len(const_blob)] = const_blob
    if ppb_bytes and ppb_seg is not None:
        pkg[ppb_offset : ppb_offset + ppb_bytes] = ppb_seg["data"]

    pkg_flags = (
        (PKG_FLAG_HAS_POSTPROC if has_postproc else 0)
        | (PKG_FLAG_HAS_TRACE if keep_trace else 0)
        | (PKG_FLAG_GVU_LONG_READ if needs_gvu_long_read else 0)
    )
    out_sizes = [o["bytes"] for o in io_out] + [0] * (PKG_MAX_OUTPUTS - len(io_out))

    # Write header fields [16..128) first so payload CRC32 covers [16..total_bytes)
    struct.pack_into(
        "<28I",
        pkg,
        16,
        pkg_flags,
        kept_step_count,
        kept_frags,
        len(io_out),
        out_sizes[0], out_sizes[1], out_sizes[2], out_sizes[3],
        prog_offset,
        prog_bytes,
        const_offset,
        len(const_blob),
        ppb_offset,
        ppb_bytes,
        arena_bytes,
        stage_bytes,
        rowstk_bytes,
        pp_out_bytes,
        in_bytes,
        INPUT_ENC_INT8_M128,
        img["dfc_words"],
        src_crc32,
        model_base,
        arena_base,
        stage_dst_base,
        rowstk_dst_base,
        overrides_offset,
        len(overrides),
    )
    payload_crc = zlib.crc32(memoryview(pkg)[16:]) & 0xFFFFFFFF
    struct.pack_into("<4I", pkg, 0, PKG_MAGIC, PKG_VERSION, total_bytes, payload_crc)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(pkg)

    summary = {
        "format": "MDP2",
        "source_cdg": str(cdg_path),
        "source_model_name": img["model"],
        "source_model_crc32": f"0x{src_crc32:08x}",
        "output_pkg": str(out_path),
        "total_bytes": total_bytes,
        "payload_crc32": f"0x{payload_crc:08x}",
        "file_crc32": f"0x{zlib.crc32(pkg) & 0xFFFFFFFF:08x}",
        "num_steps": kept_step_count,
        "num_frags": kept_frags,
        "num_outputs": len(io_out),
        "output_bytes": [o["bytes"] for o in io_out],
        "prog_offset": prog_offset,
        "prog_bytes": prog_bytes,
        "const_offset": const_offset,
        "const_bytes": len(const_blob),
        "ppb_offset": ppb_offset,
        "ppb_bytes": ppb_bytes,
        "arena_bytes": arena_bytes,
        "stage_bytes": stage_bytes,
        "rowstk_bytes": rowstk_bytes,
        "pp_out_bytes": pp_out_bytes,
        "input_bytes": in_bytes,
        "input_encoding": INPUT_ENC_INT8_M128,
        "dfc_words": img["dfc_words"],
        "gvu_long_read": needs_gvu_long_read,
        "max_gvu_read_bytes": lint_stats["max_gvu_read_bytes"],
        "has_postproc": has_postproc,
        "has_trace": keep_trace,
        "packed_bases": {
            "model_base": f"0x{model_base:08x}",
            "arena_base": f"0x{arena_base:08x}",
            "stage_base": f"0x{stage_dst_base:08x}",
            "rowstk_base": f"0x{rowstk_dst_base:08x}",
            "nchw_base": f"0x{nchw_base:08x}",
            "out_base": f"0x{out_base:08x}",
        },
        "overrides": [
            {"step_idx": si, "space_idx": sp, "role": r, "addend": add}
            for (si, sp, r, add) in overrides
        ],
        "lint": lint_stats,
    }
    if summary_path is not None:
        summary_path.parent.mkdir(parents=True, exist_ok=True)
        summary_path.write_text(json.dumps(summary, indent=2) + "\n")

    print(
        f"Packed MDP2 (relocated CDG1 -> VP_MIRROR): {out_path}\n"
        f"  total={total_bytes} B (PROG={prog_bytes} B, CONST={len(const_blob)} B, PPB={ppb_bytes} B)\n"
        f"  steps={kept_step_count} frags={kept_frags} kinds={lint_stats['kinds']} "
        f"host_fallbacks={lint_stats['host_fallbacks']} traces={lint_stats['traces']}\n"
        f"  MODEL=0x{model_base:08x} ARENA=0x{arena_base:08x} ({arena_bytes} B) "
        f"STAGE=0x{stage_dst_base:08x} ROWSTK=0x{rowstk_dst_base:08x} ({rowstk_bytes} B)\n"
        f"  overrides={len(overrides)} (dynamic input + 4-slot ring reg/cls zero-mutation) "
        f"payload_crc32=0x{payload_crc:08x}"
    )
    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--model", required=True, type=Path, help="Input CDG1 whole-graph .cdg file")
    ap.add_argument("--output", required=True, type=Path, help="Output relocated MDP2 .bin package")
    ap.add_argument("--summary", type=Path, default=None, help="Optional JSON summary output")
    ap.add_argument("--model-base", type=lambda s: int(s, 0), default=DEFAULT_MODEL_BASE)
    ap.add_argument("--arena-base", type=lambda s: int(s, 0), default=DEFAULT_ARENA_BASE)
    ap.add_argument("--npu-work-base", type=lambda s: int(s, 0), default=DEFAULT_NPU_WORK_BASE)
    ap.add_argument("--nchw-base", type=lambda s: int(s, 0), default=DEFAULT_NCHW_BASE)
    ap.add_argument("--out-base", type=lambda s: int(s, 0), default=DEFAULT_OUT_BASE)
    ap.add_argument("--keep-postproc", action="store_true", help="Keep trailing yolov8_pp step (CD_HOST_PP_YOLOV8)")
    ap.add_argument("--keep-trace", action="store_true", help="Keep CDP_TRACE hash records (slow on PL DDR4)")
    args = ap.parse_args()
    pack_cdg_to_mdp2(
        cdg_path=args.model,
        out_path=args.output,
        summary_path=args.summary,
        model_base=args.model_base,
        arena_base=args.arena_base,
        npu_work_base=args.npu_work_base,
        nchw_base=args.nchw_base,
        out_base=args.out_base,
        keep_postproc=args.keep_postproc,
        keep_trace=args.keep_trace,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
