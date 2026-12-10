// ---------------------------------------------------------------------------
// NET_RTP: system and memory commands
// PING, INFO, BAUD, WRITE, READ, MEMTEST, BOOT.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "proto.h"
#include "h264enc.h"
#include "camera.h"
#include "commands.h"

void cmd_ping(void) {
    const uint32_t words[4] = {APP_MAGIC, APP_VERSION, CPU_CLOCK_HZ, app_flags()};
    send_response(0u, words, 4u);
}

void cmd_info(void) {
    const uint32_t words[14] = {
        app_flags(), REFM_BASE, REFM_BYTES, NAL_BASE, NAL_BYTES, CMB_BASE, CMB_BYTES,
        STORE_BASE, STORE_BYTES, STAGING_BASE, STAGING_BYTES, MAX_WIDTH, MAX_HEIGHT, TS_SHIFT,
    };
    send_response(0u, words, 14u);
}

void cmd_baud(const uint8_t *p, uint32_t len) {
    if (len != 4u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t divisor = get_u32(p);
    if (divisor == 0u || divisor > 0xffffu) { send_response(ERR_BAD_CFG, 0, 0u); return; }
    send_response(0u, &divisor, 1u);
    uart_drain();
    uart_set_divisor(divisor);
}

// WRITE payload: addr:u32 data[len-4]; the data is streamed straight to memory.
void cmd_write_stream(uint32_t len, uint32_t *sum) {
    uint8_t head[4];
    for (uint32_t i = 0; i < 4u; ++i) {
        const int c = uart_getc_timeout(20000000u);
        if (c < 0) { send_response(ERR_BAD_LEN, 0, 0u); return; }
        head[i] = (uint8_t)c;
        *sum += (uint32_t)c;
    }
    const uint32_t addr = get_u32(head), bytes = len - 4u;
    const int ok = region_ok(addr, bytes);
    uint32_t word = 0u;
    for (uint32_t i = 0; i < bytes; ++i) {
        const int c = uart_getc_timeout(20000000u);
        if (c < 0) { send_response(ERR_BAD_LEN, 0, 0u); return; }
        *sum += (uint32_t)c;
        word |= (uint32_t)c << (8u * (i & 3u));
        if ((i & 3u) == 3u) {
            if (ok) write32(addr + (i & ~3u), word);
            word = 0u;
        }
    }
    uint8_t tail[4];
    for (uint32_t i = 0; i < 4u; ++i) {
        const int c = uart_getc_timeout(20000000u);
        if (c < 0) { send_response(ERR_BAD_LEN, 0, 0u); return; }
        tail[i] = (uint8_t)c;
    }
    io_fence();
    if (get_u32(tail) != *sum) { send_response(ERR_BAD_SUM, sum, 1u); return; }
    send_response(ok ? 0u : ERR_BAD_ADDR, &bytes, 1u);
}

void cmd_read(const uint8_t *p, uint32_t len) {
    if (len != 8u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t addr = get_u32(p), bytes = get_u32(p + 4);
    if (bytes > 32768u || !region_ok(addr, bytes)) { send_response(ERR_BAD_ADDR, 0, 0u); return; }
    send_memory_response(addr, bytes);
}

// MEMTEST payload: addr:u32 bytes:u32 seed:u32. Writes an address/seed
// pattern, reads it back; reports errors, first bad address, write and read
// cycles.
void cmd_memtest(const uint8_t *p, uint32_t len) {
    if (len != 12u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t addr = get_u32(p), bytes = get_u32(p + 4), seed = get_u32(p + 8);
    if (!region_ok(addr, bytes)) { send_response(ERR_BAD_ADDR, 0, 0u); return; }
    const uint64_t t0 = read_cycles();
    for (uint32_t off = 0; off < bytes; off += 4u) write32(addr + off, (addr + off) ^ seed ^ (off << 7));
    io_fence();
    const uint64_t t1 = read_cycles();
    uint32_t errors = 0u, first_bad = 0u, bad_value = 0u;
    for (uint32_t off = 0; off < bytes; off += 4u) {
        const uint32_t v = read32(addr + off);
        if (v != ((addr + off) ^ seed ^ (off << 7))) {
            if (errors == 0u) { first_bad = addr + off; bad_value = v; }
            errors++;
        }
    }
    const uint64_t t2 = read_cycles();
    const uint32_t words[5] = {errors, first_bad, bad_value, (uint32_t)(t1 - t0), (uint32_t)(t2 - t1)};
    send_response(errors ? ERR_MEMTEST : 0u, words, 5u);
}

#ifdef NET_RTP_CAM
// No BOOT copier on the camera_bringup images: load a new app with the resident
// firmware ("load", "run app") after EXIT.
void cmd_boot(const uint8_t *p, uint32_t len) {
    (void)p; (void)len;
    send_response(ERR_BAD_CMD, 0, 0u);
}

// EXIT: stop the encoder and the camera writer, answer, set UART0 back to the
// resident firmware's 115200 baud and return from main() to it.
uint32_t app_exit_requested;
void cmd_exit(void) {
    h264_write(H264_SCON, 0u);
    cam_writer_stop();
    send_response(0u, 0, 0u);
    uart_drain();
    uart_set_divisor(54u);
    app_exit_requested = 1u;
}
#else
// BOOT payload: bytes:u32 sum:u32 -- image already written to STAGING_BASE.
void cmd_boot(const uint8_t *p, uint32_t len) {
    if (len != 8u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t bytes = get_u32(p), expected = get_u32(p + 4);
    if (bytes == 0u || (bytes & 3u) != 0u || bytes > ISRAM_APP_BYTES || bytes > STAGING_BYTES) {
        send_response(ERR_BAD_LEN, 0, 0u);
        return;
    }
    uint32_t sum = 0u;
    for (uint32_t off = 0; off < bytes; off += 4u) {
        const uint32_t v = read32(STAGING_BASE + off);
        sum += (v & 0xffu) + ((v >> 8) & 0xffu) + ((v >> 16) & 0xffu) + (v >> 24);
    }
    if (sum != expected) { send_response(ERR_BAD_SUM, &sum, 1u); return; }
    send_response(0u, &sum, 1u);
    uart_drain();
    io_fence();
    fx1_copier(STAGING_BASE, bytes);
}
#endif
