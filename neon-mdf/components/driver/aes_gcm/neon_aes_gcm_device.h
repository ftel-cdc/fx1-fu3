/**
 * @file neon_aes_gcm_device.h
 * @brief Device-specific AES-GCM accelerator instances.
 * @details
 * FX1 FPGA camera Profile 1 has one AES-GCM accelerator restricted to AES-128-GCM (CSR at FX1_FPGA_AES_CSR_BASE,
 * data window at FX1_FPGA_AES_DATA_BASE, PLIC source FX1_FPGA_IRQ_AES). Other FX1 images have none:
 * neon_aes_gcm_init() then returns NEON_NOT_SUPPORTED.
 */
#ifndef __NEON_AES_GCM_DEVICE_H__
#define __NEON_AES_GCM_DEVICE_H__

typedef enum {
    NEON_AES_GCM_0 = 0, /* VLSIT AES-GCM accelerator, CSR at FX1_FPGA_AES_CSR_BASE. */
} neon_aes_gcm_t;

#define NEON_AES_GCM_INSTANCE_COUNT 1U

#endif /* __NEON_AES_GCM_DEVICE_H__ */
