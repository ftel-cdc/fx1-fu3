/*
 * FX1 FPGA probe for a new fx1_v2_fpga ETH PDI: what the image really has.
 *
 * Loaded by the UART monitor at 0xC0000000 (`load`, `run app`; PDIs from
 * fx1_v2_fpga ec6f44d on, 200 KiB window) and run as a C function. It prints
 * one "P <name> <values>" line per measurement and returns 0x00005555 to the
 * monitor when every expected property holds, else (failures << 16) | 0x3333.
 *
 * Checks: clk_sys (UART divisor of the resident firmware, and two marks timed by the host); CPU CSRs; SYSRAM size, DDR4, ISRAM usage of the monitor; which
 * addresses execute (end of the 200 KiB window, ISRAM above the monitor,
 * outside the window); fetch/load speed; FU3 timer (register dump, counting
 * direction, period, interrupt on MTIP, ack); FU3 PLIC (register dump,
 * priority width, Ethernet MAC interrupt injected with ETH_INT_INJ, claim ID 6
 * on MEIP, complete). Camera Profile 1 PDIs (AES CSR present): DDR4 execution
 * at 0xB0000000, fetch/load/store/copy speed of ISRAM, SYSRAM and DDR4, AES /
 * AES DMA / ECDSA register dumps and one 4 KiB DMA copy inside 0xA1000000
 * (profile1_crypto_1712 on); the region a dual-core CPU caches, mcycle through wfi.
 *
 * Build: tools/fx1_fpga/probe/build.sh; run: fx1_fpga_uart.py run fx1_probe.elf.
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(uintptr_t)(address))

#define UART_BASE 0x040E0000u
#define UART_THR 0x00u
#define UART_DLM 0x04u
#define UART_LCR 0x0Cu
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

/*
 * clk_sys: 100 MHz, or 80 MHz on camera Profile 3 PDIs built with PROFILE3_DUAL_SYS_MHZ=80. Nothing on the chip tells
 * (mcycle, the timer and the UART all run on it), so: the divisor the resident firmware gave the UART for 115200 Bd
 * (54 or 43), and two marks CLOCK_MARK_CYCLES apart that the host times (fx1_fpga_uart.py prints the frequency).
 */
#define CLOCK_MARK_CYCLES 300000000u
static void wait_tx_empty(void)
{
    while ((REG(UART_BASE + UART_LSR) & 0x40u) == 0u) {
    }
}

static void probe_clock(void)
{
    wait_tx_empty();
    REG(UART_BASE + UART_LCR) = 0x83u; /* DLAB: THR and IER become the divisor latch */
    const uint32_t divisor = (REG(UART_BASE + UART_THR) & 0xFFu) | ((REG(UART_BASE + UART_DLM) & 0xFFu) << 8);
    REG(UART_BASE + UART_LCR) = 0x03u;
    line_dec("uart_divisor", divisor);
    put_text("P clock_start\n");
    wait_tx_empty();
    delay_cycles(CLOCK_MARK_CYCLES);
    line_dec("clock_stop", CLOCK_MARK_CYCLES);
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

/* Word loads or stores of 4 KiB at address (sequential), in CPU cycles; 0 when the address faults. */
static uint32_t __attribute__((noinline)) access4k_cycles(uint32_t address, int store)
{
    uint32_t dummy;
    if (probe_try_load(address, &dummy) != 0u) return 0u;
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)address;
    uint32_t sum = 0u;
    uint32_t start = cycles();
    if (store) {
        for (uint32_t i = 0; i < 1024u; ++i) p[i] = i;
    } else {
        for (uint32_t i = 0; i < 1024u; ++i) sum += p[i];
    }
    (void)sum;
    return cycles() - start;
}

/* Word copy of 4 KiB, in CPU cycles. */
static uint32_t __attribute__((noinline)) copy4k_cycles(uint32_t to, uint32_t from)
{
    volatile uint32_t *d = (volatile uint32_t *)(uintptr_t)to;
    const volatile uint32_t *s = (const volatile uint32_t *)(uintptr_t)from;
    uint32_t start = cycles();
    for (uint32_t i = 0; i < 1024u; ++i) d[i] = s[i];
    return cycles() - start;
}

/*
 * Profile 1 PDIs from profile1_crypto_1712 on (fx1_v2_fpga e697a3e, d82c4f7): the CPU executes from the DDR4
 * window 0xB0000000..0xBFFFFFFF; the AES-GCM engine has a VLSIT DMA controller at 0x08630000 whose AXI
 * manager reaches only the DDR4 0xA1000000..0xA1FFFFFF and the AES FIFO (0x08610000 write, 0x08610800 read).
 */
#define P1_AES_CSR 0x08600000u
#define P1_DMA_CSR 0x08630000u
#define P1_ECDSA_CSR 0x08640000u
#define P1_DDR_EXEC 0xB0000000u
#define P1_DDR_DATA 0xB8000000u
#define P1_DMA_WINDOW 0xA1000000u
#define P1_DDR_CALIBRATED 0x08201038u
#define DMA_C_CTRL(ch) (0x100u + 0x80u * (ch))
#define DMA_C_CFG(ch) (0x104u + 0x80u * (ch))
#define DMA_C_S_LO(ch) (0x10Cu + 0x80u * (ch))
#define DMA_C_D_LO(ch) (0x114u + 0x80u * (ch))
#define DMA_C_LEN(ch) (0x11Cu + 0x80u * (ch))
#define DMA_C_STS(ch) (0x134u + 0x80u * (ch))
#define DMA_IRQ_CH 0x24u

static void probe_profile1(void)
{
    if (!probe_present("aes_csr", P1_AES_CSR)) return;
    (void)probe_present("ddr_calibrated", P1_DDR_CALIBRATED);
    dump("aes", P1_AES_CSR, 0xA8u / 4u, 0xA0u); /* skip PIO_DOUT (a read pops the output FIFO) */
    if (probe_present("aes_dma", P1_DMA_CSR)) {
        dump("aes_dma", P1_DMA_CSR, 0x28u / 4u, 0xFFFFFFFFu);
        dump("aes_dma_ch0", P1_DMA_CSR + 0x100u, 0x40u / 4u, 0xFFFFFFFFu);
        dump("aes_dma_ch1", P1_DMA_CSR + 0x180u, 0x40u / 4u, 0xFFFFFFFFu);
    }
    dump("ecdsa", P1_ECDSA_CSR, 0x20u / 4u, 0xFFFFFFFFu);

    const uint32_t ddr_exec_cause = try_exec("ddr_b0000000", P1_DDR_EXEC + 0x1000u, -1);
    try_exec("ddr_bfff0000", 0xBFFF0000u, -1);
    try_exec("ddr_a1000000", P1_DMA_WINDOW, -1);
    uint32_t dummy;
    if (ddr_exec_cause == 0u) {
        const uint32_t *src = (const uint32_t *)(uintptr_t)&spin_loop;
        volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)(P1_DDR_EXEC + 0x1000u);
        for (uint32_t i = 0; i < 256u; ++i) dst[i] = src[i];
        __asm__ volatile("fence iorw, iorw; fence.i" ::: "memory");
        uint32_t (*ddr_spin)(uint32_t) = (uint32_t (*)(uint32_t))(uintptr_t)(P1_DDR_EXEC + 0x1000u);
        line_dec("spin64x100_cycles_ddr", ddr_spin(100u));
    }
    line_dec("spin64x100_cycles_sysram_again", spin_loop(100u));

    static const uint32_t targets[] = {SYSRAM_BASE + 0x00200000u, P1_DDR_DATA, P1_DMA_WINDOW + 0x00100000u,
                                       ISRAM_BASE + 0x0000C000u};
    static const char *const load_names[] = {"load4k_cycles_sysram", "load4k_cycles_ddr_b8", "load4k_cycles_ddr_a1",
                                             "load4k_cycles_isram"};
    static const char *const store_names[] = {"store4k_cycles_sysram", "store4k_cycles_ddr_b8",
                                              "store4k_cycles_ddr_a1", "store4k_cycles_isram"};
    for (uint32_t t = 0; t < 3u; ++t) { /* ISRAM: load only (the monitor's code may lie there) */
        line_dec(store_names[t], access4k_cycles(targets[t], 1));
        line_dec(load_names[t], access4k_cycles(targets[t], 0));
    }
    (void)store_names[3];
    line_dec(load_names[3], access4k_cycles(targets[3], 0));
    line_dec("copy4k_cycles_sysram_to_ddr", copy4k_cycles(P1_DMA_WINDOW, SYSRAM_BASE + 0x00200000u));
    line_dec("copy4k_cycles_ddr_to_sysram", copy4k_cycles(SYSRAM_BASE + 0x00201000u, P1_DMA_WINDOW));
    line_dec("copy4k_cycles_ddr_to_ddr", copy4k_cycles(P1_DMA_WINDOW + 0x2000u, P1_DMA_WINDOW));
    line_dec("copy4k_cycles_sysram_to_sysram", copy4k_cycles(SYSRAM_BASE + 0x00202000u, SYSRAM_BASE + 0x00200000u));

    /* DMA M2M copy of 4 KiB inside the window (channel 0, INCR, 32-bit beats, 16-beat bursts), polled. */
    if (probe_try_load(P1_DMA_CSR, &dummy) != 0u) return;
    volatile uint32_t *src = (volatile uint32_t *)(uintptr_t)(P1_DMA_WINDOW + 0x10000u);
    volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)(P1_DMA_WINDOW + 0x20000u);
    for (uint32_t i = 0; i < 1024u; ++i) {
        src[i] = 0x13570000u ^ (i * 0x9E3779B9u);
        dst[i] = 0u;
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    REG(P1_DMA_CSR + DMA_IRQ_CH) = 0xFFFFFFFFu;
    REG(P1_DMA_CSR + DMA_C_CFG(0)) = 2u | (2u << 3) | (1u << 6) | (1u << 8) | (15u << 10);
    REG(P1_DMA_CSR + DMA_C_S_LO(0)) = P1_DMA_WINDOW + 0x10000u;
    REG(P1_DMA_CSR + DMA_C_D_LO(0)) = P1_DMA_WINDOW + 0x20000u;
    REG(P1_DMA_CSR + DMA_C_LEN(0)) = 4096u;
    uint32_t start = cycles();
    REG(P1_DMA_CSR + DMA_C_CTRL(0)) = 1u; /* dir M2M, en */
    uint32_t polls = 0u;
    while ((REG(P1_DMA_CSR + DMA_C_CTRL(0)) & 1u) != 0u && ++polls < 1000000u) {
    }
    uint32_t elapsed = cycles() - start;
    line_dec("dma_m2m4k_cycles", elapsed);
    line_hex("dma_m2m4k_ch0_sts", REG(P1_DMA_CSR + DMA_C_STS(0)));
    line_hex("dma_m2m4k_irq_ch", REG(P1_DMA_CSR + DMA_IRQ_CH));
    uint32_t bad = 0u;
    for (uint32_t i = 0; i < 1024u; ++i) {
        if (dst[i] != (0x13570000u ^ (i * 0x9E3779B9u))) ++bad;
    }
    line_dec("dma_m2m4k_bad_words", bad);
    expect(bad == 0u && polls < 1000000u, "aes dma m2m copy");
    REG(P1_DMA_CSR + DMA_IRQ_CH) = 0xFFFFFFFFu;
}

/* Position-independent loops, copied into the DDR4 by copy_to_ddr(). */
static uint32_t __attribute__((noinline, aligned(64))) read4k_loop(uint32_t address)
{
    const uint32_t start = cycles();
    for (uint32_t i = 0; i < 1024u; ++i) (void)((volatile uint32_t *)(uintptr_t)address)[i];
    return cycles() - start;
}

static uint32_t __attribute__((noinline, aligned(64))) fence_loop(uint32_t dirty, uint32_t count)
{
    if (dirty != 0u)
        for (uint32_t i = 0; i < 8192u; ++i) ((volatile uint32_t *)(uintptr_t)dirty)[i] = i;
    const uint32_t start = cycles();
    for (uint32_t i = 0; i < count; ++i) __asm__ volatile("fence iorw, iorw" ::: "memory");
    return cycles() - start;
}

static uint32_t __attribute__((noinline, aligned(64))) fence_i_once(uint32_t dirty)
{
    if (dirty != 0u)
        for (uint32_t i = 0; i < 8192u; ++i) ((volatile uint32_t *)(uintptr_t)dirty)[i] = i;
    const uint32_t start = cycles();
    __asm__ volatile("fence.i" ::: "memory");
    return cycles() - start;
}

static uintptr_t copy_to_ddr(uint32_t address, const void *code)
{
    const uint32_t *src = code;
    for (uint32_t i = 0; i < 64u; ++i) REG(address + 4u * i) = src[i];
    __asm__ volatile("fence iorw, iorw; fence.i" ::: "memory");
    return (uintptr_t)address;
}

/* Dual-core CPU (fx1_v2_fpga camera_bringup/PROFILE_1_DUAL.md): which region the PDI caches (none on the single-core
 * CPU). A second pass over 4 KiB that costs far less than the same pass over the uncached SYSRAM hits the cache. */
static void probe_cache(void)
{
    uint32_t dummy;
    line_dec("mhartid", CSR_READ(mhartid));
    line_hex("hart1_ack", REG(0x0100FFC4u)); /* 1: hart 1 answered the boot handshake */
    if (probe_try_load(P1_DDR_DATA, &dummy) != 0u) return;
    /* The loops run from the DDR4: from the uncached SYSRAM their own fetches would hide the data cache. */
    uint32_t (*const read4k)(uint32_t) = (uint32_t (*)(uint32_t))copy_to_ddr(P1_DDR_EXEC + 0x2000u, (const void *)&read4k_loop);
    uint32_t (*const fence_n)(uint32_t, uint32_t) =
        (uint32_t (*)(uint32_t, uint32_t))copy_to_ddr(P1_DDR_EXEC + 0x3000u, (const void *)&fence_loop);
    uint32_t (*const fence_i)(uint32_t) = (uint32_t (*)(uint32_t))copy_to_ddr(P1_DDR_EXEC + 0x4000u, (const void *)&fence_i_once);
    (void)read4k(P1_DDR_DATA);
    const uint32_t ddr = read4k(P1_DDR_DATA);
    (void)read4k(P1_DMA_WINDOW + 0x00100000u);
    const uint32_t dma = read4k(P1_DMA_WINDOW + 0x00100000u);
    (void)read4k(ISRAM_BASE);
    const uint32_t boot = read4k(ISRAM_BASE);
    const uint32_t sysram = read4k(SYSRAM_BASE + 0x00200000u);
    /* 16 fences with nothing dirty, then each after dirtying 0 / 32 KiB of cached DDR4: a fence that writes the whole
     * data cache back would make every driver barrier expensive. */
    (void)fence_i(0u);
    line_dec("fence16_cycles_clean", fence_n(0u, 16u));
    line_dec("fence16_cycles_dirty32k", fence_n(P1_DDR_DATA, 16u));
    line_dec("fence1_cycles_dirty32k", fence_n(P1_DDR_DATA, 1u));
    line_dec("fence_i_cycles_clean", fence_i(0u));
    line_dec("fence_i_cycles_dirty32k", fence_i(P1_DDR_DATA));
    line_dec("cache_warm4k_ddr_b8", ddr);
    line_dec("cache_warm4k_ddr_a1", dma);
    line_dec("cache_warm4k_isram", boot);
    line_dec("cache_warm4k_sysram", sysram);
    put_text(ddr * 2u < dma ? "P cached_region ddr (target FX1_FPGA_CAM_DUAL)\n"
             : boot * 2u < sysram ? "P cached_region boot or none (target FX1_FPGA_CAM_DDR)\n"
                                  : "P cached_region none (target FX1_FPGA_CAM_DDR)\n");
    expect(dma * 2u > sysram, "DMA window 0xA1000000 is uncached");

    /* The time base of the BSP is mcycle: it must keep counting while the idle task sleeps in wfi. */
    REG(TIMER_BASE + TIMER_CTRL) = 0u;
    REG(TIMER_BASE + TIMER_STATUS) = 0xFu;
    REG(TIMER_BASE + TIMER_PSC) = 0u;
    REG(TIMER_BASE + TIMER_LOAD) = 999999u; /* 10 ms */
    REG(TIMER_BASE + TIMER_CNT) = 0u;
    REG(TIMER_BASE + TIMER_IER) = 1u;
    __asm__ volatile("csrs mie, %0" :: "r"(MIE_MTIE)); /* mstatus.MIE = 0: wakes wfi, takes no trap */
    const uint32_t start = cycles();
    REG(TIMER_BASE + TIMER_CTRL) = 3u;
    while ((REG(TIMER_BASE + TIMER_STATUS) & 1u) == 0u) __asm__ volatile("wfi");
    const uint32_t slept = cycles() - start;
    __asm__ volatile("csrc mie, %0" :: "r"(MIE_MTIE));
    REG(TIMER_BASE + TIMER_CTRL) = 0u;
    REG(TIMER_BASE + TIMER_IER) = 0u;
    REG(TIMER_BASE + TIMER_STATUS) = 0xFu;
    line_dec("wfi_10ms_mcycles", slept);
    expect(slept > 990000u && slept < 1010000u, "mcycle keeps counting through wfi (1 000 000 timer clocks)");
}

/* NEO NPU of camera Profile 2/3 (fx1_v2_fpga camera_bringup/PROFILE_3_DUAL.md): identity registers and one 1 KiB copy
 * DDR4 -> NPU SRAM -> DDR4 by its DMA in the Profile 3 region 0xA4000000. Images without an NPU trap at the first read:
 * reported as absent, not as a failure. Register offsets: neon_mdf runtime_npu/platform/FX1_VP1902. */
#define NPU_BASE 0x08500000u
#define NPU_SAURIA (NPU_BASE + 0x10000u)
#define NPU_GVU (NPU_BASE + 0x20000u)
#define NPU_DMA (NPU_BASE + 0x30000u)
#define NPU_TEST_SOURCE 0xA4000000u
#define NPU_TEST_TARGET 0xA4010000u
#define NPU_TEST_BYTES 1024u

static uint32_t npu_copy(uint32_t source, uint32_t target)
{
    REG(NPU_DMA + 0x10u) = source;
    REG(NPU_DMA + 0x20u) = target;
    REG(NPU_DMA + 0x30u) = NPU_TEST_BYTES;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    REG(NPU_DMA) = 0x3u;
    for (uint32_t polls = 0u; polls < 100000u; ++polls) {
        if ((REG(NPU_DMA + 0x0Cu) & 0x3u) == 0x3u) {
            REG(NPU_DMA + 0x0Cu) = 0x3u;
            return 1u;
        }
    }
    return 0u;
}

static void probe_npu(void)
{
    uint32_t id;
    const uint32_t cause = probe_try_load(NPU_BASE, &id);
    if (cause != 0u || (id >> 24) != 0xC0u) {
        line_hex("npu_absent_value", cause != 0u ? cause : id);
        return;
    }
    line_hex("npu_dfc_id", id);
    line_hex("npu_sauria_id", REG(NPU_SAURIA));
    line_hex("npu_sauria_version", REG(NPU_SAURIA + 0x1Cu));
    line_hex("npu_dma_id", REG(NPU_DMA));
    line_hex("npu_gvu", REG(NPU_GVU));
    line_hex("npu_dfc_word_113", REG(NPU_BASE + 0x1D0u)); /* mapped: 113 DFC words, what the runtime needs */
    line_hex("npu_dfc_past_end", REG(NPU_BASE + 0x1D4u)); /* 1badadd2 */
    expect((REG(NPU_SAURIA) >> 24) == 0xACu && REG(NPU_SAURIA + 0x1Cu) == 0x00772020u, "NPU SAURIA identity");
    expect((REG(NPU_DMA) >> 24) == 0x2Du && (REG(NPU_GVU) & 1u) == 0u, "NPU DMA identity, GVU idle");
    expect(REG(NPU_BASE + 0x1D0u) != 0x1BADADD2u && REG(NPU_BASE + 0x1D4u) == 0x1BADADD2u, "NPU has 113 DFC words");
    for (uint32_t i = 0u; i < NPU_TEST_BYTES / 4u; ++i) {
        REG(NPU_TEST_SOURCE + 4u * i) = i * 0x9E3779B1u;
        REG(NPU_TEST_TARGET + 4u * i) = 0u;
    }
    REG(NPU_DMA + 0x04u) = 0x3u;
    const uint32_t start = cycles();
    const uint32_t done = npu_copy(NPU_TEST_SOURCE, 0u) != 0u && npu_copy(0u, NPU_TEST_TARGET) != 0u;
    line_dec("npu_dma_2x1k_cycles", cycles() - start);
    uint32_t bad = 0u;
    for (uint32_t i = 0u; i < NPU_TEST_BYTES / 4u; ++i) bad += REG(NPU_TEST_TARGET + 4u * i) != i * 0x9E3779B1u;
    line_dec("npu_dma_bad_words", bad);
    expect(done != 0u && bad == 0u, "NPU DMA DDR4 -> SRAM -> DDR4");
}

uint32_t probe_main(void)
{
    put_text("\nFX1 PROBE start\n");
    probe_clock();
    probe_cpu();
    probe_memories();
    probe_exec();
    probe_profile1();
    probe_cache();
    probe_npu();
    probe_timer();
    probe_plic();
    line_dec("failures", s_failures);
    put_text(s_failures == 0u ? "FX1 PROBE PASS\n" : "FX1 PROBE FAIL\n");
    wait_tx_empty();
    return s_failures == 0u ? 0x00005555u : ((s_failures << 16) | 0x3333u);
}
