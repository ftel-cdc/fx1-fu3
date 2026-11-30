/*
 * FX1 FPGA (fx1_v2_fpga ETH bring-up image) linker script, target FX1_FPGA.
 * Preprocessed with -DFX1_LINKER_SCRIPT -DFX1_PLATFORM_FPGA; the memories come
 * from fx1/fx1_platform_fpga.h.
 *
 * The UART monitor loads one flat binary (objcopy -O binary) at
 * FX1_FPGA_APP_BASE, 48 KiB at most, and calls it. Only the ISRAM executes, so
 * everything the binary carries (.text, .rodata, .data) is linked in place in
 * that window. .bss, the Ethernet DMA memory (the MAC reaches only the shared
 * SYSRAM) and the stack are NOLOAD: .bss and DMA in SYSRAM, the stack in the
 * application's DSRAM window. The monitor's own ISRAM/DSRAM areas are never
 * touched, so the application can return to its prompt.
 */
#include "fx1/fx1_memory_map.h"

OUTPUT_ARCH("riscv")
ENTRY(_start)

MEMORY
{
    IMAGE (rwx) : ORIGIN = FX1_FPGA_APP_BASE, LENGTH = FX1_FPGA_APP_SIZE
    DSRAM (rw)  : ORIGIN = FX1_FPGA_APP_DATA_BASE, LENGTH = FX1_FPGA_APP_DATA_SIZE
    SYSRAM (rw) : ORIGIN = FX1_FPGA_SYSRAM_BASE, LENGTH = FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED
}

SECTIONS
{
    .text : {
        KEEP(*(.text.init))
        *(.text .text.*)
    } > IMAGE

    .rodata : ALIGN(4) {
        *(.rodata .rodata.* .srodata .srodata.*)
    } > IMAGE

    .data : ALIGN(4) {
        *(.data .data.*)
        __global_pointer$ = . + 0x800;
        *(.sdata .sdata.*)
        . = ALIGN(4);
        __image_end = .;
    } > IMAGE

    .bss (NOLOAD) : ALIGN(8) {
        __bss_start = .;
        *(.sbss .sbss.* .bss .bss.* COMMON)
        . = ALIGN(4);
        __bss_end = .;
    } > SYSRAM

    /* Ethernet descriptor rings and buffers (fx1_eth.h), 4 KiB aligned at both
     * ends, never cleared by the start-up code. */
    .eth_dma (NOLOAD) : ALIGN(4096) {
        __eth_dma_start = .;
        KEEP(*(.eth_dma .eth_dma.*))
        . = ALIGN(4096);
        __eth_dma_end = .;
    } > SYSRAM

    /* The whole application DSRAM window is stack (sole section there). */
    .stack (NOLOAD) : {
        __stack_base = .;
        . += FX1_FPGA_APP_DATA_SIZE;
        __stack_end = .;
    } > DSRAM

    /DISCARD/ : { *(.note* .comment .riscv.attributes .eh_frame*) }
}

ASSERT(_start == FX1_FPGA_APP_BASE, "fx1 fpga: the monitor calls the image at FX1_FPGA_APP_BASE")
ASSERT(__image_end - FX1_FPGA_APP_BASE <= FX1_FPGA_APP_SIZE, "fx1 fpga: the image exceeds the monitor's 48 KiB window")
ASSERT(__stack_end - __stack_base >= 8192, "fx1 fpga: less than 8 KiB of stack")
ASSERT(__eth_dma_start >= FX1_FPGA_SYSRAM_BASE &&
       __eth_dma_end <= FX1_FPGA_SYSRAM_BASE + FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED,
       "fx1 fpga: Ethernet DMA memory must lie in the shared SYSRAM")
