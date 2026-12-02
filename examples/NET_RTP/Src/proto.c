// ---------------------------------------------------------------------------
// NET_RTP: UART packet protocol
// FX1C requests, FX1R responses and FX1N frame packets (app/uart_test_app.md).
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "proto.h"

uint8_t rx_buf[RX_BUF_BYTES];
uint32_t cur_cmd;
uint32_t cur_seq;

uint32_t get_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint32_t get_u16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }

// Response: words[0..count-1] after the status word.
void send_response(uint32_t status, const uint32_t *words, uint32_t count) {
    uart_puts("FX1R");
    tx_sum = 0u;
    uart_putc((uint8_t)cur_cmd);
    uart_putc((uint8_t)cur_seq);
    uart_u16(4u + 4u * count);
    uart_u32(status);
    for (uint32_t i = 0u; i < count; ++i) uart_u32(words[i]);
    uart_u32(tx_sum);
}

// Response whose payload is `bytes` bytes of memory at `addr` (READ).
void send_memory_response(uint32_t addr, uint32_t bytes) {
    uart_puts("FX1R");
    tx_sum = 0u;
    uart_putc((uint8_t)cur_cmd);
    uart_putc((uint8_t)cur_seq);
    uart_u16(4u + bytes);
    uart_u32(0u);
    for (uint32_t offset = 0u; offset < bytes; offset += 4u) uart_u32(read32(addr + offset));
    uart_u32(tx_sum);
}

void send_frame(uint32_t frame, uint32_t nal_addr, uint32_t bytes, uint32_t enc_cycles,
                       uint32_t t_start, uint32_t t_done, uint32_t flags) {
    uart_puts("FX1N");
    tx_sum = 0u;
    uart_u16(24u);
    uart_u16(0u);
    uart_u32(frame);
    uart_u32(bytes);
    uart_u32(enc_cycles);
    uart_u32(t_start);
    uart_u32(t_done);
    uart_u32(flags);
    for (uint32_t offset = 0u; offset < bytes; offset += 4u) uart_u32(read32(nal_addr + offset));
    uart_u32(tx_sum);
}
