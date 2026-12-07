#ifndef RTP_RAW_BOARD_H
#define RTP_RAW_BOARD_H
// ---------------------------------------------------------------------------
// RTP_RAW_STREAM: board memory map
// FX1 camera_bringup image xilinx-isp-h264-eth (VP1902): Xilinx CSI-2 RX ->
// FOX ISP v1.07 -> C2 DDR4, FTEL MAC on FMC02. This firmware is a UART app:
// the resident camera firmware loads it with "load" (XMODEM) and starts it
// with "run app"; main() returns to the resident firmware.
// ---------------------------------------------------------------------------

#include <stdint.h>

#define SYS_HZ          100000000u
#define UART0_BASE      0x040E0000u      /* 16550-style, set to 115200 by the resident firmware */
#define ISP_BASE        0x08210000u      /* FOX ISP CSR (camera_live_probe.c ISP()) */

/* DDR window 0x8000_0000-0xBFFF_FFFF (C2 DDR4). The resident firmware uses
 * 0x8000_0000-0x8FFF_FFFF (H.264), 0x9000_0000 and 0x9040_0000 (NV12 slots). */
#ifndef RGB_BUF_BASE
#define RGB_BUF_BASE    0x91000000u      /* two RGB888 frame buffers, 1 MiB apart */
#endif
#define RGB_BUF_STRIDE  0x00100000u
#ifndef ETH_DMA_BASE
#define ETH_DMA_BASE    0xA0000000u      /* MAC rings, header and receive buffers */
#endif
#define ETH_RING_LEN    128u

/* Stream defaults (Makefile overrides). Host byte order. */
#ifndef DEST_IP
#define DEST_IP         0xAC1B360Au      /* 172.27.54.10, the gateway PC */
#endif
#ifndef DEST_PORT
#define DEST_PORT       5005u
#endif
#ifndef SRC_PORT
#define SRC_PORT        5005u
#endif
#ifndef RAW_FRAMES
#define RAW_FRAMES      0u               /* frames to send, 0 = until a UART key */
#endif

static inline uint32_t rd32(uint32_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static inline void wr32(uint32_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }
static inline void io_fence(void) { __asm__ volatile ("fence iorw, iorw" ::: "memory"); }

#endif
