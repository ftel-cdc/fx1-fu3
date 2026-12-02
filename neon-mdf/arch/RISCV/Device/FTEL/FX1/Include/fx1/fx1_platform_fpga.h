/*
 * FX1 FPGA platform: the fx1_v2_fpga Ethernet bring-up image (target FX1_FPGA).
 *
 * Included at the end of fx1/fx1_memory_map.h when FX1_PLATFORM_FPGA is
 * defined. It replaces the few VP map values the FPGA image implements
 * differently and describes the memories the image really has. Sources, all
 * in fx1_v2_fpga (commit a721f4b, PDI eth_0122_0212/fx1_eth_ddr4.pdi):
 *   scripts/eth/README.md, scripts/eth/eth_console.c (ETH CSR, UART, loader),
 *   scripts/ddr4/README.md (shared SRAM and PL DDR4 map),
 *   camera_bringup/rtl/m_fpt_fx1_camera_bus.sv (ISRAM/DSRAM, DMA path),
 *   camera_bringup/rtl/m_fpt_fx1_camera_fpga_top.sv (CVA6 IRQ inputs tied 0),
 *   fw/linker/npu_uart_app.ld, fw/npu/uart_app_loader.h (UART app window).
 *
 * Probed on the board (2026-11-30, 2026-12-02): RV32IMC (misa 0x40001126, no
 * A), no CLINT, PLIC or time CSR (load/rdtime traps). Only the ISRAM is
 * executable: an instruction fetch from DSRAM, SYSRAM, DDR4 or any other
 * address traps with mcause 1 about 23 cycles after the jump, without a bus
 * access (a load that the bus rejects traps with mcause 0x13 after 33-41
 * cycles), i.e. the CVA6 execute regions cover the ISRAM only. SYSRAM 4 MiB and
 * DDR4 256 MiB read/write clean.
 *
 * What the image lacks, and so this platform does not provide: interrupts
 * (timer, software, external: inputs tied 0, ETH IRQ unconnected), atomics,
 * the VP sim-control block, a second hart, executable memory beyond the ISRAM.
 */
#ifndef FX1_PLATFORM_FPGA_H
#define FX1_PLATFORM_FPGA_H

#define FX1_PLATFORM_NAME "FX1 FPGA (fx1_v2_fpga ETH bring-up)"

/* ---- capabilities (the VP defaults are in fx1/fx1_memory_map.h) ---------- */
#undef FX1_HAS_INTERRUPTS
#define FX1_HAS_INTERRUPTS 0 /* no CLINT/PLIC; CVA6 IRQ inputs tied 0 */
#undef FX1_HAS_SIM_CTRL
#define FX1_HAS_SIM_CTRL 0 /* the verdict returns to the UART monitor */
#undef FX1_HAS_ATOMICS
#define FX1_HAS_ATOMICS 0 /* misa.A = 0 */

#undef FX1_NUM_HARTS
#define FX1_NUM_HARTS FX1_U32(1)

/* Time base: mcycle/mcycleh at the 100 MHz system clock (MMCM, board top). */
#undef FX1_MTIME_HZ
#define FX1_MTIME_HZ FX1_U32(100000000)

/* ---- peripherals --------------------------------------------------------- */
/* 16550-compatible UART0, 32-bit register stride, set to 115200 8N1 by the
 * monitor (divisor 54 at 100 MHz). */
#undef FX1_UART_BASE
#define FX1_UART_BASE FX1_U32(0x040E0000)
#define FX1_UART_16550_THR_OFF FX1_U32(0x00)
#define FX1_UART_16550_LSR_OFF FX1_U32(0x14)
#define FX1_UART_16550_LSR_THRE FX1_U32(0x20)

/* FTEL Ethernet MAC CSR (64 KiB aperture of a 1 MiB CFGBUS slot). */
#undef FX1_ETH_CSR_BASE
#define FX1_ETH_CSR_BASE FX1_U32(0x08400000)

/* ---- memories ------------------------------------------------------------ */
/* CVA6 ISRAM: 64 KiB of BRAM, the only executable memory. The UART monitor
 * occupies the first 16 KiB and loads an application at 0x14000 (XMODEM). */
#define FX1_FPGA_ISRAM_BASE FX1_U32(0x00010000)
#define FX1_FPGA_ISRAM_SIZE FX1_U32(0x00010000)
#define FX1_FPGA_APP_BASE FX1_U32(0x00014000)
#define FX1_FPGA_APP_SIZE FX1_U32(0x0000C000)
/* DSRAM: 64 KiB. Monitor data below 0x01004000; monitor stack (top
 * 0x0100F000) and LED signature (0x0100FFF0) above 0x0100C000. */
#define FX1_FPGA_DSRAM_BASE FX1_U32(0x01000000)
#define FX1_FPGA_DSRAM_SIZE FX1_U32(0x00010000)
#define FX1_FPGA_APP_DATA_BASE FX1_U32(0x01004000)
#define FX1_FPGA_APP_DATA_SIZE FX1_U32(0x00008000)
/* Shared SYSRAM: 4 MiB of BRAM behind the FX1 ddr2 port, reached by the CPU
 * and by the Ethernet DMA at the same address. Not executable. The monitor's
 * `ramtest` overwrites its last 256 bytes; the top 4 KiB stay unused.
 * (PDI eth_bringup_3011_1440 had 2 MiB: an application that keeps below
 * 2 MiB, as NET_LAN and NET_MQTT do, runs on both images.) */
#define FX1_FPGA_SYSRAM_BASE FX1_U32(0xC0000000)
#define FX1_FPGA_SYSRAM_SIZE FX1_U32(0x00400000)
#define FX1_FPGA_SYSRAM_RESERVED FX1_U32(0x00001000)
/* Target FX1_FPGA_SYSRAM (FX1_FPGA_IMAGE_SYSRAM): the image is linked at the
 * start of the SYSRAM (Source/gcc/fx1_fpga_sysram.ld.S), at most 1 MiB, and is
 * loaded by the stage-2 loader (Source/fpga/fx1_fpga_loader.c) that the monitor
 * runs from its ISRAM window. It needs a PDI whose CVA6 execute regions cover
 * the SYSRAM; on PDI eth_0122_0212 the loader reports the mcause 1 fault of its
 * execute check and does not start the image. */
#define FX1_FPGA_SYSRAM_IMAGE_BASE FX1_FPGA_SYSRAM_BASE
#define FX1_FPGA_SYSRAM_IMAGE_SIZE FX1_U32(0x00100000)
/* The loader itself takes the first 16 KiB of the monitor window; the rest of
 * the window (ISRAM, executable) takes small images, e.g. to test the loader. */
#define FX1_FPGA_LOADER_SIZE FX1_U32(0x00004000)
/* UART0 receive: LSR data-ready bit, receive buffer at the THR offset. */
#define FX1_UART_16550_RBR_OFF FX1_U32(0x00)
#define FX1_UART_16550_LSR_DR FX1_U32(0x01)
#define FX1_UART_16550_LSR_TEMT FX1_U32(0x40)
/* PL DDR4 (C2 SODIMM), first 256 MiB, same port and same addresses for the
 * CPU and the Ethernet DMA. Data only (not executable). Requests wait for the
 * controller calibration; holes return DECERR (load trap mcause 0x13). */
#define FX1_FPGA_DDR4_BASE FX1_U32(0xD0000000)
#define FX1_FPGA_DDR4_SIZE FX1_U32(0x10000000)

/* Ethernet DMA view: the MAC issues system addresses, so its "IP offset" is
 * the CPU address itself (on the VP it is the offset into DDR). */
#define FX1_ETH_DMA_BASE FX1_U32(0x00000000)
#define FX1_ETH_DMA_SIZE (FX1_FPGA_DDR4_BASE + FX1_FPGA_DDR4_SIZE)

#endif /* FX1_PLATFORM_FPGA_H */
