/* CPU-direct replay firmware for VP_FX1_V2.0 (HAS_NEO_REV=2 HAS_CPU_DIRECT=1): plays a program of register writes (W), polls (P) and output
 * checks (K) planned at compile time, through the NPU aperture at CDC_NPU0_BASE + 0x11000 (SAURIA) / 0x12000 (GVU) / 0x13000 (DMA) /
 * 0x14000 (SYNC). The DRAM image of the program is linked at IMG_BASE; it is copied into the model DRAM with SYNC 1 before the first record,
 * and every K region is copied back with SYNC 2 before it is compared with the golden image. A poll that does not complete within
 * POLL_LIMIT reads stops the run (the hardware has no timeout of its own). */
#include <stdint.h>
#include "prog.h"

#define NPU0      0x10200000u
#define UART_DR   (*(volatile uint32_t *)0x10000000u)
#define UART_FR   (*(volatile uint32_t *)0x10000018u)   /* PL011 flags: bit 5 TX FIFO full */
#define SYNC_ADDR 0x14000u
#define SYNC_SIZE 0x14004u
#define SYNC_CMD  0x14008u
#define POLL_LIMIT 20000000u

extern const uint8_t img_start[], img_end[], gold_start[];

static void wr(uint32_t a, uint32_t v) { *(volatile uint32_t *)(NPU0 + a) = v; }
static uint32_t rd(uint32_t a) { return *(volatile uint32_t *)(NPU0 + a); }
static void putc_(char c) { while (UART_FR & (1u << 5)) {} UART_DR = (uint8_t)c; }
static void puts_(const char *s) { while (*s) putc_(*s++); }
static void hex(uint32_t v) { for (int i = 28; i >= 0; i -= 4) putc_("0123456789abcdef"[(v >> i) & 15]); }
static void dec(uint32_t v) { char b[12]; int n = 0; do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v); while (n) putc_(b[--n]); }
static inline uint32_t cycles(void) { uint32_t v; __asm__ volatile("csrr %0, mcycle" : "=r"(v)); return v; }
static void sync(uint32_t sys, uint32_t n, uint32_t cmd) { wr(SYNC_ADDR, sys); wr(SYNC_SIZE, n); wr(SYNC_CMD, cmd); }

int main(void)
{
    const uint32_t img = (uint32_t)(uintptr_t)img_start, img_n = (uint32_t)(img_end - img_start);
    puts_("[cd-replay] start: "); dec(PROG_N); puts_(" records, image "); dec(img_n); puts_(" B at 0x"); hex(img); puts_("\r\n");
    const uint32_t t0 = cycles();
    sync(img, img_n, 1);                                    /* system RAM -> model DRAM (VP only) */
    uint32_t polls = 0, bad_regions = 0, bad_bytes = 0, regions = 0;
    for (uint32_t i = 0; i < PROG_N; i++) {
        const uint32_t *r = PROG[i];
        if (r[0] == 1) wr(r[1], r[2]);
        else if (r[0] == 2) {
            uint32_t k = 0;
            while ((rd(r[1]) & r[2]) != r[3]) {
                if (++k == POLL_LIMIT) { puts_("[cd-replay] TIMEOUT record "); dec(i); puts_(" poll 0x"); hex(r[1]); puts_(" read 0x"); hex(rd(r[1])); puts_("\r\n"); return 1; }
            }
            polls += k;
        } else if (r[0] == 3) {
            sync(img + r[1], r[2], 2);                      /* model DRAM -> system RAM */
            uint32_t bad = 0;
            for (uint32_t j = 0; j < r[2]; j++) bad += img_start[r[1] + j] != gold_start[r[1] + j];
            regions++; bad_bytes += bad; bad_regions += bad != 0;
            puts_("[cd-replay] region 0x"); hex(r[1]); puts_(" "); dec(r[2]); puts_(" B bad="); dec(bad); puts_(bad ? " FAIL\r\n" : " PASS\r\n");
        }
    }
    puts_("[cd-replay] RESULT: "); puts_(bad_regions ? "FAIL" : "PASS"); puts_(" regions "); dec(regions); puts_(" bad bytes "); dec(bad_bytes);
    puts_(" poll reads "); dec(polls); puts_(" cpu cycles "); dec(cycles() - t0); puts_("\r\n");
    return 0;
}
