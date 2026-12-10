#!/usr/bin/env bash
# Host test of NET_CAM_H264's cam_pad.c (both pad variants, several slice sizes). Usage: run_host_test.sh [out dir]
set -u
here="$(cd "$(dirname "$0")" && pwd)"
ex="$(cd "$here/../.." && pwd)"
out="${1:-$here/build}"
mkdir -p "$out"
cc="${CC:-cc}"
fail=0
for variant in two one; do
  def=""; [ "$variant" = one ] && def="-DONE_PLANE"
  $cc -std=gnu11 -O2 -Wall -Wextra -Werror $def -I"$here/stub" -I"$ex/Inc" -I"$ex/../NET_CAM_STREAM/Inc" \
      "$ex/Src/cam_pad.c" "$here/test_cam_pad.c" -o "$out/test_cam_pad_$variant" || exit 1
  for slice in 8192 32 1920 4096 100000 0xFFFFFFE0; do
    "$out/test_cam_pad_$variant" "$slice" || fail=1
  done
done
exit $fail
