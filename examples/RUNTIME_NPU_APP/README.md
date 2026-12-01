# Inference Runtime NPU trên VP_FX1_V3.0

`RUNTIME_NPU_APP` được cấu hình cho VP_FX1_V3.0. Ứng dụng được build bằng target FreeRTOS của SDK neon_mdf và adapter NPU VP_FX1_V3.0; `run_vp.py` khởi chạy binary `fx1_soc` được cung cấp tại `platform/virtual_platform/fx1/vp/bin/VP_FX1_V3.0/fx1_soc`. VP được lưu
tại `platform/virtual_platform/fx1/` theo cấu trúc phiên bản của repo nguồn VP_FX1

Phần triển khai runtime nằm trong `neon-mdf/components/neon_runtime`; adapter NPU nằm trong `neon-mdf/components/driver/runtime_npu/platform/FX1_V3.0`. Driver bare-metal tham chiếu của VP là `drivers/npu/fx1_npu.h`. Application phân tích  model được đóng gói trong `.nsm` bằng NEON graph
runtime và gửi các phép toán qua adapter FX1_VP_V3.0 của SDK.

Application liên kết NEON graph runtime và adapter FX1_VP_V3.0 của SDK, nhận file `.nsm` đã được biên dịch sẵn; host compiler không thuộc quá trình build SDK. Hiện tại NPU Runtime đang thực hiện bằng cách nhận một frame RGB888 đã được ISP tạo trước đó, sau đó được nhúng vào firmware ELF. Đã phát triển cơ chế bàn giao producer/consumer giữa ISP với NPU runtime nhưng hiện tại chưa áp dụng.

## Yêu cầu tài nguyên

Model yêu cầu duy nhất 1 input `[1,3,640,640]`, thứ tự kênh RGB. 
Runtiem thực hiện các bước:

1. Kiểm tra frame nguồn: `[1,640,640,3]`, layout NHWC, RGB uint8 và địa chỉ hợp lệ trong vùng `CDC_RAW_IN0`.
2. Chuẩn hóa layout input: `dst[(c*640 + y)*640 + x] = src[y*row_stride + 3*x + c]`.
3. ÁP dụng lượng tử hóa theo `.nsm`, trong trường hợp `/examples/RUNTIME_NPU_APP/models/yolov8n_full_integer_quant.nsm`:`q = pixel - 128`; model UINT8 scale `1.0`, zero point `0`.
4. Bind DLTensor layout `[1,3,640,640]` vào input graph. Frame HWC lưu nguyên vẹn cho tới khi graph chạy xong và được giải phóng.

## Memory map

Bộ nhớ DRAM trên VP_FX1_V3.0 dung lượng 256 MiB bắt đầu tại `0x80000000` được phân vùng:

| Vùng | Địa chỉ | Nội dung |
|---|---:|---|
| `CDC_FW` | `0x80000000-0x80FFFFFF` | FreeRTOS firmware và heap runtime. |
| `CDC_RAW_IN0` | `0x81000000–0x817FFFFF` | ISP ghi frame RGB. |
| `CDC_RAW_IN0` | `0x81800000–0x81FFFFFF` | Runtime chuẩn hóa frame RGB input. |
| `CDC_NPU_OUT0` | `0x82000000–0x83FFFFFF` | Output tensor của graph. |
| `CDC_VPU_OUT0` | `0x84000000–0x85FFFFFF` | Kênh truyền DMA phụ (dự phòng). |
| `CDC_NPU_WGT0` | `0x86000000–0x87FFFFFF` | Bộ đệm đích nạp trọng số qua kênh DMA ch 0. |
| `CDC_NPU_WORK0` | `0x88000000–0x8BFFFFFF` | Vùng nhớ làm việc chính của NPU. |
| `FX1_HAS_WIN_BASE` | `0x8B000000-0x8BFFFFFF` | Cửa sổ trung chuyển HasNpuTop: Bố trí `[Padded Input][W][Bias][Scale][Shift][LUT][Output]`. |
| `BLOB` | `0x8C000000–0x8EFFFFFF` | Model `.nsm` dùng bởi GraphLoader trong graph lifetime. |
| `ARENA` | `0x8F000000–0x8FFFFFFF` | Tensor Arena: Không gian tái sử dụng bộ nhớ cho toàn bộ các tensor trung gian (`INTERNAL`). |

## FLow end to end

```text
Host runner (`run_vp.py`)
  ├─ fx1_soc --fw runtime_npu_app.elf
  │    ├─ firmware tại 0x80000000
  │    ├─ frame RGB888 do ISP tạo tại CDC_RAW_IN0 0x81000000
  │    └─ model .nsm tại BLOB 0x8C000000
       │
       ▼
Firmware FreeRTOS trên FX1 V3 (`main.cpp`)
  ├─ đọc frame RGB888 640x640x3 đã được ELF nạp sẵn tại 0x81000000
  ├─ RuntimePreprocess chuyển RGB NHWC sang input NCHW của model tại 0x81800000
  └─ NeonGraphRun thực thi từng fragment; output được ghi vào CDC_NPU_OUT0,
     bắt đầu tại 0x82000000
```

Mặc định, `RUNTIME_INPUT_RGB` trỏ tới `vp_neon/result/runtime_input_rgb888.bin`, frame RGB 1.228.800 byte đã được tạo từ luồng ISP. Khi build, frame được đưa vào một ELF segment tại `0x81000000`. Hiện trạng, VP không nạp RAW tại `0x90000000` và firmware không khởi động ISP, chỉ hướng tới tích hợp NPU Runtime và xử lý frame có nguồn gốc từ ISP, đã phát triển cơ chế đồng bộ producer/consumer nhưng chưa thực hiện tại phase này.

Model được nhúng trực tiếp trong ELF dưới dạng load segment tại `BLOB` (`0x8C000000`). VP nạp model vào DDR cùng firmware khi xử lý `--fw`.

## Build and Test

Chỉ build firmware, không chạy inference:
```bash
cd fx1-fu3/examples/RUNTIME_NPU_APP
make all \
  MODEL_NSM=fx1-fu3/examples/RUNTIME_NPU_APP/models/yolov8n_full_integer_quant.nsm \
  RUNTIME_INPUT_RGB=vp_neon/result/runtime_input_rgb888.bin
```

File ELF được tạo tại `build/FX1_V3_RUNTIME/runtime_npu_app.elf`. Linker đặt `.runtime_input_rgb` tại `0x81000000` và `.model_blob` tại `0x8C000000` `embed_runtime_input.py` yêu cầu dữ liệu đầu vào đúng kích thước 640x640x3 byte; linker cũng kiểm tra giới hạn của input và BLOB model 48 MiB.

## Inference

Build firmware và chạy inference trên Virtuall Platform:
```bash
cd fx1-fu3/examples/RUNTIME_NPU_APP
make run \
  MODEL_NSM=fx1-fu3/examples/RUNTIME_NPU_APP/models/yolov8n_full_integer_quant.nsm \
  RUNTIME_INPUT_RGB=vp_neon/result/runtime_input_rgb888.bin
```

`run_vp.py` khởi chạy binary VP_FX1_V3.0 `fx1_soc` với tham số `--fw`; firmware, frame RGB và model được nạp từ các ELF segment. UART log và VP log trong `build/FX1_V3_RUNTIME/vp/`. Khi hoàn thành, log báo `PASS` và bản ghi `FRAGMENT_END` thành công cho mỗi fragment của graph và bản ghi `OUTPUT_OK` cho những output buffer. Runner sử dụng VP dump để hiển thị output tại vùng `CDC_ISP_OUT0`.

## Trạng thái

Hiện trạng hướng tới kiểm tra NPU Runtime độc lập, dùng frame RGB do ISP cung cấp và được nhúng vào ELF. Chưa xác minh tích hợp producer/consumer trực tiếp giữa ISP với NPU Runtime. Đã chạy hoàn tất đầy đủ 148 fragment, không có yêu cầu bị từ chối hoặc timeout.
Hiện tại Compiler cung cấp Model có target_device cho `VP_FX1_V2.0`.