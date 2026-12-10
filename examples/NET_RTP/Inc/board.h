#ifndef NET_RTP_BOARD_H
#define NET_RTP_BOARD_H
// ---------------------------------------------------------------------------
// NET_RTP: board memory map and MMIO
// Two platforms (Makefile PLATFORM):
//   fu3 (default)  FX1 FPGA image h264_uart_app_cam_eth (FU3 platform, VP1902).
//   cam            camera_bringup images live-xilinx-isp-h264-eth[-190mhz]
//                  (NET_RTP_CAM): a UART app at 0xC000_0000, loaded by the
//                  resident camera firmware ("load", "run app"); main() returns
//                  to it on EXIT.
// ---------------------------------------------------------------------------

#include <stdint.h>

#ifdef NET_RTP_CAM
#define UART_BASE        0x040e0000u  // set to 115200 (divisor 54) by the resident firmware
#else
#define UART_BASE        0x440d0000u
#endif
#define UART_RBR         0x00u
#define UART_IER         0x04u
#define UART_FCR         0x08u
#define UART_LCR         0x0cu
#define UART_LSR         0x14u
#define LSR_DR           0x01u
#define LSR_THRE         0x20u
#define LSR_TEMT         0x40u
#define STATUS_ADDR      0x0100fff0u
#define STATUS_PASS      0x600dcafeu
#define H264_BASE        0x08300000u
#define CPU_CLOCK_HZ     100000000u
#define ISRAM_BASE       0x00010000u
#define ISRAM_APP_BYTES  0x0000ff00u
#define TS_SHIFT         10u          // frame timestamps are mcycle >> 10

#ifdef NET_RTP_CAM
// No FX1 SYSRAM on the camera_bringup bus. Shared SRAM 0xC000_0000-0xC03F_FFFF:
// app code (<= 200 KiB) at 0xC000_0000, app data and stack 0xC004_0000-0xC007_FFFF,
// the rest is host-writable (WRITE/READ) and holds the encode-order table.
#define SYSRAM_BASE      0xc0080000u
#define SYSRAM_BYTES     0x00380000u
#define STAGING_BASE     0xc0080000u  // CFG_FLAG_ORDER table (no BOOT on this platform)
#define STAGING_BYTES    0x00010000u
#else
#define SYSRAM_BASE      0x10000000u
#define SYSRAM_BYTES     0x00200000u
#define STAGING_BASE     0x10000000u  // BOOT image staging (64 KiB)
#define STAGING_BYTES    0x00010000u
#endif

#undef APP_FLAGS_CAMERA
#define APP_FLAGS_CAMERA 4u
// FX1_APP_ETH: Ethernet RTP streaming (fw/eth, image h264_uart_app_cam_eth):
// ETH_INIT, ETH_CFG, STREAM, ETH_STATUS, ETH_TEST. MAC rings and buffers in
// DDR at ETH_DMA_BASE; the RTP payload is read by the MAC DMA from the NAL
// buffers (scripts/eth/README_rtsp.md).
#include "fx1_eth.h"
#define APP_FLAGS_ETH    8u
#define ETH_DMA_BASE     0xa0000000u  // after the STORE region, FX1_ETH_DMA_BYTES(ETH_RING)
#define ETH_RING         128u
#define DDR_BASE         0x80000000u
#define DDR_BYTES        0x40000000u  // 1 GiB of the 2 GiB window is used
#define REFM_BASE        0x80000000u
#define REFM_BYTES       0x01000000u
#define NAL_BASE         0x81000000u  // STREAM-mode scratch
#define NAL_BYTES        0x01000000u
#define CMB_BASE         0x82000000u
#define CMB_BYTES        0x0e000000u
#define STORE_BASE       0x90000000u  // index table, then NAL data
#define STORE_BYTES      0x10000000u
#define MAX_WIDTH        1920u
#define MAX_HEIGHT       1088u
#define APP_FLAGS        1u
// rtl/platform/memory/m_fpt_fx1_ddr4_subsystem.sv status window: word 0 =
// {16'hdd4c, 15'b0, calib}. DDR accesses before calibration return SLVERR
// (a CVA6 access fault), so the app checks this first. The camera_bringup bus
// has no such window (a read would fault): there ddr_ready() is always 1, the
// resident firmware has already captured into DDR before it runs the app.
#define DDR_STATUS_ADDR  0xfffff000u
#define DDR_STATUS_READY 0xdd4c0001u

// STORE: index table (16 bytes per frame: addr, bytes, cycles, t_done) at
// STORE_BASE, then NAL data. Each frame needs STORE_GUARD x frame_bytes free
// before it starts (an I frame at QP >= 10 is well below one frame size).
#define STORE_GUARD      2u
#define MAX_FRAMES        65535u       // SPARA1.fmenc is 16 bits


// Bus access.
static inline void write32(uint32_t address, uint32_t value) {
    *(volatile uint32_t *)(uintptr_t)address = value;
}

static inline uint32_t read32(uint32_t address) {
    return *(volatile uint32_t *)(uintptr_t)address;
}

static inline void io_fence(void) {
    __asm__ volatile ("fence iorw, iorw" ::: "memory");
}

static inline uint64_t read_cycles(void) {
    uint32_t hi, lo, hi2;
    do {
        __asm__ volatile ("csrr %0, mcycleh" : "=r"(hi));
        __asm__ volatile ("csrr %0, mcycle" : "=r"(lo));
        __asm__ volatile ("csrr %0, mcycleh" : "=r"(hi2));
    } while (hi != hi2);
    return ((uint64_t)hi << 32) | lo;
}

#ifndef NET_RTP_CAM
// BOOT copier (boot/startup.S, section .copier at 0x0001_ff00).
void fx1_copier(uint32_t src, uint32_t bytes) __attribute__((noreturn));
#endif

static inline uint32_t h264_read(uint32_t offset) { return read32(H264_BASE + offset); }
static inline void h264_write(uint32_t offset, uint32_t value) { write32(H264_BASE + offset, value); }

int ddr_ready(void);
uint32_t app_flags(void);
int region_ok(uint32_t addr, uint32_t bytes);
void delay_us(uint32_t us);

#endif
