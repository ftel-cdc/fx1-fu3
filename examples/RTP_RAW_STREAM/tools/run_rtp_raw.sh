#!/bin/bash
# RTP_RAW_STREAM on the board (hw-station-1): optionally program the PDI, then
# load build/rtp_raw_stream.bin into the resident camera firmware over UART0
# (XMODEM) and run it. The app streams ISP CH2 RGB888 640x360 as RFC 4175 RTP
# to the address built in (default 172.27.54.10:5005) until Ctrl-C / DURATION.
#
#   tools/run_rtp_raw.sh                         load + run until Ctrl-C (PDI already on the board)
#   DURATION=60 tools/run_rtp_raw.sh             stop after 60 s
#   PDI=<pdi> DURATION=60 tools/run_rtp_raw.sh   program the PDI first
#
# Env: PDI (program it; Vivado 2025.1 on PATH, hw_server at HW_SERVER),
#      PDI_LOG (PDI already on the board: only recorded in the log),
#      APP (48k|200k, default 48k), BIN (overrides APP), DURATION (0 = Ctrl-C),
#      PORT (CP2102N by-id path, else /dev/ttyUSB0), HW_SERVER (TCP:127.0.0.1:3121).
# Programming a PDI replaces whatever is loaded on the (shared) board.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
WORKSPACE="$(cd "$ROOT/../../.." && pwd)"
PY=/usr/bin/python3
APP="${APP:-48k}"
CP2102N=$(ls /dev/serial/by-id/usb-Silicon_Labs_CP2102N*-if00-port0 2>/dev/null | head -1)
PORT="${PORT:-${CP2102N:-/dev/ttyUSB0}}"      # UART0; its ttyUSB number changes on USB re-enumeration
HW_SERVER="${HW_SERVER:-TCP:127.0.0.1:3121}"
DURATION="${DURATION:-0}"
case "$APP" in
    48k) BIN="${BIN:-$ROOT/build/rtp_raw_stream.bin}" ;;
    200k) BIN="${BIN:-$ROOT/build/200k/rtp_raw_stream.bin}" ;;
    *) echo "APP=$APP: use 48k or 200k"; exit 1 ;;
esac
[ -f "$BIN" ] || { echo "no $BIN: run make APP=$APP in $ROOT first"; exit 1; }
mkdir -p "$WORKSPACE/logs"

if [ -n "${PDI:-}" ]; then
    PDI="$(cd "$(dirname "$PDI")" && pwd)/$(basename "$PDI")"
    command -v vivado > /dev/null || { echo "vivado not on PATH: source the Vivado 2025.1 settings first"; exit 1; }
    log="$WORKSPACE/logs/$(date +%Y%m%d_%H%M%S)_rtp_raw_program.log"
    echo "=== program $PDI (md5 $(md5sum "$PDI" | cut -c1-32)) via $HW_SERVER"
    echo "    NOTE: this replaces the image loaded on the shared board; log $log"
    (cd "$WORKSPACE/logs" && vivado -mode batch -nojournal -log "$log" \
        -source "$HERE/vivado_program_pdi.tcl" -tclargs "$PDI" "$HW_SERVER" > /dev/null)
    grep -q '^PROGRAMMED' "$log" || { echo "ERROR: programming failed, see $log"; exit 1; }
    grep '^PROGRAMMED' "$log"
fi

args=(--port "$PORT" --bin "$BIN" --duration "$DURATION")
PDI_REC="${PDI:-${PDI_LOG:-}}"
[ -n "$PDI_REC" ] && args+=(--pdi "$PDI_REC")
exec "$PY" "$HERE/fx1_app_load.py" "${args[@]}"
