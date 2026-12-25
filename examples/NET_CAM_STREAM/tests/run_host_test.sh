#!/usr/bin/env bash
# Host tests of the ISP CH2 slot hand-off and of CH0 at 1280x720 (no board): run_host_test.sh [build dir]
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
mdf="$(cd "$here/../../../neon-mdf" && pwd)"
out="${1:-$here/build}"
isp="$mdf/components/driver/isp/platform/fx1"
mkdir -p "$out"
# The hand-off as it stands in cam_isp.c: from its #if to the matching #endif.
awk '/^#if defined\(CONFIG_CAM_STREAM_RGB\)$/ && !done {getline next_line; if (next_line ~ /_Static_assert\(CAM_RGB_SLOTS/) {copy = 1} }
     copy && /^#endif$/ {copy = 0; done = 1}
     copy {if (first++ == 0) print next_line; else print}' "$here/../Src/cam_isp.c" > "$out/rgb_block.h"
grep -q cam_rgb_give "$out/rgb_block.h"
"${CC:-cc}" -std=gnu11 -O1 -g -fsanitize=undefined -fsanitize-undefined-trap-on-error -Wall -Wno-unused \
    -ffunction-sections -Wl,--gc-sections -I"$out" -I"$mdf/components/driver" \
    -I"$mdf/arch/RISCV/Device/FTEL/FX1/Include" "$here/test_rgb_slots.c" "$isp/fx1_isp_backend.c" -o "$out/test_rgb_slots"
"$out/test_rgb_slots"

# CH0 at 1280x720 through the 3A mapping and the real backend (as examples/FX1_ISP_FPGA_UART native_live_tests).
app="$here/../../FX1_ISP_FPGA_UART"
v="$mdf/components/neon_camera_runtime/algorithms/isp_3a"
(cd "$app" && "${PYTHON:-python3}" -E -B tools/generate_iq.py config/profile.csrw "$out/iq_tables.h" > /dev/null)
(cd "$app" && "${CC:-cc}" -DIMX274_TIMING_MODE=0 -std=gnu11 -O1 -g -Wall -Wno-unused -Isrc -Itests -I"$v/include" -I"$mdf/components/driver" \
    -I"$mdf/arch/RISCV/Device/FTEL/FX1/Include" -I"$out" -I"$mdf/tests/camera_hal" "$here/test_720p_profile.c" src/native.c \
    src/imx274_control.c src/native_bins.S src/profile.c "$v/core/isp_bin.c" "$v/algorithms/3a/aec.c" "$v/algorithms/3a/awb.c" \
    "$v/algorithms/3a/stats.c" "$v/algorithms/iq.c" "$v/algorithms/iq_interpolation.c" "$isp/fx1_isp_backend.c" "$isp/fx1_isp_irq.c" \
    "$isp/fx1_isp_profile_txn.c" "$isp/fx1_isp_stats.c" "$isp/fx1_isp_iq_loader.c" "$isp/fx1_isp_iq_tables.c" \
    "$mdf/components/driver/isp/platform/common/neon_isp_claim.c" -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -o "$out/test_720p_profile")
"$out/test_720p_profile"
