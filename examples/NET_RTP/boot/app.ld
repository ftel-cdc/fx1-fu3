/* Linker script for the H264 UART test app (cpu_h264_uart_app.c).
 * Same as cpu_bus_smoke.ld, except the top 256 bytes of ISRAM hold the
 * firmware copier (fw/startup/cva6_h264_app.S) used by the BOOT command.
 * The application image must end below 0x0001_ff00. */
OUTPUT_ARCH(riscv)
ENTRY(_start)

MEMORY
{
    ISRAM  (rwx) : ORIGIN = 0x00010000, LENGTH = 0xff00
    COPIER (rx)  : ORIGIN = 0x0001ff00, LENGTH = 0x100
    DSRAM  (rw)  : ORIGIN = 0x01000000, LENGTH = 64K
}

SECTIONS
{
    .text : ALIGN(4)
    {
        KEEP(*(.text.init))
        *(.text .text.*)
    } > ISRAM

    .rodata : ALIGN(4)
    {
        *(.srodata .srodata.*)
        *(.rodata .rodata.*)
    } > ISRAM

    /* The startup code does not copy .data; the app keeps all state in
     * .bss and initializes it in main(). */
    .data : ALIGN(4)
    {
        *(.sdata .sdata.*)
        *(.data .data.*)
    } > DSRAM AT> ISRAM
    ASSERT(SIZEOF(.data) == 0, "cpu_h264_app: .data is not copied at boot; use .bss")

    .bss (NOLOAD) : ALIGN(4)
    {
        __bss_start = .;
        *(.sbss .sbss.*)
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(4);
        __bss_end = .;
    } > DSRAM

    .copier : ALIGN(4)
    {
        KEEP(*(.copier))
    } > COPIER

    __stack_top = ORIGIN(DSRAM) + LENGTH(DSRAM) - 0x1000;
    __isram_image_end = LOADADDR(.data) + SIZEOF(.data);

    /DISCARD/ :
    {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
    }
}

ASSERT(__isram_image_end <= 0x0001ff00, "cpu_h264_app image overlaps the copier")
ASSERT(__bss_end < __stack_top, "cpu_h264_app data overlaps the stack")
ASSERT(_start == 0x00010000, "CVA6 reset entry is not at the ISRAM base")
ASSERT(_trap_vector == 0x00010040, "CVA6 trap vector is not at boot address + 0x40")
ASSERT(fx1_copier == 0x0001ff00, "firmware copier is not at 0x0001_ff00")
