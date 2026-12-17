/*
 * FX1 FPGA linker script, target FX1_FPGA_CAM_DDR: the camera image Profile 1 from PDI profile1_crypto_1712 on,
 * whose CVA6 also executes from the DDR4 (FX1_FPGA_DDR_EXEC_BASE, fx1_v2_fpga e697a3e). Preprocessed with
 * -DFX1_LINKER_SCRIPT -DFX1_PLATFORM_FPGA -DFX1_FPGA_PROFILE_CAMERA -DFX1_FPGA_IMAGE_DDR.
 *
 * Instruction fetch is uncached everywhere; measured with tools/fx1_fpga/probe on profile1_crypto_1712
 * (2026-12-17): 3.2 cycles per instruction from the ISRAM, 8.0 from the SYSRAM window, 18.9 from the DDR4. So the
 * DDR4 is for code that runs rarely, and the image is built in three tiers:
 *   .fast      ISRAM (48 KiB above the monitor): the hot paths of fx1_fpga_fast.ld.inc, copied at start-up;
 *   .text      SYSRAM window (200 KiB): every other code ("warm"), copied at start-up;
 *   .text.ddr  DDR4, executes in place: the image entry and the cold code of FX1_FPGA_DDR_COLD_FILES
 *              (fx1_fpga_fast.ld.inc: TLS/DTLS handshake, X.509, TCP, ICE/SDP/HTTP signaling), plus functions
 *              in .text.cold* / .text.unlikely* / .text.startup* (main(), __attribute__((cold))).
 * .rodata and .data are copied into the SYSRAM after the window (a DDR4 load costs about 40 % more), .bss and the
 * FreeRTOS heap follow there; the stack is the application's DSRAM window as for the other FPGA targets.
 *
 * The whole image is one block at FX1_FPGA_DDR_EXEC_BASE (load addresses), at most FX1_FPGA_DDR_IMAGE_SIZE:
 * the stage-2 loader (tools/fx1_fpga/fx1_fpga_uart.py run <elf> --loader fx1_fpga_loader.elf) or the resident
 * firmware's `load ddr` / `run ddr` receive it and call its first byte; the image returns to the monitor as the
 * other FPGA targets do.
 */
#include "fx1/fx1_memory_map.h"
#include "fx1_fpga_fast.ld.inc"

OUTPUT_ARCH("riscv")
ENTRY(_start)

MEMORY
{
    DDRX (rwx)   : ORIGIN = FX1_FPGA_DDR_EXEC_BASE, LENGTH = FX1_FPGA_DDR_IMAGE_SIZE
    WINDOW (rwx) : ORIGIN = FX1_FPGA_EXEC_BASE, LENGTH = FX1_FPGA_EXEC_SIZE
    SYSRAM (rw)  : ORIGIN = FX1_FPGA_EXEC_BASE + FX1_FPGA_EXEC_SIZE,
                   LENGTH = FX1_FPGA_SYSRAM_BASE + FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED
                            - (FX1_FPGA_EXEC_BASE + FX1_FPGA_EXEC_SIZE)
    DSRAM (rw)   : ORIGIN = FX1_FPGA_APP_DATA_BASE, LENGTH = FX1_FPGA_APP_DATA_SIZE
    FAST (rwx)   : ORIGIN = FX1_FPGA_FAST_BASE, LENGTH = FX1_FPGA_FAST_SIZE
    ETHDMA (rw)  : ORIGIN = FX1_FPGA_ETH_DMA_BASE, LENGTH = FX1_FPGA_ETH_DMA_SIZE
    AESDMA (rw)  : ORIGIN = FX1_FPGA_AES_DMA_WINDOW_BASE, LENGTH = FX1_FPGA_AES_DMA_WINDOW_SIZE
}

SECTIONS
{
    /* Entry and cold code: executes in place from the DDR4 (first match wins, so these come first). */
    .text.ddr : {
        KEEP(*(.text.init))
        FX1_FPGA_DDR_COLD_TEXT
        *(.text.cold .text.cold.* .text.unlikely .text.unlikely.* .text.startup .text.startup.*)
        . = ALIGN(4);
        __ddr_text_end = .;
    } > DDRX

    /* Warm code in the SYSRAM window, copied by the start-up code (startup_FX1.S). */
    .text : ALIGN(4) {
        __warm_start = .;
        EXCLUDE_FILE(FX1_FPGA_FAST_FILES FX1_FPGA_DDR_COLD_FILES) *(.text .text.*)
        . = ALIGN(4);
        __warm_end = .;
    } > WINDOW AT> DDRX
    __warm_lma = LOADADDR(.text);

    /* Constants and initialized data in the SYSRAM, one block copied by the start-up code. */
    .data : ALIGN(4) {
        __sysdata_start = .;
        *(.rodata .rodata.* .srodata .srodata.*)
        . = ALIGN(4);
        *(.data .data.*)
        __global_pointer$ = . + 0x800;
        *(.sdata .sdata.*)
        . = ALIGN(4);
        __sysdata_end = .;
    } > SYSRAM AT> DDRX
    __sysdata_lma = LOADADDR(.data);

    /* Hot code in the ISRAM (fx1_fpga_fast.ld.inc), carried after .data. */
    FX1_FPGA_FAST_SECTION(DDRX)
    __image_end = __fast_lma + SIZEOF(.fast);

    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.sbss .sbss.* .bss .bss.* COMMON)
        *(.workspace .workspace.*)
        . = ALIGN(4);
        __bss_end = .;
    } > SYSRAM

    /* Ethernet descriptor rings and buffers: the MAC DMA reaches only the DDR4. Never cleared. */
    .eth_dma (NOLOAD) : ALIGN(4096) {
        __eth_dma_start = .;
        KEEP(*(.eth_dma .eth_dma.*))
        . = ALIGN(4096);
        __eth_dma_end = .;
    } > ETHDMA

    /* Buffers the AES DMA reaches (section(".aes_dma")): NOLOAD, never cleared. */
    .aes_dma (NOLOAD) : ALIGN(64) {
        __aes_dma_start = .;
        KEEP(*(.aes_dma .aes_dma.*))
        . = ALIGN(64);
        __aes_dma_end = .;
    } > AESDMA

    /* The whole application DSRAM window is stack; FreeRTOS interrupts run on it. */
    .stack (NOLOAD) : ALIGN(16) {
        __stack_base = .;
        . += FX1_FPGA_APP_DATA_SIZE;
        __stack_end = .;
    } > DSRAM
    __freertos_irq_stack_top = __stack_end;

    /DISCARD/ : { *(.note* .comment .riscv.attributes .eh_frame*) }
}

ASSERT(_start == FX1_FPGA_DDR_EXEC_BASE, "fx1 fpga ddr: the loader calls the image at its first byte")
ASSERT(__image_end - FX1_FPGA_DDR_EXEC_BASE <= FX1_FPGA_DDR_IMAGE_SIZE, "fx1 fpga ddr: the image is too large")
ASSERT(__stack_end - __stack_base >= 8192, "fx1 fpga ddr: less than 8 KiB of stack")
ASSERT(__eth_dma_start >= FX1_FPGA_ETH_DMA_BASE && __eth_dma_end <= FX1_FPGA_ETH_DMA_BASE + FX1_FPGA_ETH_DMA_SIZE,
       "fx1 fpga ddr: Ethernet DMA memory must lie in the DDR4 area the MAC reaches")
