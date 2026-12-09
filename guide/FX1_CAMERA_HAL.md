# Camera runtime ABI 3

API hiện tại nằm trong `neon-mdf/components/neon_camera_runtime/include/`;
contract backend trong `neon-mdf/components/driver/isp/neon_isp_session.h`.
Chỉ camera service truy cập session/backend. Mọi application gọi qua ticket/command,
không MMIO hoặc gọi block helper song song với owner.

1. Cấp bốn RAW spans và bốn output Y/UV độc lập, geometry/stride phù hợp. RAW10/12 là
   unpacked LE16, zero-extended; source phải xác nhận payload đúng trước handoff.
2. Cấu hình baseline scalar và `neon_camera_freertos_create`; storage service phải
   giữ nguyên trong suốt đời worker. Worker hiện tồn tại suốt application, chưa có destroy.
3. START, collect ticket và generation. Có thể SUBMIT_BATCH tối đa bốn input trước DONE đầu;
   descriptor copy gồm input slot, tag và capture-time validity. Không thay capture time
   thật bằng thời điểm submit. BUSY không chuyển quyền sở hữu.
4. ACQUIRE output, dùng metadata ingress/profile thật cùng request_serial/input_slot.
   RETURN hoặc RETURN_BATCH đúng generation/lease. Collect mọi input terminal result
   bằng COLLECT_REQUEST; queue tám records không phải bốn context credits.
5. STOP qua mailbox độc lập queue. Tiếp tục collect/return tới drain. Timeout không cho
   phép free/reuse storage hoặc nhả claim. Restart sau khi mọi terminal result được collect.

Example `FX1_ISP_Image` arm batch bốn frame trước chờ output. `ISP_Bayer_AE` và
`FX1_ISP_Image_FreeRTOS` dùng chung source này; đã bỏ service/run-one-frame cũ.
Ví dụ hiện là scalar replay, không còn load CSR blob hoặc tự nhận là 3A/IQ đầy đủ.

Runtime có RAM profile pool/history, snapshot decoders/pool, binary FPT adapter và
control tracking. Chi tiết lifetime/API: [README runtime](../neon-mdf/components/neon_camera_runtime/README.md).
Tình trạng M0–M7, bằng chứng, deletion/move manifest và dependency package:
[FX1_CAMERA_RUNTIME_PROGRESS.md](FX1_CAMERA_RUNTIME_PROGRESS.md).

VP đã pull revision `2137d7a616f528682b669a27cddd4fdf2f7290fd` có capability
`0x003FFFFF`, thiếu INPUT_PAD bit 22. Đây là log lịch sử của guard INPUT_PAD vô điều kiện đã được sửa theo source/PAD policy; không dùng log này kết luận VP không chạy BGGR crop.
Probe `.a`/`.bin` và IRQ PASS không tương đương image/streaming/timing PASS.

Direct stream FPGA và worker pipeline hiện tại: xem
[camera-runtime-evidence/FPGA_INTEGRATION.md](camera-runtime-evidence/FPGA_INTEGRATION.md).
Source STREAM không cấp RAW buffers/SUBMIT; source DDR chỉ là explicit replay.
INPUT_PAD được xác định có trên FPGA, kiểm readback theo mode; không software padding.
Owner statistics/compute plumbing đã có nhưng full IQ/table và sensor feedback chưa
nghiệm thu; các bước scalar replay ở trên là diagnostic, không production full pipeline.
