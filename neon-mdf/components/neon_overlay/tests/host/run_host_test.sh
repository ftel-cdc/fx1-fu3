#!/usr/bin/env bash
# Host test of neon_overlay.c (no board): run_host_test.sh [build dir]
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:-$here/build}"
mkdir -p "$out"
"${CC:-cc}" -std=gnu11 -O1 -g -fsanitize=undefined -fsanitize-undefined-trap-on-error -Wall -Wextra -Werror -I"$here/../.." \
    "$here/../../src/neon_overlay.c" "$here/test_neon_overlay.c" -o "$out/test_neon_overlay"
"$out/test_neon_overlay" "$out/overlay.ppm"
