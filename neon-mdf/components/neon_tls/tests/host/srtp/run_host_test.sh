#!/usr/bin/env bash
# Host cross-check of neon_tls_srtp (SRTP/SRTCP AEAD_AES_128_GCM, mbedTLS software GCM) against libsrtp
# (cisco/libsrtp, built with OpenSSL for AES-GCM). Needs gcc, cmake, git, the OpenSSL headers and network access to
# clone libsrtp (or a clone in <work_dir>/libsrtp).
#   run_host_test.sh [work_dir]          (default: a new temporary directory)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
TLS="$(cd "$HERE/../../.." && pwd)"
M="$TLS/third_party/mbedtls"
WORK="${1:-$(mktemp -d)}"
mkdir -p "$WORK/obj"
if [ ! -d "$WORK/libsrtp" ]; then
  git clone -q --depth 1 https://github.com/cisco/libsrtp.git "$WORK/libsrtp"
fi
cmake -S "$WORK/libsrtp" -B "$WORK/libsrtp/build" -DCRYPTO_LIBRARY=openssl -DLIBSRTP_TEST_APPS=OFF \
  -DBUILD_SHARED_LIBS=OFF -DCMAKE_BUILD_TYPE=Release > "$WORK/libsrtp_cmake.log"
cmake --build "$WORK/libsrtp/build" -j8 > "$WORK/libsrtp_build.log"
for f in aes aesni aesce gcm cipher cipher_wrap platform_util platform constant_time block_cipher ccm chacha20 \
         chachapoly poly1305 des camellia aria cmac nist_kw md sha256 sha512 sha1 md5 ripemd160 sha3 psa_util \
         asn1write asn1parse bignum bignum_core ecp ecp_curves ecdsa hmac_drbg oid; do
  if [ -f "$M/library/$f.c" ]; then
    gcc -O1 -c -I"$M/include" -I"$M/library" "$M/library/$f.c" -o "$WORK/obj/$f.o"
  fi
done
printf '#include <stddef.h>\n#include <stdint.h>\nint psa_generate_random(uint8_t *o, size_t n){(void)o;(void)n;return -1;}\n' \
  > "$WORK/stub.c"
gcc -c "$WORK/stub.c" -o "$WORK/obj/stub.o"
gcc -O1 -Wall -Wextra -c -I"$M/include" -I"$TLS" "$TLS/src/neon_tls_srtp.c" -o "$WORK/obj/neon_tls_srtp.o"
gcc -O1 -c -I"$M/include" -I"$TLS" -I"$WORK/libsrtp/include" -I"$WORK/libsrtp/build" "$HERE/srtp_vs_libsrtp.c" \
  -o "$WORK/obj/test.o"
gcc "$WORK"/obj/*.o "$WORK/libsrtp/build/libsrtp3.a" -lcrypto -o "$WORK/srtp_vs_libsrtp"
"$WORK/srtp_vs_libsrtp"
