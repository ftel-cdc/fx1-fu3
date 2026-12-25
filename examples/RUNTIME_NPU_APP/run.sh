#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NEON_MODEL_NSM="${NEON_MODEL_NSM:-${HERE}/models/yolov8n_full_integer_quant.nsm}"
ISP_PROFILE="${ISP_PROFILE:-${HERE}/../FX1_ISP_FPGA_UART/config/profile.csrw}"
CAMERA_RAW="${CAMERA_RAW:-}"

for arg in "$@"; do
  case "${arg}" in
    MODEL_NSM=*) NEON_MODEL_NSM="${arg#MODEL_NSM=}" ;;
    ISP_PROFILE=*) ISP_PROFILE="${arg#ISP_PROFILE=}" ;;
    CAMERA_RAW=*) CAMERA_RAW="${arg#CAMERA_RAW=}" ;;
    ISP_RAW=*)
      printf '%s\n' 'ISP_RAW (DDR file preload) was removed; ISP now consumes live MIPI CSI-2 frames (optionally pass CAMERA_RAW=...).' >&2
      exit 2
      ;;
    RUNTIME_INPUT_RGB=*)
      printf '%s\n' 'RUNTIME_INPUT_RGB is no longer supported; the MIPI->ISP CH2 producer writes 4 RGB888 slots at 0x81000000..0x814AFFFF.' >&2
      exit 2
      ;;
    *)
      printf 'Unknown argument: %s\n' "${arg}" >&2
      exit 2
      ;;
  esac
done

cd "${HERE}"
cmake --preset FX1_V3 \
  -DNEON_MODEL_NSM="${NEON_MODEL_NSM}" \
  -DISP_PROFILE="${ISP_PROFILE}" \
  -DCAMERA_RAW="${CAMERA_RAW}"
cmake --build --preset FX1_V3 --target run
