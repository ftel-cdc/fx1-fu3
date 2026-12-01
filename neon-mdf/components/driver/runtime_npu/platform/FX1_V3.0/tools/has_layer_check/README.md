# has_layer_check — HAS_CONV2D layers on HasNpuTop without the VP

`tb_has_layer` runs layers of a compiled model on the same `has::HasNpuTop` the VP instantiates
(core_rtl/npu_top.h, Recommended profile, 1.25 ns clock, 256 MiB DRAM image, staging at 0x10000000,
window at 0x0B000000, register sequence of npu_has_gemm_conv()). Real weights, bias, scales, shifts,
LUT and zero points come from the fragment .nsm; the input is random int8 (seed 1).

Fidelity (YOLOv8m, 2026-10-09): cycles = VP "[Graph] Fragment N done ... npu_cycles" - 94..98 on every layer.

    bash build.sh
    cd ../../../../toolkit/python
    python3 -m fx1_tools.verification.has_layer_check --split-dir <outdir>/split --ops 38,101
    python3 -m fx1_tools.verification.has_layer_check --split-dir <outdir>/split --ops 29,38 --sequence
    python3 -m fx1_tools.verification.has_layer_check --split-dir <outdir>/split --ops 38 --dump-dir /tmp/new

Use it before a full VP run: a layer that fails here fails on the VP; a layer that passes here
and fails only in a full VP run points at the VP environment, not at the layer.
