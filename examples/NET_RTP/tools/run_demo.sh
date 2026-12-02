#!/bin/bash
# NET_RTP demo: (optionally) program the PDI, BOOT build/net_rtp.img over UART0 and
# start plain UDP streaming (RTP H.264) to DEST_IP:5004. The tool exits and the board
# keeps streaming until any byte arrives on UART0 (stop: printf S > /dev/ttyUSB0).
#
#   tools/run_demo.sh                                   BOOT + stream (PDI already loaded)
#   PDI=<build>/m_fpt_fx1_board_top.pdi tools/run_demo.sh   program the PDI first
#
# Env: PDI (Vivado 2025.1 on PATH, hw_server at HW_SERVER), BUILD (build folder recorded
#      in the log; default the PDI's folder), BOOT_IMG (default build/net_rtp.img),
#      DEST_IP (172.27.54.10; 255.255.255.255 = broadcast), SOURCE (camera|pattern),
#      MODE (ip|ionly), FPS (10), PORT (/dev/ttyUSB0), HW_SERVER (TCP:127.0.0.1:3121).
# Programming a PDI replaces whatever is loaded on the (shared) board.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
WORKSPACE="$(cd "$ROOT/../../.." && pwd)"
PY=/usr/bin/python3
DEST_IP="${DEST_IP:-172.27.54.10}"
SOURCE="${SOURCE:-camera}"
MODE="${MODE:-ip}"
FPS="${FPS:-10}"
PORT="${PORT:-/dev/ttyUSB0}"
HW_SERVER="${HW_SERVER:-TCP:127.0.0.1:3121}"
BOOT_IMG="${BOOT_IMG:-$ROOT/build/net_rtp.img}"
[ -f "$BOOT_IMG" ] || { echo "no $BOOT_IMG: run make in $ROOT first"; exit 1; }
mkdir -p "$WORKSPACE/logs"

if [ -n "${PDI:-}" ]; then
    PDI="$(cd "$(dirname "$PDI")" && pwd)/$(basename "$PDI")"
    BUILD="${BUILD:-$(dirname "$PDI")}"
    log="$WORKSPACE/logs/$(date +%Y%m%d_%H%M%S)_net_rtp_program.log"
    echo "=== program $PDI (md5 $(md5sum "$PDI" | cut -c1-32)) via $HW_SERVER"
    echo "    NOTE: this replaces the image loaded on the shared board; log $log"
    (cd "$WORKSPACE/logs" && vivado -mode batch -nojournal -log "$log" \
        -source "$HERE/vivado_program_pdi.tcl" -tclargs "$PDI" "$HW_SERVER" > /dev/null)
    grep -q '^PROGRAMMED' "$log" || { echo "ERROR: programming failed, see $log"; exit 1; }
    grep '^PROGRAMMED' "$log"
    sleep 3
fi

args=(--port "$PORT" --boot "$BOOT_IMG" --source "$SOURCE" --mode "$MODE" --fps "$FPS"
      --res 1280x720 --cam-mode 720p --src-port 5000 --dest-ip "$DEST_IP" --dest-lock --detach)
[ -n "${BUILD:-}" ] && args+=(--build "$BUILD")
exec "$PY" "$HERE/fx1_eth_stream_ctl.py" "${args[@]}"
