/**
 * @file neon_video_device.h
 * @brief Device-specific video codec instances.
 * @details
 * FX1 has one H.264 encoder (SISLAB H.264 2.4.0) and no decoder. The encoder register window and the CPU
 * address of encoder DMA address 0 come from Kconfig (CONFIG_NEON_MDF_H264ENC_REG_BASE and
 * CONFIG_NEON_MDF_H264ENC_DMA_BASE, menu "FTEL FX1 video stack"); without sdkconfig.h the FX1 FPGA H.264
 * image values are used. Define NEON_VIDEO_ENC0_REG_BASE / NEON_VIDEO_ENC0_DMA_BASE to override them.
 */
#ifndef __NEON_VIDEO_DEVICE_H__
#define __NEON_VIDEO_DEVICE_H__

#include <stdint.h>
#include "neon_config.h"

typedef enum {
    NEON_VIDEO_ENC0 = 0, /* H.264 encoder, registers at NEON_VIDEO_ENC0_REG_BASE. */
    NEON_VIDEO_DEC0 = 1, /* Reserved: FX1 has no decoder; the decoder API returns NEON_NOT_SUPPORTED. */
} neon_video_t;

/* Encoder instances: NEON_VIDEO_ENC0 .. NEON_VIDEO_ENC0 + count - 1. */
#define NEON_VIDEO_ENC_INSTANCE_COUNT 1U

#ifndef NEON_VIDEO_ENC0_REG_BASE
#if defined(CONFIG_NEON_MDF_H264ENC_REG_BASE)
#define NEON_VIDEO_ENC0_REG_BASE ((uint32_t)CONFIG_NEON_MDF_H264ENC_REG_BASE)
#else
/* VPU Config slot of the FX1 FPGA H.264 images (FX1/hw/fpga). The VP only reserves 0x1102_0000. */
#define NEON_VIDEO_ENC0_REG_BASE 0x08300000UL
#endif
#endif

#ifndef NEON_VIDEO_ENC0_DMA_BASE
#if defined(CONFIG_NEON_MDF_H264ENC_DMA_BASE)
#define NEON_VIDEO_ENC0_DMA_BASE ((uint32_t)CONFIG_NEON_MDF_H264ENC_DMA_BASE)
#else
/* 0: the encoder DMA issues system addresses (FX1 FPGA images). */
#define NEON_VIDEO_ENC0_DMA_BASE 0x0UL
#endif
#endif

#endif /* __NEON_VIDEO_DEVICE_H__ */
