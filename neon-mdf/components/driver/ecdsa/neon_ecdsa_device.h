/**
 * @file neon_ecdsa_device.h
 * @brief Device-specific ECDSA accelerator instances.
 * @details
 * FX1 FPGA camera Profile 1 has one digital signature engine built for ECDSA P-256 (CSR at
 * FX1_FPGA_ECDSA_CSR_BASE, PLIC source FX1_FPGA_IRQ_ECDSA). Other FX1 images have none:
 * neon_ecdsa_init() then returns NEON_NOT_SUPPORTED.
 */
#ifndef __NEON_ECDSA_DEVICE_H__
#define __NEON_ECDSA_DEVICE_H__

typedef enum {
    NEON_ECDSA_0 = 0, /* VLSIT digital signature IP, CSR at FX1_FPGA_ECDSA_CSR_BASE. */
} neon_ecdsa_t;

#define NEON_ECDSA_INSTANCE_COUNT 1U

#endif /* __NEON_ECDSA_DEVICE_H__ */
