/**
 * @file neon_sha_device.h
 * @brief Device-specific hash accelerator instances.
 * @details
 * FX1 FPGA camera Profile 1 has one SHA2/SHA3 hash IP built for SHA-256 with one context (CSR at
 * FX1_FPGA_SHA_CSR_BASE, data window at FX1_FPGA_SHA_DATA_BASE, PLIC source FX1_FPGA_IRQ_SHA). Other FX1
 * images have none: neon_sha_init() then returns NEON_NOT_SUPPORTED.
 */
#ifndef __NEON_SHA_DEVICE_H__
#define __NEON_SHA_DEVICE_H__

typedef enum {
    NEON_SHA_0 = 0, /* VLSIT SHA2/SHA3 hash IP, CSR at FX1_FPGA_SHA_CSR_BASE. */
} neon_sha_t;

#define NEON_SHA_INSTANCE_COUNT 1U

#endif /* __NEON_SHA_DEVICE_H__ */
