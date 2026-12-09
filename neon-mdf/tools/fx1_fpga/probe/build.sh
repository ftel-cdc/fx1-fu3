#!/usr/bin/env bash
# Build the FX1 FPGA probe: build.sh [output-dir]  ->  fx1_probe.elf / .bin
# -fno-zero-initialized-in-bss: every static lives in .data, sent with the image (no start-up clear).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:-$here/build}"
prefix="${RISCV_PREFIX:-riscv-none-elf-}"
mkdir -p "$out"
"${prefix}gcc" -march=rv32imc_zicsr_zifencei -mabi=ilp32 -mcmodel=medany -mno-relax -O2 \
    -ffreestanding -fno-builtin -nostdlib -nostartfiles -msmall-data-limit=0 -fno-zero-initialized-in-bss -Wall -Wextra -Werror \
    -T "$here/fx1_probe.ld" "$here/fx1_probe_start.S" "$here/fx1_probe.c" -o "$out/fx1_probe.elf"
"${prefix}objcopy" -O binary "$out/fx1_probe.elf" "$out/fx1_probe.bin"
"${prefix}size" "$out/fx1_probe.elf"
