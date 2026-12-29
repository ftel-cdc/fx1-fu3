/*
 * FX1 FPGA bus stress for the dual-core CPU with cached DDR4 (PROFILE1_DUAL_CACHE=ddr / PROFILE3_DUAL_CACHE=ddr).
 *
 * That CPU writes dirty cache lines back to the DDR4 while its other accesses go on, so two writes to different bus
 * targets can be open at once; the single-core CPU without a cache never did that. Each test runs one loop from cached
 * code: an access to one target, alone and then together with write-backs (one word in every 16-byte line of 1 MiB, more
 * than the 256 KiB last-level cache). No interrupt. The first part has no DMA either; in the second part the ISP writes
 * camera frames (I420, CH0) into the DDR4 meanwhile, one after the other, with the ISP set-up of the resident firmware.
 *
 * The last part works on the camera's configuration path (CSI-2 receiver, sensor I2C, sensor GPIO: clock crossing
 * u_csi_cdc of m_fpt_fx1_camera_subsystem.sv), without and with a 1 kHz timer interrupt.
 *
 * One "T <number> <name>" line before a test, " ok ..." after it: when the CPU stops, the last line is the culprit.
 * Afterwards the written-back memory is compared, so that a write that went elsewhere shows too.
 *
 * Build: build_stress.sh; run: fx1_fpga_uart.py run fx1_stress.elf --loader fx1_fpga_loader.elf --detach-s 90 --silence-s 10
 */
#include <stdint.h>

#define REG(address) (*(volatile uint32_t *)(uintptr_t)(address))
#define UART_BASE 0x040E0000u
#define LINES 65536u /* of 16 bytes: 1 MiB */
#define LINE_WORDS 4u
#define PASSES 4u
#define CACHED 0xB4000000u

#define EVICT 1u /* one store into the next cached line */
#define WRITE 2u
#define READ 4u
#define FENCE 8u /* fence iorw, iorw after the access, as every driver does */
#define FILL 16u /* one load from the next cached line: refills without write-backs */
#define ISP_DMA 32u /* the ISP writes frames into the DDR4 meanwhile */
#define ISP_SECONDS 3u

/* FOX ISP v1.08, as camera_bringup/fw/camera_live_probe.c uses it for a snapshot. */
#define ISP(offset) REG(0x08210000u + (offset))
#define CSI_FRAMES REG(0x08201000u)
#define FRAME_BASE 0x90000000u
#define FRAME_LUMA_BYTES (1920u * 1080u)
#define FRAME_SLOT_BYTES 0x00400000u
#define ISP_DMA_CONTROL 0x3000u /* 0: input enable, 1: output enable, 2: reset */
#define ISP_BUFFER_FREE 0x3088u
#define ISP_BUFFER_DONE 0x308Cu
#define ISP_BUFFER_Y 0x30A0u /* + 16 per slot, high word + 4 */
#define ISP_BUFFER_UV 0x30A8u
#define ISP_STREAM_ERROR 0x3188u
#define ISP_RECOVERY_STATUS 0x8C00u /* 0: busy, 1: done (W1C) */
#define SYS_HZ_80 80000000u

typedef struct {
    const char *name;
    uint32_t address;
    uint32_t value;
    uint32_t mode;
} test_t;

uint32_t probe_main(void);
void probe_trap(uint32_t mcause, uint32_t mepc, uint32_t mtval);
extern void probe_exit(uint32_t verdict) __attribute__((noreturn));

static const test_t tests[] = {
    {"write-backs alone", 0u, 0u, EVICT},
    {"refills alone", 0u, 0u, FILL},
    {"DSRAM write", 0x01006000u, 1u, WRITE | FENCE},
    {"DSRAM write + write-backs", 0x01006000u, 1u, WRITE | FENCE | EVICT},
    {"SYSRAM write + write-backs", 0xC0300000u, 1u, WRITE | FENCE | EVICT},
    {"DDR 0xA1800000 write + write-backs", 0xA1800000u, 1u, WRITE | FENCE | EVICT},
    {"DDR 0x9F000000 write + write-backs", 0x9F000000u, 1u, WRITE | FENCE | EVICT},
    {"DDR 0x9F000000 read + write-backs", 0x9F000000u, 1u, READ | EVICT},
    {"PLIC write + write-backs", 0x0C000054u, 0u, WRITE | FENCE | EVICT},
    {"UART scratch write + write-backs", UART_BASE + 0x1Cu, 0x55u, WRITE | FENCE | EVICT},
    {"ChaCha nonce write + write-backs", 0x08620040u, 0u, WRITE | FENCE | EVICT},
    {"Ethernet read + write-backs", 0x08400000u, 0u, READ | EVICT},
    {"Ethernet write + write-backs", 0x08400014u, 0u, WRITE | FENCE | EVICT},
    {"H.264 read + write-backs", 0x08300000u, 0u, READ | EVICT},
    {"camera monitor read + write-backs", 0x08201000u, 0u, READ | EVICT},
    {"camera monitor write + write-backs", 0x08201020u, 0u, WRITE | FENCE | EVICT},
    {"CSI-2 read + write-backs", 0x08100000u, 0u, READ | EVICT},
    {"ISP read", 0x08210004u, 0u, READ},
    {"ISP write", 0x08212024u, 0u, WRITE | FENCE},
    {"ISP write, read", 0x08212024u, 0u, WRITE | READ | FENCE},
    {"ISP read + refills", 0x08210004u, 0u, READ | FILL},
    {"ISP write + refills", 0x08212024u, 0u, WRITE | FENCE | FILL},
    {"ISP read + write-backs", 0x08210004u, 0u, READ | EVICT},
    {"ISP write + write-backs", 0x08212024u, 0u, WRITE | FENCE | EVICT},
    {"ISP write, no fence, + write-backs", 0x08212024u, 0u, WRITE | EVICT},
    {"ISP write, read + write-backs", 0x08212024u, 0u, WRITE | READ | FENCE | EVICT},
    {"ISP frames, CPU in its cache", 0u, 0u, ISP_DMA},
    {"ISP frames + refills", 0u, 0u, ISP_DMA | FILL},
    {"ISP frames + write-backs", 0u, 0u, ISP_DMA | EVICT},
    {"ISP frames + SYSRAM read", 0xC0300000u, 0u, ISP_DMA | READ},
    {"ISP frames + SYSRAM write", 0xC0300000u, 1u, ISP_DMA | WRITE | FENCE},
    {"ISP frames + DDR 0xA1800000 read", 0xA1800000u, 0u, ISP_DMA | READ},
    {"ISP frames + DDR 0xA1800000 write", 0xA1800000u, 1u, ISP_DMA | WRITE | FENCE},
    {"ISP frames + DDR 0x9F000000 write", 0x9F000000u, 1u, ISP_DMA | WRITE | FENCE},
    {"ISP frames + ISP read", 0x08210004u, 0u, ISP_DMA | READ},
    {"ISP frames + ISP write", 0x08212024u, 0u, ISP_DMA | WRITE | FENCE},
    {"ISP frames + ISP write + write-backs", 0x08212024u, 0u, ISP_DMA | WRITE | FENCE | EVICT},
    {"ISP frames + DDR 0xA1800000 write + write-backs", 0xA1800000u, 1u, ISP_DMA | WRITE | FENCE | EVICT},
    {"ISP frames + DDR 0x9F000000 write + write-backs", 0x9F000000u, 1u, ISP_DMA | WRITE | FENCE | EVICT},
};

/* Camera configuration path: an optional write (then a fence) and up to two reads right after each other. */
#define CSI2 0x08100000u
#define CSI2_IRQ_STATUS 0x00000044u /* write 1 to clear: writing 0 does nothing */
#define CSI2_FRAME_COUNT 0x00000030u
#define IIC 0x08101000u
#define SENSOR_GPIO 0x08102000u
#define MMIO_SECONDS 3u
typedef struct {
    const char *name;
    uint32_t write; /* 0: none */
    uint32_t value;
    uint32_t read1;
    uint32_t read2;
    uint32_t sensor; /* 1: whole I2C reads of a sensor register instead */
} mmio_test_t;

static const mmio_test_t mmio_tests[] = {
    {"CSI-2 read x2", 0u, 0u, CSI2, CSI2 + CSI2_FRAME_COUNT, 0u},
    {"CSI-2 write", CSI2 + CSI2_IRQ_STATUS, 0u, 0u, 0u, 0u},
    {"CSI-2 write, read x2", CSI2 + CSI2_IRQ_STATUS, 0u, CSI2, CSI2 + CSI2_FRAME_COUNT, 0u},
    {"sensor GPIO read", 0u, 0u, SENSOR_GPIO, 0u, 0u},
    {"I2C status read", 0u, 0u, IIC + 0x104u, 0u, 0u},
    {"I2C interrupt + status read", 0u, 0u, IIC + 0x20u, IIC + 0x104u, 0u},
    {"I2C GPO write", IIC + 0x124u, 0u, 0u, 0u, 0u},
    {"I2C GPO write, interrupt + status read", IIC + 0x124u, 0u, IIC + 0x20u, IIC + 0x104u, 0u},
    {"I2C reads of a sensor register", 0u, 0u, 0u, 0u, 1u},
};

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

static void put_hex(uint32_t value)
{
    for (int shift = 28; shift >= 0; shift -= 4) put_char("0123456789abcdef"[(value >> shift) & 0xFu]);
}

static void wait_tx_empty(void)
{
    while ((REG(UART_BASE + 0x14u) & 0x40u) == 0u) {
    }
}

void probe_trap(uint32_t mcause, uint32_t mepc, uint32_t mtval)
{
    if (mcause == 0x80000007u) { /* FU3 timer */
        REG(0x0C000218u) = 1u;
        while ((REG(0x0C000218u) & 1u) != 0u) {
        }
        ++ticks;
        return;
    }
    put_text("\nfatal mcause ");
    put_hex(mcause);
    put_text(" mepc ");
    put_hex(mepc);
    put_text(" mtval ");
    put_hex(mtval);
    put_char('\n');
    probe_exit(0xEEEE3333u);
}

/* No stack access inside: only the accesses of the test are on the bus. */
static uint32_t __attribute__((noinline, aligned(64))) hammer(volatile uint32_t *target, uint32_t value, uint32_t mode)
{
    volatile uint32_t *line = (volatile uint32_t *)(uintptr_t)CACHED;
    volatile uint32_t *const end = line + LINES * LINE_WORDS;
    const uint32_t start = cycles();
    for (uint32_t i = 0u; i < LINES * PASSES; ++i) {
        if ((mode & EVICT) != 0u) *line = i;
        if ((mode & FILL) != 0u) (void)*line;
        if ((mode & WRITE) != 0u) *target = value;
        if ((mode & READ) != 0u) (void)*target;
        if ((mode & FENCE) != 0u) __asm__ volatile("fence iorw, iorw" ::: "memory");
        line += LINE_WORDS;
        if (line == end) line = (volatile uint32_t *)(uintptr_t)CACHED;
    }
    return cycles() - start;
}

/* Line n holds the number of an iteration that wrote it: n modulo LINES. */
static uint32_t wrong_lines(void)
{
    uint32_t wrong = 0u;
    for (uint32_t n = 0u; n < LINES; ++n) {
        wrong += REG(CACHED + 16u * n) % LINES != n ? 1u : 0u;
    }
    return wrong;
}

static int isp_wait(uint32_t mask, uint32_t expected)
{
    const uint32_t start = cycles();
    while ((ISP(ISP_RECOVERY_STATUS) & mask) != expected) {
        if (cycles() - start > SYS_HZ_80) return 0;
    }
    return 1;
}

/* Input off, output DMA drained and reset: the resident firmware's reset_snapshot_dma(). */
static int isp_reset_dma(void)
{
    const uint32_t control = ISP(ISP_DMA_CONTROL) & ~5u;
    ISP(ISP_DMA_CONTROL) = control;
    if (!isp_wait(1u, 0u)) return 0;
    ISP(ISP_RECOVERY_STATUS) = 2u;
    ISP(ISP_DMA_CONTROL) = control | 4u;
    return isp_wait(3u, 2u);
}

/* Every camera frame into the next of four buffers; isp_poll() gives finished ones back at once. */
static int isp_start(void)
{
    if (!isp_reset_dma()) return 0;
    for (uint32_t slot = 0u; slot < 4u; ++slot) {
        const uint32_t base = FRAME_BASE + slot * FRAME_SLOT_BYTES;
        ISP(ISP_BUFFER_Y + 16u * slot) = base;
        ISP(ISP_BUFFER_Y + 16u * slot + 4u) = 0u;
        ISP(ISP_BUFFER_UV + 16u * slot) = base + FRAME_LUMA_BYTES;
        ISP(ISP_BUFFER_UV + 16u * slot + 4u) = 0u;
    }
    ISP(ISP_STREAM_ERROR) = 0x3Fu;
    ISP(ISP_BUFFER_DONE) = 15u;
    ISP(ISP_BUFFER_FREE) = 15u;
    const uint32_t csi = CSI_FRAMES;
    const uint32_t start = cycles();
    while (CSI_FRAMES == csi && cycles() - start < SYS_HZ_80 / 5u) {
    }
    ISP(ISP_DMA_CONTROL) = (ISP(ISP_DMA_CONTROL) & ~5u) | 3u;
    return 1;
}

static inline __attribute__((always_inline)) uint32_t isp_poll(void)
{
    const uint32_t done = ISP(ISP_BUFFER_DONE) & 15u;
    if (done != 0u) {
        ISP(ISP_BUFFER_DONE) = done;
        ISP(ISP_BUFFER_FREE) = done;
    }
    return (done & 1u) + ((done >> 1) & 1u) + ((done >> 2) & 1u) + (done >> 3);
}

/* As hammer(), for ISP_SECONDS, with a look at the ISP every 128 accesses. Returns the number of accesses. */
static uint32_t __attribute__((noinline, aligned(64))) hammer_isp(volatile uint32_t *target, uint32_t value, uint32_t mode,
                                                                 uint32_t *frames)
{
    uint32_t done = 0u;
    uint32_t i = 0u;
    const uint32_t start = cycles();
    do {
        for (uint32_t n = 0u; n < 128u; ++n, ++i) {
            volatile uint32_t *const line = (volatile uint32_t *)(uintptr_t)(CACHED + 16u * (i % LINES));
            if ((mode & EVICT) != 0u) *line = i;
            if ((mode & FILL) != 0u) (void)*line;
            if ((mode & WRITE) != 0u) *target = value;
            if ((mode & READ) != 0u) (void)*target;
            if ((mode & FENCE) != 0u) __asm__ volatile("fence iorw, iorw" ::: "memory");
        }
        done += isp_poll();
    } while (cycles() - start < ISP_SECONDS * SYS_HZ_80);
    *frames = done;
    return i;
}

/* 1 kHz at 80 MHz, 1.25 kHz at 100 MHz. */
static void timer(int on)
{
    REG(0x0C000200u) = 0u;
    REG(0x0C00021Cu) = on ? 1u : 0u;
    REG(0x0C000208u) = 79999u;
    REG(0x0C00020Cu) = 0u;
    REG(0x0C000218u) = 0xFu;
    if (on) {
        __asm__ volatile("csrs mie, %0" ::"r"(1u << 7));
        REG(0x0C000200u) = 3u;
        __asm__ volatile("csrsi mstatus, 8");
    } else {
        __asm__ volatile("csrci mstatus, 8");
        __asm__ volatile("csrc mie, %0" ::"r"(1u << 7));
    }
}

static uint32_t __attribute__((noinline, aligned(64))) hammer_mmio(const mmio_test_t *test)
{
    volatile uint32_t *const w = (volatile uint32_t *)(uintptr_t)test->write;
    volatile uint32_t *const r1 = (volatile uint32_t *)(uintptr_t)test->read1;
    volatile uint32_t *const r2 = (volatile uint32_t *)(uintptr_t)test->read2;
    const uint32_t value = test->value;
    uint32_t n = 0u;
    const uint32_t start = cycles();
    do {
        for (uint32_t i = 0u; i < 256u; ++i, ++n) {
            if (w != 0) {
                *w = value;
                __asm__ volatile("fence iorw, iorw" ::: "memory");
            }
            if (r1 != 0) (void)*r1;
            if (r2 != 0) (void)*r2;
        }
    } while (cycles() - start < MMIO_SECONDS * SYS_HZ_80);
    return n;
}

static int iic_wait(uint32_t mask, uint32_t expected)
{
    const uint32_t start = cycles();
    do {
        (void)REG(IIC + 0x20u);
        if ((REG(IIC + 0x104u) & mask) == expected) return 1;
    } while (cycles() - start < SYS_HZ_80 / 200u);
    return 0;
}

static void iic_put(uint32_t word)
{
    REG(IIC + 0x108u) = word;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

/* Reads of IMX274 register 0x300C (exposure, harmless), polled as the camera driver does. */
static uint32_t __attribute__((noinline)) hammer_sensor(uint32_t *errors)
{
    uint32_t n = 0u;
    uint32_t bad = 0u;
    const uint32_t start = cycles();
    REG(IIC + 0x40u) = 0x0Au;
    REG(IIC + 0x100u) = 1u;
    do {
        iic_put(0x134u);
        iic_put(0x30u);
        iic_put(0x20Cu);
        bad += iic_wait(0x84u, 0x80u) ? 0u : 1u; /* bus free, transmit FIFO empty */
        iic_put(0x135u);
        iic_put(0x201u);
        bad += iic_wait(0x40u, 0u) ? 0u : 1u; /* a byte arrived */
        (void)REG(IIC + 0x10Cu);
        bad += iic_wait(0x84u, 0x80u) ? 0u : 1u;
        ++n;
    } while (cycles() - start < MMIO_SECONDS * SYS_HZ_80);
    *errors = bad;
    return n;
}

static uint32_t mmio_part(uint32_t number, const char *suffix)
{
    uint32_t failures = 0u;
    for (uint32_t n = 0u; n < sizeof(mmio_tests) / sizeof(mmio_tests[0]); ++n) {
        const mmio_test_t *test = &mmio_tests[n];
        put_text("T ");
        put_dec(number + n);
        put_char(' ');
        put_text(test->name);
        put_text(suffix);
        wait_tx_empty();
        uint32_t errors = 0u;
        const uint32_t done = test->sensor != 0u ? hammer_sensor(&errors) : hammer_mmio(test);
        put_text(" ok loops ");
        put_dec(done);
        put_text(" errors ");
        put_dec(errors);
        put_char('\n');
    }
    return failures;
}

uint32_t probe_main(void)
{
    uint32_t failures = 0u;
    put_text("\nFX1 STRESS start\n");
#if defined(STRESS_MMIO_FIRST)
    failures += mmio_part(100u, "");
    timer(1);
    failures += mmio_part(200u, ", timer interrupt");
    timer(0);
    put_text("P ticks ");
    put_dec(ticks);
    put_char('\n');
#endif
    for (uint32_t n = 0u; n < sizeof(tests) / sizeof(tests[0]); ++n) {
        const test_t *test = &tests[n];
        put_text("T ");
        put_dec(n + 1u);
        put_char(' ');
        put_text(test->name);
        wait_tx_empty();
        volatile uint32_t *const target = (volatile uint32_t *)(uintptr_t)test->address;
        if ((test->mode & ISP_DMA) != 0u) {
            uint32_t frames = 0u;
            if (!isp_start()) {
                put_text(" ISP DMA reset failed\n");
                ++failures;
                continue;
            }
            const uint32_t accesses = hammer_isp(target, test->value, test->mode, &frames);
            const uint32_t errors = ISP(ISP_STREAM_ERROR);
            const int stopped = isp_reset_dma();
            put_text(" ok accesses ");
            put_dec(accesses);
            put_text(" frames ");
            put_dec(frames);
            put_text(" stream_error ");
            put_hex(errors);
            failures += frames == 0u || !stopped ? 1u : 0u;
        } else {
            const uint32_t spent = hammer(target, test->value, test->mode);
            put_text(" ok cycles/access ");
            put_dec(spent / (LINES * PASSES));
        }
        if ((test->mode & EVICT) != 0u) {
            const uint32_t wrong = wrong_lines();
            put_text(" wrong lines ");
            put_dec(wrong);
            failures += wrong != 0u ? 1u : 0u;
        }
        put_char('\n');
    }
    put_text(failures == 0u ? "FX1 STRESS PASS\n" : "FX1 STRESS FAIL\n");
    wait_tx_empty();
    return failures == 0u ? 0x00005555u : ((failures << 16) | 0x3333u);
}
