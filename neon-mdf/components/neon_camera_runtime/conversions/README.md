# Chuyển đổi ảnh bằng CPU cho demo H.264

`neon_camera_yuv_convert.c/.h` chuyển NV12 (Y riêng, UV xen kẽ) thành I420
(Y, toàn bộ U, toàn bộ V). Y hữu ích dùng chung vùng nhớ ISP đã ghi; CPU tách UV
sang hai vùng U/V đích. Đây là zero-copy đối với Y, còn chroma vẫn được đọc/ghi.

Module nằm trong `neon_camera_runtime/conversions`, là bước xử lý phần mềm gọi
sau khi nhận output ISP. Module không cấu hình thanh ghi, cấp phát buffer,
chạy trong ISR, trả frame hoặc gọi encoder. Có thể tháo riêng sau demo.

## Bố trí bộ nhớ

Theo SISLAB Hardware Architecture v2.1.11, mục 6.1 (trang 21) và 12.3 (trang 40),
encoder dùng một địa chỉ CMB và suy ra địa chỉ các plane:

```text
frame: [Y dùng chung + hàng Y đệm][toàn bộ U][toàn bộ V]
        ^ CMB                     ^ Wc*Hc   ^ Wc*Hc*5/4
uv:    [U0 V0 U1 V1 ...] -- CPU --> vùng U và vùng V phía trên
```

- Bên gọi cấp địa chỉ và dung lượng; module không cố định phân vùng DDR.
- `frame_bytes` phải chứa được toàn bộ ảnh planar sau đệm, vượt ra ngoài phần Y
  mà ISP ghi. UV nguồn phải nằm ngoài vùng ảnh planar đích; có thể thuộc cùng
  một allocation lớn. Hàm từ chối vùng nguồn/đích chồng lấn trước khi ghi pixel.
- Chiều rộng hữu ích phải chia hết cho 16, tối đa 1920; chiều cao phải chẵn,
  lớn hơn 0, tối đa 1088. `y_stride` phải bằng chiều rộng; `uv_stride` có thể lớn hơn.
- Chiều cao lưu trữ làm tròn lên bội 16; các hàng Y/U/V thêm vào lặp lại hàng cuối.
  Ví dụ 1920×1080 lưu thành 1920×1088; stride U/V là 960. Bên cấu hình encoder
  cần đặt SPS bottom crop tương ứng. Module không resize hoặc đóng gói lại Y.

## Cách gọi

Liên kết `neon_mdf::camera_yuv_convert` hoặc `neon_mdf::camera_runtime`.
Chỉ gọi khi đã acquire thành công output ISP và đồng bộ cache để CPU đọc:

```c
#include "neon_camera_yuv_convert.h"

neon_camera_yuv_convert_config_t c = {
    .frame = y_cpu, .frame_bytes = planar_capacity,
    .uv = uv_cpu, .uv_bytes = uv_capacity,
    .width = active_width, .height = active_height,
    .y_stride = isp_y_stride, .uv_stride = isp_uv_stride,
};
neon_camera_i420_layout_t planar;
neon_camera_yuv_convert_report_t report;
neon_camera_yuv_convert_result_t rc =
    neon_camera_nv12_to_i420(&c, &planar, &report);
if (rc == NEON_CAMERA_YUV_CONVERT_OK)
    neon_camera_yuv_convert_log(&report, log_value, log_context);
```

`log_value` có dạng `(void *, const char *, uint64_t)` để nối với UART/logger.
Địa chỉ trong report là con trỏ CPU; nền tảng có ánh xạ khác cần đổi sang địa chỉ
DMA khi bàn giao encoder.

Giữ quyền sử dụng output ISP trong lúc convert và trong suốt thời gian encoder/NPU
còn đọc Y. Invalidate output trước khi CPU đọc; clean ảnh planar trước khi DMA
encoder đọc. Chỉ trả frame qua runtime owner khi mọi bên đọc đã hoàn thành và
phần cứng xác nhận ngừng truy cập; timeout không đồng nghĩa có thể thu hồi buffer.
Module không quản lý vùng REFM hoặc NAL của encoder.

## Kiểm chứng và log

Truyền `report` để bật hash FNV-1a của Y hữu ích trước/sau, đối chiếu tất cả mẫu U/V
với byte chẵn/lẻ trong UV nguồn và kiểm tra hàng đệm. Log gồm địa chỉ, kích thước,
stride, `Y_SHARED`, `Y_HASH_BEFORE/AFTER`, `UV_MISMATCHES`,
`PADDING_MISMATCHES`, `PLANAR_CHECK_OK`. Lỗi kiểm tra đầu vào không cập nhật report;
phải kiểm tra mã trả về trước khi in, tránh dùng report cũ.

Có thể lưu report rồi in cuối batch để UART không kéo dài thời gian giữ frame.
Dùng `report=NULL` nếu chỉ đo vòng convert; chẩn đoán có thêm lượt đọc toàn ảnh.
Hash chỉ là chỉ dấu; các bài kiểm tra CPU còn so sánh trực tiếp Y/U/V và canary.

## Lệnh chạy test trên CPU

Mở terminal tại **thư mục gốc repo**, nơi chứa `neon-mdf/` và `examples/`.
Toàn bộ lệnh bên dưới dùng đường dẫn tương đối trong repo. Cần compiler C
(GCC/Clang) và Make; phần xuất ảnh PNG cần Python 3 có Pillow.

Các ảnh mẫu trong `build/` là dữ liệu đã chuẩn bị trên máy chạy thử, không được
lưu trong Git. Khi dùng trên máy khác, chuẩn bị file NV12/Y4M tương ứng hoặc đổi
đường dẫn đầu vào sang file ảnh của mình. Chương trình test C nhận đường dẫn qua
tham số, không phụ thuộc mã firmware của example.

### 1. Test với dữ liệu biết trước

```sh
make -C neon-mdf/tests/camera_hal test-convert
```

Makefile biên dịch rồi chạy bài test không có tham số. Bài test dùng mẫu dữ liệu
có kết quả kỳ vọng biết trước, kiểm tra toàn bộ Y/U/V, stride, padding, canary và
các cấu hình bị từ chối. Kết quả đã kiểm chứng:

```text
545 checks, 0 failures
```

Mỗi trường hợp convert hợp lệ in `YUV_SAMPLE_BASE=10`, 16 byte đầu hàng Y/UV
trước convert, 16 byte Y và 8 mẫu U/V tương ứng sau convert, tất cả ở hệ thập phân
(0..255). Log mẫu giúp quan sát phép tách UV; kết luận PASS dựa trên các phép
so sánh và kiểm tra toàn bộ buffer trong bài test.

### 2. Test với file NV12 thật

Bản checkout hiện tại có mẫu NV12 1920×1080 tại thư mục gốc. Chạy trực tiếp:

```sh
make -C neon-mdf/tests/camera_hal build/test_camera_yuv_convert
./neon-mdf/tests/camera_hal/build/test_camera_yuv_convert \
  frame_1920x1080.nv12 1920 1080 \
  neon-mdf/tests/camera_hal/build/frame_1920x1088.i420
```

Nếu không có file mẫu, thay bằng ảnh NV12 của mình và truyền đúng W/H.
Output có coded height 1088; phần Y hữu ích vẫn là 1080 hàng.
Các output sinh ra đặt dưới `build/` và không commit vào Git.

Đầu vào là NV12 8-bit đóng gói liên tục `[Y][UV]`, không có padding mỗi hàng.
Bốn tham số lần lượt là file đầu vào, chiều rộng, chiều cao hữu ích và file I420
đích. Ví dụ dùng ảnh Foreman 352×288 đã chuẩn bị:

```sh
make -C neon-mdf/tests/camera_hal build/test_camera_yuv_convert
./neon-mdf/tests/camera_hal/build/test_camera_yuv_convert \
  examples/FX1_ISP_Image/build/yuv420-foreman/input.nv12 \
  352 288 \
  neon-mdf/tests/camera_hal/build/output_foreman.i420
```

Lệnh này đọc các byte từ file ảnh, gọi bộ convert C, đối chiếu toàn bộ Y/U/V,
hàng đệm và canary, rồi ghi I420 nếu kiểm tra thành công. Không gọi VP, ISP hoặc
encoder. Kết quả mong đợi:

```text
HOST_CPU_FILE_RESULT=PASS
14 checks, 0 failures
```

Để lưu cả log chuẩn và log lỗi, thêm chuyển hướng vào cuối lệnh chạy:

```sh
./neon-mdf/tests/camera_hal/build/test_camera_yuv_convert \
  examples/FX1_ISP_Image/build/yuv420-foreman/input.nv12 \
  352 288 \
  neon-mdf/tests/camera_hal/build/output_foreman.i420 \
  > neon-mdf/tests/camera_hal/build/foreman-convert.log 2>&1
```

File NV12 thô không có header: phải truyền đúng kích thước và bảo đảm đúng NV12.
Chiều cao lưu trữ I420 được làm tròn lên bội 16; chiều cao ảnh hữu ích giữ nguyên.
Với Foreman 352×288, không cần thêm hàng đệm. Chạy binary không có tham số sẽ
chuyển sang bộ test dữ liệu biết trước ở mục 1.

### 3. So sánh ảnh YUV420 trước/sau convert

Runner đọc frame đầu của file Y4M YUV420 planar gốc, giữ riêng làm reference,
ghép UV thành NV12 để cấp cho converter C, rồi đối chiếu I420 đầu ra với
reference. Ví dụ dùng frame Foreman đã tải từ [Xiph](https://media.xiph.org/video/derf/):

```sh
make -C neon-mdf/tests/camera_hal build/test_camera_yuv_convert
python3 examples/FX1_ISP_Image/tools/check_yuv_convert_image.py \
  examples/FX1_ISP_Image/build/yuv420-foreman-source/foreman_frame0.y4m \
  --result neon-mdf/tests/camera_hal/build/foreman-check \
  --source-url https://media.xiph.org/video/derf/y4m/foreman_cif.y4m
```

Runner đọc file đã có trên máy, không tự tải ảnh. Nếu chưa có ảnh mẫu, có thể tải
video YUV420 nguồn rồi dùng frame đầu; lệnh sau cần `curl` và kết nối mạng:

```sh
mkdir -p neon-mdf/tests/camera_hal/build/yuv420-source
curl --fail --location \
  https://media.xiph.org/video/derf/y4m/foreman_cif.y4m \
  --output neon-mdf/tests/camera_hal/build/yuv420-source/foreman_cif.y4m
```

Sau đó thay đầu vào của runner bằng
`neon-mdf/tests/camera_hal/build/yuv420-source/foreman_cif.y4m`.
Đây là video nguồn khoảng 44 MB; runner chỉ đọc frame đầu. Có thể dùng file Y4M
progressive YUV420 8-bit khác phù hợp kích thước converter.

`--result` phải là **thư mục mới**; đổi tên thư mục khi chạy lại. Trong thư mục
kết quả, mở:

- `cpu-convert.log`: chuỗi YUV thập phân trước/sau.
- `comparison.png`: đầu vào NV12, đầu ra I420 và ảnh sai khác.
- `output_coded.i420`: output có hàng đệm của converter C.
- `output_visible.i420`: ảnh hữu ích bỏ hàng đệm.
- `report.md` / `report.json`: kết quả, checksum và lệnh chạy.

Mong đợi: Y/U/V khác **0 byte**, RGB khác **0 pixel**, ảnh sai khác đen hoàn toàn.
File NV12 và I420 khác thứ tự lưu byte; khi đọc đúng định dạng, ảnh hiển thị phải
trùng nhau.

### 4. Biên dịch trực tiếp trong terminal VS Code

Có thể gọi compiler C trực tiếp thay cho Makefile, vẫn từ thư mục gốc repo:

```sh
mkdir -p neon-mdf/tests/camera_hal/build
cc -std=c11 -Wall -Wextra -Werror \
  -I neon-mdf/components/neon_camera_runtime/conversions \
  neon-mdf/tests/camera_hal/test_camera_yuv_convert.c \
  neon-mdf/components/neon_camera_runtime/conversions/neon_camera_yuv_convert.c \
  -o neon-mdf/tests/camera_hal/build/test_camera_yuv_convert
```

Sau khi build, chạy binary bằng lệnh ở mục 2, hoặc dùng runner ở mục 3.
VS Code là trình soạn thảo; compiler C thực hiện biên dịch. Binary test gọi chung
hàm `neon_camera_nv12_to_i420()` trong runtime.

Ví dụ chạy ISP thật trong VP và in chuỗi byte trước/sau nằm tại
[`examples/FX1_ISP_Image`](../../../../examples/FX1_ISP_Image/README.md), bật
`FX1_IMAGE_YUV_CONVERT=ON` mặc định trong build mới của demo. Mỗi frame được
chuyển đổi trước khi trả output; cấu hình hoặc chuyển đổi lỗi sẽ báo lỗi, không
tự chuyển sang NV12. Cờ OFF chỉ dành cho bài chẩn đoán cũ. Chuỗi mẫu YUV được in ở hệ thập phân
(0..255), có dòng `YUV_SAMPLE_BASE=10`. Bản mới giữ kiểm tra statistics, dùng BGGR CROP 66×66 → 64×64 theo README example.
Ví dụ kiểm tra output sau acquire và trước return,
không tự nối vào camera owner. PASS chuyển đổi không xác nhận H.264 đã mã hóa ảnh.

## Tháo sau demo

Tắt `FX1_IMAGE_YUV_CONVERT` để chạy lại example không convert. Khi phần cứng đã
xuất đúng planar, bỏ chỗ gọi, hai file C/H của module, target CMake
`neon_mdf_camera_yuv_convert`, liên kết runtime và bài kiểm tra tương ứng.
Trong example có thể bỏ `yuv_convert_demo.c/.h`, runner và tùy chọn demo riêng.
Không cần đổi thanh ghi ISP hay ABI session để tháo bước CPU này.

## Tham khảo cách tổ chức

- Espressif tách xử lý phần mềm `conversions/` khỏi `driver/` trong
  [esp32-camera](https://github.com/espressif/esp32-camera/blob/master/CMakeLists.txt).
- [GMF video](https://docs.espressif.com/projects/esp-gmf/en/latest/gmf-framework/gmf-elements/gmf-video.html)
  tổ chức xử lý ảnh phần mềm dưới dạng các phần tử pipeline.
