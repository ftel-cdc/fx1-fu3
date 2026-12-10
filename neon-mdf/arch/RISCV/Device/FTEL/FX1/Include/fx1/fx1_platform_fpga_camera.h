/*
 * FX1 FPGA camera platform: the fx1_v2_fpga camera image with H.264 and
 * Ethernet (target FX1_FPGA_CAM).
 *
 * Included at the end of fx1/fx1_platform_fpga.h when FX1_FPGA_PROFILE_CAMERA
 * is defined. CPU, monitor and SYSRAM are the same as on the Ethernet image;
 * this header replaces only the values the camera image implements
 * differently. Every value specific to this image lives here and in
 * Source/gcc/fx1_fpga.ld.S.
 *
 * Current image: PDI /home/shared/fx1_fpga/runs/Xmipi_Fisp_Fh264_Feth_1210/
 * m_fpt_fx1_camera_board_top.pdi (2026-12-10), profile
 * live-fox-isp-h264-eth-190mhz: IMX274 -> Xilinx CSI-2 RX -> FOX ISP v1.07
 * (100 MHz) -> I420 in DDR4 -> SISLAB H.264 (190 MHz) -> FTEL Ethernet MAC.
 * Sources in fx1_v2_fpga (dev 72817ad):
 *   camera_bringup/ISP_BRINGUP.md (profile, DDR map, image padding),
 *   camera_bringup/fw/camera_live_probe.c (resident firmware: sensor, CSI RX
 *   and ISP set-up, CH0 snapshot sequence),
 *   camera_bringup/fw/fox_isp_stream_app.c, fw/net_rtp/ (reference stream
 *   app: MAC DMA in DDR4, ETH_DMA_AXI_CFG 0x33, descriptor read-back).
 * Board probe (tools/fx1_fpga/probe, 2026-12-10): SYSRAM 4 MiB, executable
 * window 0xC0000000 + 200 KiB, monitor in the ISRAM up to 0x11D64, DDR4
 * read/write at 0xA0000000..0xBFF00000, 0xD0000000 faults, the PLIC
 * (0x0C000000) and the timer (0x0C000200) fault: this image has neither.
 *
 * No interrupt reaches the CPU: applications are bare metal and poll
 * (CONFIG_NEON_MDF_NET_NO_SYS); FreeRTOS cannot run here.
 */
#ifndef FX1_PLATFORM_FPGA_CAMERA_H
#define FX1_PLATFORM_FPGA_CAMERA_H

#undef FX1_PLATFORM_NAME
#define FX1_PLATFORM_NAME "FX1 FPGA camera (fx1_v2_fpga FOX ISP + H.264 + ETH, no PLIC/timer)"

/* ---- capabilities -------------------------------------------------------- */
#undef FX1_HAS_INTERRUPTS
#define FX1_HAS_INTERRUPTS 0 /* no PLIC, no timer: nothing drives MEIP/MTIP */
#undef FX1_HAS_PLIC_FU3
#define FX1_HAS_PLIC_FU3 0
#undef FX1_HAS_TICK_TIMER
#define FX1_HAS_TICK_TIMER 0
#undef FX1_FPGA_IRQ_MASK
#define FX1_FPGA_IRQ_MASK FX1_U32(0)

/* ---- PL DDR4 ------------------------------------------------------------- */
/* C2 SODIMM behind the shared DDR4 ports: 1 GiB at 0x80000000, same addresses
 * for the CPU, the ISP, the H.264 encoder and the Ethernet DMA. Data only (not
 * executable). The resident firmware does not use it while an application
 * runs. */
#undef FX1_FPGA_DDR4_BASE
#define FX1_FPGA_DDR4_BASE FX1_U32(0x80000000)
#undef FX1_FPGA_DDR4_SIZE
#define FX1_FPGA_DDR4_SIZE FX1_U32(0x40000000)

/* DDR4 map of the camera stream (ISP_BRINGUP.md, "DDR map"), outside every
 * linker region except the Ethernet DMA area:
 *   0x80000000  16 MiB  H.264 reference frames (3 coded 1920 x 1088 frames)
 *   0x81000000  16 MiB  H.264 NAL output (two 8 MiB areas, one per frame in flight)
 *   0x90000000  32 MiB  ISP capture slots (I420, 4 MiB each)
 *   0xA0000000   1 MiB  Ethernet descriptor rings, buffers, RTP headers (.eth_dma) */
#define FX1_FPGA_H264_REF_BASE FX1_U32(0x80000000)
#define FX1_FPGA_H264_REF_SIZE FX1_U32(0x01000000)
#define FX1_FPGA_H264_NAL_BASE FX1_U32(0x81000000)
#define FX1_FPGA_H264_NAL_SIZE FX1_U32(0x01000000)
#undef FX1_FPGA_FRAME_BUF_BASE
#define FX1_FPGA_FRAME_BUF_BASE FX1_U32(0x90000000)
#undef FX1_FPGA_FRAME_BUF_SIZE
#define FX1_FPGA_FRAME_BUF_SIZE FX1_U32(0x02000000)
/* The MAC DMA of this image reaches only the DDR4 (not the SYSRAM): the
 * linker puts .eth_dma here (NOLOAD, never cleared). */
#define FX1_FPGA_ETH_DMA_BASE FX1_U32(0xA0000000)
#define FX1_FPGA_ETH_DMA_SIZE FX1_U32(0x00100000)

/* ---- camera and video peripherals (CFGBUS) -------------------------------- */
#define FX1_FPGA_CSI_BASE FX1_U32(0x08100000)  /* Xilinx CSI-2 RX (resident firmware) */
#define FX1_FPGA_ISP_BASE FX1_U32(0x08210000)  /* FOX ISP v1.07 CSR                    */
#define FX1_FPGA_H264_BASE FX1_U32(0x08300000) /* SISLAB H.264 encoder CSR             */

/* ---- Ethernet ------------------------------------------------------------- */
/* DMA view: system addresses (offset = CPU address); the window ends with the
 * DDR4, so a payload pointer into the SYSRAM is refused instead of read as
 * garbage. */
#undef FX1_ETH_DMA_BASE
#define FX1_ETH_DMA_BASE FX1_U32(0x00000000)
#undef FX1_ETH_DMA_SIZE
#define FX1_ETH_DMA_SIZE (FX1_FPGA_DDR4_BASE + FX1_FPGA_DDR4_SIZE)
/* ETH_DMA_AXI_CFG: bufferable + modifiable (0011) for reads and writes. It
 * resets to 0, and the 32 -> 512-bit upsizer in front of the DDR4 controller
 * (no narrow bursts) then splits the descriptor and data bursts: the DMA read
 * DES1 from the next 64-byte line (fx1_v2_fpga fw/net_rtp/fx1_eth.c,
 * FX1_ETH_AXI_CACHE, board 2026-12-01). */
#define FX1_ETH_DMA_AXI_CACHE FX1_U32(0x33)
/* Descriptors in DDR4: AXI orders neither the CPU's writes against the DMA's
 * reads nor writes of different IDs; every descriptor word is read back before
 * the next one (fx1_eth.c), as fx1_v2_fpga fw/net_rtp/fx1_eth.c tx_frame() does,
 * on top of eth_drv.c's read-backs before OWN and before the doorbell. */
#define FX1_ETH_DESC_READBACK 1

#endif /* FX1_PLATFORM_FPGA_CAMERA_H */
