/*
 * FX1 FPGA stage-2 loader (fx1_fpga_loader.c) linker script. Preprocessed
 * with -DFX1_LINKER_SCRIPT -DFX1_PLATFORM_FPGA.
 *
 * The monitor loads the loader like any application at FX1_FPGA_APP_BASE
 * (`load`, `run app`). Its first bytes (.stub, linked there) copy the rest of
 * it into the free ISRAM above the monitor (FX1_FPGA_LOADER_BASE, executable)
 * and jump there, so that an image may then take the whole window. .bss and
 * stack are in the application's DSRAM window: the loader never touches the
 * SYSRAM or DDR4 it loads an image into.
 */
#include "fx1/fx1_memory_map.h"

OUTPUT_ARCH("riscv")
ENTRY(fx1_loader_stub)

MEMORY
{
    LOAD (rwx)  : ORIGIN = FX1_FPGA_APP_BASE, LENGTH = FX1_FPGA_APP_SIZE
    RUN (rwx)   : ORIGIN = FX1_FPGA_LOADER_BASE, LENGTH = FX1_FPGA_LOADER_SIZE
    DSRAM (rw)  : ORIGIN = FX1_FPGA_APP_DATA_BASE, LENGTH = FX1_FPGA_APP_DATA_SIZE
}

SECTIONS
{
    .stub : {
        KEEP(*(.text.stub))
        . = ALIGN(4);
    } > LOAD

    .text : {
        __loader_vma = .;
        KEEP(*(.text.init))
        *(.text .text.*)
    } > RUN AT> LOAD
    __loader_lma = LOADADDR(.text);

    .rodata : ALIGN(4) {
        *(.rodata .rodata.* .srodata .srodata.*)
    } > RUN AT> LOAD

    .data : ALIGN(4) {
        *(.data .data.* .sdata .sdata.*)
        . = ALIGN(4);
        __loader_vma_end = .;
    } > RUN AT> LOAD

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

ASSERT(fx1_loader_stub == FX1_FPGA_APP_BASE, "fx1 fpga loader: the monitor calls the image at FX1_FPGA_APP_BASE")
ASSERT(_start == FX1_FPGA_LOADER_BASE, "fx1 fpga loader: the stub jumps to the loader's first byte")
