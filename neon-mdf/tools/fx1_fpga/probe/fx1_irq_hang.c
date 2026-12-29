/*
 * FX1 FPGA: the dual-core CPU (CVA6 cluster, PDIs profile1_dualcpu_ddr4_2212, profile3_ddr4_2512, _2812 and _2912) stops
 * for good when an interrupt arrives in a sequence "store to a device, fence, load from the device". Found on 2026-12-29
 * with fx1_stress.c: the same loop without interrupts, loads alone and stores with a fence alone all pass. One hart, no
 * DMA, no camera set-up: any slow register does. It is the quickest way, not the only one: the camera application hung
 * without a single fence too. First thing to run on a new PDI: all tests " ok" means that firmware may take interrupts
 * again (NEON_MDF_FX1_POLLED_IRQ=OFF).
 *
 * Every test is a loop of a few instructions from cached code under a 10 kHz timer interrupt. "T <number> <name>" before a
 * test, " ok ..." after it: the last line names the test that stopped the CPU (only a new PDI load helps then).
 * -DFIRST=<number> starts there, to go on behind a test that hangs.
 *
 * Build: build_stress.sh <dir> fx1_irq_hang.c [-DFIRST=n]; run as fx1_stress.c.
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(uintptr_t)(address))
#define UART_BASE 0x040E0000u
#define TIMER_BASE 0x0C000200u
#define IRQ_CYCLES 8000u /* 10 kHz at 80 MHz */
#define CSI2 0x08100000u          /* CSI-2 receiver, behind a clock crossing: slow */
#define CSI2_IRQ_STATUS (CSI2 + 0x44u) /* write 1 to clear: writing 0 does nothing */
#define ISP 0x08210000u
#define TIMER_ID (TIMER_BASE + 0x24u) /* read-only, no side effect: a load from it waits for every earlier store */
#define DDR_UNCACHED 0xA1800000u
#define DDR_CACHED 0xB4000000u
#ifndef FIRST
#define FIRST 1u
#endif
#ifndef SECONDS
#define SECONDS 4u
#endif

uint32_t probe_main(void);
void probe_trap(uint32_t mcause, uint32_t mepc, uint32_t mtval);
extern void probe_exit(uint32_t verdict) __attribute__((noreturn));
static volatile uint32_t ticks = 0u;

static inline __attribute__((always_inline)) uint32_t cycles(void)
{
    uint32_t value;
    __asm__ volatile("csrr %0, mcycle" : "=r"(value));
    return value;
}

static void put_char(char c)
{
    while ((REG(UART_BASE + 0x14u) & 0x20u) == 0u) {
    }
    REG(UART_BASE) = (uint8_t)c;
}

static void put_text(const char *text)
{
    while (*text != '\0') {
        if (*text == '\n') put_char('\r');
        put_char(*text++);
    }
}

static void put_dec(uint32_t value)
{
    char text[11];
    int n = 0;
    do {
        text[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0u);
    while (n > 0) put_char(text[--n]);
}

static void wait_tx_empty(void)
{
    while ((REG(UART_BASE + 0x14u) & 0x40u) == 0u) {
    }
}

void probe_trap(uint32_t mcause, uint32_t mepc, uint32_t mtval)
{
    (void)mepc;
    (void)mtval;
    if (mcause == 0x80000007u) {
        REG(TIMER_BASE + 0x18u) = 1u;
        while ((REG(TIMER_BASE + 0x18u) & 1u) != 0u) {
        }
        ++ticks;
        return;
    }
    put_text("\nfatal mcause ");
    put_dec(mcause);
    put_char('\n');
    probe_exit(0xEEEE3333u);
}

static void timer(int on)
{
    __asm__ volatile("csrci mstatus, 8");
    REG(TIMER_BASE + 0x00u) = 0u;
    REG(TIMER_BASE + 0x1Cu) = on ? 1u : 0u;
    REG(TIMER_BASE + 0x08u) = IRQ_CYCLES - 1u;
    REG(TIMER_BASE + 0x0Cu) = 0u;
    REG(TIMER_BASE + 0x18u) = 0xFu;
    if (on) {
        __asm__ volatile("csrs mie, %0" ::"r"(1u << 7));
        REG(TIMER_BASE) = 3u;
        __asm__ volatile("csrsi mstatus, 8");
    } else {
        __asm__ volatile("csrc mie, %0" ::"r"(1u << 7));
    }
}

/* One loop: `body` works on w (store address), r (load address), v (value stored) and x (value loaded). */
#define LOOP(name, body)                                                                                           \
    static uint32_t __attribute__((noinline, aligned(64))) name(uint32_t w, uint32_t r)                            \
    {                                                                                                              \
        uint32_t n = 0u, x = 0u;                                                                                   \
        const uint32_t v = 0u;                                                                                     \
        const uint32_t start = cycles();                                                                           \
        do {                                                                                                       \
            for (uint32_t i = 0u; i < 256u; ++i, ++n) {                                                            \
                __asm__ volatile(body : [x] "+r"(x) : [w] "r"(w), [r] "r"(r), [v] "r"(v), [b] "r"(TIMER_ID)         \
                                 : "memory");                                                                      \
            }                                                                                                      \
        } while (cycles() - start < SECONDS * 80000000u);                                                          \
        return n;                                                                                                  \
    }

#define OFF "csrci mstatus, 8\n"
#define ON "csrsi mstatus, 8\n"
#define SW "sw %[v], 0(%[w])\n"
#define LW "lw %[x], 0(%[r])\n"
#define FENCE "fence iorw, iorw\n"
#define BARRIER "lw zero, 0(%[b])\n" /* instead of a fence */

LOOP(each_masked, OFF SW FENCE ON OFF LW ON OFF LW ON)
LOOP(plain, SW FENCE LW LW)
LOOP(no_fence, SW LW LW)
LOOP(store_masked, OFF SW FENCE ON LW LW)
LOOP(loads_masked, SW FENCE OFF LW LW ON)
LOOP(fence_loads, FENCE LW LW)
LOOP(one_load, SW FENCE LW)
LOOP(fence_masked, SW OFF FENCE ON LW LW)
LOOP(critical_section, OFF SW ON LW LW)
LOOP(loads_and_stores, LW SW LW SW)
LOOP(barrier_load, SW BARRIER LW LW)
LOOP(barrier_critical, OFF SW BARRIER ON LW LW)

typedef struct {
    const char *name;
    uint32_t (*loop)(uint32_t w, uint32_t r);
    uint32_t w;
    uint32_t r;
} test_t;

uint32_t probe_main(void)
{
    /* Results of 2026-12-29 on profile3_ddr4_2812, 40 000 interrupts per test: 1, 3 to 6 and 9 to 13 pass, 14 hangs too,
     * (HANGS) as marked. profile3_ddr4_2912: 1 passes, 2 hangs. */
    const test_t tests[] = {
        /* 1: every access on its own with interrupts off */
        {"CSI-2: store+fence, load, load, each with interrupts off", each_masked, CSI2_IRQ_STATUS, CSI2},
        {"uncached DDR4: store, fence, load, load (HANGS)", plain, DDR_UNCACHED, DDR_UNCACHED + 4u},
        {"uncached DDR4: store, load, load", no_fence, DDR_UNCACHED, DDR_UNCACHED + 4u},
        {"CSI-2 store, fence, cached loads", plain, CSI2_IRQ_STATUS, DDR_CACHED},
        {"CSI-2: fence, load, load", fence_loads, 0u, CSI2},
        {"CSI-2: store, load, load (no fence)", no_fence, CSI2_IRQ_STATUS, CSI2},
        {"CSI-2: store+fence with interrupts off, loads with them on (HANGS)", store_masked, CSI2_IRQ_STATUS, CSI2},
        {"CSI-2: store+fence with interrupts on, loads with them off (HANGS)", loads_masked, CSI2_IRQ_STATUS, CSI2},
        /* 9: what firmware without any fence does */
        {"uncached DDR4: store with interrupts off, loads with them on", critical_section, DDR_UNCACHED, DDR_UNCACHED + 4u},
        {"uncached DDR4: load, store, load, store", loads_and_stores, DDR_UNCACHED, DDR_UNCACHED + 4u},
        {"uncached DDR4: store, register load as barrier, load, load", barrier_load, DDR_UNCACHED, DDR_UNCACHED + 4u},
        {"CSI-2: store, register load as barrier, load, load", barrier_load, CSI2_IRQ_STATUS, CSI2},
        {"CSI-2: store+barrier with interrupts off, loads with them on", barrier_critical, CSI2_IRQ_STATUS, CSI2},
        /* 15 and 16: not run yet, hangs expected */
        {"ISP (no clock crossing): store, fence, load, load", plain, ISP + 0x2024u, ISP + 4u},
        {"uncached DDR4: store, fence with interrupts off, load, load", fence_masked, DDR_UNCACHED, DDR_UNCACHED + 4u},
        {"CSI-2: store, fence, load", one_load, CSI2_IRQ_STATUS, CSI2},
        {"CSI-2: store, fence, load, load (HANGS)", plain, CSI2_IRQ_STATUS, CSI2},
    };
    put_text("\nFX1 IRQ HANG start\n");
    for (uint32_t n = FIRST - 1u; n < sizeof(tests) / sizeof(tests[0]); ++n) {
        put_text("T ");
        put_dec(n + 1u);
        put_char(' ');
        put_text(tests[n].name);
        wait_tx_empty();
        const uint32_t before = ticks;
        timer(1);
        const uint32_t loops = tests[n].loop(tests[n].w, tests[n].r);
        timer(0);
        put_text(" ok loops ");
        put_dec(loops);
        put_text(" interrupts ");
        put_dec(ticks - before);
        put_char('\n');
    }
    put_text("FX1 IRQ HANG none\n");
    wait_tx_empty();
    return 0x00005555u;
}
