# FX1 trên FPGA — target `FX1_FPGA`

Target `FX1_FPGA` dùng chung BSP FX1 (`neon-mdf/arch/RISCV/Device/FTEL/FX1`) cho ảnh FPGA
Ethernet của repo `fx1_v2_fpga` (`scripts/eth`, board HUINS MFP-VP1902-S). Các giá trị khác với
VP nằm trong một header: `Include/fx1/fx1_platform_fpga.h`, được `fx1/fx1_memory_map.h` include
khi có `FX1_PLATFORM_FPGA` (CMake tự định nghĩa cho target này).

## 1. Ảnh FPGA cung cấp gì

Nguồn: `fx1_v2_fpga` commit `3e1abb3` (`scripts/eth/README.md`, `scripts/eth/eth_console.c`,
`camera_bringup/rtl/m_fpt_fx1_camera_bus.sv`, `camera_bringup/rtl/m_fpt_fx1_camera_fpga_top.sv`,
`fw/npu/uart_app_loader.h`) và phép đo trên board ngày 2026-11-30.

| Hạng mục | FPGA | VP |
|---|---|---|
| CPU | CVA6 RV32 `misa=0x40001126` (I M C, F, B), **không có A**, không cache, 100 MHz | RV32IMAFC, 2 hart |
| Ngắt | **không có**: `i_cpu0_irq_plic_meip/timer/software` buộc 0, `o_eth_int_interrupt` không nối | CLINT + PLIC |
| Thời gian | `mcycle` 100 MHz (`FX1_MTIME_HZ`) | CLINT `mtime` 20 MHz |
| Bộ nhớ chạy được lệnh | **chỉ ISRAM** `0x00010000` 64 KiB; app ở `0x00014000`, tối đa **48 KiB** | DDR |
| DSRAM | `0x01000000` 64 KiB; app dùng `0x01004000`..`0x0100BFFF` (stack) | — |
| SYSRAM | `0xC0000000` 2 MiB BRAM, CPU và Ethernet DMA cùng địa chỉ; **không chạy lệnh được** | DDR `0x80000000` |
| UART0 | 16550, `0x040E0000`, bước 4 byte, 115200 8N1 do monitor đặt | PL011 `0x10000000` |
| Ethernet MAC | `0x08400000`, AXI **64 bit** (`ETH_DMA_BUILDCFG = 0x29AC2406`), DMA dùng địa chỉ hệ thống | `0x11030000`, AXI 32 bit, DMA theo offset DDR |
| Kết thúc | trả về monitor (`FX1 APP EXIT <verdict>`) | sim-control |

Lệnh nạp từ DSRAM hoặc SYSRAM gây *instruction access fault* (mcause 1); đọc CLINT `0x02000000`,
PLIC `0x0C000000` hoặc lệnh `rdtime` gây fault. Vì vậy target này: không FreeRTOS (CMake báo lỗi),
không lệnh atomic (`fx1_libc.c` cung cấp `__atomic_*_4` bằng cách che ngắt), các hàm CLINT/PLIC
của BSP không làm gì.

## 2. Bố trí ảnh (`Source/gcc/fx1_fpga.ld.S`)

| Section | Nơi | Ghi chú |
|---|---|---|
| `.text`, `.rodata`, `.data` | `0x00014000`, ≤ 48 KiB | nạp nguyên vẹn bằng XMODEM, không copy |
| `.bss` | SYSRAM | xoá ở start-up |
| `.eth_dma` | SYSRAM, căn 4 KiB | MAC chỉ tới được SYSRAM |
| stack | DSRAM `0x01004000`..`0x0100C000` | 32 KiB |

Start-up (`startup_FX1.S`, nhánh FPGA) lưu `ra/sp/gp/tp/s0..s11/mtvec/mstatus/mie` của monitor;
`fx1_pass/fx1_fail` và trap mặc định khôi phục chúng rồi trả mã verdict về monitor
(`0x00005555` = pass, `(code << 16) | 0x3333` = fail). Không đụng vùng của monitor
(ISRAM `0x10000..0x13FFF`, DSRAM `< 0x01004000` và `>= 0x0100C000`) nên nạp ảnh tiếp không cần
reset board. 4 KiB cuối SYSRAM để trống (lệnh `ramtest` của monitor ghi 256 byte cuối).

Preset dùng `MinSizeRel` (`-Os`) và `-msave-restore`. Network bare metal cỡ 46 KiB (example
`NET_LAN`): không còn chỗ cho mbedTLS.

## 3. Build và chạy

```bash
cd "$SDK_ROOT/examples/NET_LAN"
cmake --preset FX1_FPGA
cmake --build --preset FX1_FPGA                    # build/FX1_FPGA/<app>.elf.bin
neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py --port /dev/ttyUSB0 info
neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py --port /dev/ttyUSB0 run build/FX1_FPGA/net_lan.elf.bin
```

`fx1_fpga_uart.py` (chỉ cần pyserial): đánh thức prompt `eth>`, `load`, gửi XMODEM-CRC 128 byte,
`run app`, in console, dừng ở `FX1 APP EXIT`; mã thoát 0 khi verdict pass. Ảnh 46 KiB nạp trong
khoảng 6 s. `/dev/ttyUSB0` là CP2102N của UART0 trên board.

Nếu ứng dụng treo (không trả về monitor), hoặc UART im lặng sau khi board tắt/bật nguồn (PDI nạp qua JTAG
không được giữ; JTAG báo `DONE = 0`): nạp lại PDI bằng Vivado, như nhóm FPGA làm:

```tcl
# vivado -mode batch -source prog_eth.tcl   (hw_server localhost:3121, cáp JTAG của board)
open_hw_manager
connect_hw_server -url localhost:3121
open_hw_target
set dev [lindex [get_hw_devices xcvp1902*] 0]
set_property PROGRAM.FILE <đường dẫn>/fx1_eth.pdi $dev
program_hw_devices $dev        ;# "DONE bit: HIGH", rồi prompt eth> trên UART0
```

## 4. Ethernet trên ảnh này

- Driver `neon_eth` chạy polling (không IRQ): `neon_net` chế độ bare metal
  (`CONFIG_NEON_MDF_NET_NO_SYS`) gọi `neon_eth_process()` mỗi vòng `neon_net_poll()`.
- PHY VSC8531-02 port 1 đã rework sang RMII, unmanaged, MDIO địa chỉ 0, ID `0x0007/0x0572`.
- Driver chấp nhận `ETH_DMA_BUILDCFG` với độ rộng AXI 32 hoặc 64 bit (MAS 6.10.3: DMA nhận mọi
  offset byte của buffer với cả hai độ rộng); mọi tham số build khác phải trùng.
- Console của monitor (`eth_console.c`) ghi `ETH_CTRL = 0x41`, tức bit 6 (RX FIFO), không phải
  bit 3 `MDIO_RST_N` (`m_fpt_eth_rst_gen.sv`: `ETH_CTRL[3]`), nên lệnh `phy ...` của monitor báo
  `MDIO timeout` cho tới khi `csr write 0x0004 0x49`. Driver Neon tự quản lý `ETH_CTRL`.

## 5. Hạn chế

- 48 KiB code: không đủ cho TLS. Bản TLS client của `examples/NET_TLS` (chế độ remote, `-Os`,
  RV32IMC) cỡ 180 KiB (`.text` 147 KiB, `.rodata` 31 KiB; mbedTLS ~97 KiB, lwIP ~42 KiB). Cần ảnh FPGA
  có khoảng 256 KiB bộ nhớ chạy được lệnh: ISRAM được back đủ dải decode và cửa sổ app của monitor
  nới ra, hoặc SYSRAM `0xC0000000` được đánh dấu executable trong PMA của CVA6.
- Không ngắt: không FreeRTOS; mọi việc trong vòng lặp chính.
- Tốc độ bị CPU giới hạn (khoảng 3–5 Mbit/s TCP), không phải MAC.
