/**
 * @file fx1_isp_csr_ext.h
 * @brief FTEL ISP controller registers outside the generated v1.08 register bank (fx1_isp_csr.h).
 * @details
 * * Added by the fox_isp branch hcmut (31be072 "Skip CH2 RGB frames when buffers are held to keep NV12 video
 *   flowing", b4ea050 "fix bug drop frame"; isp_regs_pkg.sv A_CH1_* / A_CH2_DROP_COUNT, decoded in isp_csr_ctl.sv),
 *   built into the FPGA camera Profile 1 PDI profile1_1812. COMMON_VER_ID stays 0x00010008.
 * * Older v1.08 builds decode none of them: a read returns 0 and a write is ignored, so the counters read 0 there.
 * * CH2 RGB skip: with CH2 and CH0 or CH1 enabled (OUTPUT_ENABLE 0x5, 0x6, 0x7) a frame is admitted for CH2 only
 *   when CH2_ODMA_BUF_FREE has more free slots than earlier RGB frames still waiting for theirs; otherwise the frame
 *   goes to the YUV outputs only (no CH2 DONE, metadata or CH2_ODMA_FRAME_COUNT for it) and CH2_DROP_COUNT counts it.
 *   The RGB DMA takes its ring slot, or the lowest-numbered FREE slot when that one is held: service CH2 by its DONE
 *   bitmap and frame IDs (TUNE_CH2_BUFn_FRAME), never by assumed slot order or one CH2 DONE per video frame.
 * * CH1 slot guard: a live stream with CH1 as the primary output (OUTPUT_ENABLE[1:0] = 2) and
 *   INPUT_SRC_CTRL.DROP drops the whole input frame when no CH1 slot is free (CH1_NO_BUF_DROP_COUNT) instead of
 *   stalling the input. CH1_SLOT_CTRL.FLEX lets that channel take any FREE slot (out of ring order,
 *   CH1_SLOT_SKIP_COUNT); it is 0 after reset and the Neon ISP session backend needs it 0 (in-order retirement).
 */

#ifndef FX1_ISP_CSR_EXT_H
#define FX1_ISP_CSR_EXT_H

/* CH1_SLOT_CTRL (RW, changes only while the ISP is idle, else ERR MODE): bit 0 FLEX = free-slot selection. */
#define FX1_ISP_CH1_SLOT_CTRL_OFFSET 0x0000327Cu
#define FX1_ISP_CH1_SLOT_CTRL_FLEX_MASK 0x00000001u
/* CH1_NO_BUF_DROP_COUNT (RO): CH1-primary input frames dropped because no CH1 slot was free. */
#define FX1_ISP_CH1_NO_BUF_DROP_COUNT_OFFSET 0x00003294u
/* CH1_STALL_CYCLES (RO): ISP clock cycles a CH1 frame waited for its FREE slot. */
#define FX1_ISP_CH1_STALL_CYCLES_OFFSET 0x00003298u
/* CH1_SLOT_SKIP_COUNT (RO): CH1 frames written to a slot other than the ring head (FLEX mode). */
#define FX1_ISP_CH1_SLOT_SKIP_COUNT_OFFSET 0x0000329Cu
/* CH2_DROP_COUNT (RO): frames admitted without CH2 because every RGB slot was held (wraps modulo 2^32). The CH1
 * counters and this one clear on a common reset, not on a DMA-only reset. */
#define FX1_ISP_CH2_DROP_COUNT_OFFSET 0x00003494u

#endif /* FX1_ISP_CSR_EXT_H */
