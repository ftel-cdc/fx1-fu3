// ---------------------------------------------------------------------------
// NET_RTP: board support
// DDR calibration status, host-writable memory check, INFO flags, delays.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"

#ifdef NET_RTP_CAM
int ddr_ready(void) { return 1; }   // no status window on the camera_bringup bus (board.h)
#else
int ddr_ready(void) { return read32(DDR_STATUS_ADDR) == DDR_STATUS_READY; }
#endif

// INFO/PING flags: bit 0 = DDR image, bit 1 = DDR calibrated.
// bit 2 = camera image, bit 3 = Ethernet image.
uint32_t app_flags(void) { return APP_FLAGS | APP_FLAGS_CAMERA | APP_FLAGS_ETH | (ddr_ready() ? 2u : 0u); }

// True when [addr, addr + bytes) is host-writable memory.
int region_ok(uint32_t addr, uint32_t bytes) {
    if ((addr & 3u) != 0u || (bytes & 3u) != 0u) return 0;
    if (addr >= SYSRAM_BASE && bytes <= SYSRAM_BYTES && addr - SYSRAM_BASE <= SYSRAM_BYTES - bytes) return 1;
    if (addr >= DDR_BASE && bytes <= DDR_BYTES && addr - DDR_BASE <= DDR_BYTES - bytes) return ddr_ready();
    return 0;
}

void delay_us(uint32_t us) {
    const uint64_t end = read_cycles() + (uint64_t)us * (CPU_CLOCK_HZ / 1000000u);
    while (read_cycles() < end) {}
}
