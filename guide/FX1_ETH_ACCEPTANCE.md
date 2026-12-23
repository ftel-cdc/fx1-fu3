# Nghiệm thu nhanh IP Ethernet MAC trên FPGA — hướng dẫn tự chạy

Phiên bản: v1.0 · Ngày: 2026-12-23 · Trạng thái: đã chạy trên board với PDI `profile1_1812` (§7)

Example `examples/ETH_ACCEPTANCE` kiểm tra MAC FTEL (RTL v1.0.7) theo 5 dòng của bảng "Target Specification 2026" và
in kết quả gọn trong **một màn hình terminal** (rộng 120 cột, cao khoảng 55 dòng) để chụp lại. Một lần chạy mất khoảng 30 giây.

## 1. Chạy nhanh

Trong workspace `fx1-driver`, trên máy lab nối với board:

```sh
scripts/fpga/eth_acceptance.sh check     # ai đang dùng board, monitor có trả lời không, cáp mạng
scripts/fpga/eth_acceptance.sh           # build + nạp + chạy, xong chỉ còn lại báo cáo trên màn hình
scripts/fpga/eth_acceptance.sh png       # (tùy chọn) xuất báo cáo vừa chạy thành ảnh PNG
```

Mở terminal rộng ít nhất 120 cột trước khi chụp. Xem lại báo cáo lần chạy trước, không cần board:
`scripts/fpga/eth_acceptance.sh report`. Log đầy đủ nằm ở `build/logs/eth_acceptance/run_<ngày>_<giờ>.log`.

## 2. Chuẩn bị

1. **Board dùng chung**: báo nhóm trước khi nạp. Script không nạp PDI, và từ chối chạy nếu có tiến trình khác giữ UART.
   Nó không biết người khác đang dùng JTAG: xem dòng `Vivado:` của lệnh `check`.
2. **PDI có MAC FTEL** đang chạy, một trong hai loại (script tự nhận ra và chọn bản build tương ứng):
   - ảnh camera `/home/shared/fx1_fpga/runs/profile1_1812/m_fpt_fx1_camera_board_top.pdi` (monitor `CAMERA READY`);
   - ảnh Ethernet `/home/shared/fx1_fpga/runs/eth_irq_timer_0912/fx1_eth.pdi` (monitor `eth>`).

   Nạp khi cần: `neon_mdf/neon-mdf/tools/fx1_fpga/fx1_fpga_program.sh <file.pdi>`; ảnh camera cần khoảng 1–2 phút mới
   có monitor.
3. **Cáp mạng ở cổng 1** của card FMC+, nối tới một máy trả lời ping. Hai mạng có sẵn trong `sdkconfig`, chương trình
   thử lần lượt và dùng bên nào trả lời:

   | | IP board | IP máy bên kia |
   |---|---|---|
   | A: USB-Ethernet của máy lab | `192.168.54.12` | `192.168.54.1` |
   | B: switch lab | `172.27.54.12` | `172.27.54.10` (gateway) |

   Không có cáp thì 3.5, 3.6 và 5.1 báo `NOT RUN`, kết quả chung là `INCOMPLETE`.

Chạy bằng tay, không qua script:

```sh
. scripts/env/env.sh
cd "$SDK_ROOT/examples/ETH_ACCEPTANCE"
cmake --preset FX1_FPGA_CAM && cmake --build --preset FX1_FPGA_CAM     # ảnh Ethernet: FX1_FPGA
cmake --build --preset FX1_FPGA_CAM --target run-fpga
```

## 3. Yêu cầu và phép thử

| Dòng | Yêu cầu | Phép thử |
|---|---|---|
| 1 | Ethernet MAC Standard | 1.1 chế độ 100BASE full-duplex · 1.2 mọi cỡ frame 64–1518 B, so từng byte · 1.3 đệm frame ngắn lên 64 B · 1.4 FCS · 1.5 inter-packet gap · 1.6 địa chỉ MAC · 1.7 TX và RX đồng thời ở tốc độ đường truyền |
| 2 | PHY Interface | 2.1 PHY ở chế độ RMII · 2.2 tốc độ bit và clock 50 MHz · 2.3 dữ liệu ngẫu nhiên không lỗi · 2.4 MII |
| 3 | PHY Management | 3.1 tìm PHY · 3.2 MDC · 3.3 ghi/đọc lại thanh ghi PHY · 3.4 địa chỉ không có PHY · 3.5 auto-negotiation · 3.6 mất và có lại link |
| 4 | Host / Packet Interface | 4.1 đọc/ghi thanh ghi · 4.2 địa chỉ không tồn tại báo lỗi bus · 4.3 DMA TX/RX · 4.4 ngắt · 4.5 APB · 4.6 AXI4-Stream |
| 5 | Operation Mode | 5.1 ping máy thật · 5.2 FCS sai bị bỏ · 5.3–5.5 lọc unicast, broadcast, multicast · 5.6 đổi địa chỉ MAC · 5.7 frame quá ngắn/quá dài · 5.8 TX quá cỡ · 5.9 quá tải RX |

Nhóm 1, 2, 4 và 5.2–5.9 chạy qua loopback trong PHY nên không cần cáp. Loopback dùng TX và RX của cùng một IP, nên
không tự chứng minh FCS đúng chuẩn; việc đó dựa vào 5.1, khi card mạng của máy bên kia kiểm FCS do MAC tạo và ngược lại.

## 4. Đọc kết quả

| Kết quả | Nghĩa |
|---|---|
| `PASS` | đã đo và đúng |
| `FAIL` | đã đo và sai |
| `NOT RUN` | chưa kiểm được trong lần chạy này (thường do thiếu cáp hoặc máy bên kia) |
| `DEVIATION` | IP làm khác câu chữ của yêu cầu; không tính là đạt, cần người duyệt spec chấp nhận |

Dòng `OVERALL`: `PASS`, `FUNCTION PASS, deviations to sign off`, `INCOMPLETE` hoặc `NOT ACCEPTED`. Mã thoát của script: 0
khi không có `FAIL` và `NOT RUN`; 1 khi có; 2 khi monitor không trả lời; 4 khi UART đang bị giữ.

## 5. Ba điểm lệch so với bảng yêu cầu

Đây là khác biệt của RTL được giao, không phải lỗi khi chạy; chương trình luôn báo `DEVIATION`.

| Mục | Bảng yêu cầu | IP v1.0.7 | Nguồn |
|---|---|---|---|
| 2.4 | MII + RMII | chỉ có cổng RMII; MII phải qua adapter ngoài | HAS §2, MAS §2 |
| 4.5 | AMBA APB cho thanh ghi | AXI4-Lite; "V1.0 has no APB port" | MAS §7.6 |
| 4.6 | AXI4-Stream cho gói TX/RX | DMA AXI4 có descriptor; stream chỉ nằm bên trong IP | HAS §1.2, MAS §1.2 (accepted deviation d1) |

Chức năng tương ứng vẫn được kiểm qua giao tiếp thật có trong IP: 4.1 và 4.2 cho thanh ghi, 4.3 và 4.4 cho gói dữ liệu.
Tài liệu IP đã ghi nhận 4.6 là "accepted deviation". Người giữ bảng yêu cầu cần xác nhận cả ba, hoặc yêu cầu bổ sung RTL.

## 6. Giới hạn của phép thử

- Đây là kiểm tra chức năng trên FPGA, không thay cho bài đo hợp chuẩn IEEE 802.3 (mức điện, jitter) hay kết quả DV.
- Bit rate so với clock 100 MHz của SoC, ngưỡng đạt là ±0.02 %: đủ để xác nhận 50 MHz, không đủ để kết luận ±50 ppm.
- MDC (3.2) tính từ hiệu thời gian giữa ba hệ số chia 40/80/120 để loại thời gian chạy phần mềm; không đo dạng sóng ở chân.
- Bản build `FX1_FPGA` (ảnh Ethernet `eth>`) đã build được nhưng chưa chạy trên board.
- MAC luôn đệm frame lên 64 B, nên 5.7 kiểm bộ lọc độ dài bằng cách đặt giới hạn 128–1000 B, không phát frame dưới 64 B.
- 10 Mbps không nằm trong bảng yêu cầu nên không kiểm.

## 7. Kết quả trên board

2026-12-23, PDI `profile1_1812`, cổng 1 nối USB-Ethernet của máy lab. Bản cuối chạy 4 lần liên tiếp, lần nào cũng 29 đạt, 0 lỗi, 3 điểm lệch;
ảnh dưới vẽ từ log của lần cuối.

![Báo cáo nghiệm thu](images/eth_acceptance_report.png)

| Dòng | Đạt | Kết quả |
|---|---|---|
| 1 Ethernet MAC Standard | 7/7 | PASS |
| 2 PHY Interface | 3/3 | PASS, 1 điểm lệch (MII) |
| 3 PHY Management Interface | 6/6 | PASS |
| 4 Host / Packet Interface | 4/4 | PASS, 2 điểm lệch (APB, AXI4-Stream) |
| 5 Operation Mode | 9/9 | PASS |

Số đo chính: IPG 12.01 byte (đặt 12), bit rate 100.000 Mbit/s, TX 98.70 Mbit/s cùng lúc với RX, MDC 2.50 MHz, 10 000
frame ngẫu nhiên không lỗi, ping 300/300 ở 64–1518 B. Card mạng của máy lab không ghi nhận lỗi CRC nào.

## 8. Lỗi hay gặp

| Hiện tượng | Cách xử lý |
|---|---|
| `no monitor` (mã 2) | PDI chưa nạp, không có MAC, hoặc một ứng dụng khác đang chạy (`fx1_fpga_uart.py stop`) |
| mã 4 | đóng picocom hoặc công cụ khác đang giữ UART |
| `no link on port 1` | cắm cáp cổng 1; máy bên kia phải bật cổng mạng |
| `link up, but no configured peer answers ARP` | sửa `CONFIG_ETH_ACC_OWN_IP_*` / `PEER_IP_*` trong `sdkconfig` rồi chạy lại |
| báo cáo bị gãy dòng | mở terminal rộng ít nhất 120 cột, chạy `eth_acceptance.sh report` |
