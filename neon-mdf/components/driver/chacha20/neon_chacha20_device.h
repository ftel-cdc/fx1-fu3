/**
 * @file neon_chacha20_device.h
 * @brief Device-specific ChaCha20 accelerator instances.
 * @details
 * FX1 FPGA camera Profile 1 has one ChaCha20 keystream engine (CSR at FX1_FPGA_CHACHA_CSR_BASE). Other FX1
 * images have none: neon_chacha20_init() then returns NEON_NOT_SUPPORTED.
 */
#ifndef __NEON_CHACHA20_DEVICE_H__
#define __NEON_CHACHA20_DEVICE_H__

typedef enum {
    NEON_CHACHA20_0 = 0, /* ChaCha20 block engine, CSR at FX1_FPGA_CHACHA_CSR_BASE. */
} neon_chacha20_t;

#define NEON_CHACHA20_INSTANCE_COUNT 1U

#endif /* __NEON_CHACHA20_DEVICE_H__ */
