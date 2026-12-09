/* FX1 FPGA probe: one flat image at the monitor's application window. */
OUTPUT_ARCH("riscv")
ENTRY(_start)
MEMORY { IMAGE (rwx) : ORIGIN = 0xC0000000, LENGTH = 200K }
SECTIONS
{
    .text : { KEEP(*(.text.init)) *(.text .text.*) } > IMAGE
    .rodata : ALIGN(4) { *(.rodata .rodata.* .srodata .srodata.*) } > IMAGE
    .data : ALIGN(4) { *(.data .data.* .sdata .sdata.*) } > IMAGE
    .bss : ALIGN(4) { *(.sbss .sbss.* .bss .bss.* COMMON) . = ALIGN(4); } > IMAGE
    ASSERT(SIZEOF(.bss) == 0, "build with -fno-zero-initialized-in-bss: the monitor loads no .bss")
    /DISCARD/ : { *(.note* .comment .riscv.attributes .eh_frame*) }
}
ASSERT(_start == 0xC0000000, "the monitor calls the image at its first byte")
