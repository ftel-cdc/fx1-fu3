OUTPUT_ARCH(riscv)
ENTRY(_start)
MEMORY
{
    RAM  (rwx) : ORIGIN = 0x80000000, LENGTH = 16M
    IMG  (rw)  : ORIGIN = 0x88000000, LENGTH = 32M   /* the program's DRAM image (DMA addresses point here) */
    GOLD (r)   : ORIGIN = 0x8A000000, LENGTH = 32M   /* golden image for the K checks */
}
SECTIONS
{
    .text : { *(.text.init) *(.text*) } > RAM
    .rodata : { *(.rodata*) *(.srodata*) } > RAM
    .data : { *(.data*) *(.sdata*) } > RAM
    .bss (NOLOAD) : { . = ALIGN(4); __bss_start = .; *(.bss*) *(.sbss*) *(COMMON) . = ALIGN(4); __bss_end = .; } > RAM
    _stack_top = ORIGIN(RAM) + LENGTH(RAM);
    .img : { KEEP(*(.img)) } > IMG
    .gold : { KEEP(*(.gold)) } > GOLD
}
