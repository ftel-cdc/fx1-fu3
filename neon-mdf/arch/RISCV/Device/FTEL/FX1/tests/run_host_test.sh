#!/usr/bin/env bash
# Host test of the BSP's copy routines (no board): run_host_test.sh [build dir]
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:-$here/build}"
mkdir -p "$out"
# The copy functions only: the file up to memcmp, which is followed by parts for the CPU.
sed '/^int memcmp(/,$d' "$here/../Source/fx1_libc.c" > "$out/fx1_libc_copy.c"
"${CC:-cc}" -std=gnu11 -Os -Wall -Wextra -fno-builtin -Dmemcpy=fx1_memcpy -Dmemmove=fx1_memmove -Dmemset=fx1_memset \
    -c "$out/fx1_libc_copy.c" -o "$out/fx1_libc_copy.o"
"${CC:-cc}" -std=gnu11 -O1 -Wall -Wextra "$here/test_fx1_libc_copy.c" "$out/fx1_libc_copy.o" -o "$out/test_fx1_libc_copy"
"$out/test_fx1_libc_copy"
