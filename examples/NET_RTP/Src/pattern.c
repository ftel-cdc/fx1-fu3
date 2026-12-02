// ---------------------------------------------------------------------------
// NET_RTP: test pattern
// Diagonal gradient, moving box, moving chroma ramps; bit-exact with fx1_uart_test.py.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "h264enc.h"
#include "pattern.h"

static uint32_t pattern_y(uint32_t x, uint32_t y, uint32_t k, uint32_t bx, uint32_t by) {
    if (x - bx < 64u && y - by < 64u) return 235u;
    return 16u + ((((x + 4u * k) & 255u) + ((y + 2u * k) & 255u)) >> 2);
}

void pattern_frame(uint32_t base, uint32_t k) {
    const uint32_t w = cfg.width, h = cfg.height;
    const uint32_t bx = (k * 8u) % (w - 64u), by = (k * 4u) % (h - 64u);
    uint32_t addr = base;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; x += 4u) {
            uint32_t word = 0u;
            for (uint32_t i = 0; i < 4u; ++i) word |= pattern_y(x + i, y, k, bx, by) << (8u * i);
            write32(addr, word);
            addr += 4u;
        }
    }
    for (uint32_t plane = 0; plane < 2u; ++plane) {
        for (uint32_t y = 0; y < h / 2u; ++y) {
            for (uint32_t x = 0; x < w / 2u; x += 4u) {
                uint32_t word = 0u;
                for (uint32_t i = 0; i < 4u; ++i) {
                    const uint32_t v = plane == 0u ? 64u + (((x + i) + 2u * k) & 127u)
                                                   : 64u + ((y + k) & 127u);
                    word |= v << (8u * i);
                }
                write32(addr, word);
                addr += 4u;
            }
        }
    }
    io_fence();
}
