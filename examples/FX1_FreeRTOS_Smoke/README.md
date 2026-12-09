# FX1 FreeRTOS smoke — CPU/tick/FPU/PLIC

## FPGA (preset `FX1_FPGA`)

`Src/main_fpga.c` + `Src/int_probe.S` trên ảnh FPGA (`neon-mdf/guide/FX1_FPGA.md`): tick FreeRTOS từ
timer FU3 (MTIP, 1 kHz), ngắt ngoài qua PLIC FU3 (MEIP); RV32IMC/ilp32 nên không có context FPU.
Nguồn ngắt thử là Ethernet MAC (PLIC ID 6) bằng `ETH_INT_INJ`, thay cho dòng sim-control của VP.
27 check: startup/layout (ảnh ở cửa sổ SYSRAM, `.bss` ở SYSRAM, stack DSRAM), hai task CPU cùng
priority bị tick preempt mà vẫn giữ s0..s11/a3..a7/t3..t6, tick hook, critical section lồng nhau,
`vTaskDelay(10 ms)` và 1000 tick = 1 s đo bằng `mcycle`, đăng ký PLIC sai bị từ chối, priority/enable
đọc lại, nguồn bị che vẫn pending, ISR đánh thức task, ack thiết bị trước complete, 200 ngắt liên tiếp
mỗi ngắt một lần.

```bash
cd "$SDK_ROOT/examples/FX1_FreeRTOS_Smoke"
cmake --preset FX1_FPGA
cmake --build --preset FX1_FPGA --target run-fpga   # nạp qua monitor, log build/FX1_FPGA/fpga/console.log
```

Kết quả 2026-12-09, PDI `eth_irq_timer_0912`: `[FX1_FPGA] SUMMARY checks=27 failed=0`,
`FX1 APP EXIT 00005555`; `delay(1000 ms)` = 1000 tick = 100 028 554 chu kỳ `mcycle`.

## VP (preset `FX1_VP`, không còn phát triển)

Preset `FX1_VP` dùng cùng family/BSP local với target `FX1`. App không chứa
driver ISP, không cần RAW; kiểm startup, tick, context FPU, PLIC và ISR/task.
Chuẩn bị công cụ và biến môi trường theo
[FX1 Quickstart](../../guide/FX1_FREERTOS.md).

## Build và chạy

```bash
cd "$SDK_ROOT/examples/FX1_FreeRTOS_Smoke"
cmake --preset FX1_VP \
  -DNEON_MDF_PYTHON3="$FX1_PYTHON" \
  -DNEON_FX1_VP_EXECUTABLE="$NEON_FX1_VP_EXECUTABLE"
cmake --build --preset FX1_VP --target run-vp
```

Chỉ build ELF: `cmake --build --preset FX1_VP --target fx1_freertos_smoke`.
Build ELF không yêu cầu VP; run target mới kiểm executable và chạy mô phỏng.

| File trong `build/FX1_VP/` | Nội dung |
|---|---|
| `fx1_freertos_smoke.elf` | Firmware |
| `vp/platform.log` | 25 check firmware và verdict VP |
| `vp/result.json` | Verdict, số check và hash ELF/VP |
| `vp/elf_inspect.txt` | Kiểm ELF/ISA/ABI |

Mong đợi `[FX1_VP] SUMMARY checks=25 failed=0`, `[fx1_soc] RESULT PASS`,
exit 0. Runner kiểm ELF32/RISC-V/little-endian/single-float ABI, ISA object,
đủ các check và summary. Banner hoặc build thành công chưa là runtime PASS.

Sau chuyển máy/thư mục: `cmake --fresh --preset FX1_VP` rồi truyền lại
Python và đường dẫn VP như lệnh configure trên.

## Phạm vi nền tảng

CLINT mtime 20 MHz, tick 1 kHz, PLIC và FreeRTOS chạy trên hart 0;
hart 1 chờ. Giữ `NEON_FX1_SAVE_FPU_CONTEXT=ON`, `configENABLE_FPU=0` theo
extension local đã kiểm. Startup/linker ở `Device/FTEL/FX1/Source/gcc/`,
FPU glue ở `rtos/port/fx1/`. Chi tiết và bài negative control:
[FX1 VP Bring-up](../../guide/FX1_FREERTOS.md).

Kết quả smoke không thay kiểm driver/pixel ISP hay xác nhận silicon.
