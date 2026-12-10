#!/usr/bin/env bash
# Receiver: H.264 RTP (examples/NET_CAM_H264, port 5004) into ffplay. The picture is shown at 960 pixels wide so
# that the display (a remote one above all) keeps up with the stream; extra arguments go to rtp_h264_rx.py.
cd "$(dirname "$0")" && python3 rtp_h264_rx.py --port "${PORT:-5004}" "$@" --out - | \
    ffplay -fflags nobuffer -flags low_delay -probesize 200000 -analyzeduration 0 -f h264 -vf scale=960:-2 -i -
