# FX1 trên FPGA — target `FX1_FPGA`, `FX1_FPGA_SYSRAM`

Hai target dùng chung BSP FX1 (`neon-mdf/arch/RISCV/Device/FTEL/FX1`) cho ảnh FPGA Ethernet của repo
`fx1_v2_fpga` (`scripts/eth`, board HUINS MFP-VP1902-S). Các giá trị khác với VP nằm trong một header:
`Include/fx1/fx1_platform_fpga.h`, được `fx1/fx1_memory_map.h` include khi có `FX1_PLATFORM_FPGA`
(CMake tự định nghĩa cho cả hai target).

| Target | Ảnh nằm ở | Nạp bằng | Dùng cho |
|---|---|---|---|
| `FX1_FPGA` | ISRAM `0x00014000`, ≤ 48 KiB | monitor (`load`, XMODEM) | `NET_LAN`, `NET_MQTT`, `NET_PERF` (chạy được trên PDI hiện tại) |
| `FX1_FPGA_SYSRAM` | SYSRAM `0xC0000000`, ≤ 1 MiB | loader tầng 2 (`fx1_fpga_loader`) qua monitor | `NET_TLS` (HTTPS + MQTTS); **cần PDI có CPU chạy lệnh từ SYSRAM** |

## 1. Ảnh FPGA cung cấp gì

Nguồn: `fx1_v2_fpga` commit `a721f4b` ("apply new memory system with 4 MiB SRAM and 256 MiB DDR4";
`scripts/eth/README.md`, `scripts/eth/eth_console.c`, `scripts/ddr4/README.md`,
`camera_bringup/rtl/m_fpt_fx1_camera_bus.sv`, `camera_bringup/rtl/m_fpt_fx1_camera_fpga_top.sv`,
`fw/npu/uart_app_loader.h`), PDI `/home/shared/fx1_fpga/runs/eth_0122_0212/fx1_eth_ddr4.pdi`, và phép đo
trên board ngày 2026-11-30 (PDI `eth_bringup_3011_1440`) và 2026-12-02 (PDI `eth_0122_0212`).

| Hạng mục | FPGA | VP |
|---|---|---|
| CPU | CVA6 RV32 `misa=0x40001126` (I M C, F, B), **không có A**, không cache, 100 MHz | RV32IMAFC, 2 hart |
| Ngắt | **không có**: `i_cpu0_irq_plic_meip/timer/software` buộc 0, `o_eth_int_interrupt` không nối | CLINT + PLIC |
| Thời gian | `mcycle` 100 MHz (`FX1_MTIME_HZ`) | CLINT `mtime` 20 MHz |
| Bộ nhớ chạy được lệnh | **chỉ ISRAM** `0x00010000` 64 KiB; app ở `0x00014000`, tối đa **48 KiB** | DDR |
| DSRAM | `0x01000000` 64 KiB; app dùng `0x01004000`..`0x0100BFFF` (stack) | — |
| SYSRAM | `0xC0000000` **4 MiB** BRAM (PDI cũ: 2 MiB), CPU và Ethernet DMA cùng địa chỉ; chỉ dữ liệu | DDR `0x80000000` |
| DDR4 | `0xD0000000` **256 MiB** (SODIMM C2), CPU và DMA cùng địa chỉ; chỉ dữ liệu; đã calib khi monitor lên | — |
| UART0 | 16550, `0x040E0000`, bước 4 byte, 115200 8N1 do monitor đặt | PL011 `0x10000000` |
| Ethernet MAC | `0x08400000`, AXI **64 bit** (`ETH_DMA_BUILDCFG = 0x29AC2406`), DMA dùng địa chỉ hệ thống | `0x11030000`, AXI 32 bit, DMA theo offset DDR |
| Kết thúc | trả về monitor (`FX1 APP EXIT <verdict>`) | sim-control |

Đo trên PDI `eth_0122_0212` (app thăm dò nạp qua monitor):

- Đọc/ghi: SYSRAM 4 MiB và DDR4 256 MiB đúng hết (0 lỗi trên 2 MiB SYSRAM cao, 1 MiB đầu và 64 KiB cuối
  DDR4); ngoài vùng (`0xC0400000`, `0x00020000`, `0x01010000`, `0x80000000`, ...) load trả lỗi bus,
  trap `mcause 0x13` sau 33–41 chu kỳ.
- Nạp lệnh: từ DSRAM, SYSRAM, DDR4 và mọi địa chỉ khác ngoài ISRAM đều trap `mcause 1` sau **~23 chu kỳ**
  kể từ lệnh nhảy, như nhau cho vùng có bộ nhớ và vùng trống. Lỗi bus còn chậm hơn thế (33–41 chu kỳ), nên
  đây là CVA6 chặn ở PMA: **vùng execute của CVA6 chỉ gồm ISRAM**. `scripts/ddr4/README.md` cũng ghi
  "Running instructions from DDR4 needs a CPU execute-region and linker update".
- Tốc độ: lệnh từ ISRAM ~9 chu kỳ/lệnh (không cache); load/store SYSRAM ~22 chu kỳ, DDR4 ~27 chu kỳ.

Lệnh nạp từ DSRAM/SYSRAM/DDR4 gây *instruction access fault* (mcause 1); đọc CLINT `0x02000000`, PLIC
`0x0C000000` hoặc lệnh `rdtime` gây fault. Vì vậy: không FreeRTOS (CMake báo lỗi), không lệnh atomic
(`fx1_libc.c` cung cấp `__atomic_*_4` bằng cách che ngắt), các hàm CLINT/PLIC của BSP không làm gì.

## 2. Bố trí ảnh

`FX1_FPGA` (`Source/gcc/fx1_fpga.ld.S`):

| Section | Nơi | Ghi chú |
|---|---|---|
| `.text`, `.rodata`, `.data` | `0x00014000`, ≤ 48 KiB | monitor nạp nguyên vẹn bằng XMODEM, không copy |
| `.bss` | SYSRAM | xoá ở start-up |
| `.eth_dma` | SYSRAM, căn 4 KiB | MAC tới được SYSRAM và DDR4 |
| stack | DSRAM `0x01004000`..`0x0100C000` | 32 KiB |

`FX1_FPGA_SYSRAM` (`Source/gcc/fx1_fpga_sysram.ld.S`): `.text/.rodata/.data` tại `0xC0000000`
(`FX1_FPGA_SYSRAM_IMAGE_SIZE` = 1 MiB), `.bss` và `.eth_dma` ở phần SYSRAM phía sau, stack như trên.
Không `-msave-restore`, assert lwIP bật lại (không bị giới hạn 48 KiB).

Start-up (`startup_FX1.S`, nhánh FPGA) lưu `ra/sp/gp/tp/s0..s11/mtvec/mstatus/mie` của monitor;
`fx1_pass/fx1_fail` và trap mặc định khôi phục chúng rồi trả mã verdict về monitor
(`0x00005555` = pass, `(code << 16) | 0x3333` = fail). Không đụng vùng của monitor
(ISRAM `0x10000..0x13FFF`, DSRAM `< 0x01004000` và `>= 0x0100C000`) nên nạp ảnh tiếp không cần
reset board. 4 KiB cuối SYSRAM để trống (lệnh `ramtest` của monitor ghi 256 byte cuối, `0xC03FFF00`).

Preset dùng `MinSizeRel` (`-Os`); `FX1_FPGA` thêm `-msave-restore`. Network bare metal cỡ 46 KiB (example
`NET_LAN`): không còn chỗ cho mbedTLS trong 48 KiB.

## 3. Build và chạy

```bash
cd "$SDK_ROOT/examples/NET_LAN"
cmake --preset FX1_FPGA
cmake --build --preset FX1_FPGA                        # build/FX1_FPGA/<app>.elf (+ .bin)
cmake --build --preset FX1_FPGA --target run-fpga      # nạp + chạy + log build/FX1_FPGA/fpga/console.log
# hoặc trực tiếp:
neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py --port /dev/ttyUSB0 info
neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py --port /dev/ttyUSB0 run build/FX1_FPGA/net_lan.elf
```

`fx1_fpga_uart.py` (chỉ cần pyserial): đánh thức prompt `eth>`, `load`, gửi XMODEM-CRC 128 byte,
`run app`, in console, dừng ở `FX1 APP EXIT`; mã thoát 0 khi verdict pass. Nhận ELF (lấy nội dung các
segment `PT_LOAD`) hoặc file `.bin` cho `0x00014000`. Ảnh 46 KiB nạp trong khoảng 6 s. `/dev/ttyUSB0` là
CP2102N của UART0 trên board.

### Ảnh ngoài cửa sổ monitor: loader tầng 2

Monitor chỉ nạp vào `0x14000`..`0x1FFFF`. Ảnh `FX1_FPGA_SYSRAM` đi qua `fx1_fpga_loader`
(`Source/fpga/fx1_fpga_loader.{S,c,ld.S}`, 1.6 KiB, CMake build cùng mọi app FPGA thành
`build/<preset>/neon-mdf-build/fx1_fpga_loader.elf`):

1. monitor nạp và chạy loader (16 KiB đầu cửa sổ ISRAM; `.bss`/stack ở DSRAM, không đụng SYSRAM/DDR4);
2. loader in `FX1 LOADER READY`, nhận `"FX1L" address size entry crc32`, kiểm tra vùng (SYSRAM, DDR4,
   hoặc ISRAM phía trên loader), rồi nhận ảnh theo khối 1 KiB, mỗi khối trả `.` (≈ 11 KiB/s ở 115200);
3. kiểm CRC32, đặt 2 lệnh (`li a0,42; ret`) ngay sau ảnh và gọi thử: trap → `ERR exec mcause=…`, trả
   `0x00053333` về monitor; chạy được → `GO <entry>`, khôi phục thanh ghi của monitor và nhảy vào ảnh, ảnh
   kết thúc thì trả thẳng về monitor.

```bash
cd "$SDK_ROOT/examples/NET_TLS"
cmake --preset FX1_FPGA_SYSRAM                        # dùng sdkconfig.FX1_FPGA_SYSRAM (EMQX thật)
cmake --build --preset FX1_FPGA_SYSRAM --target run-fpga
# tương đương:
neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py run build/FX1_FPGA_SYSRAM/net_tls.elf \
    --loader build/FX1_FPGA_SYSRAM/neon-mdf-build/fx1_fpga_loader.elf
```

Kiểm trên board 2026-12-02 (PDI `eth_0122_0212`): ảnh thử 255 byte ở ISRAM `0x18000` đi hết đường
(`CRC OK`, `GO 00018000`, chạy với `ra`/`sp` của monitor, `FX1 APP EXIT 00005555`); `NET_TLS` 192 844 byte
vào `0xC0000000` trong 17.2 s, CRC32 `0x7841b87c` khớp file, rồi `ERR exec mcause=00000001 at c002f150`
và `FX1 APP EXIT 00053333` — đúng như phép đo ở mục 1.

App có cấu hình riêng cho một target thì giữ `sdkconfig.<TARGET>` cạnh `sdkconfig`
(`cmake/kconfig.cmake`): `NET_TLS` dùng `sdkconfig` (self test) trên VP và `sdkconfig.FX1_FPGA_SYSRAM`
(assets.emqx.com, broker.emqx.io:8883, IP tĩnh) trên board.

### Board mất cấu hình

Nếu ứng dụng treo (không trả về monitor), hoặc UART im lặng (PDI nạp qua JTAG không được giữ khi tắt
nguồn; JTAG báo `DONE = 0`; hoặc một app trước đó treo dù `DONE = 1`): nạp lại PDI bằng Vivado, như nhóm
FPGA làm:

```tcl
# vivado -mode batch -source prog_eth.tcl   (hw_server localhost:3121, cáp JTAG của board)
open_hw_manager
connect_hw_server -url localhost:3121
open_hw_target
set dev [lindex [get_hw_devices xcvp1902*] 0]
set_property PROGRAM.FILE /home/shared/fx1_fpga/runs/eth_0122_0212/fx1_eth_ddr4.pdi $dev
program_hw_devices $dev        ;# "DONE bit: HIGH", rồi boot log + prompt eth> trên UART0
```

## 4. Ethernet trên ảnh này

- Driver `neon_eth` chạy polling (không IRQ): `neon_net` chế độ bare metal
  (`CONFIG_NEON_MDF_NET_NO_SYS`) gọi `neon_eth_process()` mỗi vòng `neon_net_poll()`.
- PHY VSC8531-02 port 1 đã rework sang RMII, unmanaged, MDIO địa chỉ 0, ID `0x0007/0x0572`.
- Driver chấp nhận `ETH_DMA_BUILDCFG` với độ rộng AXI 32 hoặc 64 bit (MAS 6.10.3: DMA nhận mọi
  offset byte của buffer với cả hai độ rộng); mọi tham số build khác phải trùng. Cửa sổ DMA của driver
  (`FX1_ETH_DMA_SIZE`) phủ tới hết DDR4.
- Console của monitor (`eth_console.c`, vẫn vậy ở `a721f4b`) ghi `ETH_CTRL = 0x41`, tức bit 6 (RX FIFO),
  không phải bit 3 `MDIO_RST_N` (`m_fpt_eth_rst_gen.sv`: `ETH_CTRL[3]`), nên lệnh `phy ...` của monitor báo
  `MDIO timeout` cho tới khi `csr write 0x0004 0x49`. Driver Neon tự quản lý `ETH_CTRL`.

## 5. Hạn chế và việc cần ở phía FPGA

- **TLS cần CPU chạy lệnh từ SYSRAM (hoặc DDR4).** Bản TLS client của `examples/NET_TLS` là 192 KiB
  (`-Os`, RV32IMC; mbedTLS ~97 KiB, lwIP ~42 KiB). PDI `eth_0122_0212` thêm bộ nhớ dữ liệu nhưng vùng
  execute của CVA6 vẫn chỉ là ISRAM. Cần: thêm `0xC0000000`–`0xC03FFFFF` (và nếu được
  `0xD0000000`–`0xDFFFFFFF`) vào vùng execute của CVA6 (cấu hình `ExecuteRegion*` của CPU). Phía NEON đã
  sẵn: target `FX1_FPGA_SYSRAM` + loader, không cần monitor đổi.
- Tốc độ crypto (mbedTLS 3.6, code ở ISRAM, đo 2026-12-02): SHA-256 16 KiB 85 ms, AES-128-GCM 16 KiB
  455 ms, RSA-2048 public 625 ms, ECDH P-256 sinh khoá 400 ms / bí mật chung 1137 ms, X25519 844/856 ms.
  Handshake ECDHE-RSA tới EMQX (3 lần kiểm RSA + 2 phép ECDH) ước ~4 s tính toán từ ISRAM, ~2 lần hơn
  khi code ở SYSRAM; dưới hạn `handshake_timeout` 15 s mặc định của EMQX. Bật I-cache của CVA6 sẽ nhanh
  hơn nhiều.
- Không ngắt: không FreeRTOS; mọi việc trong vòng lặp chính.
- Tốc độ mạng bị CPU giới hạn, không phải MAC. Đo bằng `examples/NET_PERF` (TCP tới chính địa chỉ của board qua
  PHY loopback, một CPU gánh cả hai chiều, 2026-12-02): ban đầu 2.3 Mbit/s; chép theo word (`memcpy` của BSP)
  3.9; bỏ bản chép trung gian (RX zero-copy, TX chép thẳng pbuf chain vào buffer DMA) 6.4; thêm checksum IPv4/TCP
  bằng MAC (`CONFIG_NEON_MDF_NET_CHECKSUM_OFFLOAD`) 9.4 Mbit/s. Phần còn lại chủ yếu là nạp lệnh không cache;
  bước tiếp theo ở phía FPGA: ngắt ETH và I-cache (`docs/md/fpga/fpga_request_freertos.md` của workspace).
