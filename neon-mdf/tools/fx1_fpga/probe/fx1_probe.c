/*
 * FX1 FPGA probe for a new fx1_v2_fpga ETH PDI: what the image really has.
 *
 * Loaded by the UART monitor at 0xC0000000 (`load`, `run app`; PDIs from
 * fx1_v2_fpga ec6f44d on, 200 KiB window) and run as a C function. It prints
 * one "P <name> <values>" line per measurement and returns 0x00005555 to the
 * monitor when every expected property holds, else (failures << 16) | 0x3333.
 *
 * Checks: CPU CSRs; SYSRAM size, DDR4, ISRAM usage of the monitor; which
 * addresses execute (end of the 200 KiB window, ISRAM above the monitor,
 * outside the window); fetch/load speed; FU3 timer (register dump, counting
 * direction, period, interrupt on MTIP, ack); FU3 PLIC (register dump,
 * priority width, Ethernet MAC interrupt injected with ETH_INT_INJ, claim ID 6
 * on MEIP, complete).
 *
 * Build: tools/fx1_fpga/probe/build.sh; run: fx1_fpga_uart.py run fx1_probe.elf.
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(uintptr_t)(address))

#define UART_BASE 0x040E0000u
#define UART_THR 0x00u
#define UART_LSR 0x14u

#define SYSRAM_BASE 0xC0000000u
#define EXEC_WINDOW_SIZE 0x00032000u
#define ISRAM_BASE 0x00010000u
#define ISRAM_SIZE 0x00010000u
#define DSRAM_BASE 0x01000000u

#define PLIC_BASE 0x0C000000u
#define PLIC_PENDING 0x000u
#define PLIC_TRIGGER 0x004u
#define PLIC_PRIORITY(id) (0x004u + 4u * (id))
#define PLIC_ENABLE 0x088u
#define PLIC_THRESHOLD 0x08Cu
#define PLIC_CLAIM 0x090u
#define TIMER_BASE 0x0C000200u
#define TIMER_CTRL 0x00u
#define TIMER_PSC 0x04u
#define TIMER_LOAD 0x08u
#define TIMER_CNT 0x0Cu
#define TIMER_STATUS 0x18u
#define TIMER_IER 0x1Cu
#define TIMER_WORDS 11u /* +0x00..+0x28 decode; +0x2C.. return SLVERR (probed) */

#define ETH_BASE 0x08400000u
#define ETH_CTRL 0x0004u
#define ETH_INT_RAW 0x0010u
#define ETH_INT_EN 0x0014u
#define ETH_INT_INJ 0x0018u
#define ETH_INT_STATUS 0x001Cu
#define ETH_IRQ_ID 6u

#define MCAUSE_IRQ 0x80000000u
#define MIE_MTIE (1u << 7)
#define MIE_MEIE (1u << 11)

extern uint32_t probe_try_load(uint32_t address, uint32_t *value);
extern uint32_t probe_try_store(uint32_t address, uint32_t value);
extern uint32_t probe_try_call(uint32_t address);
extern void probe_exit(uint32_t verdict) __attribute__((noreturn));
extern volatile uint32_t probe_call_result;
uint32_t probe_main(void);
void probe_trap(uint32_t mcause, uint32_t mepc, uint32_t mtval);

static uint32_t s_failures = 0u;
static volatile uint32_t s_timer_irqs = 0u;
static volatile uint32_t s_timer_spurious = 0u;
static volatile uint32_t s_ext_irqs = 0u;
static volatile uint32_t s_ext_last_id = 0u;
static volatile uint32_t s_ext_ack_eth = 0u;
static volatile uint32_t s_timer_first_cycle = 0u, s_timer_last_cycle = 0u;

static inline __attribute__((always_inline)) uint32_t cycles(void)
{
    uint32_t value;
    __asm__ volatile("csrr %0, mcycle" : "=r"(value));
    return value;
}

#define CSR_READ(name) ({ uint32_t v_; __asm__ volatile("csrr %0, " #name : "=r"(v_)); v_; })

static void put_char(char c)
{
    while ((REG(UART_BASE + UART_LSR) & 0x20u) == 0u) {
    }
    REG(UART_BASE + UART_THR) = (uint8_t)c;
}

static void put_text(const char *text)
{
    while (*text != '\0') {
        if (*text == '\n') put_char('\r');
        put_char(*text++);
    }
}

static void put_hex(uint32_t value)
{
    static const char digits[] = "0123456789abcdef";
    put_text("0x");
    for (int shift = 28; shift >= 0; shift -= 4) put_char(digits[(value >> shift) & 0xFu]);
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

static void line_hex(const char *name, uint32_t value)
{
    put_text("P ");
    put_text(name);
    put_char(' ');
    put_hex(value);
    put_char('\n');
}

static void line_dec(const char *name, uint32_t value)
{
    put_text("P ");
    put_text(name);
    put_char(' ');
    put_dec(value);
    put_char('\n');
}

static void expect(int ok, const char *what)
{
    put_text(ok ? "OK   " : "FAIL ");
    put_text(what);
    put_char('\n');
    if (!ok) ++s_failures;
}

static void delay_cycles(uint32_t count)
{
    uint32_t start = cycles();
    while (cycles() - start < count) {
    }
}

void probe_trap(uint32_t mcause, uint32_t mepc, uint32_t mtval)
{
    if (mcause == (MCAUSE_IRQ | 7u)) {
        if ((REG(TIMER_BASE + TIMER_STATUS) & 1u) == 0u) {
            ++s_timer_spurious;
        }
        REG(TIMER_BASE + TIMER_STATUS) = 1u; /* W1C OVF */
        for (uint32_t i = 0; i < 64u && (REG(TIMER_BASE + TIMER_STATUS) & 1u) != 0u; ++i) {
        }
        uint32_t now = cycles();
        if (s_timer_irqs == 0u) s_timer_first_cycle = now;
        s_timer_last_cycle = now;
        ++s_timer_irqs;
        return;
    }
    if (mcause == (MCAUSE_IRQ | 11u)) {
        uint32_t id = REG(PLIC_BASE + PLIC_CLAIM);
        s_ext_last_id = id;
        ++s_ext_irqs;
        if (id == ETH_IRQ_ID) {
            s_ext_ack_eth = REG(ETH_BASE + ETH_INT_STATUS);
            REG(ETH_BASE + ETH_INT_INJ) = 0u; /* clear the cause at the source first */
            (void)REG(ETH_BASE + ETH_INT_INJ);
        }
        REG(PLIC_BASE + PLIC_CLAIM) = id;
        return;
    }
    put_text("\nP fatal mcause ");
    put_hex(mcause);
    put_text(" mepc ");
    put_hex(mepc);
    put_text(" mtval ");
    put_hex(mtval);
    put_char('\n');
    REG(TIMER_BASE + TIMER_CTRL) = 0u;
    REG(TIMER_BASE + TIMER_IER) = 0u;
    REG(PLIC_BASE + PLIC_ENABLE) = 0u;
    probe_exit(0xEEEE3333u);
}

static void probe_cpu(void)
{
    line_hex("misa", CSR_READ(misa));
    line_hex("mvendorid", CSR_READ(mvendorid));
    line_hex("marchid", CSR_READ(marchid));
    line_hex("mimpid", CSR_READ(mimpid));
    line_hex("mstatus", CSR_READ(mstatus));
    line_hex("mip", CSR_READ(mip));
}

/* Size of a memory: the first power-of-two step that faults or aliases. */
static void probe_memories(void)
{
    static const uint32_t sysram_steps[] = {0x00100000u, 0x00200000u, 0x00300000u, 0x003FF000u, 0x00400000u,
                                            0x00800000u};
    enum { STEPS = sizeof(sysram_steps) / sizeof(sysram_steps[0]) };
    uint32_t cause_of[STEPS];
    for (uint32_t i = 0; i < STEPS; ++i) cause_of[i] = probe_try_store(SYSRAM_BASE + sysram_steps[i], 0xA5000000u | i);
    uint32_t sysram_bytes = 0u;
    int contiguous = 1;
    for (uint32_t i = 0; i < STEPS; ++i) {
        uint32_t value = 0u;
        uint32_t cause = cause_of[i] ? cause_of[i] : probe_try_load(SYSRAM_BASE + sysram_steps[i], &value);
        put_text("P sysram+");
        put_hex(sysram_steps[i]);
        put_text(cause ? " fault mcause " : " rw ");
        put_hex(cause ? cause : value);
        put_char('\n');
        if (cause != 0u || value != (0xA5000000u | i)) contiguous = 0;
        if (contiguous) sysram_bytes = sysram_steps[i] + 4096u;
    }
    line_hex("sysram_bytes_at_least", sysram_bytes);
    expect(sysram_bytes >= 0x00400000u, "SYSRAM 4 MiB");

    /* DDR4 windows: ETH image 0xD0000000; camera/H.264 images 0x80000000..0xBFFFFFFF (avoid the
     * capture slots at 0x90000000 and the H.264 rings at 0x80000000..0x8FFFFFFF: test above). */
    static const uint32_t ddr_test[] = {0xA0000000u, 0xB0000000u, 0xBFF00000u, 0xD0100000u, 0xDFF00000u};
    uint32_t ddr_ok = 0u;
    for (uint32_t i = 0; i < sizeof(ddr_test) / sizeof(ddr_test[0]); ++i) {
        uint32_t value = 0u;
        uint32_t cause = probe_try_store(ddr_test[i], 0x5A5A0000u | i);
        if (cause == 0u) cause = probe_try_load(ddr_test[i], &value);
        put_text("P ddr ");
        put_hex(ddr_test[i]);
        put_text(cause ? " fault mcause " : " rw ");
        put_hex(cause ? cause : value);
        put_char('\n');
        if (cause == 0u && value == (0x5A5A0000u | i)) ddr_ok |= 1u << i;
    }
    line_hex("ddr_ok_mask", ddr_ok);

    /* The monitor's ISRAM image: last nonzero word. */
    uint32_t last = ISRAM_BASE;
    for (uint32_t a = ISRAM_BASE; a < ISRAM_BASE + ISRAM_SIZE; a += 4u)
        if (REG(a) != 0u) last = a;
    line_hex("isram_last_nonzero", last);
    uint32_t dsram_last = DSRAM_BASE;
    for (uint32_t a = DSRAM_BASE; a < DSRAM_BASE + 0x10000u; a += 4u)
        if (REG(a) != 0u) dsram_last = a;
    line_hex("dsram_last_nonzero", dsram_last);
    line_hex("probe_sp", (uint32_t)(uintptr_t)__builtin_frame_address(0));
}

/* li a0, 42; ret */
static const uint32_t s_ret42[2] = {0x02A00513u, 0x00008067u};

static uint32_t try_exec(const char *name, uint32_t address, int expected_ok)
{
    uint32_t saved0 = REG(address), saved1 = REG(address + 4u);
    REG(address) = s_ret42[0];
    REG(address + 4u) = s_ret42[1];
    __asm__ volatile("fence iorw, iorw; fence.i" ::: "memory");
    probe_call_result = 0u;
    uint32_t cause = probe_try_call(address);
    REG(address) = saved0;
    REG(address + 4u) = saved1;
    put_text("P exec ");
    put_text(name);
    put_char(' ');
    put_hex(address);
    put_text(cause ? " fault mcause " : " ok ");
    put_hex(cause ? cause : probe_call_result);
    put_char('\n');
    int ok = cause == 0u && probe_call_result == 42u;
    if (expected_ok >= 0) expect(ok == expected_ok, name);
    return cause;
}

/* A loop of 64 adds plus loop overhead, run where the code lies. */
static uint32_t __attribute__((noinline, aligned(64))) spin_loop(uint32_t rounds)
{
    uint32_t acc = 0u;
    uint32_t start = cycles();
    for (uint32_t r = 0; r < rounds; ++r) {
        __asm__ volatile(".rept 64\n addi %0, %0, 1\n .endr" : "+r"(acc));
    }
    (void)acc;
    return cycles() - start;
}

static void probe_exec(void)
{
    try_exec("window_end", SYSRAM_BASE + EXEC_WINDOW_SIZE - 8u, 1);
    try_exec("after_window", SYSRAM_BASE + EXEC_WINDOW_SIZE, 0);
    try_exec("sysram_1m", SYSRAM_BASE + 0x00100000u, -1);
    try_exec("ddr_a0000000", 0xA0000000u, -1);
    try_exec("dsram", DSRAM_BASE + 0x00006000u, -1);
    /* ISRAM above the monitor only when that word range is unused (zero). */
    uint32_t free_isram = 1u;
    for (uint32_t a = ISRAM_BASE + 0xC000u; a < ISRAM_BASE + 0xC100u; a += 4u)
        if (REG(a) != 0u) free_isram = 0u;
    if (free_isram) try_exec("isram_0x1c000", ISRAM_BASE + 0xC000u, -1);

    uint32_t sysram_cycles = spin_loop(100u);
    line_dec("spin64x100_cycles_sysram", sysram_cycles);
    if (free_isram) {
        /* Copy spin_loop into ISRAM and run it there (position independent: PC-relative only). */
        const uint32_t *src = (const uint32_t *)(uintptr_t)&spin_loop;
        volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)(ISRAM_BASE + 0xC000u);
        for (uint32_t i = 0; i < 256u; ++i) dst[i] = src[i];
        __asm__ volatile("fence iorw, iorw; fence.i" ::: "memory");
        uint32_t (*isram_spin)(uint32_t) = (uint32_t (*)(uint32_t))(uintptr_t)(ISRAM_BASE + 0xC000u);
        line_dec("spin64x100_cycles_isram", isram_spin(100u));
        for (uint32_t i = 0; i < 256u; ++i) dst[i] = 0u;
    }
    static const uint32_t load_targets[] = {SYSRAM_BASE + 0x00200000u, DSRAM_BASE + 0x00006000u,
                                            ISRAM_BASE + 0x0000C000u, 0xA0200000u};
    static const char *const load_names[] = {"load1k_cycles_sysram", "load1k_cycles_dsram", "load1k_cycles_isram",
                                             "load1k_cycles_ddr_a0200000"};
    for (uint32_t t = 0; t < 4u; ++t) {
        uint32_t dummy;
        if (probe_try_load(load_targets[t], &dummy) != 0u) continue;
        volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)load_targets[t];
        uint32_t start = cycles();
        uint32_t sum = 0u;
        for (uint32_t i = 0; i < 1024u; ++i) sum += p[i & 63u];
        (void)sum;
        line_dec(load_names[t], cycles() - start);
    }
}

static void dump(const char *name, uint32_t base, uint32_t words, uint32_t skip_offset)
{
    put_text("P dump ");
    put_text(name);
    for (uint32_t i = 0; i < words; ++i) {
        if ((i & 7u) == 0u) {
            put_text("\nP   +");
            put_hex(i * 4u);
            put_char(':');
        }
        put_char(' ');
        uint32_t value = 0u;
        if (i * 4u == skip_offset) {
            put_text("(skip)    ");
            continue;
        }
        uint32_t cause = probe_try_load(base + i * 4u, &value);
        if (cause != 0u) {
            put_text("fault");
            put_hex(cause);
        } else {
            put_hex(value);
        }
    }
    put_char('\n');
}

static int probe_present(const char *name, uint32_t address)
{
    uint32_t value = 0u;
    const uint32_t cause = probe_try_load(address, &value);
    put_text("P present ");
    put_text(name);
    put_text(cause ? " no (mcause " : " yes (");
    put_hex(cause ? cause : value);
    put_text(")\n");
    return cause == 0u;
}

static void probe_timer(void)
{
    if (!probe_present("timer", TIMER_BASE + 0x24u)) return;
    dump("timer", TIMER_BASE, 16u, 0xFFFFFFFFu);
    line_hex("timer_id", REG(TIMER_BASE + 0x24u));
    /* Which word counts: run free with a large LOAD and read every word twice. */
    REG(TIMER_BASE + TIMER_IER) = 0u;
    REG(TIMER_BASE + TIMER_CTRL) = 0u;
    REG(TIMER_BASE + TIMER_PSC) = 0u;
    REG(TIMER_BASE + TIMER_LOAD) = 0xFFFFFFF0u;
    REG(TIMER_BASE + TIMER_STATUS) = 0xFu;
    REG(TIMER_BASE + TIMER_CTRL) = 0x3u; /* EN | MODE */
    delay_cycles(2000u);
    uint32_t first[TIMER_WORDS], second[TIMER_WORDS];
    for (uint32_t i = 0; i < TIMER_WORDS; ++i) first[i] = REG(TIMER_BASE + 4u * i);
    delay_cycles(1000u);
    for (uint32_t i = 0; i < TIMER_WORDS; ++i) second[i] = REG(TIMER_BASE + 4u * i);
    uint32_t cnt_offset = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < TIMER_WORDS; ++i) {
        if (first[i] != second[i]) {
            put_text("P timer_changing +");
            put_hex(4u * i);
            put_char(' ');
            put_hex(first[i]);
            put_text(" -> ");
            put_hex(second[i]);
            put_char('\n');
            if (cnt_offset == 0xFFFFFFFFu) cnt_offset = 4u * i;
        }
    }
    line_hex("timer_cnt_offset", cnt_offset);
    expect(cnt_offset != 0xFFFFFFFFu, "timer counts with CTRL=EN|MODE");
    REG(TIMER_BASE + TIMER_CTRL) = 0u;

    /* Period and mode: LOAD = 9999 (100 us at 100 MHz), poll STATUS.OVF. */
    uint32_t mode_events[2] = {0u, 0u};
    for (uint32_t mode = 0; mode < 2u; ++mode) {
        REG(TIMER_BASE + TIMER_CTRL) = 0u;
        REG(TIMER_BASE + TIMER_LOAD) = 9999u;
        REG(TIMER_BASE + TIMER_CNT) = 0u; /* EN = 0 keeps the count */
        REG(TIMER_BASE + TIMER_STATUS) = 0xFu;
        delay_cycles(100u);
        REG(TIMER_BASE + TIMER_CTRL) = 1u | (mode << 1);
        uint32_t events = 0u, t_first = 0u, t_last = 0u;
        uint32_t start = cycles();
        while (cycles() - start < 200000u) { /* 2 ms */
            if (REG(TIMER_BASE + TIMER_STATUS) & 1u) {
                uint32_t now = cycles();
                if (events == 0u) t_first = now;
                t_last = now;
                ++events;
                REG(TIMER_BASE + TIMER_STATUS) = 1u;
                while (REG(TIMER_BASE + TIMER_STATUS) & 1u) {
                }
            }
        }
        mode_events[mode] = events;
        put_text("P timer_mode");
        put_dec(mode);
        put_text(" ovf_events_in_2ms ");
        put_dec(events);
        put_text(" mean_period_cycles ");
        put_dec(events > 1u ? (t_last - t_first) / (events - 1u) : 0u);
        put_text(" status ");
        put_hex(REG(TIMER_BASE + TIMER_STATUS));
        put_char('\n');
    }
    REG(TIMER_BASE + TIMER_CTRL) = 0u;

    /* Interrupt: periodic 1 ms (PSC 0, LOAD 99999), IER.OVF, MTIE. */
    uint32_t periodic_mode = mode_events[1] >= mode_events[0] ? 1u : 0u;
    line_dec("timer_periodic_mode", periodic_mode);
    REG(TIMER_BASE + TIMER_LOAD) = 99999u;
    REG(TIMER_BASE + TIMER_CNT) = 0u;
    REG(TIMER_BASE + TIMER_STATUS) = 0xFu;
    REG(TIMER_BASE + TIMER_IER) = 1u;
    line_hex("mip_before_timer", CSR_READ(mip));
    s_timer_irqs = 0u;
    s_timer_spurious = 0u;
    __asm__ volatile("csrs mie, %0" ::"r"(MIE_MTIE));
    __asm__ volatile("csrsi mstatus, 8");
    REG(TIMER_BASE + TIMER_CTRL) = 1u | (periodic_mode << 1);
    delay_cycles(10200000u); /* 102 ms */
    __asm__ volatile("csrci mstatus, 8");
    REG(TIMER_BASE + TIMER_CTRL) = 0u;
    REG(TIMER_BASE + TIMER_IER) = 0u;
    REG(TIMER_BASE + TIMER_STATUS) = 0xFu;
    __asm__ volatile("csrc mie, %0" ::"r"(MIE_MTIE));
    line_dec("timer_irqs_in_102ms", s_timer_irqs);
    line_dec("timer_spurious", s_timer_spurious);
    line_dec("timer_irq_mean_period_cycles",
             s_timer_irqs > 1u ? (s_timer_last_cycle - s_timer_first_cycle) / (s_timer_irqs - 1u) : 0u);
    expect(s_timer_irqs >= 95u && s_timer_irqs <= 105u, "timer MTIP interrupt at 1 kHz");
    line_hex("mip_after_timer", CSR_READ(mip));
}

static void probe_plic(void)
{
    if (!probe_present("plic", PLIC_BASE + PLIC_ENABLE)) return;
    dump("plic", PLIC_BASE, 128u, PLIC_CLAIM);
    /* Priority width: write all ones to source 6. */
    REG(PLIC_BASE + PLIC_PRIORITY(ETH_IRQ_ID)) = 0xFFFFFFFFu;
    line_hex("plic_priority6_all_ones", REG(PLIC_BASE + PLIC_PRIORITY(ETH_IRQ_ID)));
    REG(PLIC_BASE + PLIC_ENABLE) = 0xFFFFFFFFu;
    line_hex("plic_enable_all_ones", REG(PLIC_BASE + PLIC_ENABLE));
    REG(PLIC_BASE + PLIC_ENABLE) = 0u;
    REG(PLIC_BASE + PLIC_THRESHOLD) = 0xFFFFFFFFu;
    line_hex("plic_threshold_all_ones", REG(PLIC_BASE + PLIC_THRESHOLD));
    line_hex("plic_trigger_reset", REG(PLIC_BASE + PLIC_TRIGGER));

    /* Inject the MAC's TX_DONE interrupt. */
    line_hex("eth_ctrl", REG(ETH_BASE + ETH_CTRL));
    line_hex("eth_int_raw", REG(ETH_BASE + ETH_INT_RAW));
    REG(PLIC_BASE + PLIC_TRIGGER) = 0u; /* level */
    REG(PLIC_BASE + PLIC_PRIORITY(ETH_IRQ_ID)) = 1u;
    REG(PLIC_BASE + PLIC_THRESHOLD) = 0u;
    REG(ETH_BASE + ETH_INT_EN) = 1u;
    REG(ETH_BASE + ETH_INT_INJ) = 1u;
    delay_cycles(100u);
    line_hex("eth_int_status_injected", REG(ETH_BASE + ETH_INT_STATUS));
    uint32_t pending = REG(PLIC_BASE + PLIC_PENDING);
    line_hex("plic_pending_injected", pending);
    expect((pending & (1u << (ETH_IRQ_ID - 1u))) != 0u, "PLIC pending bit 5 = ETH (ID 6)");
    line_hex("mip_pending_disabled", CSR_READ(mip));
    /* Polled claim with the CPU interrupt off. */
    REG(PLIC_BASE + PLIC_ENABLE) = 1u << (ETH_IRQ_ID - 1u);
    delay_cycles(100u);
    line_hex("mip_enabled", CSR_READ(mip));
    expect((CSR_READ(mip) & MIE_MEIE) != 0u, "MEIP raised by PLIC");
    uint32_t id = REG(PLIC_BASE + PLIC_CLAIM);
    line_dec("plic_polled_claim", id);
    expect(id == ETH_IRQ_ID, "claim returns 6");
    REG(ETH_BASE + ETH_INT_INJ) = 0u;
    REG(PLIC_BASE + PLIC_CLAIM) = id;
    delay_cycles(100u);
    line_hex("mip_after_complete", CSR_READ(mip));
    expect((CSR_READ(mip) & MIE_MEIE) == 0u, "MEIP low after clear + complete");

    /* Interrupt path: MEIE + MIE, inject, the handler claims and completes. */
    s_ext_irqs = 0u;
    __asm__ volatile("csrs mie, %0" ::"r"(MIE_MEIE));
    __asm__ volatile("csrsi mstatus, 8");
    uint32_t t0 = cycles();
    REG(ETH_BASE + ETH_INT_INJ) = 1u;
    while (s_ext_irqs == 0u && cycles() - t0 < 1000000u) {
    }
    uint32_t latency = cycles() - t0;
    delay_cycles(100000u);
    __asm__ volatile("csrci mstatus, 8");
    __asm__ volatile("csrc mie, %0" ::"r"(MIE_MEIE));
    line_dec("ext_irqs", s_ext_irqs);
    line_dec("ext_last_id", s_ext_last_id);
    line_hex("ext_eth_status_in_isr", s_ext_ack_eth);
    line_dec("ext_latency_cycles", latency);
    expect(s_ext_irqs == 1u && s_ext_last_id == ETH_IRQ_ID, "ETH injected IRQ -> MEIP trap, claim 6, once");

    /* Priority vs threshold: threshold = priority masks the source. */
    REG(PLIC_BASE + PLIC_THRESHOLD) = 1u;
    REG(ETH_BASE + ETH_INT_INJ) = 1u;
    delay_cycles(100u);
    line_hex("mip_threshold_eq_priority", CSR_READ(mip));
    REG(ETH_BASE + ETH_INT_INJ) = 0u;
    REG(PLIC_BASE + PLIC_THRESHOLD) = 0u;
    delay_cycles(100u);
    if (REG(PLIC_BASE + PLIC_PENDING) & (1u << (ETH_IRQ_ID - 1u))) {
        uint32_t stale = REG(PLIC_BASE + PLIC_CLAIM);
        REG(PLIC_BASE + PLIC_CLAIM) = stale;
        line_dec("plic_stale_claim", stale);
    }

    REG(ETH_BASE + ETH_INT_EN) = 0u;
    REG(PLIC_BASE + PLIC_ENABLE) = 0u;
    REG(PLIC_BASE + PLIC_PRIORITY(ETH_IRQ_ID)) = 0u;
}

uint32_t probe_main(void)
{
    put_text("\nFX1 PROBE start\n");
    probe_cpu();
    probe_memories();
    probe_exec();
    probe_timer();
    probe_plic();
    line_dec("failures", s_failures);
    put_text(s_failures == 0u ? "FX1 PROBE PASS\n" : "FX1 PROBE FAIL\n");
    while ((REG(UART_BASE + UART_LSR) & 0x40u) == 0u) {
    }
    return s_failures == 0u ? 0x00005555u : ((s_failures << 16) | 0x3333u);
}
