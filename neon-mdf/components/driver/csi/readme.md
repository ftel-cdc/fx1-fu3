# MIPI CSI stream nối vào ISP

## Xác nhận từ team FPGA

Ngày 02/12/2026, theo trao đổi với team FPGA được người tích hợp xác nhận:

- Đầu ra stream MIPI đã sửa thành **16 bit, 1 pixel mỗi beat** để đồng bộ với
  đầu vào stream của ISP.
- **Các thanh ghi vẫn giữ nguyên tác dụng.** Thay đổi độ rộng datapath không phải
  lý do đổi register map, bitfield hoặc cách lập trình các thanh ghi hiện có.
- Mô tả đầu ra AXI4-Stream 64 bit trong MAS MIPI v1.4 chưa phản ánh thay đổi này.
  Với bản FPGA đã sửa, dùng handoff 16 bit; không thêm converter 64→16.

Đây là xác nhận thiết kế từ team FPGA, không phải kết quả đo handshake/timing
trên board. RAW16 vẫn là container cho pixel native RAW10/RAW12, không phải
sensor RAW16 và không phải lý do đổi ý nghĩa `STREAM_CONFIG.stream_format`.

## Nối các tín hiệu stream

```text
Sensor → D-PHY → MIPI CSI RX / RAW unpacking
                    ↓ stream 16 bit, 1 pixel/beat
              CDC FIFO nếu khác clock
                    ↓
              ISP raw stream input → IFMT → pipeline
                    ↓
              CH0 ODMA → DDR Y/UV ring → consumer
```

Nếu cùng clock, nối các tín hiệu dưới đây trực tiếp. Tên phía MIPI theo quy ước
AXI4-Stream của MAS; đối chiếu tên cổng top thực tế khi nối RTL.

| MIPI master | ISP slave | Ý nghĩa |
|---|---|---|
| `m_axis_tdata[15:0]` | `i_s_axis_tdata[15:0]` | Một pixel native, zero extended |
| `m_axis_tvalid` | `i_s_axis_tvalid` | Payload hợp lệ |
| `m_axis_tready` | `o_s_axis_tready` | Ready truyền ngược từ ISP về MIPI |
| SOF, tức `m_axis_tuser[0]` nếu vẫn giữ bố trí sideband cũ | `i_s_axis_tuser` | Pixel đầu tiên của frame |
| `m_axis_tlast` | `i_s_axis_tlast` | Pixel cuối mỗi dòng, không phải chỉ cuối frame |

Một pixel chỉ được chuyển khi `TVALID && TREADY`. Trong khi `TVALID=1` và
`TREADY=0`, nguồn giữ nguyên DATA/SOF/EOL và không tiến con trỏ pixel. Dùng
miền clock ISP ở phía slave; nếu khác clock, FIFO CDC phải chuyển cả data lẫn
markers theo cùng thứ tự. Reset/release reset phải tuân theo từng miền clock;
flush phối hợp với recovery để không trộn pixel của hai generation.

| Depth sensor | Pixel trong container | Cấu hình ISP |
|---|---|---|
| RAW10 | `[9:0]` chứa pixel, `[15:10]=0` | `raw_depth=10`, DEPTH=1 |
| RAW12 | `[11:0]` chứa pixel, `[15:12]=0` | `raw_depth=12`, DEPTH=0 |

Không shift RAW10 trước ISP: ISP tự normalize trái 2 bit một lần. W/H, depth
và CFA phải khớp sensor/TPG. SOF gắn pixel `(0,0)`, EOL gắn pixel `(W-1,y)`.

Xác nhận 16 bit/1 pixel mỗi beat không tự xác định lại TKEEP, TID hoặc error
sideband. ISP raw input chỉ có DATA/VALID/READY/SOF/EOL. Nếu MIPI vẫn có
TUSER error, exposure ID hoặc null abort, xử lý chúng ở lớp integration trước
handoff và chuyển lỗi/capture evidence về camera owner; không nối error bit vào
SOF hoặc biến null abort thành pixel. Mốc đầu dùng Linear một exposure; ISP
v1.07 không hỗ trợ HDR merge Long/Short.

## Cấu hình driver hiện có

| Phía | Thiết lập |
|---|---|
| CSI | `output=NEON_CSI_OUTPUT_STREAM` |
| CSI | `pixel_packing=NEON_CSI_PACKING_UNPACKED16`; `raw_format` theo sensor |
| CSI stream | `stream_format=1`, `stream_follow_dma_drop=0`; bật `axis_enable` ở start |
| CSI DMA | Không bật RAW DMA; DMA addresses/sizes/pitch bằng 0, metadata DMA tắt |
| ISP session | `source=NEON_ISP_SOURCE_STREAM`, đúng W/H, depth, CFA và policy PAD/CROP |
| ISP input | `INPUT_SRC_CTRL.SEL=1`; chọn HOLD/DROP theo nguồn |
| ISP DMA control | Vẫn bật `DMA_CTRL.IDMA_EN` để enable đầu vào stream; bật ODMA cho output |
| ISP input buffers | `inputs[]` và `raw_stride` bằng 0; không SUBMIT RAW hoặc set IDMA VALID |
| ISP output | Bốn slot Y/UV CH0, stride/cache/alignment đúng board |

Driver đã thực hiện phần CSI này trong
[`neon_csi.c`](platform/fx1/neon_csi.c): `neon_csi_calculate_layout()` validate
stream UNPACKED16 không DMA buffers; `csi_write_stream_path()` đặt format khi
AXIS tắt; `neon_csi_start()` bật stream, chỉ bật RAW DMA cho output DMA.

ISP backend tại [`fx1_isp_backend.c`](../isp/platform/fx1/fx1_isp_backend.c)
đã chọn nguồn STREAM, lập trình geometry/depth/CFA, arm bốn output buffers rồi
enable input. Không cần viết lại hai driver để đổi format thanh ghi chỉ vì cổng
MIPI đã chuyển sang 16 bit.

## Trình tự chạy

1. Giữ sensor standby/LP-11. Configure PHY/CSI và sensor mode, chuẩn bị clock,
   handoff và đường lỗi. CSI chưa start, sensor chưa phát pixel.
2. Chuẩn bị ISP profile, output buffers và camera service. START owner để backend
   load/SEAL, queue baseline APPLY và arm output/input.
3. Đợi `status.hardware.ingress_ready`. Không đợi profile active trước khi bật
   nguồn: baseline APPLY cần SOF đầu tiên để trở thành active.
4. `neon_csi_start()`, rồi sensor stream-on. Sau stream-on, gọi
   `neon_csi_confirm_link()` đến OK với deadline để xác nhận HS clock/lanes.
5. ACQUIRE output → consumer xử lý → RETURN. Chỉ trả buffer cho hardware khi
   consumer đã xong; clear DONE trước FREE qua backend hiện có.
6. App gửi STOP mailbox; owner cancel feedback/jobs, yêu cầu ISP recovery,
   gọi sensor standby rồi CSI stop/deinit bằng API. Đợi source off, authoritative
   ISP drain, trả consumer leases/compute borrows trước pipeline STOPPED/restart.
   Lỗi/timeout giữ ownership và nguyên nhân gốc; STOP mới retry cleanup.

Với nguồn live, có thể chọn `stream_drop=true` để ISP bỏ frame không admit được
ở SOF. DROP không loại bỏ stall của frame đã admit; cần budget clock/FIFO và
độ trễ consumer vì D-PHY không throttle được. TPG có thể dùng HOLD khi nguồn
chịu được backpressure.

## Phần cần tích hợp và kiểm chứng

- Cung cấp board port cho
  [`FX1_CAMERA_STREAM`](../../../../examples/FX1_CAMERA_STREAM/README.md) qua
  `FX1_CAMERA_BOARD_SOURCE`; mặc định vẫn dùng `board_missing.c`.
- Nối IRQ/lỗi nguồn vào owner; mapping source capture với ISP ingress frame,
  nhất là khi có drop/recovery. IRQ sticky/frame counter không thay capture proof.
- Tính active geometry bằng `neon_isp_active_geometry()`; stream không replay
  parity row cuối như DDR. Cấp output spans và statistics ROI theo active raster.
- Chạy TPG rồi sensor: kiểm từng pixel/SOF/EOL, native RAW10/12, stall, drop,
  lỗi giữa frame, stop/restart và buffer ownership. Kiểm đủ timing FPGA riêng.

Xem [plan runtime toàn luồng](../../../../guide/FX1_MIPI_CSI2_RUNTIME_PLAN.md)
cho implementation camera owner điều phối MIPI và ISP bằng API driver hiện có;
[plan handoff](../../../../guide/FX1_MIPI_ISP_STREAM_PLAN.md) có throughput budget.
Thay đổi trong ghi chú này không tuyên bố board
đã chạy PASS và không thay ABI/register map của driver.

Service đã tích hợp polling CSI trong cùng owner (CONFIG_NEON_MDF_DRIVER_CSI=y).
CSI sub-event masks bằng zero; get_events/take_sub_events vẫn đọc/ack sticky flags
qua API, giữ diagnostic union và counters trước cleanup. Corrected ECC, watermark
và DROP riêng không mặc định fatal; CRC/ECC uncorrectable/framing/lane abort/overflow
quarantine và STOP toàn pipeline. Không thêm CSI ISR khi platform chưa có gate phù
hợp. Không sửa driver hoặc register map trong phần tích hợp runtime này.
