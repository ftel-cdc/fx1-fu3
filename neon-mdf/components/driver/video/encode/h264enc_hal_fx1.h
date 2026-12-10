/*
 * h264enc_hal_fx1.h - HAL for the FX1 platform (CVA6 RV32IMC, bare metal).
 *
 * FX1 FPGA images (FX1/hw/fpga, docs/address_map.md):
 *   - H264 registers: VPU Config slot, 0x0830_0000 (64 KiB used);
 *   - no interrupt is routed to the CPU: the driver polls (use_irq = 0);
 *   - time: the CPU cycle counter mcycle (100 MHz system clock);
 *   - the encoder DMA and the CPU see the same addresses (DMA address =
 *     CPU address): FX1 SYSRAM 0x1000_0000 (2 MiB BRAM, every image) and,
 *     on FX1_DDR4 images, the PL DDR4 window 0x8000_0000..0xFFFF_EFFF
 *     (DDR accesses fault until the controller is calibrated: check
 *     h264enc_hal_fx1_ddr_ready() first);
 *   - the CVA6 configuration has no cacheable region (NrCachedRegionRules
 *     = 0), so DMA buffers need no cache maintenance; the barrier is a
 *     `fence iorw, iorw`.
 *
 * Host test hook: with H264ENC_FX1_HOST_TEST defined, the bus accesses and
 * the cycle counter go to functions the test provides (see the end of this
 * file). Never define it in a target build.
 */
#ifndef H264ENC_HAL_FX1_H
#define H264ENC_HAL_FX1_H

#include <stdint.h>

#include "h264enc_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define H264ENC_FX1_REG_BASE        0x08300000u
#define H264ENC_FX1_CPU_HZ          100000000u
#define H264ENC_FX1_SYSRAM_BASE     0x10000000u
#define H264ENC_FX1_SYSRAM_BYTES    0x00200000u
#define H264ENC_FX1_DDR_BASE        0x80000000u
#define H264ENC_FX1_DDR_END         0xFFFFF000u   /* exclusive; status page above */
#define H264ENC_FX1_DDR_STATUS      0xFFFFF000u   /* {16'hdd4c, 15'b0, calib} */
#define H264ENC_FX1_DDR_READY       0xDD4C0001u

struct h264enc_hal_fx1 {
    uint32_t reg_base;      /* encoder register window */
    uint32_t cpu_mhz;       /* mcycle ticks per microsecond */
    uint32_t q, r;          /* 2^32 = cpu_mhz * q + r (cycles -> us without 64-bit division) */
    uint32_t ddr;           /* 1 = DDR window accepted by the mem_* functions */
};

/* h264enc_hal_fx1_init() flags. */
#define H264ENC_FX1_F_DDR  (1u << 0)   /* FX1_DDR4 image: accept the DDR window for
                                          mem_* (only if the DDR status reads ready) */

/* Fills hal (ops + ctx = fx1). reg_base 0 = H264ENC_FX1_REG_BASE, cpu_hz 0 =
 * H264ENC_FX1_CPU_HZ (must be a multiple of 1 MHz). Without
 * H264ENC_FX1_F_DDR only SYSRAM is accepted and the DDR status page is never
 * read (it is a bus error on images without FX1_DDR4). No .data/.bss
 * state: both structs belong to the caller. Returns 0, -1 on bad arguments,
 * -2 if H264ENC_FX1_F_DDR was given but the DDR is not calibrated. */
int h264enc_hal_fx1_init(struct h264enc_hal *hal, struct h264enc_hal_fx1 *fx1, uint32_t reg_base, uint32_t cpu_hz,
                         uint32_t flags);

uint64_t h264enc_hal_fx1_cycles(void);   /* mcycle (64 bits) */
/* DDR controller calibrated. Only on FX1_DDR4 images (bus error otherwise). */
int h264enc_hal_fx1_ddr_ready(void);

#ifdef H264ENC_FX1_HOST_TEST
/* Provided by the host test (simulated bus and cycle counter). */
uint32_t h264enc_fx1_test_rd32(uint32_t addr);
void h264enc_fx1_test_wr32(uint32_t addr, uint32_t value);
uint8_t h264enc_fx1_test_rd8(uint32_t addr);
void h264enc_fx1_test_wr8(uint32_t addr, uint8_t value);
uint64_t h264enc_fx1_test_cycles(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* H264ENC_HAL_FX1_H */
