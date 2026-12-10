/* NET_RTP, PLATFORM=cam: UART app for the camera_bringup 200 KiB images
 * (live-xilinx-isp-h264-eth[-190mhz]). The resident firmware loads the image
 * at 0xC000_0000 (XMODEM, <= 200 KiB, the CVA6 execute region) and calls it;
 * data and stack in shared SRAM at 0xC004_0000. Same layout as
 * examples/RTP_RAW_STREAM/boot/app_200k.ld. */
OUTPUT_ARCH(riscv)
ENTRY(_start)

MEMORY {
    APP (rwx) : ORIGIN = 0xC0000000, LENGTH = 200K
    DATA (rw) : ORIGIN = 0xC0040000, LENGTH = 256K
}

SECTIONS {
    .text : { KEEP(*(.text.init)) *(.text .text.*) } > APP
    .rodata : { *(.srodata .srodata.* .rodata .rodata.*) } > APP
    .data : ALIGN(4) {
        __data_start = .;
        *(.sdata .sdata.* .data .data.*)
        . = ALIGN(4);
        __data_end = .;
    } > DATA AT> APP
    __data_load_start = LOADADDR(.data);
    .bss (NOLOAD) : ALIGN(4) {
        __bss_start = .;
        *(.sbss .sbss.* .bss .bss.* COMMON)
        . = ALIGN(4);
        __bss_end = .;
    } > DATA
    __stack_top = ORIGIN(DATA) + LENGTH(DATA);
    __image_end = LOADADDR(.data) + SIZEOF(.data);
    /DISCARD/ : { *(.comment .note* .eh_frame*) }
}

ASSERT(_start == ORIGIN(APP), "UART app entry must equal APP base")
ASSERT(__image_end <= ORIGIN(APP) + LENGTH(APP), "UART app exceeds 200 KiB")
ASSERT(__bss_end <= __stack_top - 4096, "UART app must reserve 4 KiB for its stack")
