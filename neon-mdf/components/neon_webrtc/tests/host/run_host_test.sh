#!/usr/bin/env bash
# Host interop test of neon_webrtc's libpeer + DTLS-SRTP + neon_tls_srtp against a running MediaMTX
# (WebRTC on 127.0.0.1:8889, e.g. ./mediamtx with default settings).
#   run_host_test.sh [work_dir] [whip_path]       (defaults: a new temporary directory, /hosttest/whip)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
WEBRTC="$(cd "$HERE/../.." && pwd)"
TLS="$(cd "$WEBRTC/../neon_tls" && pwd)"
M="$TLS/third_party/mbedtls"
WORK="${1:-$(mktemp -d)}"
WHIP_PATH="${2:-/hosttest/whip}"
mkdir -p "$WORK/obj"
rm -rf "$WORK/libpeer"
mkdir -p "$WORK/libpeer"
cp -r "$WEBRTC/third_party/libpeer/src" "$WORK/libpeer/src"
for p in "$WEBRTC"/patches/*.patch; do
  patch -p1 --forward --quiet -d "$WORK/libpeer" -i "$p"
done
LP="$WORK/libpeer/src"
CF=(-O1 -g -I"$HERE" -I"$M/include" -I"$M/library" -I"$TLS" -I"$LP" '-DMBEDTLS_CONFIG_FILE="host_mbedtls_config.h"')
for f in "$M"/library/*.c; do
  gcc "${CF[@]}" -w -c "$f" -o "$WORK/obj/mbed_$(basename "$f" .c).o"
done
gcc "${CF[@]}" -Wall -Wextra -c "$TLS/src/neon_tls_srtp.c" -o "$WORK/obj/neon_tls_srtp.o"
for f in address agent base64 dtls_srtp ice peer_connection ports rtcp rtp sctp sdp socket stun utils; do
  gcc "${CF[@]}" -DCONFIG_USE_USRSCTP=0 -DCONFIG_DTLS_USE_ECDSA=1 -DDISABLE_PEER_SIGNALING=1 -DLOG_LEVEL=2 \
    -DCONFIG_MAX_NALU_SIZE=4096 -w -c "$LP/$f.c" -o "$WORK/obj/lp_$f.o"
done
gcc "${CF[@]}" -DCONFIG_USE_USRSCTP=0 -c "$HERE/host_stubs.c" -o "$WORK/obj/stubs.o"
gcc "${CF[@]}" -DCONFIG_USE_USRSCTP=0 -Wall -c "$HERE/whip_host_test.c" -o "$WORK/obj/main.o"
gcc "$WORK"/obj/*.o -o "$WORK/whip_host_test"
"$WORK/whip_host_test" "$WHIP_PATH"
