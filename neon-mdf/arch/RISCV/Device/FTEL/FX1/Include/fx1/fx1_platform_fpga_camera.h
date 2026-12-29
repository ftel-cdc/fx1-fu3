/*
 * FX1 FPGA camera platform: the fx1_v2_fpga camera image "Profile 1" with
 * H.264, Ethernet, crypto, FU3 PLIC and FU3 timer (target FX1_FPGA_CAM).
 *
 * Included at the end of fx1/fx1_platform_fpga.h when FX1_FPGA_PROFILE_CAMERA
 * is defined. CPU, monitor window, SYSRAM, PLIC and timer layouts are the
 * same as on the Ethernet image; this header replaces only the values the
 * camera image implements differently. Every value specific to this image
 * lives here and in Source/gcc/fx1_fpga.ld.S.
 *
 * Current image: PDI /home/shared/fx1_fpga/runs/profile1_crypto_1512/
 * m_fpt_fx1_camera_board_top.pdi (2026-12-16), target live-profile-1:
 * IMX274 -> FOX D-PHY/MIPI CSI-2 (200 MHz) -> FOX ISP v1.08 (100 MHz) ->
 * I420 in DDR4 -> SISLAB H.264 (200 MHz) -> FTEL Ethernet MAC (100 MHz),
 * AES-128-GCM, ChaCha20, ECDSA P-256 and SHA-256 on the CPU bus (100 MHz).
 * Sources in fx1_v2_fpga (dev d5a3461):
 *   docs/address_map.md (Profile 1 MMIO, crypto apertures, DDR map),
 *   docs/interrupt_map.md ("Live Profile 1": PLIC IDs 3..9, timer on MTIP),
 *   camera_bringup/ISP_BRINGUP.md ("Profile 1 with FOX D-PHY and MIPI"),
 *   camera_bringup/fw/profile1_irq.c (reference ISR: ISP W1C status, H.264
 *   STAT read, MAC status, 1 ms timer), fw/profile1_crypto.h,
 *   camera_bringup/fw/net_rtp/ (MAC DMA in DDR4, ETH_DMA_AXI_CFG 0x33).
 * Board probe (tools/fx1_fpga/probe, 2026-12-16): SYSRAM 4 MiB, executable
 * window 0xC0000000 + 200 KiB and the ISRAM above the monitor (which ends at
 * 0x139D0), DDR4 read/write at 0xA0000000..0xBFF00000, 0xD0000000 faults,
 * FU3 timer (ID 0x72130200, 1 kHz reload interrupt on MTIP) and FU3 PLIC
 * (MAC injection claimed as ID 6 on MEIP) present as on the Ethernet image.
 *
 * Dual-core CPU (profile1_dualcpu_ddr4_2212 on, fx1_v2_fpga camera_bringup/PROFILE_1_DUAL.md): two CVA6 at 100 MHz
 * with L1 and a shared 256 KiB L2, same address and interrupt map. Only hart 0 runs applications (hart 1 is parked by
 * the resident firmware and takes no interrupt), so FX1_NUM_HARTS stays 1. The CPU caches one region, not coherent
 * with DMA, chosen when the PDI is built: the DDR4 0xB0000000..0xBFFFFFFF (PROFILE1_DUAL_CACHE=ddr: target
 * FX1_FPGA_CAM_DUAL) or the boot SRAM (boot: the other FX1_FPGA_CAM targets). tools/fx1_fpga/probe tells which.
 *
 * Profile 3 dual (profile3_ddr4_2812, fx1_v2_fpga 974a757 camera_bringup/PROFILE_3_DUAL.md): Profile 1 dual plus the NEO
 * NPU. clk_sys may be 80 MHz (FX1_FPGA_SYS_MHZ); H.264, camera and DDR4 clocks do not change. The probe tells both.
 *
 * Applications run FreeRTOS (tick: FU3 timer) with the MAC, the encoder and
 * the ISP on PLIC sources (rtos/port/fx1/neon_freertos_fx1.c).
 */
#ifndef FX1_PLATFORM_FPGA_CAMERA_H
#define FX1_PLATFORM_FPGA_CAMERA_H

#undef FX1_PLATFORM_NAME
#define FX1_PLATFORM_NAME "FX1 FPGA camera Profile 1 (FOX MIPI + ISP v1.08 + H.264 + ETH + crypto, PLIC + timer)"

/* ---- interrupts ------------------------------------------------------------ */
/* FU3 PLIC sources of Profile 1 (docs/interrupt_map.md, "Live Profile 1"); all
 * active-high level. The ISP and AES IDs differ from the VP map (FX1_IRQ_ISP 3):
 * use these names on this image. */
#define FX1_FPGA_IRQ_AES FX1_U32(3)    /* AES-128-GCM                                   */
#define FX1_FPGA_IRQ_ISP FX1_U32(4)    /* FOX ISP                                       */
#define FX1_FPGA_IRQ_H264 FX1_U32(5)   /* SISLAB H.264, synchronized from 200 to 100 MHz */
#define FX1_FPGA_IRQ_CHACHA FX1_U32(7) /* ChaCha20                                      */
#define FX1_FPGA_IRQ_ECDSA FX1_U32(8)  /* ECDSA P-256                                   */
#define FX1_FPGA_IRQ_SHA FX1_U32(9)    /* SHA-256                                       */
#define FX1_FPGA_IRQ_NPU FX1_U32(10)   /* NEO NPU control interrupt, Profile 3 only     */
#undef FX1_FPGA_IRQ_MASK
#define FX1_FPGA_IRQ_MASK                                                                                       \
    ((FX1_U32(1) << FX1_FPGA_IRQ_AES) | (FX1_U32(1) << FX1_FPGA_IRQ_ISP) | (FX1_U32(1) << FX1_FPGA_IRQ_H264) | \
     (FX1_U32(1) << FX1_IRQ_ETH) | (FX1_U32(1) << FX1_FPGA_IRQ_CHACHA) | (FX1_U32(1) << FX1_FPGA_IRQ_ECDSA) |  \
     (FX1_U32(1) << FX1_FPGA_IRQ_SHA))

/* ---- PL DDR4 ------------------------------------------------------------- */
/* C2 SODIMM behind the shared DDR4 ports: 1 GiB at 0x80000000 (camera streaming
 * window), same addresses for the CPU, the ISP, the H.264 encoder and the
 * Ethernet DMA. Data only (not executable). The resident firmware does not use
 * it while an application runs. */
#undef FX1_FPGA_DDR4_BASE
#define FX1_FPGA_DDR4_BASE FX1_U32(0x80000000)
#undef FX1_FPGA_DDR4_SIZE
#define FX1_FPGA_DDR4_SIZE FX1_U32(0x40000000)

/* DDR4 map of the camera stream (docs/address_map.md, ISP_BRINGUP.md "DDR map"),
 * outside every linker region except the Ethernet DMA area:
 *   0x80000000  16 MiB  H.264 reference frames (3 coded 1920 x 1088 frames)
 *   0x81000000  16 MiB  H.264 NAL output (two 8 MiB areas, one per frame in flight)
 *   0x90000000  32 MiB  ISP frame buffers (I420, 4 MiB each)
 *   0xA0000000   1 MiB  Ethernet descriptor rings, buffers, RTP headers (.eth_dma)
 *   0xA1000000  16 MiB  AES DMA staging window (.aes_dma, PDIs from profile1_crypto_1712)
 *   0xA4000000 144 MiB  NEO NPU and ISP CH2 RGB (Profile 3, FX1_FPGA_NPU_* and FX1_FPGA_RGB_*)
 *   0xB0000000 256 MiB  executable DDR4 (target FX1_FPGA_CAM_DDR, PDIs from profile1_crypto_1712) */
#define FX1_FPGA_H264_REF_BASE FX1_U32(0x80000000)
#define FX1_FPGA_H264_REF_SIZE FX1_U32(0x01000000)
#define FX1_FPGA_H264_NAL_BASE FX1_U32(0x81000000)
#define FX1_FPGA_H264_NAL_SIZE FX1_U32(0x01000000)
#undef FX1_FPGA_FRAME_BUF_BASE
#define FX1_FPGA_FRAME_BUF_BASE FX1_U32(0x90000000)
#undef FX1_FPGA_FRAME_BUF_SIZE
#define FX1_FPGA_FRAME_BUF_SIZE FX1_U32(0x02000000)
/* Profile 3 (PDI profile3_ddr4_2512, fx1_v2_fpga dfe678a camera_bringup/PROFILE_3_DUAL.md and fw/profile_3_map.h) is
 * Profile 1 plus the NEO NPU of Profile 2: CSR at 0x08500000 (four 64 KiB windows; nothing answers there on
 * Profile 1), PLIC source 10. The NPU's DMA is a master of the DDR4 multiplexer alone: it reaches no SYSRAM. Its
 * buffers and the ISP's CH2 RGB slots lie below 0xB0000000, which no CPU of these images caches. */
#define FX1_FPGA_NPU_CSR_BASE FX1_U32(0x08500000)
#define FX1_FPGA_NPU_INPUT_BASE FX1_U32(0xA4000000) /* input tensor                                   */
#define FX1_FPGA_NPU_INPUT_SIZE FX1_U32(0x01000000)
#define FX1_FPGA_NPU_MODEL_BASE FX1_U32(0xA5000000) /* program and weights, loaded by the stage-2 loader */
#define FX1_FPGA_NPU_MODEL_SIZE FX1_U32(0x04000000)
#define FX1_FPGA_NPU_ARENA_BASE FX1_U32(0xA9000000) /* intermediate tensors                           */
#define FX1_FPGA_NPU_ARENA_SIZE FX1_U32(0x01000000)
#define FX1_FPGA_NPU_WORK_BASE FX1_U32(0xAA000000) /* stage, row stack, raw outputs, scratch          */
#define FX1_FPGA_NPU_WORK_SIZE FX1_U32(0x01000000)
#define FX1_FPGA_RGB_BUF_BASE FX1_U32(0xAB000000) /* ISP CH2: 4 slots of 8 MiB                        */
#define FX1_FPGA_RGB_BUF_SIZE FX1_U32(0x02000000)
#define FX1_FPGA_RGB_SLOT_BYTES FX1_U32(0x00800000)
/* The MAC DMA of this image reaches only the DDR4 (not the SYSRAM): the
 * linker puts .eth_dma here (NOLOAD, never cleared). */
#define FX1_FPGA_ETH_DMA_BASE FX1_U32(0xA0000000)
#define FX1_FPGA_ETH_DMA_SIZE FX1_U32(0x00100000)
/* AES DMA staging window (PDIs from profile1_crypto_1712, fx1_v2_fpga d82c4f7 m_fpt_fx1_profile1_aes_dma.sv): the
 * AXI manager of the AES DMA controller reaches only DDR4 addresses 0xA1xxxxxx and the AES FIFO; every other address
 * is a DECERR. The linker puts .aes_dma here (NOLOAD, never cleared): AES-GCM driver bounce buffer and zero-copy
 * buffers of the application (e.g. SRTP packets). */
#define FX1_FPGA_AES_DMA_WINDOW_BASE FX1_U32(0xA1000000)
#define FX1_FPGA_AES_DMA_WINDOW_SIZE FX1_U32(0x01000000)
/* Executable DDR4 (PDIs from profile1_crypto_1712, fx1_v2_fpga e697a3e): the CVA6 fetches instructions from
 * 0xB0000000..0xBFFFFFFF (no cache, like the SYSRAM window). Target FX1_FPGA_CAM_DDR links its image here; the
 * resident firmware's `load ddr` / `run ddr` and the stage-2 loader both accept it. MON(+0x38) bit 0 reports DDR
 * calibration. */
#define FX1_FPGA_DDR_EXEC_BASE FX1_U32(0xB0000000)
#define FX1_FPGA_DDR_EXEC_SIZE FX1_U32(0x10000000)
/* Target FX1_FPGA_CAM_DDR (fx1_fpga_ddr.ld.S): load image in the first 128 MiB, as the FPGA team's DDR app linker
 * (camera_bringup/fw/profile1_ddr_app.ld); the second 128 MiB stays free for the application. */
#define FX1_FPGA_DDR_IMAGE_SIZE FX1_U32(0x08000000)
#define FX1_FPGA_DDR_CALIBRATED_REG (FX1_FPGA_CAM_MON_BASE + FX1_U32(0x38))

/* ---- camera and video peripherals (CFGBUS) -------------------------------- */
#define FX1_FPGA_CSI_BASE FX1_U32(0x08100000)  /* FOX (FTEL) CSI-2 RX v1.2 (IP_VERSION 0x00010200)       */
#define FX1_FPGA_SENSOR_I2C_BASE FX1_U32(0x08101000) /* AXI IIC to the IMX274 (7-bit address 0x1A)       */
#define FX1_FPGA_SENSOR_GPIO_BASE FX1_U32(0x08102000) /* IMX274 XCLR and power                          */
/* Camera monitor: CSI frame/line counters, XPHY status, per-lane XPHY delay override (+0x18/+0x1C) and
 * read-back (+0x24/+0x28), HS timing (+0x30/+0x34) (fw/camera_live_probe.c MON()). */
#define FX1_FPGA_CAM_MON_BASE FX1_U32(0x08201000)
#define FX1_FPGA_ISP_BASE FX1_U32(0x08210000)  /* FOX ISP v1.08 CSR                                     */
#define FX1_FPGA_H264_BASE FX1_U32(0x08300000) /* SISLAB H.264 encoder CSR                              */
/* Encoder clock (own MMCM): converts the encoder's PERF_CYCLES to time. */
#define FX1_FPGA_H264_CLOCK_HZ FX1_U32(200000000)

/* ---- crypto accelerators (docs/address_map.md, fw/profile1_crypto.h) ------- */
#define FX1_FPGA_AES_CSR_BASE FX1_U32(0x08600000)    /* AES-128-GCM CSR (APB)                    */
#define FX1_FPGA_AES_DATA_BASE FX1_U32(0x08610000)   /* AXI: input +0x000, output +0x800         */
#define FX1_FPGA_CHACHA_CSR_BASE FX1_U32(0x08620000) /* ChaCha20: ctrl, status, key, nonce, data */
/* VLSIT DMA controller of the AES engine (profile1_crypto_1712 on): 2 channels, 2 request lines (0 = AES input,
 * 1 = AES output), 32-bit AXI, bursts of at most 16 beats, interrupt not connected (polled). Older Profile 1 PDIs
 * decode nothing here (an access traps): drivers use it only with CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA. */
#define FX1_FPGA_AES_DMA_CSR_BASE FX1_U32(0x08630000)
#define FX1_FPGA_ECDSA_CSR_BASE FX1_U32(0x08640000)  /* ECDSA P-256, indirect buffer (APB)       */
#define FX1_FPGA_SHA_CSR_BASE FX1_U32(0x08660000)    /* SHA-256 CSR (APB)                        */
#define FX1_FPGA_SHA_DATA_BASE FX1_U32(0x08670000)   /* AXI: input +0x000, digest +0x800         */

/* ---- Ethernet ------------------------------------------------------------- */
/* DMA view: system addresses (offset = CPU address); the window ends with the
 * DDR4, so a payload pointer into the SYSRAM is refused instead of read as
 * garbage. */
#undef FX1_ETH_DMA_BASE
#define FX1_ETH_DMA_BASE FX1_U32(0x00000000)
#undef FX1_ETH_DMA_SIZE
#if defined(FX1_FPGA_DDR_CACHED)
/* Target FX1_FPGA_CAM_DUAL: the image and its heap lie in the cached DDR4 from FX1_FPGA_DDR_EXEC_BASE on, which the
 * MAC would read behind the CPU's back: a payload pointer there is refused, as one into the SYSRAM. */
#define FX1_ETH_DMA_SIZE FX1_FPGA_DDR_EXEC_BASE
#else
#define FX1_ETH_DMA_SIZE (FX1_FPGA_DDR4_BASE + FX1_FPGA_DDR4_SIZE)
#endif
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
