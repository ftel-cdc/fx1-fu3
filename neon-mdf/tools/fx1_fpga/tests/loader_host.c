/* Host build of the stage-2 loader's protocol (Source/fpga/fx1_fpga_loader.c, compiled unchanged through run_test.sh's
 * copy with the register, cycle and fence primitives replaced): UART on a pseudo terminal, DDR4 as mapped memory at the
 * board's addresses. Usage: loader_host <pty path file> <damaged byte or 0> <the monitor's UART divisor>. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "loader_copy.h"

static int pty;
static unsigned bytes_in, damage_at;
static uint32_t lcr, divisor;

uint32_t host_cycles(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 100000000u + (uint64_t)now.tv_nsec / 10u);
}

uint32_t host_reg_read(uint32_t address) {
    if (address == FX1_UART_BASE + FX1_UART_16550_LSR_OFF) {
        struct pollfd wait = {pty, POLLIN, 0};
        uint32_t lsr = FX1_UART_16550_LSR_THRE | FX1_UART_16550_LSR_TEMT;
        if (poll(&wait, 1, 0) > 0 && (wait.revents & POLLIN) != 0) {
            lsr |= FX1_UART_16550_LSR_DR;
        }
        return lsr;
    }
    if ((lcr & FX1_UART_16550_LCR_DLAB) != 0u) {
        return address == FX1_UART_BASE + FX1_UART_16550_DLM_OFF ? divisor >> 8 : divisor & 0xFFu;
    }
    unsigned char byte = 0;
    if (read(pty, &byte, 1) != 1) {
        exit(3);
    }
    /* One damaged byte per run: the block must be asked for again. */
    if (++bytes_in == damage_at) {
        byte ^= 0x40u;
    }
    return byte;
}

void host_reg_write(uint32_t address, uint32_t value) {
    if (address == FX1_UART_BASE + FX1_UART_16550_LCR_OFF) {
        lcr = value;
    } else if ((lcr & FX1_UART_16550_LCR_DLAB) == 0u && address == FX1_UART_BASE + FX1_UART_16550_THR_OFF) {
        unsigned char byte = (unsigned char)value;
        if (write(pty, &byte, 1) != 1) {
            exit(3);
        }
    } else if (address == FX1_UART_BASE + FX1_UART_16550_THR_OFF) {
        divisor = value;
        fprintf(stderr, "divisor %u\n", value);
    }
}

volatile uint32_t fx1_loader_trap_cause;
uint32_t fx1_loader_try_call(uint32_t address) {
    (void)address;
    return 42u;
}
void fx1_loader_start_image(uint32_t entry) {
    fprintf(stderr, "start %08x\n", entry);
    usleep(300000);
    exit(0);
}

int main(int argc, char **argv) {
    if (argc != 4 || mmap((void *)0xA0000000ul, 0x20000000u, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED) {
        return 2;
    }
    damage_at = (unsigned)atoi(argv[2]);
    divisor = (uint32_t)atoi(argv[3]);
    pty = posix_openpt(O_RDWR | O_NOCTTY);
    grantpt(pty);
    unlockpt(pty);
    struct termios raw;
    const int slave = open(ptsname(pty), O_RDWR | O_NOCTTY); /* stays open: no hang-up between two clients */
    tcgetattr(slave, &raw);
    cfmakeraw(&raw);
    tcsetattr(slave, TCSANOW, &raw);
    FILE *name = fopen(argv[1], "w");
    fputs(ptsname(pty), name);
    fclose(name);
    if (fork() != 0) { /* the test goes on once the terminal exists */
        return 0;
    }
    usleep(700000); /* pyserial discards what arrived before it opened the port */
    const uint32_t verdict = fx1_loader_main();
    fprintf(stderr, "verdict %08x\n", verdict);
    usleep(1000000); /* the tool still has the terminal open */
    return 1;
}
