#ifndef ISP_HAL_H
#define ISP_HAL_H

#include <stddef.h>
#include <stdint.h>
#include "isp_types.h"

/* Lowest-level board HAL. MMIO and DMA addresses are assigned by the BSP.
 * This layer exposes hardware/SoC primitives; camera stream lifecycle, buffer
 * ownership and frame notifications are handled by isp_driver_ops_t and
 * isp_stream_ops_t above it. No allocation or OS-specific handle is implied. */
typedef struct {
    void *user;
    uint32_t (*read32)(void *user, uintptr_t address);
    void (*write32)(void *user, uintptr_t address, uint32_t value);
    isp_status_t (*clock_set)(void *user, uint32_t clock_id, uint32_t rate_hz,
                              uint8_t enable);
    isp_status_t (*reset_set)(void *user, uint32_t reset_id, uint8_t asserted);
    isp_status_t (*gpio_set)(void *user, uint32_t pin, uint8_t level);
    isp_status_t (*i2c_read)(void *user, uint8_t bus, uint8_t addr,
                             uint16_t reg, uint16_t *value);
    isp_status_t (*i2c_write)(void *user, uint8_t bus, uint8_t addr,
                              uint16_t reg, uint16_t value);
    /* irq_attach callback must only acknowledge IRQ and enqueue work. */
    isp_status_t (*irq_attach)(void *user, uint32_t irq,
                               void (*callback)(void *), void *callback_user);
    isp_status_t (*irq_enable)(void *user, uint32_t irq, uint8_t enable);
    uint64_t (*time_us)(void *user);
    void (*dma_sync_for_device)(void *user, void *buffer, size_t size);
    void (*dma_sync_for_cpu)(void *user, void *buffer, size_t size);
} isp_hal_ops_t;

#endif
