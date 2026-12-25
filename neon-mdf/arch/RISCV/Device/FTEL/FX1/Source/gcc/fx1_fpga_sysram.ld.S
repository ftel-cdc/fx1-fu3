/*
 * FX1 FPGA linker script, target FX1_FPGA_SYSRAM: an image larger than the
 * monitor's window. Preprocessed with -DFX1_LINKER_SCRIPT -DFX1_PLATFORM_FPGA
 * -DFX1_FPGA_IMAGE_SYSRAM; the memories come from fx1/fx1_platform_fpga.h.
 *
 * Only .text needs the executable window (FX1_FPGA_EXEC_BASE, 200 KiB);
 * .rodata and .data follow in the data-only SYSRAM above it, the whole image
 * at most FX1_FPGA_SYSRAM_IMAGE_SIZE. The stage-2 loader
 * (Source/fpga/fx1_fpga_loader.c) receives it and calls _start with the
 * monitor's registers. .bss and the Ethernet DMA memory follow in the SYSRAM,
 * the stack is the application's DSRAM window, as for target FX1_FPGA, and the
 * image returns to the monitor the same way.
 *
 * Camera image (target FX1_FPGA_CAM_SYSRAM, FX1_FPGA_PROFILE_CAMERA): the MAC DMA
 * reaches only the DDR4, so .eth_dma goes to FX1_FPGA_ETH_DMA_BASE, as in
 * fx1_fpga.ld.S.
 */
#include "fx1/fx1_memory_map.h"
#include "fx1_fpga_fast.ld.inc"

OUTPUT_ARCH("riscv")
ENTRY(_start)

MEMORY
{
    EXEC (rwx)  : ORIGIN = FX1_FPGA_EXEC_BASE, LENGTH = FX1_FPGA_EXEC_SIZE
    IMAGE (rw)  : ORIGIN = FX1_FPGA_EXEC_BASE + FX1_FPGA_EXEC_SIZE,
                  LENGTH = FX1_FPGA_SYSRAM_IMAGE_SIZE - FX1_FPGA_EXEC_SIZE
    SYSRAM (rw) : ORIGIN = FX1_FPGA_SYSRAM_IMAGE_BASE + FX1_FPGA_SYSRAM_IMAGE_SIZE,
                  LENGTH = FX1_FPGA_SYSRAM_BASE + FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED
                           - (FX1_FPGA_SYSRAM_IMAGE_BASE + FX1_FPGA_SYSRAM_IMAGE_SIZE)
    DSRAM (rw)  : ORIGIN = FX1_FPGA_APP_DATA_BASE, LENGTH = FX1_FPGA_APP_DATA_SIZE
    FAST (rwx)  : ORIGIN = FX1_FPGA_FAST_BASE, LENGTH = FX1_FPGA_FAST_SIZE
#if defined(FX1_FPGA_ETH_DMA_BASE)
    ETHDMA (rw) : ORIGIN = FX1_FPGA_ETH_DMA_BASE, LENGTH = FX1_FPGA_ETH_DMA_SIZE
#endif
#if defined(FX1_FPGA_AES_DMA_WINDOW_BASE)
    AESDMA (rw) : ORIGIN = FX1_FPGA_AES_DMA_WINDOW_BASE, LENGTH = FX1_FPGA_AES_DMA_WINDOW_SIZE
#endif
}

SECTIONS
{
    .text : {
        KEEP(*(.text.init))
        EXCLUDE_FILE(FX1_FPGA_FAST_FILES) *(.text .text.*)
        *(.window) /* tagged code of files that are otherwise in the ISRAM */
        __text_end = .;
    } > EXEC

    .rodata : ALIGN(4) {
        *(.rodata .rodata.* .srodata .srodata.*)
    } > IMAGE

    .data : ALIGN(4) {
        *(.data .data.*)
        __global_pointer$ = . + 0x800;
        *(.sdata .sdata.*)
        . = ALIGN(4);
    } > IMAGE

    /* Hot code in the ISRAM (fx1_fpga_fast.ld.inc), carried after .data. */
    FX1_FPGA_FAST_SECTION(IMAGE)
    __image_end = __fast_lma + SIZEOF(.fast);

    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.sbss .sbss.* .bss .bss.* COMMON)
        /* Large zero-initialised application state tagged section(".workspace") (camera ISP/3A owner of
         * examples/FX1_ISP_FPGA_UART, reused by NET_CAM_STREAM): cleared with .bss. */
        *(.workspace .workspace.*)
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
#if defined(FX1_FPGA_ETH_DMA_BASE)
    } > ETHDMA
#else
    } > SYSRAM
#endif

#if defined(FX1_FPGA_AES_DMA_WINDOW_BASE)
    /* Buffers the AES DMA reaches (camera Profile 1, fx1_platform_fpga_camera.h): tagged
     * section(".aes_dma"), NOLOAD, never cleared. */
    .aes_dma (NOLOAD) : ALIGN(64) {
        __aes_dma_start = .;
        KEEP(*(.aes_dma .aes_dma.*))
        . = ALIGN(64);
        __aes_dma_end = .;
    } > AESDMA
#endif

    /* The whole application DSRAM window is stack (sole section there). */
    .stack (NOLOAD) : ALIGN(16) {
        __stack_base = .;
        . += FX1_FPGA_APP_DATA_SIZE;
        __stack_end = .;
    } > DSRAM
    /* FreeRTOS (no configISR_STACK_SIZE_WORDS): interrupts run on the main
     * stack, idle once the scheduler started. */
    __freertos_irq_stack_top = __stack_end;

    /DISCARD/ : { *(.note* .comment .riscv.attributes .eh_frame*) }
}

ASSERT(_start == FX1_FPGA_EXEC_BASE, "fx1 fpga sysram: the loader calls the image at its first byte")
ASSERT(__text_end <= FX1_FPGA_EXEC_BASE + FX1_FPGA_EXEC_SIZE, "fx1 fpga sysram: .text exceeds the executable window")
ASSERT(__image_end - FX1_FPGA_SYSRAM_IMAGE_BASE <= FX1_FPGA_SYSRAM_IMAGE_SIZE,
       "fx1 fpga sysram: the image exceeds FX1_FPGA_SYSRAM_IMAGE_SIZE")
ASSERT(__stack_end - __stack_base >= 8192, "fx1 fpga sysram: less than 8 KiB of stack")
#if defined(FX1_FPGA_ETH_DMA_BASE)
ASSERT(__eth_dma_start >= FX1_FPGA_ETH_DMA_BASE &&
       __eth_dma_end <= FX1_FPGA_ETH_DMA_BASE + FX1_FPGA_ETH_DMA_SIZE,
       "fx1 fpga sysram: Ethernet DMA memory must lie in the DDR4 area the MAC reaches")
#else
ASSERT(__eth_dma_start >= FX1_FPGA_SYSRAM_BASE &&
       __eth_dma_end <= FX1_FPGA_SYSRAM_BASE + FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED,
       "fx1 fpga sysram: Ethernet DMA memory must lie in the shared SYSRAM")
#endif
