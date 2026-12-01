# Đối chứng LSC resident 0 và 1 — 30/11/2026

Không sửa component. Test hook trong `fx1_iq_loader_probe.c` chạy trong owner,
đổi lựa chọn resident đầu, ghi địa chỉ/giá trị thật và đọc nguyên trạng thái VP.
Không fake readback, capability, valid/active hoặc bỏ kiểm tra của loader.
Do allocator hiện dùng một resident index chung cho LSC/EE, hook chọn cả hai
resident index đó là 1; payload IQ và các bit enable giữ nguyên.

Input giống probe lỗi trước: synthetic RGGB RAW10 2592×1944, mỗi mẫu uint16 LE
bằng 300, DDR DMA CROP. Không phải ảnh A/BGGR, không đổi mode của package.
Startup IQ resolve qua archive bàn giao; statistics/3A feedback không chạy trong test này.

| Trường hợp | Giao dịch thật | Kết quả |
|---|---|---|
| Resident 0 | LSC_PROFILE_SEL=0; LSC_LOAD_CTRL=0x100 tại offset 0x410 | LSC_ERROR đổi 0→1 ngay sau LOAD_BEGIN, trước dữ liệu mesh; FAIL 0xce01 |
| Resident 1 | LSC_PROFILE_SEL=1; LSC_LOAD_CTRL=0x101, VALIDATE=0x201 | Nạp/validate không lỗi, frame 1/profile 7 hoàn tất, STOP hoàn tất; PASS |

Ở đối chứng resident 0, TUNE_MODE=1 và LSC_PROFILE_STATUS=0x80:
geometry valid, chưa có resident valid/active. Điều này khoanh lỗi vào hành vi
VP khi nhận LOAD_BEGIN resident 0, trái với trường hợp load đầu được phép ở
MAS §6.9.4.1; không phải suy đoán lỗi từ thiếu output. Chưa kiểm tra source/RTL nội bộ.

Ở resident 1, LSC_PROFILE_STATUS sau frame là 0xD2: resident 1 valid, active index 1,
active valid và geometry valid. IDMA đọc 10.077.696 byte; ODMA ghi 7.558.272 byte
đúng một frame NV12 2592×1944. Không DMA error/outstanding cuối. BLC/LSC/WB/CCM/
gamma/EE giữ profile authored. Đây là một frame IQ startup, không phải nghiệm thu
stream liên tục, đổi epoch nhiều lần, sensor feedback, 3A convergence hoặc FPGA.

Build từ workspace, thay `RESIDENT` bằng 0 hoặc 1:

```sh
cmake -S fx1-fu3/examples/FX1_ISP_Image -B /tmp/fx1-iq-resident-build -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/fx1-fu3/neon-mdf/cmake/toolchain/fx1.cmake" \
  -DNEON_MDF_TARGET=FX1 -DNEON_MDF_PYTHON3=/usr/bin/python3 \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFX1_CAMERA_IRQ_PORT_PROBE=ON \
  -DFX1_IQ_PROBE_FIRST_RESIDENT="$RESIDENT"
cmake --build /tmp/fx1-iq-resident-build --target fx1_iq_loader_probe -j4
```

Giá trị rỗng giữ probe mặc định hai frame, không hook override. Option chỉ áp dụng
target test; runtime/service/component và allocator production không đổi.

Logs: resident1-pass.log, resident0-control.log. ELF, traffic và NV12 của lượt
resident 1 ở `/tmp/fx1-iq-resident1-vp/`; input ở `/tmp/fx1-iq-loader-vp/raw10.isp16`.
