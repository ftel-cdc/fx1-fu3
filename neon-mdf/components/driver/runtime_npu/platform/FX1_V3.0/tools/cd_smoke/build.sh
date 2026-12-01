#!/bin/bash
# build.sh <program dir (mmio.txt, dram_init.bin, dram_golden.bin)> -> <program dir>/replay.elf
set -eu
HERE=$(cd "$(dirname "$0")" && pwd); P=$(cd "$1" && pwd)
CC=${CC:-/opt/riscv-tools/xpack-riscv-none-elf-gcc-14.2.0-3/bin/riscv-none-elf-gcc}
python3 "$HERE/mk_fw_prog.py" "$P/mmio.txt" "$P/prog.h"
cd "$P"
$CC -march=rv32imac_zicsr -mabi=ilp32 -O2 -ffreestanding -nostdlib -I"$P" -T "$HERE/link.ld" \
    "$HERE/start.S" "$HERE/replay.c" -Wa,-I"$P" "$HERE/images.S" -o "$P/replay.elf"
echo "built $P/replay.elf"
