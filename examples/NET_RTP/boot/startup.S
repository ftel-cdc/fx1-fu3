// Startup for the H264 UART test app (fw/tests/cpu_h264_uart_app.c).
//
// Same reset entry and trap vector as cva6_h264_encode.S, plus a firmware
// copier at the top of ISRAM (section .copier, 0x0001_ff00, see
// fw/linker/cpu_h264_app.ld). The app's BOOT command jumps here to copy a new
// image from SYSRAM into ISRAM and restart it, so firmware changes do not
// need a new PDI. Every app image links the same copier at the same address
// and a new image never covers it (images are limited to 0xff00 bytes).

    .section .text.init
    .option norvc
    .option norelax
    .globl _start
    .type _start, @function

_start:
    la      sp, __stack_top
    j       main

    .org    0x40
    .globl  _trap_vector
_trap_vector:
    li      t0, 0x0100fff0
    li      t1, 0xdead0601
    sw      t1, 0(t0)
1:  j       1b

    .size _start, . - _start

// void fx1_copier(uint32_t src, uint32_t bytes)   -- does not return
//   a0 = source address (word aligned), a1 = byte count (multiple of 4).
// Copies to the ISRAM base, makes the new code visible to instruction
// fetch and jumps to the reset entry. Uses no stack and no other code.
    .section .copier, "ax"
    .globl  fx1_copier
    .type   fx1_copier, @function
fx1_copier:
    li      t0, 0x00010000
    add     t1, t0, a1
2:  bgeu    t0, t1, 3f
    lw      t2, 0(a0)
    sw      t2, 0(t0)
    addi    a0, a0, 4
    addi    t0, t0, 4
    j       2b
3:  fence   iorw, iorw
    .insn i 0x0f, 1, x0, x0, 0   // fence.i (Zifencei, implemented by CVA6)
    li      t0, 0x00010000
    jr      t0
    .size fx1_copier, . - fx1_copier

    .section .note.GNU-stack,"",@progbits
