OUTPUT_ARCH(riscv)
/* SPDX-License-Identifier: Apache-2.0 */

ENTRY(_start)

/* V2 firmware executes from the first 16 MiB of RAM0. The external test RGB
 * payload and compiler model occupy independent ELF load segments in their
 * fixed runtime regions; firmware does not copy either payload. */
MEMORY
{
    RAM     (rwx) : ORIGIN = 0x80000000, LENGTH = 16M
    RAW_IN0 (rw)  : ORIGIN = 0x81000000, LENGTH = 16M
    BLOB    (r)   : ORIGIN = 0x8C000000, LENGTH = 48M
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

    .runtime_input ORIGIN(RAW_IN0) : {
        KEEP(*(.runtime_input))
    } > RAW_IN0
    ASSERT(SIZEOF(.runtime_input) == 0 || SIZEOF(.runtime_input) == 1228800,
           "runtime RGB888 input must be exactly 640x640x3 bytes")

    .model_blob ORIGIN(BLOB) : ALIGN(16) {
        KEEP(*(.model_blob))
    } > BLOB
    ASSERT(SIZEOF(.model_blob) > 0, "compiler model .nsm is missing from firmware ELF")
    ASSERT(SIZEOF(.model_blob) <= LENGTH(BLOB), "model .nsm exceeds the 48 MiB BLOB region")

    . = ALIGN(16);
    _stack_top = ORIGIN(RAM) + LENGTH(RAM);
}
