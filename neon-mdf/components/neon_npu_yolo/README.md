# neon_npu_yolo: phát hiện người/đầu bằng YOLOv8n trên NPU NEO (ảnh FPGA camera Profile 3)

Một lời gọi chặn từ task FreeRTOS: ảnh RGB888 640x640 → box theo pixel của khung hình (`neon_npu_yolo.h`). Driver và runtime
là của nhóm NPU (nhánh `feature/runtime_npu`), build từ đúng chỗ nhóm đó bảo trì:
`components/driver/runtime_npu/platform/FX1_VP1902` và `examples/RUNTIME_NPU_APP/vp1902`. Component này thay phần `main.cpp`
bare-metal của example đó:

| | `RUNTIME_NPU_APP` (Profile 2) | `neon_npu_yolo` |
|---|---|---|
| Bản đồ DDR | cố định `0xD0000000` | do ứng dụng đưa vào; package đóng gói lại bằng `neon_mdf_npu_yolo_model()` |
| Bộ đệm BRAM cho DMA của NPU | 160 KiB ở `0xC004xxxx` | **không**: DMA của NPU ở Profile 3 chỉ nối vào DDR; chương trình của graph chép sang RAM của CPU |
| Chờ NPU | poll liên tục | job DFC chờ ngắt NEO (PLIC 10), các chỗ khác poll ngắn rồi ngủ 1 tick; mất ngắt thì tự chuyển sang poll |
| Tự kiểm tra lúc khởi động | chọn đường nhanh nhất cho kết quả đúng từng byte | giữ nguyên cách làm, bỏ các đường cần BRAM |

```cmake
include(${NEON_MDF_PATH}/cmake/neon_npu_yolo.cmake)     # sau neon_mdf_add_freertos()
neon_mdf_add_npu_yolo()                                 # link neon_mdf::npu_yolo
neon_mdf_npu_yolo_model(my_model ${CMAKE_CURRENT_BINARY_DIR}/yolo.bin
  MODEL_BASE 0xA5000000 ARENA_BASE 0xA9000000 WORK_BASE 0xAA000000 TENSOR_BASE 0xA4000000)
```

Package (11.9 MB) nạp riêng vào DDR: `tools/fx1_fpga/fx1_fpga_uart.py run <elf> --loader <loader> --load-baud 1250000
--blob yolo.bin@0xA5000000` (bỏ qua khi DDR đã có đúng nội dung). `neon_npu_yolo_init()` kiểm CRC32 toàn package.

Kiểm thử trên PC: `tests/host/run_host_test.sh` đóng gói model theo bản đồ Profile 3 và chạy cả graph (60 job DFC, 88 job
SAURIA) trên bộ mô phỏng thanh ghi NPU của `RUNTIME_NPU_APP`; mọi địa chỉ DMA phải nằm trong vùng NPU. Bộ mô phỏng không
tính ra kết quả của mạng: độ đúng của box chỉ kiểm được trên board.
