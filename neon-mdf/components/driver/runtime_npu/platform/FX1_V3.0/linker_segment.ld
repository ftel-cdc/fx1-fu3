OUTPUT_ARCH(riscv)
/* SPDX-License-Identifier: Apache-2.0 */

ENTRY(_start)

/* Local large-model variant of the VP SDK linker script (MODEL_IN_BLOB=1). The SDK copy under
 * third_party/ is left untouched; this file only ADDS a BLOB region (model + test vectors) and an ARENA region (graph tensors), which is far too large (25 MiB of NSM) for the 16 MiB
 * firmware window. The VP maps RAM 0x80000000..0x90000000 (default.yaml:7) and
 * its ELF loader backdoor-writes every PT_LOAD at its p_paddr
 * (cdc/cpu/elf_loader.h:100-125), so a section at 0x8C000000 loads directly. */
MEMORY
{
    RAM  (rwx) : ORIGIN = 0x80000000, LENGTH = 16M
    /* 0x8C000000-0x90000000 is the ONLY span in RAM not already claimed by a
     * named SoC buffer region -- see soc_memory_map.h: CDC_FW (16M) + RAW_IN0
     * (16M) + ISP_OUT0 (32M) + VPU_OUT0 (32M) + NPU_WGT0 (32M) + NPU_WORK0
     * (64M) = 192M, covering 0x80000000-0x8C000000 entirely. NPU_WORK0 in
     * particular is where RichGemmEmitter.cpp bakes ABSOLUTE (in_addr_space=1)
     * im2col staging addresses for GEMM_FUSED (measured: 117/205 fragments'
     * instructions land at 0x8a000000, squarely inside NPU_WORK0) -- placing
     * the blob/arena there silently corrupted whichever data overlapped that
     * staging traffic. 48 MiB holds the yolov8m graph (≈38–40 MB) plus its test vectors (5.2 MB).
     */
    BLOB (rw)  : ORIGIN = 0x8C000000, LENGTH = 48M    /* model + test vectors; yolov8m ≈ 44 MB */
    /* Graph tensor arena (runtime/graph/ArenaPlanner): the last 16 MiB of RAM. It lies inside
     * the span the old segment packer used for its arena (ARENA_BASE 0x8E800000), validated on
     * the VP. yolov8m needs 13,516,800 B (12.89 MiB). */
    ARENA (rw) : ORIGIN = 0x8F000000, LENGTH = 16M
}

SECTIONS
{
    . = ORIGIN(RAM);

    .text : {
        *(.text.init)
        *(.text*)
    } > RAM

    .rodata : { *(.rodata*) *(.srodata*) } > RAM
    .data   : { *(.data*) *(.sdata*) } > RAM

    .bss (NOLOAD) : {
        . = ALIGN(4);
        __bss_start = .;
        *(.bss*)
        *(.sbss*)
        *(COMMON)
        . = ALIGN(4);
        __bss_end = .;
    } > RAM

    /* Model + test vectors (MODEL_IN_BLOB=1), outside the 16 MiB firmware window. */
    .segment_blob : ALIGN(16) {
        __segment_blob_start = .;
        KEEP(*(.segment_blob))
        __segment_blob_end = .;
    } > BLOB

    /* NOLOAD: the ELF loader must not write 16 MiB of zeros. */
    .tensor_arena (NOLOAD) : ALIGN(64) {
        __tensor_arena_start = .;
        . = ORIGIN(ARENA) + LENGTH(ARENA);
        __tensor_arena_end = .;
    } > ARENA

    /* Boot stack for _start/main before the scheduler runs. */
    . = ALIGN(16);
    _stack_top = ORIGIN(RAM) + LENGTH(RAM);
}
