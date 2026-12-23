/*
 * FX1 FPGA linker script, target FX1_FPGA_CAM_DUAL: the camera image Profile 1 with the dual-core CPU built with
 * PROFILE1_DUAL_CACHE=ddr (fx1_v2_fpga camera_bringup/PROFILE_1_DUAL.md), which caches 0xB0000000..0xBFFFFFFF.
 * Preprocessed with -DFX1_LINKER_SCRIPT -DFX1_PLATFORM_FPGA -DFX1_FPGA_PROFILE_CAMERA -DFX1_FPGA_DDR_CACHED.
 *
 * Code, constants, data, FreeRTOS heap and stacks all lie in the cached DDR4 and are used where the stage-2 loader
 * (or `load ddr`) put them: no copy into the SYSRAM window or the ISRAM (.fast is empty), which this CPU does not
 * cache. The caches are not coherent with any DMA: whatever a device reads or writes stays in the uncached DDR4
 * below 0xB0000000 (.eth_dma, .aes_dma and the ISP / H.264 areas of fx1/fx1_platform_fpga_camera.h).
 */
#include "fx1/fx1_memory_map.h"

OUTPUT_ARCH("riscv")
ENTRY(_start)

MEMORY
{
    DDRX (rwx)  : ORIGIN = FX1_FPGA_DDR_EXEC_BASE, LENGTH = FX1_FPGA_DDR_IMAGE_SIZE
    ETHDMA (rw) : ORIGIN = FX1_FPGA_ETH_DMA_BASE, LENGTH = FX1_FPGA_ETH_DMA_SIZE
    AESDMA (rw) : ORIGIN = FX1_FPGA_AES_DMA_WINDOW_BASE, LENGTH = FX1_FPGA_AES_DMA_WINDOW_SIZE
}

SECTIONS
{
    .text : {
        KEEP(*(.text.init))
        *(.fast .fast.* .text .text.*)
        . = ALIGN(4);
    } > DDRX

    .rodata : ALIGN(16) { *(.rodata .rodata.* .srodata .srodata.*) } > DDRX

    .data : ALIGN(16) {
        *(.data .data.*)
        __global_pointer$ = . + 0x800;
        *(.sdata .sdata.*)
        . = ALIGN(4);
    } > DDRX
    __image_end = .;
    /* Nothing for the start-up code to copy into the ISRAM. */
    __fast_lma = .;
    __fast_start = .;
    __fast_end = .;

    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.sbss .sbss.* .bss .bss.* COMMON)
        *(.workspace .workspace.*)
        . = ALIGN(4);
        __bss_end = .;
    } > DDRX

    /* main() before the scheduler, then the FreeRTOS interrupts. */
    .stack (NOLOAD) : ALIGN(16) {
        __stack_base = .;
        . += 0x10000;
        __stack_end = .;
    } > DDRX
    __freertos_irq_stack_top = __stack_end;

    /* Ethernet descriptor rings and buffers, uncached. Never cleared. */
    .eth_dma (NOLOAD) : ALIGN(4096) {
        __eth_dma_start = .;
        KEEP(*(.eth_dma .eth_dma.*))
        . = ALIGN(4096);
        __eth_dma_end = .;
    } > ETHDMA

    /* Buffers the AES DMA reaches (section(".aes_dma")), uncached. Never cleared. */
    .aes_dma (NOLOAD) : ALIGN(64) {
        __aes_dma_start = .;
        KEEP(*(.aes_dma .aes_dma.*))
        . = ALIGN(64);
        __aes_dma_end = .;
    } > AESDMA

    /DISCARD/ : { *(.note* .comment .riscv.attributes .eh_frame*) }
}

ASSERT(_start == FX1_FPGA_DDR_EXEC_BASE, "fx1 fpga ddr cached: the loader calls the image at its first byte")
ASSERT(__eth_dma_end <= FX1_FPGA_DDR_EXEC_BASE && __aes_dma_end <= FX1_FPGA_DDR_EXEC_BASE,
       "fx1 fpga ddr cached: DMA memory must lie in the uncached DDR4")
