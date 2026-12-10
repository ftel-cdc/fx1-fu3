#!/usr/bin/env bash
# Receiver: raw I420 1920x1080 RTP (examples/NET_CAM_STREAM, port 5006) into ffplay, shown at 960 pixels wide;
# extra arguments go to rtp_raw_rx.py (--partial: also frames with lost packets).
cd "$(dirname "$0")" && python3 rtp_raw_rx.py --port "${PORT:-5006}" --format i420 --width 1920 --height 1080 "$@" \
    --raw-out - | ffplay -f rawvideo -pixel_format yuv420p -video_size 1920x1080 -vf scale=960:-2 -i -
