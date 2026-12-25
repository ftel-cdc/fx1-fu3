#!/usr/bin/env bash
# Host test of the ISP CH2 slot hand-off (no board): run_host_test.sh [build dir]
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
