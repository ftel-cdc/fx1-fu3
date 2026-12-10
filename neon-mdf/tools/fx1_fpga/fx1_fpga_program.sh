#!/usr/bin/env bash
# Program a PDI into the FPGA board's VP1902 over JTAG (Vivado 2025.1, hw_server on localhost:3121).
#   fx1_fpga_program.sh <file.pdi>
# The board is shared: program it only when nobody else uses it. VIVADO and HW_SERVER override the defaults.
set -u
[ $# -eq 1 ] && [ -f "$1" ] || { echo "usage: $0 <file.pdi>" >&2; exit 2; }
pdi="$(readlink -f "$1")"
vivado="${VIVADO:-/opt/xilinx/2025.1/Vivado/bin/vivado}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cat > "$work/program.tcl" <<TCL
open_hw_manager
connect_hw_server -url ${HW_SERVER:-localhost:3121}
open_hw_target
set dev [lindex [get_hw_devices xcvp1902*] 0]
set_property PROGRAM.FILE {$pdi} \$dev
program_hw_devices \$dev
puts "PROGRAM DONE"
close_hw_target
disconnect_hw_server
TCL
out="$(cd "$work" && "$vivado" -mode batch -nojournal -nolog -source program.tcl 2>&1)"
printf '%s\n' "$out" | grep -E "DONE bit|ERROR|CRITICAL WARNING" || true
if printf '%s\n' "$out" | grep -q '^PROGRAM DONE'; then
  echo "[fx1_fpga] programmed $pdi"
else
  echo "[fx1_fpga] programming failed: $pdi" >&2
  exit 1
fi
