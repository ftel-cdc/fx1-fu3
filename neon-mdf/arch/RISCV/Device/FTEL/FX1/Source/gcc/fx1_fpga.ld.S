/*
 * FX1 FPGA (fx1_v2_fpga ETH bring-up image) linker script, target FX1_FPGA.
 * Preprocessed with -DFX1_LINKER_SCRIPT -DFX1_PLATFORM_FPGA; the memories come
 * from fx1/fx1_platform_fpga.h.
 *
 * The UART monitor loads one flat binary (objcopy -O binary, or the ELF's
 * PT_LOAD contents) at FX1_FPGA_APP_BASE, at most FX1_FPGA_APP_SIZE, and calls
 * its first byte. That window is the part of the SYSRAM the CVA6 executes, so
 * everything the binary carries (.text, .rodata, .data) is linked in place
 * there. .bss, the Ethernet DMA memory and the FreeRTOS heap (in .bss) follow
 * in the rest of the SYSRAM, the stack is the application's DSRAM window. The
 * monitor's own ISRAM/DSRAM areas are never touched, so the application can
 * return to its prompt.
 *
 * Camera image (FX1_FPGA_PROFILE_CAMERA): its MAC DMA reaches only the DDR4,
 * so .eth_dma goes to the DDR4 area FX1_FPGA_ETH_DMA_BASE instead.
 */
#include "fx1/fx1_memory_map.h"
#include "fx1_fpga_fast.ld.inc"

OUTPUT_ARCH("riscv")
ENTRY(_start)

MEMORY
{
    IMAGE (rwx) : ORIGIN = FX1_FPGA_APP_BASE, LENGTH = FX1_FPGA_APP_SIZE
    DSRAM (rw)  : ORIGIN = FX1_FPGA_APP_DATA_BASE, LENGTH = FX1_FPGA_APP_DATA_SIZE
    FAST (rwx)  : ORIGIN = FX1_FPGA_FAST_BASE, LENGTH = FX1_FPGA_FAST_SIZE
    SYSRAM (rw) : ORIGIN = FX1_FPGA_APP_BASE + FX1_FPGA_APP_SIZE,
                  LENGTH = FX1_FPGA_SYSRAM_BASE + FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED
                           - (FX1_FPGA_APP_BASE + FX1_FPGA_APP_SIZE)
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
    } > IMAGE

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

    /* The whole application DSRAM window is stack (sole section there): main,
     * then the FreeRTOS interrupt stack (configISR_STACK_SIZE_WORDS in .bss
     * otherwise). */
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

ASSERT(_start == FX1_FPGA_APP_BASE, "fx1 fpga: the monitor calls the image at FX1_FPGA_APP_BASE")
ASSERT(__image_end - FX1_FPGA_APP_BASE <= FX1_FPGA_APP_SIZE,
       "fx1 fpga: the image exceeds the monitor's 200 KiB executable window (target FX1_FPGA_SYSRAM)")
ASSERT(__stack_end - __stack_base >= 8192, "fx1 fpga: less than 8 KiB of stack")
#if defined(FX1_FPGA_ETH_DMA_BASE)
ASSERT(__eth_dma_start >= FX1_FPGA_ETH_DMA_BASE &&
       __eth_dma_end <= FX1_FPGA_ETH_DMA_BASE + FX1_FPGA_ETH_DMA_SIZE,
       "fx1 fpga: Ethernet DMA memory must lie in the DDR4 area the MAC reaches")
#else
ASSERT(__eth_dma_start >= FX1_FPGA_SYSRAM_BASE &&
       __eth_dma_end <= FX1_FPGA_SYSRAM_BASE + FX1_FPGA_SYSRAM_SIZE - FX1_FPGA_SYSRAM_RESERVED,
       "fx1 fpga: Ethernet DMA memory must lie in the shared SYSRAM")
#endif
