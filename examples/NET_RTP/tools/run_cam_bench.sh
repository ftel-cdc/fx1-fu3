#!/bin/bash
# NET_RTP on the camera_bringup H.264 images (make PLATFORM=cam), e.g.
# live-xilinx-isp-h264-eth-190mhz: optionally program the PDI, load the app into
# the resident camera firmware, then measure over UART0:
#   pattern       1920x1080 (coded 1088, crop 4) back to back (--no-pace): encoder
#                 fps, NAL boundaries (repaired = SISLAB packer bug, bad), PSNR Y/U/V
#                 against the frames generated on the board;
#   camera        IMX274 1080p30 through the I420 writer, back to back: camera fps,
#                 NAL boundaries, PSNR Y/U/V of the last encoded frame;
#   camera_nofix  the same without the chroma relayout (does the encoder read the
#                 writer's 1080-row layout by itself?);
#   eth           RTP/UDP stream of the camera to DEST_IP:5004 (plain UDP) for
#                 ETH_DURATION seconds: fps, kbit/s, NAL repaired/bad, TX errors;
# then EXIT back to the resident firmware. Logs: <workspace>/logs.
#
#   tools/run_cam_bench.sh                               PDI already on the board
#   PDI=<pdi> tools/run_cam_bench.sh                     program the PDI first
#   CASES=pattern FRAMES=120 tools/run_cam_bench.sh
#
# Env: PDI (program it), PDI_LOG (PDI already on the board, for the logs), CASES
#      (pattern,camera,camera_nofix,eth), FRAMES (60), MODES (ionly,ip), CAM_MODES (ip),
#      BAUD (1562500), ETH_FPS (30), ETH_DURATION (30), DEST_IP (172.27.54.10),
#      PORT (CP2102N by-id path), HW_SERVER (TCP:127.0.0.1:3121),
#      VIVADO (/opt/xilinx/2025.1/Vivado/bin/vivado).
# The board is shared: the script stops if another process holds UART0, and
# programming a PDI replaces whatever is loaded on it.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
WORKSPACE="$(cd "$ROOT/../../.." && pwd)"
PY=/usr/bin/python3
CP2102N=$(ls /dev/serial/by-id/usb-Silicon_Labs_CP2102N*-if00-port0 2>/dev/null | head -1)
PORT="${PORT:-${CP2102N:-/dev/ttyUSB0}}"
HW_SERVER="${HW_SERVER:-TCP:127.0.0.1:3121}"
VIVADO="${VIVADO:-/opt/xilinx/2025.1/Vivado/bin/vivado}"
CASES="${CASES:-pattern,camera,camera_nofix,eth}"
FRAMES="${FRAMES:-60}"
MODES="${MODES:-ionly,ip}"
CAM_MODES="${CAM_MODES:-ip}"
BAUD="${BAUD:-1562500}"
ETH_FPS="${ETH_FPS:-30}"
ETH_DURATION="${ETH_DURATION:-30}"
DEST_IP="${DEST_IP:-172.27.54.10}"
BIN="$ROOT/build/cam/net_rtp.bin"
[ -f "$BIN" ] || { echo "no $BIN: run make PLATFORM=cam in $ROOT first"; exit 1; }
mkdir -p "$WORKSPACE/logs"

dev="$(readlink -f "$PORT")"
# fuser only sees this user's processes; other users' terminals show up in ps.
holders=$( (fuser "$dev" 2>/dev/null || true; ps -eo pid=,args= | grep -E "$(basename "$dev")\b|CP2102N" \
           | grep -v -e grep -e "$$" | awk '{print $1}') | tr -s ' \n' ' ')
if [ -n "${holders// /}" ]; then
    echo "ERROR: $dev (UART0) is in use:"
    ps -o user,pid,lstart,args -p $(echo $holders) || true
    echo "The board is shared: ask its user to close it first."
    exit 1
fi

if [ -n "${PDI:-}" ]; then
    PDI="$(cd "$(dirname "$PDI")" && pwd)/$(basename "$PDI")"
    log="$WORKSPACE/logs/$(date +%Y%m%d_%H%M%S)_net_rtp_cam_program.log"
    echo "=== program $PDI (md5 $(md5sum "$PDI" | cut -c1-32)) via $HW_SERVER; log $log"
    (cd "$WORKSPACE/logs" && "$VIVADO" -mode batch -nojournal -log "$log" \
        -source "$HERE/vivado_program_pdi.tcl" -tclargs "$PDI" "$HW_SERVER" > /dev/null) || true
    grep -q '^PROGRAMMED' "$log" || { echo "ERROR: programming failed, see $log"; exit 1; }
    grep '^PROGRAMMED' "$log"
    # Boot log of the resident firmware (sensor, CSI, first snapshot) up to CAMERA READY.
    "$PY" "$HERE/fx1_app_load.py" --port "$PORT" --listen 60 --pdi "$PDI" --tag net_rtp_cam_boot
fi
PDI_REC="${PDI:-${PDI_LOG:-}}"
build_args=()
[ -n "$PDI_REC" ] && build_args=(--build "$(dirname "$PDI_REC")")

load_args=(--port "$PORT" --bin "$BIN" --detach --tag net_rtp_cam_load)
[ -n "$PDI_REC" ] && load_args+=(--pdi "$PDI_REC")
"$PY" "$HERE/fx1_app_load.py" "${load_args[@]}"

uart_test() { "$PY" "$HERE/fx1_uart_test.py" --port "$PORT" --baud "$BAUD" "${build_args[@]}" "$@" || true; }
rc=0
IFS=, read -ra case_list <<< "$CASES"
for c in "${case_list[@]}"; do
    echo "=== case $c"
    case "$c" in
        pattern)
            uart_test --source pattern --res 1920x1080 --frames "$FRAMES" --fps 30 --no-pace --allow-late \
                --modes "$MODES" --deliver store ;;
        camera)
            uart_test --source camera --cam-mode 1080p --cam-raw off --res 1920x1080 --frames "$FRAMES" --fps 30 \
                --no-pace --allow-late --modes "$CAM_MODES" --deliver store ;;
        camera_nofix)
            uart_test --source camera --cam-mode 1080p --cam-raw off --res 1920x1080 --frames 10 --fps 30 \
                --no-pace --allow-late --modes "$CAM_MODES" --deliver store --cam-nofix ;;
        eth)
            eth_args=(--no-boot --port "$PORT" --baud "$BAUD" --source camera --cam-mode 1080p --res 1920x1080
                      --fps "$ETH_FPS" --mode ip --dest-ip "$DEST_IP" --dest-lock --src-port 5000
                      --duration "$ETH_DURATION")
            [ -n "$PDI_REC" ] && eth_args+=(--build "$(dirname "$PDI_REC")")
            "$PY" "$HERE/fx1_eth_stream_ctl.py" "${eth_args[@]}" || rc=1 ;;
        *) echo "unknown case $c"; rc=1 ;;
    esac
done

# EXIT: back to the resident firmware prompt (115200 baud), ready for the next load.
"$PY" -c "
import os, sys
sys.path.insert(0, '$HERE')
import fx1_uart_test as u
port = u.Port('$PORT', u.BOOT_BAUD, open(os.devnull, 'wb'), open(os.devnull, 'w'), None)
app = u.App(port, print)
try:
    app.connect(u.BOOT_BAUD)
except Exception:
    app.connect($BAUD)
    app.restore_baud()
st, _ = port.command(u.CMD_EXIT, idle_timeout=5)
print('EXIT:', u.err_name(st) if st else 'OK (resident firmware prompt is back)')
port.close()
" || rc=1
exit $rc
