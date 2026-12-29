# FX1 trên FPGA — target `FX1_FPGA`, `FX1_FPGA_SYSRAM`, `FX1_FPGA_CAM`

Hai target dùng chung BSP FX1 (`neon-mdf/arch/RISCV/Device/FTEL/FX1`) cho ảnh FPGA Ethernet của repo
`fx1_v2_fpga` (`scripts/eth`, board HUINS MFP-VP1902-S). Các giá trị riêng của ảnh FPGA nằm trong
một header, `Include/fx1/fx1_platform_fpga.h` (được `fx1/fx1_memory_map.h` include khi có
`FX1_PLATFORM_FPGA`, CMake tự định nghĩa cho cả hai target), và hai linker script
`Source/gcc/fx1_fpga*.ld.S` (+ `fx1_fpga_fast.ld.inc`). Ảnh FPGA là SoC tạm cho bring-up IP Ethernet
và sẽ còn đổi: khi có PDI mới thì sửa ở các file đó.

Từ 2026-12-09 VP không còn được phát triển; mọi kiểm thử chạy trên board.

| Target | Ảnh nằm ở | Nạp bằng | Dùng cho |
|---|---|---|---|
| `FX1_FPGA` | SYSRAM `0xC0000000`, cả ảnh ≤ **200 KiB** (cửa sổ CVA6 chạy lệnh được) | monitor (`load`, XMODEM; `run app`) | mọi example: `FX1_FreeRTOS_Smoke`, `NET_LAN`, `NET_MQTT`, `NET_TLS`, `NET_PERF` |
| `FX1_FPGA_SYSRAM` | `.text` ≤ 200 KiB trong cửa sổ, `.rodata/.data` ở SYSRAM phía trên (ảnh ≤ 1 MiB) | loader tầng 2 (`fx1_fpga_loader`) qua monitor | ảnh lớn hơn cửa sổ (vd. bản chẩn đoán của `NET_TLS`) |
| `FX1_FPGA_CAM` | như `FX1_FPGA`, cho **ảnh camera Profile 1** (FOX MIPI + ISP v1.08 + H.264 + MAC + crypto, PLIC + timer FU3: FreeRTOS), `.eth_dma` ở DDR4 | monitor camera (`CAMERA READY`, `load`/`run app`) | `NET_CAM_STREAM`, `NET_CAM_H264`, `FX1_CRYPTO_TEST` (§9) |
| `FX1_FPGA_CAM_SYSRAM` | như `FX1_FPGA_SYSRAM` trên ảnh camera Profile 1 (`.eth_dma` ở DDR4) | loader tầng 2 qua monitor camera | `NET_WEBRTC_WHIP`, `NET_CAM_WEBRTC` (§9) |
| `FX1_FPGA_CAM_DDR` | ảnh camera Profile 1 **từ PDI `profile1_crypto_1712`**: ảnh ở DDR4 `0xB0000000` (≤ 128 MiB), code "warm" chép vào cửa sổ 200 KiB, `.rodata/.data` chép vào SYSRAM, code "cold" chạy tại chỗ ở DDR4 (`fx1_fpga_ddr.ld.S`) | loader tầng 2 qua monitor camera (hoặc `load ddr`/`run ddr`) | `NET_CAM_WEBRTC` (mặc định), `FX1_CRYPTO_TEST` (§9.1) |
| `FX1_FPGA_CAM_DUAL` | ảnh camera Profile 1 với **CPU hai nhân có cache** (PDI build `PROFILE1_DUAL_CACHE=ddr`): code, dữ liệu, heap và stack đều ở DDR4 cached `0xB0000000`, chạy tại chỗ (`fx1_fpga_ddr_cached.ld.S`); bộ nhớ DMA ở DDR4 không cache | loader tầng 2 qua monitor camera (hoặc `load ddr`/`run ddr`) | `FX1_CRYPTO_TEST` (mới build), ứng dụng ngoài repo (§9.3) |

## 1. Ảnh FPGA cung cấp gì

Nguồn: `fx1_v2_fpga` dev `ea67093` (commit `ec6f44d` "[ETH] add PLIC + timer + interrupt";
`docs/interrupt_map.md`, `docs/address_map.md`, `scripts/eth/m_fpt_fx1_eth_plic.sv`,
`scripts/eth/README.md`, `scripts/eth/run_eth_bus_timing.sh`,
`camera_bringup/rtl/cv32a6_camera_200k_config_pkg.sv`, `camera_bringup/rtl/m_fpt_fx1_camera_fpga_top.sv`),
PDI `/home/shared/fx1_fpga/runs/eth_irq_timer_0912/fx1_eth.pdi`, và đo trên board ngày 2026-12-09 bằng
`tools/fx1_fpga/probe` (§2).

| Hạng mục | FPGA (PDI `eth_irq_timer_0912`) |
|---|---|
| CPU | CVA6 RV32 `misa=0x40001126` (I M C, F, B), **không có A**, không cache, không Zicntr (`rdtime` trap), 100 MHz, 1 hart |
| Ngắt | **PLIC FU3** → MEIP (chỉ nguồn ID 6 = Ethernet MAC được nối), **timer FU3** → MTIP; MSIP buộc 0; không có CLINT (`0x02000000` lỗi bus) |
| Thời gian | `mcycle` 100 MHz (`FX1_MTIME_HZ`); tick FreeRTOS từ timer FU3 |
| Chạy lệnh được | ISRAM `0x00010000` 64 KiB (monitor dùng tới `0x11760`) và SYSRAM `0xC0000000`–`0xC0031FFF` (200 KiB) |
| DSRAM | `0x01000000` 64 KiB; app dùng `0x01004000`..`0x0100BFFF` (stack main + stack ngắt FreeRTOS) |
| SYSRAM | `0xC0000000` **4 MiB** BRAM, CPU và Ethernet DMA cùng địa chỉ |
| DDR4 | `0xD0000000` 256 MiB, chỉ dữ liệu |
| UART0 | 16550, `0x040E0000`, bước 4 byte, 115200 8N1 do monitor đặt; ngắt không nối |
| Ethernet MAC | `0x08400000`, AXI 64 bit (`ETH_DMA_BUILDCFG = 0x29AC2406`), DMA dùng địa chỉ hệ thống |
| Monitor | `eth>`; `load` nạp ≤ 200 KiB vào `0xC0000000`, `run app` gọi byte đầu; app trả về → `FX1 APP EXIT <verdict>` |

Đo bằng probe (2026-12-09):

- SYSRAM đọc/ghi đúng tới `0xC03FF000`, `0xC0400000` lỗi bus (`mcause 0x13`); DDR4 đọc/ghi đúng.
- Chạy lệnh: `0xC0031FF8` chạy; `0xC0032000`, `0xC0100000`, DSRAM: `mcause 1`; ISRAM `0x1C000` chạy.
- Tốc độ (không cache): vòng lệnh nén 3.2 chu kỳ/lệnh từ ISRAM, **7.4 chu kỳ/lệnh từ SYSRAM**.
- PLIC FU3: priority và threshold 5 bit (`0x1F`); thanh ghi tới `+0x118`, phần còn lại của cửa sổ trả
  SLVERR. ETH tiêm ngắt (`ETH_INT_INJ`) → pending bit 5 → MEIP → claim 6 → complete; trễ ~1100 chu kỳ.
- Timer FU3: ID `0x72130200`; 1 kHz: 102 ngắt trong 102 ms, chu kỳ 99 999 chu kỳ, không ngắt giả.

## 2. PLIC và timer FU3

**PLIC** (`0x0C000000`, một context = hart 0 M-mode; nguồn ID n dùng bit n−1):

| Thanh ghi | Offset | Ghi chú |
|---|---|---|
| Pending | `0x000` | bit n−1 |
| Trigger type | `0x004` | bit n−1: 1 edge, 0 level (BSP xoá bit khi enable) |
| Priority nguồn n | `0x004 + 4·n` | 0..31; ETH (ID 6) ở `0x01C` |
| Enable | `0x088` | bit n−1 |
| Threshold | `0x08C` | nguồn có priority > threshold mới ngắt |
| Claim / complete | `0x090` | đọc = claim, ghi ID = complete |

Một nguồn level đã vào gateway thì còn pending tới khi được claim, kể cả khi đường ngắt đã hạ.
BSP: `fx1_plic_*` (`Source/fx1_fw.c`, nhánh `FX1_HAS_PLIC_FU3`); API trả `fx1_plic_pending()` theo bit
n như layout SiFive.

**Timer** (`0x0C000200`, clock 100 MHz; trường CTRL lấy từ netlist FU3 `m_ftel_timer_csr`, hành vi đo):

| Thanh ghi | Offset | Ghi chú |
|---|---|---|
| CTRL | `0x00` | [0] EN, [1] MODE (1 = nạp lại khi CNT = LOAD, 0 = chạy tự do tới 2^32), [3:2] CAP_EDGE, [4] CAP_EN, [5] CMP_EN, [7:6] CMP_MODE |
| PSC | `0x04` | 8 bit: đếm ở clock/(PSC+1) |
| LOAD | `0x08` | chu kỳ = (PSC+1)·(LOAD+1) clock |
| CNT | `0x0C` | đếm lên, **ghi được**; EN = 0 hoặc ghi LOAD không xoá CNT |
| CMP, CAP | `0x10`, `0x14` | |
| STATUS | `0x18` | W1C: [0] OVF, [1] CAP, [2] CMP, [3] CAP_OVR |
| IER | `0x1C` | cùng bit; IRQ mức nối thẳng MTIP |
| DMAEN, ID, CMDSTAT | `0x20`, `0x24`, `0x28` | `+0x2C..+0x3C` trả SLVERR |

Ghi thanh ghi đi qua mailbox sang miền clock của core trong một lần truy cập APB (CMDSTAT.BUSY chưa
từng thấy bật). Khởi động tick (`fx1_tick_timer_start`): CTRL = 0, PSC = 0, LOAD = 100 MHz/rate − 1,
**CNT = 0**, STATUS = W1C, IER = OVF, CTRL = EN|MODE. Ack trong ISR: W1C STATUS.OVF rồi chờ (có giới
hạn) tới khi STATUS đọc lại 0, để MTIP đã hạ trước `mret`.

## 3. Bố trí ảnh

`FX1_FPGA` (`Source/gcc/fx1_fpga.ld.S`):

| Section | Nơi | Ghi chú |
|---|---|---|
| `.text`, `.rodata`, `.data` | cửa sổ `0xC0000000`, cả ảnh ≤ 200 KiB | monitor nạp nguyên vẹn, không copy |
| `.fast` | ISRAM `0x14000`..`0x1FFFF` (48 KiB), mang theo sau `.data` | start-up chép vào ISRAM trước `main` |
| `.bss` (gồm heap FreeRTOS) | SYSRAM `0xC0032000`.. | xoá ở start-up |
| `.eth_dma` | SYSRAM, căn 4 KiB | descriptor + buffer Ethernet: 64 descriptor mỗi ring trên FPGA (`FX1_ETH_RING`, VP 16), header ring của `neon_rtp` |
| frame buffer | DDR4 `FX1_FPGA_FRAME_BUF_BASE` (`0xD0000000`, 32 MiB) | ngoài mọi vùng linker: slot frame camera/ISP, video (`neon_rtp`) |
| stack | DSRAM `0x01004000`..`0x0100C000` | 32 KiB; FreeRTOS dùng lại làm stack ngắt (`__freertos_irq_stack_top`) |

`.fast` (`Source/gcc/fx1_fpga_fast.ld.inc`): code nóng chạy nhanh hơn 2.3 lần ở ISRAM: `memcpy/memset`
của BSP, mbedTLS bignum/bignum_core/ECP/ECP curves/RSA/SHA-256 (handshake TLS), và hàm gắn
`__attribute__((section(".fast")))`. Lời gọi giữa cửa sổ và ISRAM không rút gọn được (auipc+jalr):
không đưa hàm save/restore của libgcc vào (làm `NET_TLS` to thêm 7.5 KiB).
App có thể thêm macro riêng cho linker script bằng biến CMake `NEON_MDF_FX1_LINKER_DEFINES` (đặt trước
`include(project.cmake)`, `cmake/fx1.cmake`). `FX1_FPGA_FAST_TLS_PK_IN_WINDOW`: bignum/ECP/ECP curves/RSA của mbedTLS
(chỉ chạy lúc handshake) nằm lại cửa sổ, `bignum_core` và SHA-256 vẫn ở ISRAM; `NET_CAM_WEBRTC` dùng để nhường ISRAM
cho chủ camera + 3A + đường TX Ethernet (giải phóng ~10 KiB).

`FX1_FPGA_SYSRAM` (`Source/gcc/fx1_fpga_sysram.ld.S`): `.text` trong cửa sổ, `.rodata/.data/.fast(LMA)`
ở SYSRAM `0xC0032000`.., ảnh ≤ `FX1_FPGA_SYSRAM_IMAGE_SIZE` (1 MiB); `.bss` từ `0xC0100000`.

Cả hai dùng `-Os` (`MinSizeRel`) và `-msave-restore`. Start-up (`startup_FX1.S`, nhánh FPGA) lưu
`ra/sp/gp/tp/s0..s11/mtvec/mstatus/mie` của monitor; `fx1_pass/fx1_fail`/trap mặc định tắt timer, tắt
mọi nguồn PLIC, khôi phục chúng rồi trả verdict (`0x00005555` = pass, `(code << 16) | 0x3333` = fail).
App không đụng vùng của monitor (ISRAM < `0x14000`, DSRAM < `0x01004000` và ≥ `0x0100C000`) nên nạp
app tiếp không cần reset board.

### Loader tầng 2

`fx1_fpga_loader` (`Source/fpga/fx1_fpga_loader.{S,c,ld.S}`, 1.6 KiB, build cùng mọi app FPGA thành
`build/<preset>/neon-mdf-build/fx1_fpga_loader.elf`): monitor nạp nó vào `0xC0000000`; stub đầu ảnh chép
thân loader vào ISRAM `0x14000` và chạy ở đó, nên ảnh được dùng cả cửa sổ. Loader in
`FX1 LOADER READY`, nhận `"FX1L" address size entry crc32`, kiểm vùng (SYSRAM, DDR4, ISRAM phía trên
loader), **gọi thử 2 lệnh đặt tại entry** (trap → `ERR exec mcause=…`), nhận ảnh theo khối 1 KiB
(≈ 11 KiB/s), kiểm CRC32 rồi nhảy vào với thanh ghi của monitor.

## 4. FreeRTOS trên FPGA

- `cmake/freertos.cmake`: `FX1_FPGA*` dùng port `GCC_RISC_V_GENERIC` + `RISCV_no_extensions`
  (`portasmHAS_MTIME = 0`), không lưu FPU (ABI ilp32, `NEON_MDF_FREERTOS_HAS_FPU = 0`).
- `rtos/port/fx1/neon_freertos_fx1.c`: `vPortSetupTimerInterrupt()` khởi động timer FU3 theo
  `configTICK_RATE_HZ` và bật MTIE|MEIE; `freertos_risc_v_application_interrupt_handler()`: mcause 7 →
  `fx1_tick_timer_ack()` rồi `xTaskIncrementTick()` (STATUS = 0 là ngắt giả, không đếm), mcause 11 →
  claim PLIC, ISR đã đăng ký (`NEON_FX1_IRQ_Register`), complete, `portYIELD_FROM_ISR`.
- `FreeRTOSConfig.h` của app: khi `FX1_HAS_TICK_TIMER`, `configMTIME_BASE_ADDRESS = 0`,
  `configMTIMECMP_BASE_ADDRESS = 0`, `configCPU_CLOCK_HZ = FX1_TICK_TIMER_HZ`, không định nghĩa
  `configISR_STACK_SIZE_WORDS` (ngắt chạy trên stack main ở DSRAM). Xem `examples/*/Inc/FreeRTOSConfig.h`.
- Không có lệnh atomic: `fx1_libc.c` cung cấp `__atomic_*_4` bằng cách che ngắt (một hart).

## 5. Build và chạy

```bash
. scripts/env/env.sh                                     # ở gốc workspace fx1-driver
cd "$SDK_ROOT/examples/NET_TLS"
cmake --preset FX1_FPGA
cmake --build --preset FX1_FPGA                          # build/FX1_FPGA/<app>.elf (+ .bin)
cmake --build --preset FX1_FPGA --target run-fpga        # nạp + chạy + log build/FX1_FPGA/fpga/console.log
# hoặc trực tiếp:
neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py info
neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py run build/FX1_FPGA/net_tls.elf
# ảnh lớn hơn cửa sổ (FX1_FPGA_SYSRAM):
neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py run build/FX1_FPGA_SYSRAM/net_tls.elf \
    --loader build/FX1_FPGA_SYSRAM/neon-mdf-build/fx1_fpga_loader.elf
```

`fx1_fpga_uart.py` (chỉ cần pyserial): cổng mặc định `$FX1_FPGA_UART`, nếu không thì CP2102N của board
trong `/dev/serial/by-id` (đã đổi từ `/dev/ttyUSB0` sang `ttyUSB2` trên máy lab); **từ chối chạy (mã 4)
khi một tiến trình khác có tên cổng trong dòng lệnh** (board dùng chung, ví dụ công cụ stream H.264 của
nhóm khác; `--force` để bỏ qua; nhưng không thấy được một ảnh khác đang chạy mà không ai mở cổng); đánh thức `eth>`,
`load`, XMODEM-CRC 128 byte, `run app`, in console, dừng ở `FX1 APP EXIT`; mã thoát 0 khi pass. Ảnh
200 KiB nạp trong khoảng 24 s. PDI cũ (cửa sổ 48 KiB ở `0x14000`): `--app-base 0x14000 --app-max 49152`.

Hồi quy cả bộ trên board: `scripts/fpga/fpga_regress.sh` của workspace (hoặc
`scripts/env/verify.sh neon-fpga-build fpga-run`).

App có cấu hình riêng cho một target thì giữ `sdkconfig.<TARGET>` cạnh `sdkconfig`
(`cmake/kconfig.cmake`): `NET_TLS` dùng `sdkconfig.FX1_FPGA` (EMQX, IP tĩnh lab, FreeRTOS).

### Nạp lại PDI

Board dùng chung với các nhóm khác: chỉ nạp khi board rảnh. PDI nạp qua JTAG không giữ khi tắt nguồn.
hw_server của máy lab là 2025.1, nên dùng Vivado 2025.1 (Vivado 2025.2 báo
"Cannot support older hw_server version 2025.1"):

```tcl
# . /opt/xilinx/2025.1/Vivado/settings64.sh; vivado -mode batch -source prog_eth.tcl
open_hw_manager
connect_hw_server -url localhost:3121
open_hw_target
set dev [lindex [get_hw_devices xcvp1902*] 0]
set_property PROGRAM.FILE /home/shared/fx1_fpga/runs/eth_irq_timer_0912/fx1_eth.pdi $dev
program_hw_devices $dev        ;# "DONE bit: HIGH", rồi prompt eth> trên UART0
```

Cùng việc đó bằng một lệnh: `neon-mdf/tools/fx1_fpga/fx1_fpga_program.sh <file.pdi>` (Vivado 2025.1, `VIVADO` và
`HW_SERVER` đổi được mặc định).

## 6. Ethernet trên ảnh này

- `neon_net` mặc định chạy FreeRTOS: tcpip thread là chủ driver `neon_eth`; ngắt MAC (PLIC ID 6,
  priority 2) chỉ gọi `neon_eth_irq_handler()` và gửi một message vào mailbox tcpip để chạy
  `neon_eth_process()`. Bare metal (`CONFIG_NEON_MDF_NET_NO_SYS=y`, dò liên tục) vẫn build được.
- Lớp altcp TLS (mbedTLS 3.6) dùng được ở cả hai chế độ: ở FreeRTOS, MQTT/HTTP client (raw API) chạy
  trong tcpip thread, task của app gọi raw API dưới `LOCK_TCPIP_CORE()`; handshake TLS chạy trong tcpip
  thread nên stack tcpip 16 KiB (`CONFIG_NEON_MDF_NET_TCPIP_STACK_BYTES`).
- TX zero-copy: `neon_eth_transmit_ref()` cho một frame tối đa 4 mảnh ở bộ nhớ của người gọi (mỗi mảnh
  một descriptor, FS…LS, OWN bật từ cuối về đầu theo MAS Table 9-4); bộ nhớ thuộc DMA tới khi
  `neon_eth_get_tx_retired()` vượt ticket (descriptor bị bỏ khi stop/recover cũng tính là đã nhả).
  `neon_rtp` (video RFC 4175 từ slot DDR4, `examples/NET_RTP_RAW`) dùng đường này.
- PHY VSC8531-02 port 1 đã rework sang RMII, unmanaged, MDIO địa chỉ 0. Monitor của PDI này đã ghi
  `ETH_CTRL = 0x9` (MDIO nhả reset, `58a2334`).

## 7. Kết quả trên board (2026-12-09, PDI `eth_irq_timer_0912`)

| App | Kết quả |
|---|---|
| `tools/fx1_fpga/probe` | PASS (§1) |
| `FX1_FreeRTOS_Smoke` | 27/27: preemption không yield, tick 1 kHz (1000 tick = 1.0003 s mcycle), PLIC/ETH IRQ 202 lần mỗi lần một ISR |
| `NET_LAN` (FreeRTOS) | 7/7: link 100 Mbps, ping gateway `.10` 4/4 và peer `.56` 4/4 (RTT đo ~1 ms, độ phân giải tick) |
| `NET_MQTT` (FreeRTOS) | 10/10 với broker.emqx.io:1883: CONNECT 567 ms, PUBLISH QoS 1 ×3 nhận lại 0.19–0.40 s |
| `NET_TLS` (FreeRTOS) | 14/14: HTTPS GET assets.emqx.com 200 (1338 byte, 3.98 s), **MQTTS broker.emqx.io:8883** CONNECT 4.79 s, PUBLISH QoS 1 ×3 nhận lại 0.21–0.42 s |
| `NET_PERF` (bare metal) | 7/7, TCP qua PHY loopback 7.4 Mbit/s (9.4 trên PDI cũ khi code ở ISRAM) |
| `NET_RTP_RAW` | chưa chạy trên board (board bận); công cụ host đã thử trên localhost |

Ghi chú TLS:

- CA của EMQX (`DigiCert Global Root CA`) tự ký bằng sha1WithRSA: cần `MBEDTLS_SHA1_C` để parse
  (profile kiểm tra mặc định vẫn từ chối SHA-1 trong chuỗi).
- Khi crypto chạy từ SYSRAM, handshake với broker mất ~6.9 s và broker đóng TCP trước khi xong
  (lwIP ERR_ABRT); đưa bignum/ECP/RSA/SHA-256 vào ISRAM (`.fast`) còn 4.8 s.
- HTTPS phải gọi theo tên (`httpc_get_file_dns`): CDN trả 403 khi header `Host` là địa chỉ IP.

## 8. Hạn chế và việc cần phía FPGA

- **Cửa sổ chạy lệnh 200 KiB rất sát**: `NET_TLS` = 194 KiB (dư 6 KiB, đã bỏ phần TLS server). Đề nghị
  mở `ExecuteRegionLength` của SYSRAM lên 4 MiB (CPU không cache nên không có vấn đề đồng bộ). Ảnh lớn
  hơn: target `FX1_FPGA_SYSRAM` (chỉ `.text` bị giới hạn).
- Không cache: code ở SYSRAM chậm hơn ISRAM 2.3 lần; I-cache sẽ tăng tốc toàn bộ.
- Không lệnh atomic (RVA = 0), không ngắt UART, PDI mất khi tắt nguồn.

## 9. Ảnh camera — target `FX1_FPGA_CAM`

PDI `/home/shared/fx1_fpga/runs/profile1_crypto_1512/m_fpt_fx1_camera_board_top.pdi` (2026-12-16, target
`live-profile-1` của `fx1_v2_fpga/camera_bringup`, dev `d5a3461`; `ISP_BRINGUP.md` "Profile 1 with FOX D-PHY and
MIPI", `docs/address_map.md`, `docs/interrupt_map.md` "Live Profile 1"): IMX274 → FOX D-PHY/CSI-2 (200 MHz) → FOX
ISP v1.08 (100 MHz) → I420 trong DDR4 → SISLAB H.264 (200 MHz) → MAC FTEL (100 MHz), thêm AES-128-GCM, ChaCha20,
ECDSA P-256, SHA-256 trên bus CPU. Giá trị riêng của ảnh: `Include/fx1/fx1_platform_fpga_camera.h` (được
`fx1_platform_fpga.h` include khi có `FX1_FPGA_PROFILE_CAMERA`; CMake định nghĩa cho target này).

| Khác với ảnh Ethernet | Ảnh camera Profile 1 |
|---|---|
| PLIC `0x0C000000`, timer `0x0C000200` | **có**, cùng layout FU3 (probe 2026-12-16: timer ID `0x72130200`, ngắt reload 1 kHz trên MTIP; MAC inject → claim ID 6 trên MEIP) → FreeRTOS. Nguồn PLIC: AES 3, **ISP 4**, **H.264 5**, MAC 6, ChaCha20 7, ECDSA 8, SHA 9 (`FX1_FPGA_IRQ_*`; ISP khác VP `FX1_IRQ_ISP` = 3) |
| DDR4 | `0x80000000`–`0xBFFFFFFF` (1 GiB); `0xD0000000` lỗi |
| DMA của MAC | chỉ tới DDR4 (không tới SYSRAM): linker đặt `.eth_dma` ở `FX1_FPGA_ETH_DMA_BASE` `0xA0000000` (1 MiB) |
| `ETH_DMA_AXI_CFG` | phải là `0x33` (bufferable + modifiable): reset = 0 thì upsizer 32→512 bit trước DDR4 cắt burst, DMA đọc nhầm DES1 (team FPGA đo 2026-12-01); driver ghi trước `eth_init` (`FX1_ETH_DMA_AXI_CACHE`) |
| Descriptor | ở DDR4: driver đọc lại word descriptor cuối trước OWN và OWN của FS trước doorbell (`eth_drv.c`, mọi platform); trên ảnh camera còn đọc lại **từng** word descriptor (`FX1_ETH_DESC_READBACK`, như `fx1_v2_fpga fw/net_rtp/fx1_eth.c`) |
| ISRAM (`.fast`) | thêm đường TX Ethernet (`neon_eth`, `fx1_eth`, `eth_drv`) và chủ ISP (`cam_isp`, backend/stats/IRQ ISP), ~45 KB / 48 KB (`fx1_fpga_fast.ld.inc`, chỉ khi `FX1_FPGA_PROFILE_CAMERA`); monitor kết thúc ở `0x139D0` |
| ISP | ODMA dùng 4 index theo thứ tự xoay vòng và **chờ** ở index phần mềm còn giữ; luồng sensor không chờ được → mất pixel (`SHORT_LINE`). Giữ frame lâu thì trỏ index sang buffer khác (pool trong `NET_CAM_STREAM/Src/cam_isp.c`) |
| Camera | FOX CSI-2 RX v1.2 `0x08100000`, I2C sensor `0x08101000`, GPIO sensor `0x08102000`, monitor camera / delay XPHY `0x08201000`; app tự reset sensor (XCLR) và cấu hình CSI (như `examples/FX1_MIPI_ISP_UART`) |
| Monitor | firmware thường trú `camera_live_probe.c`: khởi tạo sensor/CSI/ISP lúc boot, in `CSI LIVE CHECK/PASS` mỗi giây; trả `CAMERA READY: snap \| dump thumb \| load \| run app \| help` cho lệnh lạ (115200 Bd); cùng loader XMODEM, app ≤ 200 KiB ở `0xC0000000` |

Bản đồ DDR4 (giống app stream của team FPGA): reference H.264 `0x80000000` (16 MiB), NAL `0x81000000`
(2 × 8 MiB), frame buffer ISP `0x90000000` (`FX1_FPGA_FRAME_BUF_*`, 32 MiB = 8 × 4 MiB, pool dùng 7),
`.eth_dma` `0xA0000000`. ISP `0x08210000`, H.264 `0x08300000` (`FX1_FPGA_H264_CLOCK_HZ` 200 MHz), crypto
`0x08600000`–`0x08670FFF` (`FX1_FPGA_AES_*`, `FX1_FPGA_CHACHA_CSR_BASE`, `FX1_FPGA_ECDSA_CSR_BASE`, `FX1_FPGA_SHA_*`).

```sh
cd neon_mdf/examples/NET_CAM_STREAM          # hoặc NET_CAM_H264
cmake --preset FX1_FPGA_CAM && cmake --build --preset FX1_FPGA_CAM
cmake --build --preset FX1_FPGA_CAM --target run-fpga    # stream 120 s rồi gửi phím dừng (--stop-after-s)
```

Hai example chạy FreeRTOS (tick timer FU3 1 kHz; `FreeRTOSConfig.h` chung ở `NET_CAM_STREAM/Inc`), dùng chung chủ
camera (`cam_isp.c`: task `cam_isp` theo ngắt ISP + task `cam_3a`; `cam_mipi.c`), task RTP `cam_tx` (đẩy gói dưới
`LOCK_TCPIP_CORE()`, trả buffer theo ticket TX) và console qua ring (`cam_log.c`):
- `NET_CAM_STREAM`: frame I420 1080 gốc của ISP, RFC 4175 framing, port 5006, trần 90 Mbit/s (CPU đạt ~52,
  ~2 frame/s).
- `NET_CAM_H264`: H.264 1920x1072 (ISP crop), RFC 6184, port 5004; task `cam_enc` ngủ chờ ngắt encoder
  (`neon_video_enc_config_t.irq_arm/irq_wait`), ~9.4–9.9 frame/s (encoder 103 ms/frame), CPU rảnh ~75 %.
- Ngắt TX của MAC được gộp (`neon_eth_config_t.tx_coalesce_frames/us` = 128 / 2 ms): ~40 ngắt/s thay vì một ngắt
  mỗi gói.
- `NET_CAM_WEBRTC` (target `FX1_FPGA_CAM_SYSRAM`): cùng chủ camera và `cam_enc` của `NET_CAM_H264`, nhưng access unit
  đi qua `neon_webrtc` (WHIP tới MediaMTX, DTLS 1.2, SRTP AES-128-GCM trên engine AES-GCM) với timestamp lúc chụp;
  task `cam_whip` thay cho `cam_tx`. Build vừa sát cả hai vùng chạy lệnh (`.text` 199.7/200 KiB, `.fast` 46.8/48 KiB:
  mbedTLS cắt còn DTLS server, không DNS). Board 2026-12-16: PASS có video (sau khi tắt/bật nguồn board để luồng MIPI
  chạy lại), 1920x1072, ~2–7 frame/s, ~1.5 Mbit/s: CPU kín ở ~165 gói SRTP/s (engine AES-GCM ~1.6 ms + lwIP ~1.25 ms
  mỗi gói). 2026-12-17: gửi UDP thẳng xuống driver ETH (0.42 ms/gói) + gửi theo NAL unit (patch libpeer 0009): chế độ
  benchmark không camera (`CAM_WEBRTC_SYNTHETIC`) đạt 10 frame/s (giới hạn encoder), 270 gói/s; xem
  `docs/md/net/cam_webrtc.md`.

Máy nhận dùng `neon-mdf/tools/rtp/` (`rtp_play_h264.sh`, `rtp_play_raw.sh`, hoặc `rtp_h264_rx.py`,
`rtp_raw_rx.py --format i420 --height 1080`). Nạp PDI: `fx1_fpga_program.sh` với PDI camera (board dùng chung: chỉ
nạp khi rảnh); app stream chạy tới khi có phím: `fx1_fpga_uart.py run <elf> --detach-s 20` để chạy tiếp,
`fx1_fpga_uart.py stop` để dừng. Hướng dẫn nhanh từng bước (cho nhóm ISP): `guide/FX1_CAM_STREAM_QUICKSTART.md`.

### 9.1 PDI `profile1_crypto_1712` (2026-12-17)

PDI `/home/shared/fx1_fpga/runs/profile1_crypto_1712/m_fpt_fx1_camera_board_top.pdi` (fx1_v2_fpga `dev` `9d56017`),
khác PDI 1512 ở ba điểm (probe `tools/fx1_fpga/probe` 2026-12-17, PASS):
- **DDR4 `0xB0000000`–`0xBFFFFFFF` chạy lệnh được** (`e697a3e`), không cache: 18.9 cycle/lệnh, so với 8.0 ở cửa sổ
  SYSRAM và 3.2 ở ISRAM. Đọc DDR4 chậm hơn SYSRAM ~40 %, ghi như nhau. `MON(+0x38)` bit 0 = DDR đã calibrate. Monitor
  có thêm `load ddr` / `run ddr`; loader tầng 2 cũng nạp được vào đây. Target `FX1_FPGA_CAM_DDR` chia code làm ba
  tầng: `.fast` (ISRAM) → cửa sổ (warm) → DDR4 (cold: `FX1_FPGA_DDR_COLD_FILES` trong `fx1_fpga_fast.ld.inc`, cùng
  các hàm `.text.cold/.unlikely/.startup`).
- **AES-GCM có DMA** (`d82c4f7`): controller VLSIT `0x08630000` (`FX1_FPGA_AES_DMA_CSR_BASE`, 2 kênh, ngắt không nối),
  AXI manager chỉ tới cửa sổ DDR4 `0xA1000000`–`0xA1FFFFFF` (`FX1_FPGA_AES_DMA_WINDOW_*`, section `.aes_dma`
  NOLOAD trong mọi linker script camera) và FIFO AES. Driver: `NEON_AES_GCM_DATA_DMA`
  (`CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA`; **phải tắt cho PDI 1512**, ở đó truy cập controller gây trap). Gói 1200 B:
  18.9k cycle tại chỗ, so với 121.5k qua cửa sổ AXI.
- Frame guard CSI→ISP (`699bf64`): luồng camera không còn đứng sau khi app khởi động lại sensor.
- ECDSA vẫn băm lại đầu vào như PDI 1512 (input kind MESSAGE).

`NET_CAM_WEBRTC` trên PDI này (target `FX1_FPGA_CAM_DDR`, camera thật): PASS, ~9.8 frame/s (giới hạn encoder),
350 gói SRTP/s, GCM 0.30 ms/gói bằng DMA tại chỗ (gói RTP dựng trong `.aes_dma`, libpeer patch 0010). Chi tiết:
`docs/md/net/cam_webrtc.md` §6, `docs/md/crypto/fx1_crypto_drivers.md` §8 (superproject).

### 9.2 PDI `profile1_1812` (2026-12-18)

PDI `/home/shared/fx1_fpga/runs/profile1_1812/m_fpt_fx1_camera_board_top.pdi` (fx1_v2_fpga `dev` `67d3463`: chỉ thêm
xử lý tham số `u_ec` của IP chữ ký mới; bản đồ bộ nhớ, DDR exec, AES DMA như PDI 1712). Hai IP đổi:
- **ECDSA bỏ băm nội bộ** (fx1-ip `digital_signature` `dev` `14674c6`): ở dạng prehash, các bước băm của ROM ECDSA
  (e và h1 của RFC 6979) đọc thẳng 32 byte ở `OFF_MSG` làm digest → e = input (`NEON_ECDSA_INPUT_DIGEST`); ký/verify
  ECDSA dạng khác bị từ chối (`ERR.OPUNS`). Driver tự dò kiểu đầu vào khi init (Kconfig choice
  `NEON_MDF_DRIVER_ECDSA_INPUT`, mặc định `_AUTO`: một chữ ký KAT RFC 6979 A.2.5), nên cùng một firmware chạy đúng
  trên PDI 1512/1712 (MESSAGE) và 1812 (DIGEST); `neon_tls` chỉ dùng engine khi kiểu là DIGEST (ký + verify P-256 cho
  TLS/DTLS, mutex riêng).
- **ISP** (ip-dev `fox_isp` nhánh `hcmut` `b4ea050`, Phuongnn; VER_ID vẫn `0x00010008`): CH0/CH1 vẫn I420 planar, layout
  không đổi. Khi CH2 RGB bật cùng một kênh YUV (`OUTPUT_ENABLE` 5/6/7) mà cả 4 slot RGB đang bị giữ, frame chỉ ra kênh
  YUV (`CH2_DROP_COUNT` `0x3494`), video không bị chặn; DMA RGB lấy slot FREE thấp nhất khi slot vòng bị giữ.
  Stream sống CH1 chính + DROP: thiếu slot CH1 thì bỏ cả frame vào (`CH1_NO_BUF_DROP_COUNT` `0x3294`);
  `CH1_SLOT_CTRL.FLEX` (`0x327C`, mặc định 0, backend Neon cần 0). Sửa khóa grant AXI ghi theo AWVALID (lỗi drop
  frame). Thanh ghi: `Include/fx1_isp/fx1_isp_csr_ext.h` (ngoài bank sinh tự động; RTL cũ đọc ra 0). Backend ISP
  đưa `ch2_drops` / `ch1_no_buf_drops` vào `neon_isp_hw_snapshot_t` (chỉ đọc ở chế độ CH1/CH2). Các app camera chỉ
  dùng CH0 → không phải đổi.

Board 2026-12-18: probe PASS (bản đồ như PDI 1712: SYSRAM 4 MiB, DDR4 `0xB0000000` chạy lệnh, AES DMA M2M 4 KiB 5680
cycle, timer 1 kHz, PLIC ETH ID 6; ECDSA VERSION `0x00010000`). `FX1_CRYPTO_TEST` 87/87 trên `FX1_FPGA_CAM` và
`FX1_FPGA_CAM_DDR`: init dò ra **DIGEST** (16.8 ms), KAT khớp RFC 6979, ký 16.7 ms / verify 31.8 ms. `NET_CAM_H264`
(camera thật, 60 s): ~9.8 frame/s (encoder 102 ms), ISP ~30 frame/s, `isp_drop` 0, `isp_fault` 0, `isp_stream_err` 0,
CRC CSI 0, exit PASS. `NET_WEBRTC_WHIP` → MediaMTX qua USB-Eth: PASS, toàn bộ ECDSA của DTLS chạy trên khối (ký 2, verify 1,
phần mềm 0; verify CertificateVerify SHA-384 của pion lấy 256 bit trái của hash), kết nối 3.47 s (5.3 s ở PDI 1512).
Kiểm lại hai example camera theo `guide/FX1_CAM_STREAM_QUICKSTART.md` (PDI nạp lại 18:39, máy dev nhận qua USB-Eth):
`NET_CAM_H264` ~9.7 frame/s, 1119 AU trong 120 s không mất gói, giải mã không lỗi; `NET_CAM_STREAM` ~2.1 frame/s,
~54 Mbit/s, 123 frame I420 đủ trong 60 s; 8 lần chạy liên tiếp không nạp lại PDI đều `link_restarts` 0, exit PASS.

### 9.3 PDI `profile1_dualcpu_ddr4_2212`: CPU hai nhân có cache (2026-12-22)

PDI `/home/shared/fx1_fpga/runs/profile1_dualcpu_ddr4_2212/m_fpt_fx1_camera_board_top.pdi`; tài liệu của nhóm FPGA:
fx1_v2_fpga `dev` `4a57044` `camera_bringup/PROFILE_1_DUAL.md`. Bản đồ địa chỉ và ngắt như PDI 1812. Khác:
- 2 × CVA6 100 MHz, L1 I$ 16 KiB / D$ 32 KiB write-back mỗi hart, L2 256 KiB chung. Ứng dụng chỉ chạy trên hart 0: firmware
  boot cho hart 1 ngủ, mọi ngắt của hart 1 nối 0 trong RTL (`FX1_NUM_HARTS` vẫn 1).
- CPU cache **một** vùng, chọn lúc build PDI, không coherent với DMA. PDI này là bản `ddr`: `0xB0000000..0xBFFFFFFF`
  → target `FX1_FPGA_CAM_DUAL`. Bản `boot` thì dùng `FX1_FPGA_CAM_DDR`. Probe in `P cached_region`.
- Quy tắc: buffer thiết bị đọc/ghi phải ở DDR4 dưới `0xB0000000` (`.eth_dma`, `.aes_dma`, vùng ISP/H.264). Driver ETH từ
  chối con trỏ zero-copy vào vùng cached (`FX1_ETH_DMA_SIZE`). Không cần `cbo.*` khi giữ quy tắc này.

Probe trên board 2026-12-22 (PASS), cycle:

| | CPU 2212 | CPU một nhân (1712) |
|---|---|---|
| Lệnh từ DDR4 `0xB0000000` | 1.04 / lệnh | 18.9 / lệnh |
| Lệnh từ ISRAM / SYSRAM | 10.6 / 15.4 | 3.2 / 8.0 |
| Đọc 4 KiB lần hai: DDR4 cached / cửa sổ DMA `0xA1000000` | 3 081 / 49 942 | — |
| `fence iorw, iorw` / `fence.i` | ~11 / ~86 000 | — |

Code chạy từ ISRAM/SYSRAM **chậm hơn** CPU cũ: các target khác chạy được nhưng chậm hơn trên PDI này.

**Lỗi còn mở (2026-12-23):**
- **Treo cứng, đã tái hiện** (không còn UART, ngắt tick cũng ngừng, không có exception; phải nạp lại PDI). Bài lặp `cam_open()` →
  bật mạng → tắt mạng → `cam_close()` treo 3/3 lần chạy trên PDI 2212:

  | Bố trí ảnh | Camera lúc boot | Treo ở |
  |---|---|---|
  | `FX1_FPGA_CAM_DUAL` (cached) | lỗi | vòng 8, trong `cam_open()`: đang cấu hình ISP hoặc nạp bảng IQ |
  | `FX1_FPGA_CAM_DUAL` (cached) | tốt | vòng 1, camera đang phát, MAC vừa khởi động |
  | `FX1_FPGA_CAM_DDR` (SYSRAM/ISRAM) | lỗi | vòng 35, trong `cam_open()`: đang cấu hình ISP (`FX1_SETUP_REST`) |

  Đối chứng: PDI 1812 (CPU một nhân), đúng file ảnh `FX1_FPGA_CAM_DDR` đó, chạy đủ 40 vòng cả 2 lần → rất có thể lỗi thuộc PDI 2212.
  Cả hai bố trí đều treo → không do target cached. Chưa thấy khi ứng dụng chạy ổn định (nhiều lần 1 phút). Đã loại trừ: `fence`
  (~11 cycle), UART (36 000 loạt ghi 16 byte xen miss cache, ghi bẩn, DDR không cache: không treo). Gỡ treo:
  `CFLAGS=-DNEON_FX1_DIAG_TICK=100`, ISR tick in task, `mepc`, số ngắt.
- **Camera chập chờn theo từng lần nạp PDI**: tốt ở 2 lần boot (2026-12-22 22:32, 2026-12-23 13:43), lỗi ở các lần boot khác có log,
  kể cả 2 lần với PDI 1812. Lúc lỗi firmware boot báo `SNAP FAIL`; trong cửa sổ đo 5 s (150 khung) số gói CSI như lúc tốt
  (`delta_packets` 0x2864a), CRC 0, nhưng 0 khung kết thúc (`delta_csi_capture_ends`) và 2 lane abort mỗi khung
  (`delta_aborts` 300) → cảm biến vẫn phát, bộ thu CSI-2 / D-PHY không nhận ranh giới khung. `cam_open()` nay đòi bộ thu giao
  được ít nhất một khung, nếu không thì khởi động lại cảm biến + bộ thu (tối đa 3 lần): chạy đúng trên board nhưng không cứu được
  camera; nạp lại PDI thì có lúc được.

Lịch sử: PDI 1210 (`Xmipi_Fisp_Fh264_Feth_1210`, Xilinx CSI-2 RX, ISP v1.07, H.264 190 MHz, không PLIC/timer) chạy
hai example bare metal (RAW 2.8 frame/s, H.264 9.2 frame/s với CPU bận); chi tiết `docs/md/net/cam_dual_stream.md`
(superproject).

### 9.4 PDI `profile3_ddr4_2512`: Profile 1 + NPU NEO (2026-12-25)

PDI `/home/shared/fx1_fpga/runs/profile3_ddr4_2512/m_fpt_fx1_camera_board_top.pdi` (fx1_v2_fpga `dev` `dfe678a`,
`camera_bringup/PROFILE_3_DUAL.md`): Profile 1 với CPU hai nhân, thêm NPU NEO của Profile 2. Theo tài liệu của team FPGA, bản DDR4
**không đạt timing** (`clk_sys` −1.467 ns) và chưa chạy trên board; `PROFILE3_DUAL_CACHE=boot` nên dùng target
`FX1_FPGA_CAM_DDR` (bản `ddr`: `FX1_FPGA_CAM_DUAL`; probe in `cached_region`). **Phần dưới mới build và kiểm trên PC.**

- NPU: CSR `0x08500000`–`0x0853FFFF`, ngắt PLIC nguồn 10 (`FX1_FPGA_IRQ_NPU`), DMA chỉ tới DDR4 (không tới SYSRAM). Trên PDI
  Profile 1 vùng CSR này không có gì trả lời: truy cập gây trap.
- DDR4 thêm (`FX1_FPGA_NPU_*`, `FX1_FPGA_RGB_*`): tensor vào `0xA4000000`, model `0xA5000000` (64 MiB), arena `0xA9000000`, vùng
  làm việc `0xAA000000`, 4 slot RGB của ISP CH2 `0xAB000000`. Tất cả dưới `0xB0000000` (CPU không cache).
- ISP CH0 + CH2 cùng lúc (`OUTPUT_ENABLE` 5): `fx1_isp_backend_t.ch2_stream`, `fx1_isp_ch2_done/frame/free()`;
  `cam_isp` với `CONFIG_CAM_STREAM_RGB`: `cam_rgb_take()/cam_rgb_give()` giao frame RGB mới nhất. Bên dùng chậm chỉ làm ISP bỏ
  frame RGB, không chặn CH0.
- `components/neon_npu_yolo` (YOLOv8n, person/head) và `components/neon_overlay` (vẽ box vào I420).
- Khởi động sensor/CSI hai pha (theo `examples/FX1_MIPI_ISP_UART`, "BOOT WARM CONTINUOUS"), dùng cho mọi example camera: reset
  D-PHY số, stream với clock không liên tục để D-PHY xong T_INIT, rồi chuyển clock liên tục trong standby. Chưa chạy trên board.

#### Nạp dữ liệu lớn (model) qua UART

Loader tầng 2 có thêm lệnh đổi baud và nạp khối dữ liệu (CRC32 từng khối 4 KiB, khối hỏng được gửi lại). DDR giữ nội dung giữa
các lần chạy ứng dụng (không giữ khi nạp lại PDI), nên lần sau loader so CRC32 và bỏ qua:

```sh
fx1_fpga_uart.py run app.elf --loader fx1_fpga_loader.elf --load-baud 1250000 --blob model.bin@0xA5000000
```

12 MB: ước ~100 s ở 1 250 000 Bd (115200 Bd: ~17 phút). Baud không chạy được thì công cụ tự quay về 115200. Test giao thức trên
PC: `tools/fx1_fpga/tests/run_test.sh`.

Đo fps khi có NPU: ứng dụng gửi video nhiều gói/giây có thể bật `FX1_FPGA_FAST_SEND_PATH` (linker) cùng `NEON_FAST_SEND_PATH`
(compiler): SRTP, AES-GCM và UDP mỗi gói chạy từ ISRAM, SHA-256 phần mềm ra khỏi ISRAM. ISP CH0 có thể ra 1280x720
(`CONFIG_CAM_STREAM_ISP_720P`). Theo dõi ứng dụng đang chạy mà không dừng nó:
`fx1_fpga_uart.py watch [--seconds N] [--key K] [--until T] [--log F]`. Cả ba mới build và kiểm trên PC.

### 9.5 PDI `profile3_ddr4_2912`: Profile 3, 80 MHz, CPU có cache (2026-12-29)

PDI `/home/shared/fx1_fpga/runs/profile3_ddr4_2912/m_fpt_fx1_camera_board_top.pdi` (fx1_v2_fpga `dev` `974a757`: D-cache của CPU trong block RAM). Bản
`profile3_ddr4_2812` cùng ngày chạy như nhau với firmware. Khác bản 2512: `clk_sys` 80 MHz (CPU, bus, ISP, NPU; H.264, camera và DDR4 giữ nguyên), CPU
cache DDR4 từ `0xB0000000`. Log boot không in hai điều này; probe in `uart_divisor` (43: 80 MHz, 54: 100 MHz) và `cached_region`.

| | |
|---|---|
| Target | `FX1_FPGA_CAM_DUAL` với `-DNEON_MDF_FX1_SYS_MHZ=80` |
| FCAM lên App FPT, có box | preset `FCAM_FPT_NPU_DUAL80` (720p) |
| Kiểm PDI mới từng bước, không cần cloud | preset `FCAM_PDI_CHECK_DUAL80`, khoảng 80 s; gửi lưu lượng mạng tới bo trong lúc chạy |

- **Đúng clock mới chạy.** Ảnh build cho clock khác dừng ngay lúc khởi động với mã `0xC1`. Loader và `fx1_fpga_uart.py` tự nhận ra clock khi đổi baud.
- **CPU không được nhận ngắt.** CPU hai nhân của các PDI 2212, 2512, 2812, 2912 treo hẳn khi nhận ngắt lúc đang truy cập bus; chỉ nạp lại PDI mới chạy tiếp.
  Target này vì vậy bật `NEON_MDF_FX1_POLLED_IRQ`: FreeRTOS tự hỏi cờ ngắt khi ra khỏi critical section, sau mỗi lần nhường CPU và lúc rảnh, rồi gọi đúng
  handler cũ. API không đổi. Khi có PDI sửa CPU: build với `OFF`; `tools/fx1_fpga/probe/fx1_irq_hang.c` cho biết CPU đã hết lỗi chưa.
- **Đoạn tính lâu phải có điểm hỏi.** Task tính quá vài trăm micro giây mà không gọi FreeRTOS thì giữ luôn CPU, kể cả với task ưu tiên cao hơn. Đặt
  `NEON_FX1_IRQ_POLL_POINT()` trong vòng lặp, hoặc build cả thư viện với `-pg` (đã làm cho mbedTLS, `neon_npu_yolo`, `neon_overlay`).
  `NEON_FX1_IRQ_GetPollStats()` cho lần hỏi trễ nhất và task gây ra; FCAM in ở `poll_late_us`. Thư viện 3A dựng sẵn giữ CPU 20–25 ms mỗi lần chạy, nên
  FCAM build 3A từ nguồn với `-pg` trên target này.
- `fx1_irq_enable()` báo lỗi lúc biên dịch trên target này.
- **ISP 720p** cần camera 15 khung/s (`IMX274_TIMING_MODE=2`): ở 80 MHz, với 30 và cả 20 khung/s, cứ hai khung thì một khung bị ISP cắt. `cam_isp.c` từ
  chối build tổ hợp sai; FCAM tự chọn.
- **Không đặt buffer DMA vào SYSRAM khi NPU chạy.** Ảnh trên target này không dùng SYSRAM lúc chạy nên nhìn như còn trống 4 MiB. Nhưng khi NPU, ISP hoặc
  encoder dùng nó song song với DDR, encoder H.264 chậm rồi hết giờ chờ, và bus chậm mãi tới khi nạp lại PDI.
- **Sau khi nạp PDI, monitor cần khoảng 65 s** mới trả `CAMERA READY` (thử camera, tính CRC một khung 3 MB). Chờ 120 s rồi hãy coi là lỗi.
