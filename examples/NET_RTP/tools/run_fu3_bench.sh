#!/bin/bash
# NET_RTP on the FU3-platform images (default `make` build in ISRAM), e.g. the FX1_0312
# reference platform with SISLAB H.264 2.5.4 at 190 MHz (camera_bringup profile
# xilinx-isp-h264-eth-190mhz, m_fpt_fx1_board_top.pdi). The firmware boots from ISRAM,
# so nothing is loaded: optionally program the PDI (boot banner logged), then over UART0:
#   pattern720 / pattern1080  moving pattern, back to back (--no-pace): encoder fps,
#                             NAL boundaries (repaired = SISLAB packer bug, bad), PSNR Y/U/V
#   camera720 / camera1080    IMX274 through the camera writer ring, back to back
#   eth                       camera RTP/UDP to DEST_IP:5004 (plain UDP) for ETH_DURATION s:
#                             fps, kbit/s, rep/bad boundaries, TX errors (board side only;
#                             reception is checked on the PC cabled to the board)
# Logs: <workspace>/logs/<ts>_fu3_bench.log (+ one log per case).
#
#   PDI=<pdi> ENC_HZ=190e6 tools/run_fu3_bench.sh        program, then all cases
#   PDI_LOG=<pdi> CASES=pattern1080 tools/run_fu3_bench.sh  PDI already on the board
#
# Env: PDI, PDI_LOG, CASES (pattern720,pattern1080,camera720,camera1080,eth), FRAMES (60),
#      MODES (ionly,ip), CAM_MODES (ip), BAUD (1562500), ENC_HZ (100e6: clock of the encoder
#      PERF counter; 190e6 for the 190 MHz H.264), ETH_CAM (720p), ETH_FPS (30),
#      ETH_DURATION (30), DEST_IP (172.27.54.10), PORT (CP2102N by-id path),
#      HW_SERVER (TCP:127.0.0.1:3121), VIVADO (/opt/xilinx/2025.1/Vivado/bin/vivado).
# The board is shared: the script stops if another process holds UART0, and
# programming a PDI replaces whatever is loaded on it.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
WORKSPACE="$(cd "$ROOT/../../.." && pwd)"
PY=/usr/bin/python3
CP2102N=$(ls /dev/serial/by-id/usb-Silicon_Labs_CP2102N*-if00-port0 2>/dev/null | head -1)
PORT="${PORT:-${CP2102N:-/dev/ttyUSB0}}"
HW_SERVER="${HW_SERVER:-TCP:127.0.0.1:3121}"
VIVADO="${VIVADO:-/opt/xilinx/2025.1/Vivado/bin/vivado}"
CASES="${CASES:-pattern720,pattern1080,camera720,camera1080,eth}"
FRAMES="${FRAMES:-60}"
MODES="${MODES:-ionly,ip}"
CAM_MODES="${CAM_MODES:-ip}"
BAUD="${BAUD:-1562500}"
ENC_HZ="${ENC_HZ:-100e6}"
ETH_CAM="${ETH_CAM:-720p}"
ETH_FPS="${ETH_FPS:-30}"
ETH_DURATION="${ETH_DURATION:-30}"
DEST_IP="${DEST_IP:-172.27.54.10}"
mkdir -p "$WORKSPACE/logs"
TS=$(date +%Y%m%d_%H%M%S)
MASTER="$WORKSPACE/logs/${TS}_fu3_bench.log"
exec > >(tee -a "$MASTER") 2>&1
echo "# fu3 bench $(date '+%F %T') on $(hostname -s); cases $CASES; ENC_HZ $ENC_HZ; log $MASTER"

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
    plog="$WORKSPACE/logs/${TS}_fu3_program.log"
    blog="$WORKSPACE/logs/${TS}_fu3_boot_uart.log"
    echo "=== program $PDI (md5 $(md5sum "$PDI" | cut -c1-32)) via $HW_SERVER; log $plog"
    # The ISRAM firmware prints its banner right after programming: listen from before.
    stty -F "$dev" 115200 raw -echo -ixon -ixoff -crtscts cs8 -cstopb -parenb
    timeout 600 cat "$dev" > "$blog" &
    listener=$!
    (cd "$WORKSPACE/logs" && "$VIVADO" -mode batch -nojournal -log "$plog" \
        -source "$HERE/vivado_program_pdi.tcl" -tclargs "$PDI" "$HW_SERVER" > /dev/null)
    sleep 8
    kill "$listener" 2>/dev/null; wait "$listener" 2>/dev/null
    grep -q '^PROGRAMMED' "$plog" || { echo "ERROR: programming failed, see $plog"; exit 1; }
    grep '^PROGRAMMED' "$plog"
    echo "=== boot UART ($blog):"
    tr -d '\r' < "$blog" | strings -n 3 | head -20
fi
PDI_REC="${PDI:-${PDI_LOG:-}}"
build_args=()
[ -n "$PDI_REC" ] && build_args=(--build "$(dirname "$PDI_REC")")

uart_test() {
    "$PY" "$HERE/fx1_uart_test.py" --port "$PORT" --baud "$BAUD" --enc-hz "$ENC_HZ" "${build_args[@]}" "$@" \
        || echo "(case returned $?)"
}
rc=0
IFS=, read -ra case_list <<< "$CASES"
for c in "${case_list[@]}"; do
    echo "=== case $c $(date +%T)"
    case "$c" in
        pattern720)
            uart_test --source pattern --res 1280x720 --frames "$FRAMES" --fps 30 --no-pace --allow-late \
                --modes "$MODES" --deliver store ;;
        pattern1080)
            uart_test --source pattern --res 1920x1080 --frames "$FRAMES" --fps 30 --no-pace --allow-late \
                --modes "$MODES" --deliver store ;;
        camera720)
            uart_test --source camera --cam-mode 720p --cam-raw off --res 1280x720 --frames "$FRAMES" --fps 60 \
                --no-pace --allow-late --modes "$CAM_MODES" --deliver store ;;
        camera1080)
            uart_test --source camera --cam-mode 1080p --cam-raw off --res 1920x1080 --frames "$FRAMES" --fps 60 \
                --no-pace --allow-late --modes "$CAM_MODES" --deliver store ;;
        eth)
            case "$ETH_CAM" in 1080p) eth_res=1920x1080 ;; *) eth_res=1280x720 ;; esac
            eth_args=(--no-boot --port "$PORT" --baud "$BAUD" --source camera --cam-mode "$ETH_CAM" --res "$eth_res"
                      --fps "$ETH_FPS" --mode ip --dest-ip "$DEST_IP" --dest-lock --src-port 5000
                      --duration "$ETH_DURATION")
            [ -n "$PDI_REC" ] && eth_args+=(--build "$(dirname "$PDI_REC")")
            "$PY" "$HERE/fx1_eth_stream_ctl.py" "${eth_args[@]}" || { echo "(eth returned $?)"; rc=1; } ;;
        *) echo "unknown case $c"; rc=1 ;;
    esac
done
echo "=== done $(date +%T); log $MASTER"
exit $rc
