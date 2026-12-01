#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Build the VP_FX1_V2.0 firmware with the hwsim self-test enabled and run it on
# the virtual platform. Prints the UART log and returns non-zero on FAIL.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
dev="$(cd "${here}/.." && pwd)"
vp_dir="$(cd "${dev}/../../third_party/fx1/vp/bin/VP_FX1_V2.0" && pwd)"
log="${dev}/build/hwsim_selftest.log"

echo "[1/3] regenerating coefficient banks and golden vectors"
python3 "${here}/tools/fit_softmax_poly.py" \
    --coeff "${here}/fx1_softmax_coeffs.h" \
    --golden "${here}/fx1_softmax_golden.h"

echo "[2/3] building firmware (HWSIM_SELFTEST=1)"
make -C "${dev}" -B -j4 HWSIM_SELFTEST=1

echo "[3/3] running on vp_fx1_full_soc"
mkdir -p "$(dirname "${log}")"
export LD_LIBRARY_PATH="${vp_dir}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
timeout 300 "${vp_dir}/vp_fx1_full_soc" \
    -c "${vp_dir}/default.yaml" \
    --fw "${dev}/build/freertos_fx1.elf" \
    --sim-ms 4000 --quantum 10000 >"${log}" 2>&1 || true

grep -a '^\[HWSIM\]' "${log}" || true

if grep -aFq '[HWSIM] RESULT: PASS' "${log}"; then
    echo "hwsim self-test PASS; full log: ${log}"
    exit 0
fi
echo "hwsim self-test FAIL; full log: ${log}" >&2
tail -n 40 "${log}" >&2
exit 1
