#!/bin/bash
# Builds tb_has_layer next to this script from the VP's own HasNpuTop sources and SystemC.
#   bash build.sh             (-O2)        OPT=-O0 bash build.sh   (same optimisation as the deployed VP)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
NS=$(cd "$HERE/../../../.." && pwd)                                   # neon_studio
CORE=$NS/third_party/CDC-VP/components/npu_tlm/models/v4.7_model/core_rtl
SC_INC=${SC_INC:-/opt/arm/fastmodels/FastModels_11.31_28/SystemC/include}   # the VP's SYSTEMC_INCLUDE_DIR
SC_LIB_DIR=${SC_LIB_DIR:-$NS/third_party/fx1/vp/bin/VP_FX1_V2.0}           # libsystemc.so.2.3 shipped with the VP
OPT=${OPT:--O2}
g++ -std=c++17 $OPT -g -I"$CORE" -I"$CORE/driver" -I"$CORE/instrumentation" -isystem "$SC_INC" \
    "$HERE/tb_has_layer.cpp" -L"$SC_LIB_DIR" -Wl,-rpath,"$SC_LIB_DIR" -l:libsystemc.so.2.3 -lm -pthread \
    -o "$HERE/tb_has_layer"
echo "built $HERE/tb_has_layer"
