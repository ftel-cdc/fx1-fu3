#!/usr/bin/env bash
# Host test of neon_rtp_stream.c (no board): build it with the host compiler, send RFC 4175 and RFC 6184
# packets over 127.0.0.1 and let reference depacketizers rebuild them:
#   raw-rgb   GStreamer rtpvrawdepay (sampling=RGB) and tools/rtp/rtp_raw_rx.py
#   raw-i420  tools/rtp/rtp_raw_rx.py --format i420 (1-byte pgroups, coded frame)
#   h264      GStreamer rtph264depay (byte-stream) and tools/rtp/rtp_h264_rx.py
#   pace      rate ceiling 40 Mbit/s within 10 %
# Every rebuilt stream must equal the file the sender wrote, byte for byte. GStreamer steps are skipped
# when gst-launch-1.0 or the element is missing. Exit status 0 when every step passed.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
mdf="$(cd "$here/../../../.." && pwd)"
out="${1:-$here/build}"
mkdir -p "$out"
cc="${CC:-cc}"
$cc -std=gnu11 -O2 -Wall -Wextra -Werror -DNEON_RTP_STREAM_NO_LWIP -I"$here/stub" -I"$mdf/components/driver" \
    -I"$mdf/components/neon_rtp" "$mdf/components/neon_rtp/src/neon_rtp_stream.c" "$here/test_neon_rtp_stream.c" \
    -o "$out/test_neon_rtp_stream" || exit 1
tools="$mdf/tools/rtp"
fail=0
have_gst() { command -v gst-launch-1.0 >/dev/null && gst-inspect-1.0 "$1" >/dev/null 2>&1; }
check() {  # name expected actual
    if cmp -s "$2" "$3"; then echo "PASS $1 ($(stat -c %s "$3") bytes)"; else echo "FAIL $1"; fail=1; fi
}

# raw-rgb: 5 frames 640x360
gst_pid=
if have_gst rtpvrawdepay; then
    timeout -s INT 12 gst-launch-1.0 -q -e udpsrc port=15004 buffer-size=33554432 \
        caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=RAW,sampling=RGB,depth=(string)8,width=(string)640,height=(string)360,payload=96" \
        ! rtpvrawdepay ! filesink location="$out/rgb_gst.bin" & gst_pid=$!
fi
python3 -I "$tools/rtp_raw_rx.py" --port 15005 --width 640 --height 360 --count 5 --timeout 12 \
    --raw-out "$out/rgb_py.bin" 2>"$out/rgb_py.log" & py_pid=$!
sleep 1
"$out/test_neon_rtp_stream" raw-rgb 15004 "$out/rgb_expected.bin" 2>"$out/rgb_gst_tx.log" || fail=1
"$out/test_neon_rtp_stream" raw-rgb 15005 "$out/rgb_expected.bin" 2>"$out/rgb_py_tx.log" || fail=1
wait $py_pid; [ -n "$gst_pid" ] && { sleep 1; kill -INT $gst_pid 2>/dev/null; wait $gst_pid; }
[ -n "$gst_pid" ] && check "raw-rgb GStreamer rtpvrawdepay" "$out/rgb_expected.bin" "$out/rgb_gst.bin"
check "raw-rgb rtp_raw_rx.py" "$out/rgb_expected.bin" "$out/rgb_py.bin"

# raw-i420: 3 coded frames 1920x1088
python3 -I "$tools/rtp_raw_rx.py" --port 15006 --format i420 --width 1920 --height 1088 --visible-height 1080 \
    --raw-coded --count 3 --timeout 15 --raw-out "$out/i420_py.bin" 2>"$out/i420_py.log" & py_pid=$!
sleep 1
"$out/test_neon_rtp_stream" raw-i420 15006 "$out/i420_expected.bin" 2>"$out/i420_tx.log" || fail=1
wait $py_pid
check "raw-i420 rtp_raw_rx.py" "$out/i420_expected.bin" "$out/i420_py.bin"

# h264: 6 access units
gst_pid=
if have_gst rtph264depay; then
    timeout -s INT 12 gst-launch-1.0 -q -e udpsrc port=15008 buffer-size=33554432 \
        caps="application/x-rtp,media=video,clock-rate=90000,encoding-name=H264,payload=96" \
        ! rtph264depay ! video/x-h264,stream-format=byte-stream,alignment=nal ! filesink location="$out/h264_gst.bin" & gst_pid=$!
fi
python3 -I "$tools/rtp_h264_rx.py" --port 15009 --count 6 --timeout 12 --out "$out/h264_py.bin" \
    2>"$out/h264_py.log" & py_pid=$!
sleep 1
"$out/test_neon_rtp_stream" h264 15008 "$out/h264_expected.bin" 2>"$out/h264_gst_tx.log" || fail=1
"$out/test_neon_rtp_stream" h264 15009 "$out/h264_expected.bin" 2>"$out/h264_py_tx.log" || fail=1
wait $py_pid; [ -n "$gst_pid" ] && { sleep 1; kill -INT $gst_pid 2>/dev/null; wait $gst_pid; }
[ -n "$gst_pid" ] && check "h264 GStreamer rtph264depay" "$out/h264_expected.bin" "$out/h264_gst.bin"
check "h264 rtp_h264_rx.py" "$out/h264_expected.bin" "$out/h264_py.bin"

# pace
if "$out/test_neon_rtp_stream" pace 15010 2>"$out/pace.log"; then echo "PASS pace ($(grep -o '= .*' "$out/pace.log"))"
else echo "FAIL pace"; cat "$out/pace.log"; fail=1; fi
tail -n 1 "$out"/*_tx.log
exit $fail
