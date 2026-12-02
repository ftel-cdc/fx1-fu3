/*
 * FX1 FPGA stage-2 loader (fx1_fpga_loader.c) linker script. Preprocessed
 * with -DFX1_LINKER_SCRIPT -DFX1_PLATFORM_FPGA.
 *
 * Code and data in the monitor's ISRAM window (loaded by `load`, run by
 * `run app`, at most FX1_FPGA_LOADER_SIZE: the rest of the window takes
 * images), .bss and stack in the application's DSRAM window: the loader
 * never touches the SYSRAM or DDR4 it loads an image into.
 */
#include "fx1/fx1_memory_map.h"

OUTPUT_ARCH("riscv")
ENTRY(_start)

MEMORY
{
    IMAGE (rwx) : ORIGIN = FX1_FPGA_APP_BASE, LENGTH = FX1_FPGA_LOADER_SIZE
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
        *(.data .data.* .sdata .sdata.*)
        . = ALIGN(4);
    } > IMAGE

    .bss (NOLOAD) : ALIGN(4) {
        __bss_start = .;
        *(.sbss .sbss.* .bss .bss.* COMMON)
        . = ALIGN(4);
        __bss_end = .;
    } > DSRAM

    .stack (NOLOAD) : ALIGN(16) {
        . += 4096;
        __stack_end = .;
    } > DSRAM

    /DISCARD/ : { *(.note* .comment .riscv.attributes .eh_frame*) }
}

ASSERT(_start == FX1_FPGA_APP_BASE, "fx1 fpga loader: the monitor calls the image at FX1_FPGA_APP_BASE")
