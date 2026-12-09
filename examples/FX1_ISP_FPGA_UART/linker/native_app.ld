/* xilinx-isp-200k-crop shared SRAM layout; see supplied ISP_BRINGUP.md. */
OUTPUT_ARCH(riscv)
ENTRY(_start)
MEMORY {
 APP (rx) : ORIGIN = 0xC0000000, LENGTH = 200K
 DATA (rw) : ORIGIN = 0xC0040000, LENGTH = 256K
 WORK (rw) : ORIGIN = 0xD1000000, LENGTH = 1M
}
SECTIONS {
 .text : { KEEP(*(.text.init)) *(.text .text.*) } > APP
 .rodata : { *(.rodata .rodata.* .srodata .srodata.*) } > APP
 .data : ALIGN(4) {
  __data_start = .; *(.data .data.* .sdata .sdata.*) . = ALIGN(4); __data_end = .;
 } > DATA AT> APP
 __data_load_start = LOADADDR(.data);
 .bss (NOLOAD) : ALIGN(4) {
  __bss_start = .; *(.bss .bss.* .sbss .sbss.* COMMON) . = ALIGN(4); __bss_end = .;
 } > DATA
 .workspace (NOLOAD) : ALIGN(16) {
  __work_start = .; *(.workspace) . = ALIGN(16); __work_end = .;
 } > WORK
 __stack_top = ORIGIN(DATA) + LENGTH(DATA);
 /DISCARD/ : { *(.comment .note* .eh_frame*) }
}
ASSERT(_start == ORIGIN(APP), "App entry differs from loader")
ASSERT(__bss_end <= __stack_top - 8192, "Reserve 8 KiB app stack")
