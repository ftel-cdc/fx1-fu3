/*
 * FX1 FPGA stage-2 loader (targets FX1_FPGA, FX1_FPGA_SYSRAM).
 *
 * The fx1_v2_fpga UART monitor loads at most 48 KiB, into its ISRAM window.
 * An image linked elsewhere (target FX1_FPGA_SYSRAM: SYSRAM 0xC0000000) is
 * loaded in two steps: the monitor loads and runs this loader (XMODEM, `run
 * app`), the loader receives the image over the same UART into SYSRAM or
 * DDR4, checks it, and calls it with the monitor's registers
 * (fx1_fpga_loader.S), so the image returns to the monitor itself.
 * Host side: neon-mdf/tools/fx1_fpga/fx1_fpga_uart.py (`run <image.elf>
 * --loader <loader.elf>`).
 *
 * Memories: SYSRAM and DDR4, and the ISRAM above the loader's 16 KiB.
 *
 * Protocol (115200 8N1, set by the monitor; all words little endian):
 *   loader -> host  "FX1 LOADER READY\r\n"
 *   host -> loader  "FX1L" address size entry crc32       (crc32: IEEE, zlib)
 *   loader -> host  "OK\r\n" | "ERR range\r\n"
 *   host -> loader  the image in 1024-byte chunks; the loader answers '.'
 *                   after each chunk (flow control)
 *   loader -> host  "CRC OK\r\n" | "ERR crc <crc>\r\n"
 *   loader -> host  "GO <entry>\r\n" and jumps, or "ERR exec mcause=<cause>
 *                   at <address>\r\n" when the memory does not execute (a
 *                   two-instruction routine is placed right after the image
 *                   and called first: on PDI eth_0122_0212 the CVA6 execute
 *                   regions cover the ISRAM only, mcause 1).
 * On an error the loader returns (code << 16) | 0x3333 to the monitor.
 */
#include <stdint.h>

#include "fx1/fx1_memory_map.h"

#define LOADER_MAGIC 0x4C315846u /* "FX1L" */
#define LOADER_CHUNK_BYTES 1024u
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

/* Memories an image may be loaded into: SYSRAM and DDR4 (data only on PDI
 * eth_0122_0212), and the ISRAM above the loader (small images, loader test). */
static const struct loader_region s_regions[] = {
    {FX1_FPGA_SYSRAM_BASE, FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED},
    {FX1_FPGA_DDR4_BASE, FX1_FPGA_DDR4_SIZE},
    {FX1_FPGA_APP_BASE + FX1_FPGA_LOADER_SIZE, FX1_FPGA_APP_SIZE - FX1_FPGA_LOADER_SIZE},
};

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

static uint32_t crc32_update(uint32_t crc, uint8_t byte)
{
    crc ^= byte;
    for (uint32_t bit = 0u; bit < 8u; ++bit) {
        crc = (crc >> 1) ^ ((crc & 1u) != 0u ? 0xEDB88320u : 0u);
    }
    return crc;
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
    return LOADER_VERDICT_FAIL(error);
}

/* Calls a two-instruction routine placed right after the image. */
static uint32_t check_exec(const struct loader_region* region, uint32_t image_end, uint32_t* probe)
{
    uint32_t address = (image_end + 15u) & ~15u;
    if (address - region->base > region->size - sizeof(s_probe_code)) {
        *probe = 0u;
        return 0u; /* no room after the image: let the image run */
    }
    volatile uint32_t* code = (volatile uint32_t*)(uintptr_t)address;
    code[0] = s_probe_code[0];
    code[1] = s_probe_code[1];
    __asm__ volatile("fence iorw, iorw\n\tfence.i" ::: "memory");
    fx1_loader_trap_cause = 0u;
    uint32_t result = fx1_loader_try_call(address);
    code[0] = 0u;
    code[1] = 0u;
    *probe = address;
    return result == LOADER_PROBE_RESULT ? 0u : (fx1_loader_trap_cause != 0u ? fx1_loader_trap_cause : 0xFFFFFFFFu);
}

uint32_t fx1_loader_main(void)
{
    put_text("\r\nFX1 LOADER READY\r\n");

    /* Skip whatever precedes the magic (line endings of the `run app` command). */
    uint32_t window = 0u;
    uint32_t start = cycles();
    while (window != LOADER_MAGIC) {
        uint32_t elapsed = cycles() - start;
        if (elapsed >= LOADER_HEADER_TIMEOUT_CYCLES) {
            return fail(LOADER_ERR_NO_HEADER, "no header");
        }
        int byte = get_byte(LOADER_HEADER_TIMEOUT_CYCLES - elapsed);
        if (byte < 0) {
            return fail(LOADER_ERR_NO_HEADER, "no header");
        }
        window = (window >> 8) | ((uint32_t)byte << 24);
    }

    uint32_t address = 0u;
    uint32_t size = 0u;
    uint32_t entry = 0u;
    uint32_t expected_crc = 0u;
    if (!get_word(&address) || !get_word(&size) || !get_word(&entry) || !get_word(&expected_crc)) {
        return fail(LOADER_ERR_TIMEOUT, "timeout");
    }
    const struct loader_region* region = find_region(address, size);
    if (size == 0u || region == 0 || entry - address >= size) {
        return fail(LOADER_ERR_RANGE, "range");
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
        return LOADER_VERDICT_FAIL(LOADER_ERR_CRC);
    }
    put_text("CRC OK\r\n");

    uint32_t probe = 0u;
    uint32_t cause = check_exec(region, address + size, &probe);
    if (cause != 0u) {
        put_text("ERR exec mcause=");
        put_hex(cause);
        put_text(" at ");
        put_hex(probe);
        put_text(" (the CPU does not execute from this memory on this FPGA image)\r\n");
        wait_tx_empty();
        return LOADER_VERDICT_FAIL(LOADER_ERR_EXEC);
    }

    put_text("GO ");
    put_hex(entry);
    put_text("\r\n");
    wait_tx_empty();
    fx1_loader_start_image(entry);
}
