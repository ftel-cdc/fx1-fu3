# Unified ISP + NPU Runtime trên FPGA Huins VP1902 (`RUNTIME_NPU_APP`)

`RUNTIME_NPU_APP` triển khai luồng bare-metal **IMX274 / MIPI CSI-2 → FX1 ISP CH2 RGB888 + Native 3A → NPU DFC 1-Shot Preprocess → YOLOv8n INT8 NPU Inference → Hybrid NPU+CPU Post-processing → 4-Slot `BBoxSlot` Ring (`0xD2000000–0xD3FFFFFF`)** trên board FPGA **Huins MFP-VP1902-S**.

- **Target chính:** `FX1_VP1902`.
- **PDI thống nhất (ISP + NPU + FOX DDR3):** `/home/shared/fx1_fpga/runs/profile2_ddr3_2412/m_fpt_fx1_camera_board_top.pdi`.
- **Model `MDP2`:** `models/yolov8n_full_integer_quant.cdg` (`109` OPs nguồn → đóng gói relocate `VP_MIRROR` thành `yolov8n_vp1902_pkg.bin` `MDP2`: `11,891,328 B`, `CRC32=0x104ed47d`, `60` DFC jobs, `88` SAURIA, `PROG=54,312 B`, `FLAG_GVU_LONG_READ=1`, `max_gvu_read=25,600 B`). Input `[1,3,640,640]` INT8 (`zp=-128`); 2 raw output `reg [1,64,8400]` (`537,600 B`) & `cls [1,2,8400]` (`16,800 B`) được hậu xử lý ra `BBoxRecord` (`0=HEAD`, `1=PERSON`).

---

## Kiến trúc luồng dữ liệu trên FPGA

```text
IMX274 Sensor -> FTEL MIPI CSI-2 RX (0x0810_0000, auto 2-phase recovery)
  -> FX1 ISP (0x0821_0000, CH2-only RGB888 640x640, Native 3A + Tuned IQ IMX274)
     └─► 4 slot CH2 trong DDR (0xD1000000..0xD14AFFFF, stride 0x0012C000 = 1,228,800 B):
           Slot 0: 0xD1000000 .. 0xD112BFFF
           Slot 1: 0xD112C000 .. 0xD1257FFF
           Slot 2: 0xD1258000 .. 0xD1383FFF
           Slot 3: 0xD1384000 .. 0xD14AFFFF   (kết thúc tại 0xD14B0000)
             │
             ▼  Vp1902IspBridge: đọc TUNE_CH2_BUF0..3_FRAME, chọn frame mới nhất,
                trả slot cũ (CH2_ODMA_BUF_DONE W1C -> CH2_ODMA_BUF_FREE W1S),
                giữ KHÓA (FREE bit = 0) duy nhất slot đang đọc.
  Vp1902Preprocess (100% NPU Hardware, 0 BRAM DMA):
    - Mặc định `npu_dfc_sauria`: 1-shot autonomous 113-word DFC GEMM_FUSED (c=mini4,
      ct=32 WALIGNED=1, 128 tile trong 1 lệnh DF_CTRL=1, template cache trên DATA BRAM)
      ghi thẳng NCHW INT8 [1,3,640,640] (zp=-128) vào 0xD1800000..0xD192BFFF.
    - Fallback tự động: `npu_sauria_gvu` -> `npu_sram_gvu` -> `npu_sram` -> `npu_dma`.
             │
             ▼  Mở khóa slot ISP CH2 ngay sau preprocess (trước khi chạy graph)
  Vp1902GraphRunner / CpuDirectExecutor:
    - Boot self-test 16 vòng VBANK2 -> BRAM/DDR (16 KiB + 4,112 B) nâng gvu_rd=32768.
    - Chạy whole-graph MDP2 từ 0xDC000000 (108 steps: 60 DFC + 88 SAURIA + 2 upsampleStream,
      Arena 0xDF000000, DATA BRAM 32 KiB CDP1 window + 128 KiB 2x64 KiB SRAM_C bias LRU).
    - Ghi 2 raw tensor trung gian vào NPU_WORK: reg @ 0xD8400000, cls @ 0xD8490000.
             │
             ▼  Vp1902YoloPostproc (`npu_hybrid`, 0 FPU / 0 soft-float):
                NPU PAD2D + GVU MAXPOOL 4x4 s4 -> DMA cls/reg vào DATA BRAM ->
                CPU integer DFL/NMS/0-ULP Sigmoid LUT -> DMA writeback BBoxRecord[].
             │
             ▼  Vp1902OutputRing (0xD2000000..0xD3FFFFFF, 4 slot x 8 MiB latest-output-wins):
                State machine: FREE -> NPU_WRITING -> READY -> HOST_READING -> FREE
                Mỗi slot (12,352 B max): +0x00 header (64 B), +0x40 BBoxRecord[0..511] (24 B/box)
```

Khi khởi động, nếu ISP, NPU và `MDP2` tại `0xDC000000` đều hợp lệ, firmware tự động vào vòng lặp `while(1)` (`stream`): luôn lấy frame mới nhất theo CSR Frame ID và publish `BBoxSlot` liên tục vào 4-slot ring.

---

## Bản đồ bộ nhớ trên FPGA (`BRAM_200K` + `VP_MIRROR`)

| Vùng nhớ | Địa chỉ VP1902 | Kích thước | Nội dung |
|---|---|---:|---|
| `APP` (BRAM) | `0xC0000000–0xC0031FFF` | 200 KiB | Firmware `.bin` (`203,504 B`, XMODEM `203,520 B`, entry `0xC0000000`) |
| `DATA` (BRAM) | `0xC0040000–0xC007FFFF` | 256 KiB | `.data`, `.bss` (`32 KiB` cửa sổ `CDP1` + `128 KiB` `2×64 KiB` `SRAM_C` bias LRU & postproc), stack (`__stack_top = 0xC0080000`, dư ~60 KiB) |
| `RESIDENT_DDR` | `0xD0000000–0xD0FFFFFF` | 16 MiB | Dành riêng cho resident monitor PDI `CAMERA READY`|
| `CH2` Pool (4 slot ISP) | `0xD1000000–0xD14AFFFF` | 4 × 1.17 MiB | 4 slot RGB888 640×640 (`0xD1000000`, `0xD112C000`, `0xD1258000`, `0xD1384000`) |
| `WORK` / `RGB_ARCHIVE` | `0xD1500000` / `0xD1600000` | 1 MiB / 1.17 MiB | `.workspace` trạng thái ISP + Native 3A và vùng archive cho `snap` / `dump rgb` |
| `NCHW` (Preprocess) | `0xD1800000–0xD1FFFFFF` | 8 MiB | Tensor input `[1,3,640,640]` INT8 NCHW (dùng `0xD1800000–0xD192BFFF`) |
| `OUT_REGION` (4-Slot `BBoxSlot`) | `0xD2000000–0xD3FFFFFF` | 4 × 8 MiB | 4 slot `BBoxSlot` (`0xD2000000`, `0xD2800000`, `0xD3000000`, `0xD3800000`): `+0x00` header 64 B, `+0x40` `BBoxRecord[0..511]` (24 B/box, tối đa `12,352 B`) |
| `NPU_WORK` | `0xD8000000–0xDBFFFFFF` | 64 MiB | `STAGE` (`0xD8000000`, 256 KiB) + `ROWSTK` (`0xD8040000`, `1,648,704 B`) + raw `reg` (`0xD8400000`, `537,600 B`) + raw `cls` (`0xD8490000`, `16,800 B`) + `pp_scratch` (`0xD84A0000`, 64 KiB) + DFC/GVU/Upsample scratch (`0xD84C0000–0xD84EFFFF`) |
| `MODEL` (`BLOB`) | `0xDC000000–0xDEFFFFFF` | 48 MiB | Model (`yolov8n_vp1902_pkg.bin`, `11,891,328 B`, `CRC32=0x104ed47d`) |
| `ARENA` | `0xDF000000–0xDFFFFFFF` | 16 MiB | Tensor Arena trung gian cho NPU (`3,276,800 B` với YOLOv8n) |

---

## Build, Pack & Audit

```bash
cd examples/RUNTIME_NPU_APP

# 1. Đóng gói & relocate CDG1 -> MDP2 (VP_MIRROR)
python3 -B tools/pack_vp1902_model.py \
  --model models/yolov8n_full_integer_quant.cdg \
  --output build/FX1_VP1902_UNIFIED/yolov8n_vp1902_pkg.bin \
  --summary build/FX1_VP1902_UNIFIED/yolov8n_vp1902_pkg.json

# 2. Xác thực độc lập gói MDP2 (CRC32, 65/65 CONST, memory map sạch, FLAG_GVU_LONG_READ)
python3 -B tools/verify_vp1902_pkg.py \
  --pkg build/FX1_VP1902_UNIFIED/yolov8n_vp1902_pkg.bin \
  --model models/yolov8n_full_integer_quant.cdg

# 3. Cấu hình, build firmware & audit ELF/BIN (BRAM_200K, 0 FPU/RVA/soft-float)
cmake --preset FX1_VP1902_UNIFIED
cmake --build --preset FX1_VP1902_UNIFIED --target audit_runtime_npu_app
```

Output: `examples/RUNTIME_NPU_APP/build/FX1_VP1902_UNIFIED/`:
- `runtime_npu_fpga_unified.bin` — firmware nạp vào APP BRAM `0xC0000000` qua XMODEM (`203,504 B`).
- `yolov8n_vp1902_pkg.bin` (và `.json`) — Model (`11,891,328 B`, `CRC32=0x104ed47d`) nạp riêng vào DDR `0xDC000000`.

### Các preset CMake khác

| Preset | Mục đích |
|---|---|
| `FX1_VP1902_UNIFIED` | Runtime hợp nhất ISP + NPU trên FPGA VP1902 (`BRAM_200K`, `VP_MIRROR`) — **mặc định** |
| `FX1_VP1902_ISRAM_48K` | Firmware probe NPU độc lập (ISRAM `0x00014000`, `<= 48 KiB`) |
| `FX1_VP1902_BRAM_200K` | Firmware probe ISP CSR độc lập (`BRAM_200K`) |
| `FX1_V3` | Preset Virtual Platform cũ (`VP_FX1_V3.0`, FreeRTOS + `.nsm`) |

---

## Triển khai lên FPGA Huins VP1902 (PDI FOX DDR3)

### Bước 1 — Nạp bitstream PDI & kích hoạt DDR3

1. Mở terminal UART `picocom` (`Terminal 1`, thay `/dev/ttyUSB0` tùy cổng):
   ```bash
   picocom -b 115200 --flow n --parity n --databits 8 --stopbits 1 \
     --send-cmd '/usr/bin/sx' --logfile uart.log /dev/ttyUSB0
   ```
2. Ở terminal khác (`Terminal 2`), nạp PDI qua Vivado Tcl rồi đóng `hw_manager` ngay để trả cáp JTAG:
   ```tcl
   open_hw_manager
   connect_hw_server -url localhost:3121
   open_hw_target
   set dev [lindex [get_hw_devices xcvp1902*] 0]
   set_property PROGRAM.FILE /home/shared/fx1_fpga/runs/profile2_ddr3_2412/m_fpt_fx1_camera_board_top.pdi $dev
   program_hw_devices $dev
   close_hw_manager
   exit
   ```
3. **Kích hoạt & chờ DDR3 training trong `Terminal 1` (`picocom`):**
   - Khi UART in: `Check FMC+03 VCCO = 1.5 V (SW194) and VTT. Press 'y' to enable DDR3.` → bấm phím **`y`**.
   - Chờ in đủ **`DDR3 BOOT OK`** (`mismatch=00000000`), **`DDR3 SMOKE OK`** (`mismatch=00000000`), và **`CAMERA READY: snap | isp status | dump thumb | load | run app | help`** rồi mới sang Bước 2.

### Bước 2 — Nạp Firmware & Model lên board

1. Trong `picocom`: gõ `load` → bấm `Ctrl-A` rồi `Ctrl-S` → nhập `runtime_npu_fpga_unified.bin` → chờ `LOAD OK`.
2. Gõ `run app` để khởi chạy firmware.
3. Kiểm tra nhanh `diag ddr` và `probe` (xem mục Bước 3 bên dưới).
4. Nếu DDR `0xDC000000` chưa có model `MDP2` (`MODEL_STATUS=NOT_LOADED`):
   - Thoát tạm `picocom` bằng **`Ctrl-A`** rồi **`Ctrl-X`** (**KHÔNG** gõ `exit` để giữ firmware đang chạy).
   - Nạp Model qua UART (`python3 -B upload_model.py`, mặc định `/dev/ttyUSB0` `115200` baud) đến khi hiện `UPLOAD_OK` và `VERIFY_OK`, rồi mở lại `picocom`.
5. Nếu chỉ rebuild firmware mà không reset board (model vẫn còn hợp lệ ở `0xDC000000`), chỉ cần gõ `exit` → `load` → gửi lại `runtime_npu_fpga_unified.bin` → `run app`.

### Bước 3 — Kiểm tra & đo hiệu năng trên UART shell

Mốc xác nhận boot thành công trên PDI `profile2_ddr3_2412`:
- `[ISP] CH2-only 640x640 RGB888 active ver=0x00010008 rev=0x00010008 @ 0xd1000000 stride=0x0012c000`
- `[PREPROC] dfc_sauria=1(...c=mini4...) ... selected=npu_dfc_sauria`
- `[UPSAMPLE] stream=192us ... selected=stream`
- `[POSTPROC] npu_hybrid=1 ... selected=npu_hybrid`
- `[NPU] boot_ok=1 opgen=1 bitstream=3 dfc_words=113 gvu_rd=32768 bram=1 tdma_sh=1 gvu_xor=1 fnv=0 ups=stream preproc=npu_dfc_sauria postproc=npu_hybrid`

```text
diag ddr       # xác nhận 0:cpu256m=PASS và ReDMA 1..4 rc=0 trên DDR3
probe          # xác nhận PROBE_ISP_OK=1 PROBE_NPU_OK=1 PROBE_BS=3 PROBE_DFC_WORDS=113 PROBE_GVU_RD=32768
test postproc  # benchmark bit-exact 4 mode postproc (0-mismatch)
infer 1        # chạy 1 frame và in telemetry pre_us / post_us / npu_ms / boxes
prof           # xem breakdown PREPROC_US, POSTPROC_US, conv/add/pool/copy/up/lut
dump bbox      # xem nội dung BBoxSlot vừa publish tại 0xD2000000..0xD3FFFFFF
stream         # chạy vòng lặp while(1) liên tục (bấm phím bất kỳ để pause)
```

*(Chụp 10 frame thực kèm vẽ BBox về server: thoát tạm `picocom` bằng `Ctrl-A` `Ctrl-X` không `exit`, rồi chạy `python3 -B capture_npu_bbox.py /dev/ttyUSB0 ./npu_capture --frames 10 --baud 230400`.)*

---

## Bảng lệnh UART Shell

| Lệnh | Chức năng |
|---|---|
| `probe` / `status` | Xem trạng thái ISP (`ver`/`rev`, `CH1=0`, `CH2_ODMA_BUF_DONE`/`FREE`, `TUNE_CH2_BUF0..3_FRAME`), NPU (`BS`, `DFC_WORDS`, `GVU_RD`) và bản đồ DDR |
| `diag ddr` | Kiểm tra CPU 256 MiB DDR3 (`0xD1A00000..0xDF000000`) và 4 đường NPU ReDMA (`SRAM`, `DDR->SRAM`, `SRAM->DDR`, `TDMA DDR->DDR`) |
| `iq` | Xem trạng thái live Native 3A & IQ IMX274 (AEC, AWB/WB, BLC, 2DNR, CNF, EE, CCM/LSC/Gamma) |
| `csi <status\|recover\|tpg on\|tpg off\|exp shr pgc>` | Kiểm tra/phục hồi link MIPI CSI-2, bật/tắt TPG, chỉnh phơi sáng IMX274 |
| `verify` | Xác thực CRC32 và lập kế hoạch workspace cho `MDP2` tại `0xDC000000` |
| `preproc <npu_dfc_sauria\|npu_sauria_gvu\|npu_sram_gvu\|npu_sram\|npu_dma\|cpu>` | Chọn đường preprocess (mặc định `npu_dfc_sauria` 1-shot DFC, 0 BRAM DMA) |
| `dfc_c <ddr\|mini\|mini4\|oc_m32\|oc_m4\|onchip>` | Chọn chế độ `START_C` cho `npu_dfc_sauria` |
| `upsample <stream\|bram\|sram\|split>` | Chọn đường thực thi `CDP_UPSAMPLE` (mặc định Q6 `stream`) |
| `postproc <npu_hybrid\|npu_n1_ddr\|cpu_bram\|cpu_only>` | Chọn đường post-processing YOLOv8n (mặc định `npu_hybrid`) |
| `postcoord <isp\|1920\|640>` / `postconf <1..99>` | Chọn hệ tọa độ BBox đầu ra (mặc định `isp`) và ngưỡng confidence `%` (mặc định `25`) |
| `bram <on\|off>` / `xor <gvu\|cpu>` / `fnv <on\|off>` / `steplog <on\|off>` | Bật/tắt DATA BRAM cho graph/postproc, chọn XOR, hash FNV-1a32 và log CSV từng step |
| `test dma` / `test postproc` | Benchmark bit-exact các đường preprocess (`64×64`) và post-processing (`empty`/`typical`/`crowded`) |
| `infer [N]` / `stream` / `prof` | Chạy `N` frame, chạy `while(1)` liên tục, và xem breakdown latency |
| `ring` / `claim [fid]` / `release <epoch> <slot> <seq>` | Kiểm tra & thao tác giao thức 4-slot `BBoxSlot` ring (`0xD2000000–0xD3FFFFFF`) |
| `archive <on\|off>` / `drawbbox` / `snap` / `dump rgb` / `dump bbox [s]` / `dump out <0\|1>` | Lưu/vẽ BBox trên ảnh RGB888, dump ảnh, `BBoxSlot` hoặc raw tensor `reg`/`cls` |
| `upload <addr> <len> <crc>` / `baud <div>` | Nạp binary vào DDR qua UART và đổi baud (`54`=115200, `27`=230400, `13`=460800) |
| `exit` | Dừng ISP sạch sẽ, trả UART về `115200` baud và quay về resident monitor `CAMERA READY` |
