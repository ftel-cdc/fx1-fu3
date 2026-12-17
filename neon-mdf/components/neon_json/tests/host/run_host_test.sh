#!/bin/sh
# Host check of the neon_json port: cJSON.c with port/neon_json_port.h force-included, C library heap.
set -e
# SANITIZE="-fsanitize=address,undefined" where the sanitizer runtimes are installed.
here=$(cd "$(dirname "$0")" && pwd)
comp=$here/../..
out=${TMPDIR:-/tmp}/neon_json_host_test
mkdir -p "$out"
cc -std=c11 -O1 -g -Wall -Wextra -DNEON_JSON_PORT_HOST -DCJSON_NESTING_LIMIT=16 ${SANITIZE} \
  -I"$comp/third_party/cJSON" -I"$comp/port" \
  -include "$comp/port/neon_json_port.h" -c "$comp/third_party/cJSON/cJSON.c" -o "$out/cJSON.o" -w
cc -std=c11 -O1 -g -Wall -Wextra -DNEON_JSON_PORT_HOST ${SANITIZE} \
  -c "$comp/port/neon_json_port.c" -o "$out/port.o"
cc -std=c11 -O1 -g -Wall -Wextra ${SANITIZE} -I"$comp/third_party/cJSON" \
  "$here/json_port_test.c" "$out/cJSON.o" "$out/port.o" -lm -o "$out/json_port_test"
"$out/json_port_test"
