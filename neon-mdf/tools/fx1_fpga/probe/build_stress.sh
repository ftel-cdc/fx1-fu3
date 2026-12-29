#!/usr/bin/env bash
# Build fx1_stress.c or another program of this folder as an image for the cached DDR4, <output-dir>/<name>.elf:
#   build_stress.sh [output-dir] [source.c] [-D...]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:-$here/build}"
prefix="${RISCV_PREFIX:-riscv-none-elf-}"
mkdir -p "$out"
shift || true
source=fx1_stress.c
case "${1:-}" in *.c) source="$1"; shift ;; esac
name="${source%.c}"
sed -e 's/ORIGIN = 0xC0000000, LENGTH = 200K/ORIGIN = 0xB0000000, LENGTH = 1M/' -e 's/_start == 0xC0000000/_start == 0xB0000000/' \
    "$here/fx1_probe.ld" > "$out/$name.ld"
"${prefix}gcc" -march=rv32imc_zicsr_zifencei -mabi=ilp32 -mcmodel=medany -mno-relax -O2 -ffreestanding -fno-builtin \
    -nostdlib -nostartfiles -msmall-data-limit=0 -fno-zero-initialized-in-bss -Wall -Wextra -Werror "$@" \
    -T "$out/$name.ld" "$here/fx1_probe_start.S" "$here/$source" -o "$out/$name.elf"
"${prefix}size" "$out/$name.elf"
