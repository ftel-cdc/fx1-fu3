#!/usr/bin/env bash
# Host test of the stage-2 loader protocol (no board): run_test.sh [build dir]. Needs pyserial ($PYTHON).
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
mdf="$(cd "$here/../../.." && pwd)"
out="${1:-$here/build}"
device="$mdf/arch/RISCV/Device/FTEL/FX1"
mkdir -p "$out"
# The loader as it is, apart from three primitives of the CPU.
{
    echo '#include <stdint.h>'
    echo 'uint32_t host_reg_read(uint32_t); void host_reg_write(uint32_t, uint32_t); uint32_t host_cycles(void);'
    sed -e 's/return \*(volatile uint32_t\*)(uintptr_t)address;/return host_reg_read(address);/' \
        -e 's/^    \*(volatile uint32_t\*)(uintptr_t)address = value;/    host_reg_write(address, value);/' \
        -e 's/__asm__ volatile("csrr %0, mcycle" : "=r"(value));/value = host_cycles();/' \
        -e 's/__asm__ volatile("fence[^;]*;/;/' -e 's/__attribute__((noreturn))//' "$device/Source/fpga/fx1_fpga_loader.c"
} > "$out/loader_copy.h"
"${CC:-cc}" -std=gnu11 -O1 -w -DFX1 -DFX1_PLATFORM_FPGA -DFX1_FPGA_PROFILE_CAMERA -I"$device/Include" -I"$out" \
    "$here/loader_host.c" -o "$out/loader_host"
"${PYTHON:-python3}" -B "$here/test_loader.py" "$out"
