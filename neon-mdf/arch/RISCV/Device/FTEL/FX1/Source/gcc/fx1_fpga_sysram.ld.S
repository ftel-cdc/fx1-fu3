/*
 * FX1 FPGA linker script, target FX1_FPGA_SYSRAM: the image runs from the
 * shared SYSRAM. Preprocessed with -DFX1_LINKER_SCRIPT -DFX1_PLATFORM_FPGA
 * -DFX1_FPGA_IMAGE_SYSRAM; the memories come from fx1/fx1_platform_fpga.h.
 *
 * .text, .rodata and .data are linked in place at FX1_FPGA_SYSRAM_IMAGE_BASE
 * (at most FX1_FPGA_SYSRAM_IMAGE_SIZE) and loaded there by the stage-2 loader
 * (Source/fpga/fx1_fpga_loader.c), which calls _start with the monitor's
 * registers. .bss and the Ethernet DMA memory follow in the SYSRAM, the stack
 * is the application's DSRAM window, as for target FX1_FPGA, and the image
 * returns to the monitor the same way. Needs an FPGA image whose CPU executes
 * from the SYSRAM (not PDI eth_0122_0212: the loader reports mcause 1).
 */
#include "fx1/fx1_memory_map.h"

OUTPUT_ARCH("riscv")
ENTRY(_start)

MEMORY
{
    IMAGE (rwx) : ORIGIN = FX1_FPGA_SYSRAM_IMAGE_BASE, LENGTH = FX1_FPGA_SYSRAM_IMAGE_SIZE
    SYSRAM (rw) : ORIGIN = FX1_FPGA_SYSRAM_IMAGE_BASE + FX1_FPGA_SYSRAM_IMAGE_SIZE,
                  LENGTH = FX1_FPGA_SYSRAM_BASE + FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED
                           - (FX1_FPGA_SYSRAM_IMAGE_BASE + FX1_FPGA_SYSRAM_IMAGE_SIZE)
    DSRAM (rw)  : ORIGIN = FX1_FPGA_APP_DATA_BASE, LENGTH = FX1_FPGA_APP_DATA_SIZE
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

ASSERT(_start == FX1_FPGA_SYSRAM_IMAGE_BASE, "fx1 fpga sysram: the loader calls the image at its first byte")
ASSERT(__image_end - FX1_FPGA_SYSRAM_IMAGE_BASE <= FX1_FPGA_SYSRAM_IMAGE_SIZE, "fx1 fpga sysram: the image exceeds FX1_FPGA_SYSRAM_IMAGE_SIZE")
ASSERT(__stack_end - __stack_base >= 8192, "fx1 fpga sysram: less than 8 KiB of stack")
ASSERT(__eth_dma_start >= FX1_FPGA_SYSRAM_BASE &&
       __eth_dma_end <= FX1_FPGA_SYSRAM_BASE + FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED,
       "fx1 fpga sysram: Ethernet DMA memory must lie in the shared SYSRAM")
