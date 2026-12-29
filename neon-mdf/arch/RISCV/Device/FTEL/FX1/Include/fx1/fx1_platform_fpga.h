/*
 * FX1 FPGA platform: the fx1_v2_fpga Ethernet bring-up image (targets
 * FX1_FPGA, FX1_FPGA_SYSRAM).
 *
 * Included at the end of fx1/fx1_memory_map.h when FX1_PLATFORM_FPGA is
 * defined. It replaces the VP map values the FPGA image implements
 * differently and describes what the image really has. The image is a
 * temporary bring-up SoC that will keep changing: every PDI-specific value
 * lives here and in the two linker scripts.
 *
 * Current image: fx1_v2_fpga dev ea67093 (ec6f44d "[ETH] add PLIC + timer +
 * interrupt"), PDI /home/shared/fx1_fpga/runs/eth_irq_timer_0912/fx1_eth.pdi.
 * Sources in fx1_v2_fpga:
 *   docs/interrupt_map.md, docs/address_map.md (PLIC, timer, app windows),
 *   scripts/eth/m_fpt_fx1_eth_plic.sv (FU3 PLIC + FU3 timer on one APB bridge),
 *   scripts/eth/README.md, scripts/eth/run_eth_bus_timing.sh (monitor:
 *   APP_BASE 0xC0000000, APP_MAX 200 KiB),
 *   camera_bringup/rtl/cv32a6_camera_200k_config_pkg.sv (CVA6: execute
 *   regions ISRAM + SYSRAM 0xC0000000..0xC0031FFF, no cache, RVA 0, no
 *   Zicntr), camera_bringup/rtl/m_fpt_fx1_camera_fpga_top.sv (MEIP from the
 *   PLIC, MTIP from the timer, MSIP tied 0),
 *   scripts/ddr4/README.md (shared SRAM and PL DDR4).
 * Timer CTRL fields: FU3 netlist m_ftel_timer_csr (reg_ctrl_* flops).
 * Board measurements: tools/fx1_fpga/probe (guide/FX1_FPGA.md).
 *
 * The image has no CLINT (no mtime/mtimecmp, no MSIP), no time CSR, no A
 * extension, no cache and one hart. Time base: mcycle at clk_sys. Tick: the
 * FU3 timer's reload interrupt on MTIP. External interrupts: FU3 PLIC (not the
 * SiFive layout of the VP), Ethernet MAC on ID 6, every other input tied 0.
 */
#ifndef FX1_PLATFORM_FPGA_H
#define FX1_PLATFORM_FPGA_H

#define FX1_PLATFORM_NAME "FX1 FPGA (fx1_v2_fpga ETH, FU3 PLIC + timer)"

/* ---- capabilities (the VP defaults are in fx1/fx1_memory_map.h) ---------- */
#undef FX1_HAS_INTERRUPTS
#define FX1_HAS_INTERRUPTS 1 /* MEIP (FU3 PLIC) and MTIP (FU3 timer) */
#undef FX1_HAS_CLINT
#define FX1_HAS_CLINT 0 /* no mtime/mtimecmp/msip: 0x02000000 faults */
#undef FX1_HAS_TIME_CSR
#define FX1_HAS_TIME_CSR 0 /* CVA6 without Zicntr: rdtime traps */
#undef FX1_HAS_PLIC_FU3
#define FX1_HAS_PLIC_FU3 1 /* FU3 register layout, see below */
#undef FX1_HAS_TICK_TIMER
#define FX1_HAS_TICK_TIMER 1 /* FU3 timer drives MTIP */
#undef FX1_HAS_SIM_CTRL
#define FX1_HAS_SIM_CTRL 0 /* the verdict returns to the UART monitor */
#undef FX1_HAS_ATOMICS
#define FX1_HAS_ATOMICS 0 /* misa.A = 0 */

#undef FX1_NUM_HARTS
#define FX1_NUM_HARTS FX1_U32(1)

/* clk_sys of the image (MMCM, board top): CPU, buses, FU3 timer, UART and Ethernet MAC, on the camera images also the ISP
 * and the NPU. 100 MHz, but 80 MHz on camera Profile 3 PDIs built with PROFILE3_DUAL_SYS_MHZ=80 (fx1_v2_fpga f449464:
 * profile3_ddr4_2812). The build sets it (CMake NEON_MDF_FX1_SYS_MHZ). No register tells the clock, only the divisor the
 * resident firmware gave the UART for 115200 Bd: fx1_fpga_check_clock() compares it at start-up, tools/fx1_fpga/probe
 * measures the clock. */
#ifndef FX1_FPGA_SYS_MHZ
#define FX1_FPGA_SYS_MHZ 100
#endif
#if FX1_FPGA_SYS_MHZ == 100
#define FX1_FPGA_SYS_HZ FX1_U32(100000000)
#define FX1_FPGA_UART_MONITOR_DIVISOR FX1_U32(54)
#define FX1_FPGA_UART_OTHER_DIVISOR FX1_U32(43)
#elif FX1_FPGA_SYS_MHZ == 80
#define FX1_FPGA_SYS_HZ FX1_U32(80000000)
#define FX1_FPGA_UART_MONITOR_DIVISOR FX1_U32(43)
#define FX1_FPGA_UART_OTHER_DIVISOR FX1_U32(54)
#else
#error "FX1_FPGA_SYS_MHZ: 100 or 80"
#endif

/* Time base: mcycle/mcycleh at clk_sys. */
#undef FX1_MTIME_HZ
#define FX1_MTIME_HZ FX1_FPGA_SYS_HZ

/* ---- FU3 PLIC (APB, behind the CPU's 0x0C000000 decode) ------------------ */
/* One context (hart 0 M-mode, MEIP). Source ID n uses bit n-1 of the pending,
 * trigger and enable words; its priority register is at 0x4 + 4 * n. Probed:
 * registers up to +0x118 decode, the rest of the window answers SLVERR; a level
 * source stays pending in the gateway until claimed, even if its line fell. */
#undef FX1_PLIC_SIZE
#define FX1_PLIC_SIZE FX1_U32(0x00000200)
#define FX1_PLIC_FU3_PENDING_OFF FX1_U32(0x000)   /* bit n-1: source n pending  */
#define FX1_PLIC_FU3_TRIGGER_OFF FX1_U32(0x004)   /* bit n-1: 1 edge, 0 level   */
#define FX1_PLIC_FU3_PRIORITY_OFF FX1_U32(0x004)  /* + 4 * n                    */
#define FX1_PLIC_FU3_ENABLE_OFF FX1_U32(0x088)    /* bit n-1                    */
#define FX1_PLIC_FU3_THRESHOLD_OFF FX1_U32(0x08C) /* above threshold interrupts */
#define FX1_PLIC_FU3_CLAIM_OFF FX1_U32(0x090)     /* read claim, write complete */
#undef FX1_PLIC_NUM_SOURCES
#define FX1_PLIC_NUM_SOURCES FX1_U32(33) /* IDs 1..32; 0 = none */
#undef FX1_PLIC_PRIORITY_MAX
#define FX1_PLIC_PRIORITY_MAX FX1_U32(31) /* 5-bit priority and threshold (probed) */
/* Sources wired on this image (docs/interrupt_map.md): only the MAC. */
#define FX1_FPGA_IRQ_MASK (FX1_U32(1) << FX1_IRQ_ETH)

/* ---- FU3 timer (same APB bridge, right after the PLIC window) ----------- */
#define FX1_TICK_TIMER_BASE FX1_U32(0x0C000200)
#define FX1_TICK_TIMER_HZ FX1_FPGA_SYS_HZ
/* Measured (tools/fx1_fpga/probe, 2026-12-09): the counter counts up at
 * clock / (PSC + 1); with MODE = 1 it restarts from 0 after CNT == LOAD and
 * sets STATUS.OVF, so the period is (PSC + 1) * (LOAD + 1) clocks; MODE = 0
 * runs free to 2^32. Disabling (EN = 0) and writing LOAD keep CNT: write CNT
 * (sel 3 of the core's command mailbox) to restart it. Writes reach the core
 * through a mailbox within one APB access (CMDSTAT.BUSY never seen set).
 * +0x2C..+0x3C answer SLVERR. ID reads 0x72130200. */
#define FX1_TIMER_CTRL_OFF FX1_U32(0x00)
#define FX1_TIMER_PSC_OFF FX1_U32(0x04)     /* 8-bit prescaler: clock / (PSC + 1) */
#define FX1_TIMER_LOAD_OFF FX1_U32(0x08)    /* reload value (MODE = 1)            */
#define FX1_TIMER_CNT_OFF FX1_U32(0x0C)     /* counter, writable                  */
#define FX1_TIMER_CMP_OFF FX1_U32(0x10)
#define FX1_TIMER_CAP_OFF FX1_U32(0x14)
#define FX1_TIMER_STATUS_OFF FX1_U32(0x18)  /* W1C: [0] OVF [1] CAP [2] CMP [3] CAP_OVR */
#define FX1_TIMER_IER_OFF FX1_U32(0x1C)     /* same bits                          */
#define FX1_TIMER_DMAEN_OFF FX1_U32(0x20)
#define FX1_TIMER_ID_OFF FX1_U32(0x24)
#define FX1_TIMER_CMDSTAT_OFF FX1_U32(0x28)
#define FX1_TIMER_CTRL_EN FX1_U32(0x01)
#define FX1_TIMER_CTRL_MODE FX1_U32(0x02) /* 1: reload at LOAD (periodic)        */
#define FX1_TIMER_STATUS_OVF FX1_U32(0x01)
#define FX1_TIMER_IER_OVF FX1_U32(0x01)

/* ---- peripherals --------------------------------------------------------- */
/* 16550-compatible UART0, 32-bit register stride, set to 115200 8N1 by the
 * monitor (FX1_FPGA_UART_MONITOR_DIVISOR). Its interrupt is not wired. */
#undef FX1_UART_BASE
#define FX1_UART_BASE FX1_U32(0x040E0000)
#define FX1_UART_16550_THR_OFF FX1_U32(0x00)
#define FX1_UART_16550_RBR_OFF FX1_U32(0x00)
#define FX1_UART_16550_LSR_OFF FX1_U32(0x14)
#define FX1_UART_16550_LSR_DR FX1_U32(0x01)
#define FX1_UART_16550_LSR_THRE FX1_U32(0x20)
#define FX1_UART_16550_LSR_TEMT FX1_U32(0x40)
/* Baud rate: divisor latch (LCR bit 7) over THR (low byte) and IER (high byte), clk_sys / 16 / divisor; it reads back. */
#define FX1_UART_16550_DLM_OFF FX1_U32(0x04)
#define FX1_UART_16550_LCR_OFF FX1_U32(0x0C)
#define FX1_UART_16550_LCR_DLAB FX1_U32(0x80)
#define FX1_UART_16550_LCR_8N1 FX1_U32(0x03)

/* FTEL Ethernet MAC CSR (64 KiB aperture of a 1 MiB CFGBUS slot). */
#undef FX1_ETH_CSR_BASE
#define FX1_ETH_CSR_BASE FX1_U32(0x08400000)
#define FX1_ETH_CTRL_OFF FX1_U32(0x0004)
/* Descriptors per ring of the Ethernet driver (fx1_eth.h; 16 on the VP): the zero-copy video
 * path (neon_rtp) uses two or three per packet and keeps tens of packets in flight. Buffers:
 * 2 x 64 x 2 KiB in .eth_dma (SYSRAM). */
#define FX1_ETH_RING FX1_U32(64)

/* ---- memories ------------------------------------------------------------ */
/* CVA6 ISRAM: 64 KiB of BRAM holding the UART monitor (first 16 KiB);
 * executable. The monitor no longer loads applications there. */
#define FX1_FPGA_ISRAM_BASE FX1_U32(0x00010000)
#define FX1_FPGA_ISRAM_SIZE FX1_U32(0x00010000)
#define FX1_FPGA_MONITOR_SIZE FX1_U32(0x00004000)
/* DSRAM: 64 KiB. Monitor data below 0x01004000; monitor stack (top
 * 0x0100F000) and LED signature (0x0100FFF0) above 0x0100C000. The
 * application's stack takes the window between. */
#define FX1_FPGA_DSRAM_BASE FX1_U32(0x01000000)
#define FX1_FPGA_DSRAM_SIZE FX1_U32(0x00010000)
#define FX1_FPGA_APP_DATA_BASE FX1_U32(0x01004000)
#define FX1_FPGA_APP_DATA_SIZE FX1_U32(0x00008000)
/* Shared SYSRAM: 4 MiB of BRAM behind the FX1 ddr2 port, reached by the CPU
 * and by the Ethernet DMA at the same address. The monitor's `ramtest`
 * overwrites its last 256 bytes; the top 4 KiB stay unused. */
#define FX1_FPGA_SYSRAM_BASE FX1_U32(0xC0000000)
#define FX1_FPGA_SYSRAM_SIZE FX1_U32(0x00400000)
#define FX1_FPGA_SYSRAM_RESERVED FX1_U32(0x00001000)
/* Executable window of the SYSRAM (CVA6 ExecuteRegion): the monitor loads an
 * application here (`load`, XMODEM, at most FX1_FPGA_APP_SIZE) and calls its
 * first byte (`run app`). */
#define FX1_FPGA_APP_BASE FX1_U32(0xC0000000)
#define FX1_FPGA_APP_SIZE FX1_U32(0x00032000)
#define FX1_FPGA_EXEC_BASE FX1_FPGA_APP_BASE
#define FX1_FPGA_EXEC_SIZE FX1_FPGA_APP_SIZE
/* Target FX1_FPGA_SYSRAM: .text fills the window, .rodata/.data follow in
 * the (data only) SYSRAM, the whole image up to FX1_FPGA_SYSRAM_IMAGE_SIZE,
 * loaded by the stage-2 loader. */
#define FX1_FPGA_SYSRAM_IMAGE_BASE FX1_FPGA_SYSRAM_BASE
#define FX1_FPGA_SYSRAM_IMAGE_SIZE FX1_U32(0x00100000)
/* ISRAM above the monitor (which ends at 0x11760 on this image, probed):
 * executable and 2.3 times faster than the SYSRAM window. The application's
 * hot code (.fast, Source/gcc/fx1_fpga_fast.ld.inc) is copied there at
 * start-up; the stage-2 loader runs there while it loads an image. */
#define FX1_FPGA_FAST_BASE (FX1_FPGA_ISRAM_BASE + FX1_FPGA_MONITOR_SIZE)
#define FX1_FPGA_FAST_SIZE (FX1_FPGA_ISRAM_SIZE - FX1_FPGA_MONITOR_SIZE)
/* Stage-2 loader (Source/fpga/fx1_fpga_loader.c): the monitor loads it at
 * FX1_FPGA_APP_BASE; it moves itself into the free ISRAM above the monitor
 * and runs there, so that an image may take the whole window. */
#define FX1_FPGA_LOADER_BASE (FX1_FPGA_ISRAM_BASE + FX1_FPGA_MONITOR_SIZE)
#define FX1_FPGA_LOADER_SIZE FX1_U32(0x00002000)
/* PL DDR4 (C2 SODIMM), first 256 MiB, same port and same addresses for the
 * CPU and the Ethernet DMA. Data only (not executable). */
#define FX1_FPGA_DDR4_BASE FX1_U32(0xD0000000)
#define FX1_FPGA_DDR4_SIZE FX1_U32(0x10000000)
/* Frame buffers (camera/ISP output, video streaming) at the start of the DDR4,
 * outside every linker region: 32 MiB, e.g. 8 slots of 640 x 640 RGB888
 * (1 228 800 bytes, 4 KiB aligned slots of 1 232 896 bytes). */
#define FX1_FPGA_FRAME_BUF_BASE FX1_FPGA_DDR4_BASE
#define FX1_FPGA_FRAME_BUF_SIZE FX1_U32(0x02000000)

/* Ethernet DMA view: the MAC issues system addresses, so its "IP offset" is
 * the CPU address itself (on the VP it is the offset into DDR). */
#define FX1_ETH_DMA_BASE FX1_U32(0x00000000)
#define FX1_ETH_DMA_SIZE (FX1_FPGA_DDR4_BASE + FX1_FPGA_DDR4_SIZE)

/* Camera image (target FX1_FPGA_CAM): same CPU, monitor and SYSRAM, no PLIC or
 * timer, DDR4 at 0x80000000, MAC DMA in the DDR4. */
#if defined(FX1_FPGA_PROFILE_CAMERA)
#include "fx1/fx1_platform_fpga_camera.h"
#endif

#endif /* FX1_PLATFORM_FPGA_H */
