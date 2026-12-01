# Camera streaming scalar replay

Một camera owner/service, ABI 2. Bốn input RAW và bốn output NV12 có ownership riêng;
application submit batch trước chờ DONE, collect terminal input results và return output
leases. START/STOP một lần cho nhiều frame. Table consumers và statistics của baseline
scalar đang tắt; không tuyên bố 3A closed-loop hoặc full IQ.

```sh
cmake --preset FX1 -B /tmp/fx1-camera-runtime-cross \
  -DFX1_IMAGE_WIDTH=64 -DFX1_IMAGE_HEIGHT=48 -DFX1_IMAGE_FRAME_COUNT=8 \
  -DFX1_CAMERA_IRQ_PORT_PROBE=ON
cmake --build /tmp/fx1-camera-runtime-cross
```

Preload input hợp lệ tại `0x81000000 + slot*0x00800000`; output tại
`0x88000000 + slot*0x00800000`, UV offset `0x00400000`. Default 2688×1520,
RAW12 unpacked LE16; bốn RAW slots cần dữ liệu thật trước SUBMIT. Replay không biết
capture time nên giữ validity false.

`FX1_CAMERA_IRQ_PORT_PROBE=ON` còn build:

- `fx1_camera_irq_port_probe.elf`: stopped-device IRQ/PLIC lifecycle, không ảnh.
- `fx1_3a_package_probe.elf`: gọi archive RV32 thực, strict/replay binary init,
  synthetic statistics process một lần, wrong mode/truncated/corrupt binary rejection.
  Synthetic statistics không là ảnh hoặc sensor feedback.

Archive và hai `.bin` nằm ở runtime algorithms/tuning. Không sửa public ABI,
không compile source thuật toán hoặc parse JSON runtime. Package thực có sensor mode
2592×1944 RAW10 RGGB; replay geometry ở ví dụ không phải mode sensor này.

VP mới `fx1/vp/bin/VP_FX1_V3.0/fx1_soc`, revision `2137d7a…`, vẫn trả
`TUNE_CAPS=0x003FFFFF`; thiếu INPUT_PAD, camera trả UNSUPPORTED trước DMA.
Probe package và IRQ PASS; chưa có image/pixel/timing evidence. Xem
[tiến độ và dependencies](../../guide/FX1_CAMERA_RUNTIME_PROGRESS.md).
