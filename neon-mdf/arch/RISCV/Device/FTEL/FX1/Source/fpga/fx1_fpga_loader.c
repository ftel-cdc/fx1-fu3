/*
 * FX1 FPGA stage-2 loader (targets FX1_FPGA, FX1_FPGA_SYSRAM).
 *
 * The fx1_v2_fpga UART monitor loads one flat block of at most 200 KiB at
 * 0xC0000000, the executable window of the SYSRAM. An image beyond that
 * (target FX1_FPGA_SYSRAM: .text in the window, .rodata/.data above it) is
 * loaded in two steps: the monitor loads and runs this loader (XMODEM, `run
 * app`), which moves itself into the free ISRAM above the monitor
 * (fx1_fpga_loader.S), receives the image over the same UART into SYSRAM,
 * DDR4 or ISRAM, checks it, and calls it with the monitor's registers, so the
 * image returns to the monitor itself.
 * Host side: neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py (`run <image.elf>
 * --loader <loader.elf>`).
 *
 * Memories: SYSRAM and DDR4, and the ISRAM above the loader.
 *
 * Protocol (115200 8N1, set by the monitor; all words little endian):
 *   loader -> host  "FX1 LOADER UART divisor <8 hex digits>\r\n" (the monitor's:
 *                   tells the host clk_sys, for "FX1S"), then
 *                   "FX1 LOADER READY\r\n"
 *   host -> loader  "FX1L" address size entry crc32       (crc32: IEEE, zlib)
 *   loader -> host  "OK\r\n" | "ERR range\r\n" | "ERR exec mcause=<cause> at
 *                   <entry>\r\n" (a two-instruction routine placed at the
 *                   entry is called first: the memory must execute)
 *   host -> loader  the image in 1024-byte chunks; the loader answers '.'
 *                   after each chunk (flow control)
 *   loader -> host  "CRC OK\r\n" | "ERR crc <crc>\r\n"
 *   loader -> host  "GO <entry>\r\n" and jumps.
 * Before that, any number of these two (data of an application such as an
 * NPU model, loaded once and kept in the DDR4 over application restarts):
 *   host -> loader  "FX1S" divisor      -> "OK\r\n", then the new baud rate
 *                   and "FX1 LOADER READY\r\n" there; without a command in 3 s
 *                   the loader goes back to 115200 and is ready again. The
 *                   image starts at 115200 in any case.
 *   host -> loader  "FX1B" address size crc32 -> "HAVE\r\n" when the memory
 *                   already holds these bytes, "ERR range\r\n", or "SEND\r\n":
 *                   blocks of 4096 bytes (the last one shorter), each followed
 *                   by its crc32; '.' accepts a block, '!' asks for it again;
 *                   then "CRC OK\r\n" or "ERR crc <crc>\r\n".
 * On an error the loader returns (code << 16) | 0x3333 to the monitor.
 */
#include <stdint.h>

#include "fx1/fx1_memory_map.h"

#define LOADER_MAGIC 0x4C315846u /* "FX1L" */
#define LOADER_MAGIC_SPEED 0x53315846u /* "FX1S" */
#define LOADER_MAGIC_BLOB 0x42315846u  /* "FX1B" */
#define LOADER_CHUNK_BYTES 1024u
#define LOADER_BLOB_BLOCK_BYTES 4096u
#define LOADER_BLOB_RETRIES 16u
#define LOADER_BLOB_GAP_CYCLES (FX1_MTIME_HZ / 10u) /* a silent line inside a block: bytes were lost */
#define LOADER_SPEED_TIMEOUT_CYCLES (3u * FX1_MTIME_HZ)
#define LOADER_SPEED_SETTLE_CYCLES (FX1_MTIME_HZ / 5u) /* the host changes its rate meanwhile */
#define LOADER_BLOB_REGIONS 2u /* of s_regions: data regions, not the loader's ISRAM */
#define LOADER_HEADER_TIMEOUT_CYCLES (30u * FX1_MTIME_HZ)
#define LOADER_BYTE_TIMEOUT_CYCLES (5u * FX1_MTIME_HZ)
#define LOADER_VERDICT_FAIL(code) ((((uint32_t)(code)) << 16) | 0x3333u)
#define LOADER_PROBE_RESULT 42u

enum loader_error {
    LOADER_ERR_NO_HEADER = 1,
    LOADER_ERR_RANGE = 2,
    LOADER_ERR_TIMEOUT = 3,
    LOADER_ERR_CRC = 4,
    LOADER_ERR_EXEC = 5,
};

struct loader_region {
    uint32_t base;
    uint32_t size;
};

extern void fx1_loader_start_image(uint32_t entry) __attribute__((noreturn));
extern uint32_t fx1_loader_try_call(uint32_t address);
extern volatile uint32_t fx1_loader_trap_cause;
uint32_t fx1_loader_main(void);

/* Memories an image may be loaded into: SYSRAM (executable window at its
 * start) and DDR4 (data only), and the ISRAM above the loader (executable). */
static const struct loader_region s_regions[] = {
    {FX1_FPGA_SYSRAM_BASE, FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED},
    {FX1_FPGA_DDR4_BASE, FX1_FPGA_DDR4_SIZE},
    {FX1_FPGA_LOADER_BASE + FX1_FPGA_LOADER_SIZE,
     FX1_FPGA_ISRAM_BASE + FX1_FPGA_ISRAM_SIZE - (FX1_FPGA_LOADER_BASE + FX1_FPGA_LOADER_SIZE)},
};

static uint32_t s_crc_table[4][256];
static uint32_t s_divisor;
static uint32_t s_monitor_divisor;

/* li a0, 42; ret */
static const uint32_t s_probe_code[2] = {0x02A00513u, 0x00008067u};

static inline uint32_t reg_read(uint32_t address)
{
    return *(volatile uint32_t*)(uintptr_t)address;
}

static inline void reg_write(uint32_t address, uint32_t value)
{
    *(volatile uint32_t*)(uintptr_t)address = value;
}

static inline uint32_t cycles(void)
{
    uint32_t value;
    __asm__ volatile("csrr %0, mcycle" : "=r"(value));
    return value;
}

static void put_char(char c)
{
    while ((reg_read(FX1_UART_BASE + FX1_UART_16550_LSR_OFF) & FX1_UART_16550_LSR_THRE) == 0u) {
    }
    reg_write(FX1_UART_BASE + FX1_UART_16550_THR_OFF, (uint8_t)c);
}

static void put_text(const char* text)
{
    while (*text != '\0') {
        put_char(*text++);
    }
}

static void put_hex(uint32_t value)
{
    static const char digits[] = "0123456789abcdef";
    for (int shift = 28; shift >= 0; shift -= 4) {
        put_char(digits[(value >> shift) & 0xFu]);
    }
}

static void wait_tx_empty(void)
{
    while ((reg_read(FX1_UART_BASE + FX1_UART_16550_LSR_OFF) & FX1_UART_16550_LSR_TEMT) == 0u) {
    }
}

/* One received byte, or -1 after timeout_cycles without one. */
static int get_byte(uint32_t timeout_cycles)
{
    uint32_t start = cycles();
    while ((reg_read(FX1_UART_BASE + FX1_UART_16550_LSR_OFF) & FX1_UART_16550_LSR_DR) == 0u) {
        if (cycles() - start >= timeout_cycles) {
            return -1;
        }
    }
    return (int)(reg_read(FX1_UART_BASE + FX1_UART_16550_RBR_OFF) & 0xFFu);
}

static int get_word(uint32_t* value)
{
    uint32_t word = 0u;
    for (uint32_t index = 0u; index < 4u; ++index) {
        int byte = get_byte(LOADER_BYTE_TIMEOUT_CYCLES);
        if (byte < 0) {
            return 0;
        }
        word |= (uint32_t)byte << (8u * index);
    }
    *value = word;
    return 1;
}

static void crc32_init(void)
{
    for (uint32_t index = 0u; index < 256u; ++index) {
        uint32_t crc = index;
        for (uint32_t bit = 0u; bit < 8u; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1u) != 0u ? 0xEDB88320u : 0u);
        }
        s_crc_table[0][index] = crc;
    }
    for (uint32_t index = 0u; index < 256u; ++index) {
        for (uint32_t table = 1u; table < 4u; ++table) {
            uint32_t crc = s_crc_table[table - 1u][index];
            s_crc_table[table][index] = (crc >> 8) ^ s_crc_table[0][crc & 0xFFu];
        }
    }
}

static uint32_t crc32_update(uint32_t crc, uint8_t byte)
{
    return (crc >> 8) ^ s_crc_table[0][(crc ^ byte) & 0xFFu];
}

/* CRC32 of a word-aligned memory range, a word at a time. */
static uint32_t crc32_memory(uint32_t address, uint32_t size)
{
    const volatile uint32_t* word = (const volatile uint32_t*)(uintptr_t)address;
    uint32_t crc = 0xFFFFFFFFu;
    for (; size >= 4u; size -= 4u) {
        crc ^= *word++;
        crc = s_crc_table[3][crc & 0xFFu] ^ s_crc_table[2][(crc >> 8) & 0xFFu] ^
              s_crc_table[1][(crc >> 16) & 0xFFu] ^ s_crc_table[0][crc >> 24];
    }
    const volatile uint8_t* byte = (const volatile uint8_t*)word;
    while (size-- != 0u) {
        crc = crc32_update(crc, *byte++);
    }
    return ~crc;
}

static void delay_cycles(uint32_t count)
{
    uint32_t start = cycles();
    while (cycles() - start < count) {
    }
}

static void set_divisor(uint32_t divisor)
{
    wait_tx_empty();
    reg_write(FX1_UART_BASE + FX1_UART_16550_LCR_OFF, FX1_UART_16550_LCR_DLAB);
    reg_write(FX1_UART_BASE + FX1_UART_16550_THR_OFF, divisor & 0xFFu);
    reg_write(FX1_UART_BASE + FX1_UART_16550_DLM_OFF, (divisor >> 8) & 0xFFu);
    reg_write(FX1_UART_BASE + FX1_UART_16550_LCR_OFF, FX1_UART_16550_LCR_8N1);
    s_divisor = divisor;
}

/* The divisor as the monitor left it: it depends on clk_sys, which the loader does not have to be built for. */
static uint32_t get_divisor(void)
{
    wait_tx_empty();
    reg_write(FX1_UART_BASE + FX1_UART_16550_LCR_OFF, FX1_UART_16550_LCR_DLAB | FX1_UART_16550_LCR_8N1);
    uint32_t divisor = reg_read(FX1_UART_BASE + FX1_UART_16550_THR_OFF) & 0xFFu;
    divisor |= (reg_read(FX1_UART_BASE + FX1_UART_16550_DLM_OFF) & 0xFFu) << 8;
    reg_write(FX1_UART_BASE + FX1_UART_16550_LCR_OFF, FX1_UART_16550_LCR_8N1);
    return divisor != 0u ? divisor : FX1_FPGA_UART_MONITOR_DIVISOR;
}

/* The monitor's rate for whatever runs next, once the host had time to follow. */
static void restore_speed(void)
{
    if (s_divisor != s_monitor_divisor) {
        set_divisor(s_monitor_divisor);
        delay_cycles(LOADER_SPEED_SETTLE_CYCLES);
    }
}

/* The region holding [address, address + size), or 0. */
static const struct loader_region* find_region(uint32_t address, uint32_t size)
{
    for (uint32_t index = 0u; index < sizeof(s_regions) / sizeof(s_regions[0]); ++index) {
        const struct loader_region* region = &s_regions[index];
        if (address >= region->base && size <= region->size &&
            address - region->base <= region->size - size) {
            return region;
        }
    }
    return 0;
}

static uint32_t fail(enum loader_error error, const char* text)
{
    put_text("ERR ");
    put_text(text);
    put_text("\r\n");
    wait_tx_empty();
    restore_speed();
    return LOADER_VERDICT_FAIL(error);
}

/* Calls a two-instruction routine placed at the (word-aligned) entry, before
 * the image overwrites it: 0 when it returned, else the trap cause. */
static uint32_t check_exec(uint32_t entry)
{
    volatile uint32_t* code = (volatile uint32_t*)(uintptr_t)(entry & ~3u);
    code[0] = s_probe_code[0];
    code[1] = s_probe_code[1];
    __asm__ volatile("fence iorw, iorw\n\tfence.i" ::: "memory");
    fx1_loader_trap_cause = 0u;
    uint32_t result = fx1_loader_try_call((uint32_t)(uintptr_t)code);
    code[0] = 0u;
    code[1] = 0u;
    return result == LOADER_PROBE_RESULT ? 0u : (fx1_loader_trap_cause != 0u ? fx1_loader_trap_cause : 0xFFFFFFFFu);
}

/* The next command, skipping whatever precedes it (line endings of the `run app` command); 0 after the timeout. */
static uint32_t get_magic(uint32_t timeout_cycles)
{
    uint32_t window = 0u;
    uint32_t start = cycles();
    for (;;) {
        uint32_t elapsed = cycles() - start;
        int byte = elapsed < timeout_cycles ? get_byte(timeout_cycles - elapsed) : -1;
        if (byte < 0) {
            return 0u;
        }
        window = (window >> 8) | ((uint32_t)byte << 24);
        if (window == LOADER_MAGIC || window == LOADER_MAGIC_SPEED || window == LOADER_MAGIC_BLOB) {
            return window;
        }
    }
}

/* One block of a blob and its CRC32: 1 when it arrived intact. */
static int get_block(volatile uint8_t* target, uint32_t size)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t expected = 0u;
    for (uint32_t index = 0u; index < size; ++index) {
        int byte = get_byte(index == 0u ? LOADER_BYTE_TIMEOUT_CYCLES : LOADER_BLOB_GAP_CYCLES);
        if (byte < 0) {
            return 0;
        }
        target[index] = (uint8_t)byte;
        crc = crc32_update(crc, (uint8_t)byte);
    }
    for (uint32_t index = 0u; index < 4u; ++index) {
        int byte = get_byte(LOADER_BLOB_GAP_CYCLES);
        if (byte < 0) {
            return 0;
        }
        expected |= (uint32_t)byte << (8u * index);
    }
    return expected == ~crc;
}

/* "FX1B": 0, or the verdict for the monitor. */
static uint32_t load_blob(void)
{
    uint32_t address = 0u;
    uint32_t size = 0u;
    uint32_t expected_crc = 0u;
    if (!get_word(&address) || !get_word(&size) || !get_word(&expected_crc)) {
        return fail(LOADER_ERR_TIMEOUT, "timeout");
    }
    const struct loader_region* region = find_region(address, size);
    if (size == 0u || (address & 3u) != 0u || region == 0 || region >= &s_regions[LOADER_BLOB_REGIONS]) {
        return fail(LOADER_ERR_RANGE, "range");
    }
    if (crc32_memory(address, size) == expected_crc) {
        put_text("HAVE\r\n");
        return 0u;
    }
    put_text("SEND\r\n");
    uint32_t retries = 0u;
    for (uint32_t offset = 0u; offset < size;) {
        uint32_t block = size - offset < LOADER_BLOB_BLOCK_BYTES ? size - offset : LOADER_BLOB_BLOCK_BYTES;
        if (get_block((volatile uint8_t*)(uintptr_t)(address + offset), block)) {
            offset += block;
            put_char('.');
        } else if (++retries > LOADER_BLOB_RETRIES) {
            return fail(LOADER_ERR_TIMEOUT, "timeout");
        } else {
            while (get_byte(LOADER_BLOB_GAP_CYCLES) >= 0) { /* the rest of the damaged block */
            }
            put_char('!');
        }
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    uint32_t crc = crc32_memory(address, size);
    if (crc != expected_crc) {
        put_text("ERR crc ");
        put_hex(crc);
        put_text("\r\n");
        wait_tx_empty();
        restore_speed();
        return LOADER_VERDICT_FAIL(LOADER_ERR_CRC);
    }
    put_text("CRC OK\r\n");
    return 0u;
}

uint32_t fx1_loader_main(void)
{
    s_monitor_divisor = get_divisor();
    s_divisor = s_monitor_divisor;
    crc32_init();
    put_text("\r\nFX1 LOADER UART divisor ");
    put_hex(s_monitor_divisor);
    put_text("\r\nFX1 LOADER READY\r\n");

    for (;;) {
        int fast = s_divisor != s_monitor_divisor;
        uint32_t magic = get_magic(fast ? LOADER_SPEED_TIMEOUT_CYCLES : LOADER_HEADER_TIMEOUT_CYCLES);
        if (magic == LOADER_MAGIC) {
            break;
        }
        if (magic == LOADER_MAGIC_BLOB) {
            uint32_t verdict = load_blob();
            if (verdict != 0u) {
                return verdict;
            }
        } else if (magic == LOADER_MAGIC_SPEED) {
            uint32_t divisor = 0u;
            if (!get_word(&divisor) || divisor == 0u || divisor > 0xFFFFu) {
                return fail(LOADER_ERR_RANGE, "range");
            }
            put_text("OK\r\n");
            set_divisor(divisor);
            delay_cycles(LOADER_SPEED_SETTLE_CYCLES);
            put_text("\r\nFX1 LOADER READY\r\n");
        } else if (fast) { /* the host does not get through at this rate */
            restore_speed();
            put_text("\r\nFX1 LOADER READY\r\n");
        } else {
            return fail(LOADER_ERR_NO_HEADER, "no header");
        }
    }

    uint32_t address = 0u;
    uint32_t size = 0u;
    uint32_t entry = 0u;
    uint32_t expected_crc = 0u;
    if (!get_word(&address) || !get_word(&size) || !get_word(&entry) || !get_word(&expected_crc)) {
        return fail(LOADER_ERR_TIMEOUT, "timeout");
    }
    const struct loader_region* region = find_region(address, size);
    if (size == 0u || region == 0 || entry - address >= size || entry - address > size - sizeof(s_probe_code)) {
        return fail(LOADER_ERR_RANGE, "range");
    }
    uint32_t cause = check_exec(entry);
    if (cause != 0u) {
        put_text("ERR exec mcause=");
        put_hex(cause);
        put_text(" at ");
        put_hex(entry);
        put_text(" (the CPU does not execute from this memory on this FPGA image)\r\n");
        wait_tx_empty();
        restore_speed();
        return LOADER_VERDICT_FAIL(LOADER_ERR_EXEC);
    }
    put_text("OK\r\n");

    volatile uint8_t* image = (volatile uint8_t*)(uintptr_t)address;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t offset = 0u; offset < size;) {
        uint32_t chunk = size - offset < LOADER_CHUNK_BYTES ? size - offset : LOADER_CHUNK_BYTES;
        for (uint32_t index = 0u; index < chunk; ++index) {
            int byte = get_byte(LOADER_BYTE_TIMEOUT_CYCLES);
            if (byte < 0) {
                return fail(LOADER_ERR_TIMEOUT, "timeout");
            }
            image[offset + index] = (uint8_t)byte;
            crc = crc32_update(crc, (uint8_t)byte);
        }
        offset += chunk;
        put_char('.');
    }
    crc = ~crc;
    if (crc != expected_crc) {
        put_text("ERR crc ");
        put_hex(crc);
        put_text("\r\n");
        wait_tx_empty();
        restore_speed();
        return LOADER_VERDICT_FAIL(LOADER_ERR_CRC);
    }
    put_text("CRC OK\r\n");

    put_text("GO ");
    put_hex(entry);
    put_text("\r\n");
    wait_tx_empty();
    restore_speed();
    fx1_loader_start_image(entry);
}
