/**
 * @file neon_aes_gcm_device.h
 * @brief Device-specific AES-GCM accelerator instances.
 * @details
 * FX1 FPGA camera Profile 1 has one AES-GCM accelerator restricted to AES-128-GCM (CSR at FX1_FPGA_AES_CSR_BASE,
 * data window at FX1_FPGA_AES_DATA_BASE, PLIC source FX1_FPGA_IRQ_AES; from PDI profile1_crypto_1712 a DMA controller
 * at FX1_FPGA_AES_DMA_CSR_BASE reaching the staging window FX1_FPGA_AES_DMA_WINDOW_BASE). Other FX1 images have none:
 * neon_aes_gcm_init() then returns NEON_NOT_SUPPORTED.
 */
#ifndef __NEON_AES_GCM_DEVICE_H__
#define __NEON_AES_GCM_DEVICE_H__

#if defined(FX1)
#include "fx1/fx1_memory_map.h" /* FX1_FPGA_AES_DMA_WINDOW_BASE of the camera Profile 1 */
#endif

typedef enum {
    NEON_AES_GCM_0 = 0, /* VLSIT AES-GCM accelerator, CSR at FX1_FPGA_AES_CSR_BASE. */
} neon_aes_gcm_t;

#define NEON_AES_GCM_INSTANCE_COUNT 1U

#endif /* __NEON_AES_GCM_DEVICE_H__ */
