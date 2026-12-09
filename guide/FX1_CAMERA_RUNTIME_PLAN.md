# Kế hoạch nối statistics, 3A và IQ cho FPGA

Đây là kế hoạch theo trao đổi đã chốt ngày 30/11/2026. File plan gốc từng được
tham chiếu không có trong checkout ở đầu lượt; không coi file guide lịch sử là plan.
Tiến độ/bằng chứng tại FX1_CAMERA_RUNTIME_PROGRESS.md.

1. Audit archive/public headers/.bin và caller; đối chiếu MAS v1.07 §6.4.7,
   LSC/EE/table loaders, §9.6–9.9. Không sửa distribution ABI để giả export.
2. Một session/service/ISP owner. STREAM dùng PAD FPGA, không DMA input ring.
   Statistics lease → snapshot → frame/capture association, không trộn frame.
3. Worker gọi AE/AWB `.a`, rồi IQ `.a`; startup resolve trước stream-on. Không JSON
   runtime hoặc source import từ producer. Sensor/tuning chỉ lấy binary bàn giao.
4. Native profile đầy đủ, scalar/table loading theo loại storage, xác nhận trước
   SEAL/APPLY. Không thay geometry bằng tuning update. Epoch switch theo drain MAS.
5. Fixed staging pool 2 slots, history/output metadata không giữ payload. Compute
   output scratch và workspaces có lifetime riêng; worker không ghi đè scratch đang
   được owner mượn. Không giải phóng khi chỉ timeout.
6. Owner tự tiêu thụ kết quả; sensor transport phân biệt proposal, acceptance và
   effective observation. Board cung cấp source/ingress mapping thật. ISP WB/DG
   gắn với frame bằng profile serial, không đọc active bank hiện tại cho frame cũ.
7. AF thiếu API, AWB thiếu ROI populations, CNF thiếu GF_EPS, mode/tuning hoặc
   sensor port không khớp phải báo dependency/held/unsupported. Không thuật toán thay thế.
8. Nghiệm thu theo mức: host ownership/protocol; RV32 archive; VP nếu tương thích;
   FPGA stream, controls, chất lượng ảnh và timing. Không gộp host PASS thành board PASS.

M0 audit; M1 profile/storage; M2 statistics; M3 adapter/compute; M4 loader/APPLY;
M5 sensor/effective evidence; M6 lifecycle; M7 FPGA acceptance. Các mục cần package
hoặc phần cứng thật chỉ được đóng sau bằng chứng, không sau compile/link.
