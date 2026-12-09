/*
 * uint32_t fx1_smoke_int_probe(uint32_t pattern, volatile uint32_t *ticks,
 *                              uint32_t wait_ticks)
 *
 * FPGA smoke (RV32IMC, no FPU): loads pattern + k into 21 integer registers
 * (s0..s11, a3..a7, t3..t6; k = 1..21), spins without any OS call until
 * *ticks has advanced by wait_ticks (the task must be preempted by the tick
 * meanwhile), then checks them. Returns 0, or k of the first register that
 * changed.
 */
    .text
    .globl  fx1_smoke_int_probe
    .type   fx1_smoke_int_probe, @function
fx1_smoke_int_probe:
    addi    sp, sp, -64
    sw      s0,  0(sp)
    sw      s1,  4(sp)
    sw      s2,  8(sp)
    sw      s3, 12(sp)
    sw      s4, 16(sp)
    sw      s5, 20(sp)
    sw      s6, 24(sp)
    sw      s7, 28(sp)
    sw      s8, 32(sp)
    sw      s9, 36(sp)
    sw      s10, 40(sp)
    sw      s11, 44(sp)
    sw      ra, 48(sp)
    addi    s0,  a0, 1
    addi    s1,  a0, 2
    addi    s2,  a0, 3
    addi    s3,  a0, 4
    addi    s4,  a0, 5
    addi    s5,  a0, 6
    addi    s6,  a0, 7
    addi    s7,  a0, 8
    addi    s8,  a0, 9
    addi    s9,  a0, 10
    addi    s10, a0, 11
    addi    s11, a0, 12
    addi    a3,  a0, 13
    addi    a4,  a0, 14
    addi    a5,  a0, 15
    addi    a6,  a0, 16
    addi    a7,  a0, 17
    addi    t3,  a0, 18
    addi    t4,  a0, 19
    addi    t5,  a0, 20
    addi    t6,  a0, 21
    lw      t0, 0(a1)
1:  lw      t1, 0(a1)
    sub     t1, t1, t0
    bltu    t1, a2, 1b

    .macro  CHECK reg, k
    addi    t1, a0, \k
    li      t2, \k
    bne     \reg, t1, 9f
    .endm
    CHECK   s0, 1
    CHECK   s1, 2
    CHECK   s2, 3
    CHECK   s3, 4
    CHECK   s4, 5
    CHECK   s5, 6
    CHECK   s6, 7
    CHECK   s7, 8
    CHECK   s8, 9
    CHECK   s9, 10
    CHECK   s10, 11
    CHECK   s11, 12
    CHECK   a3, 13
    CHECK   a4, 14
    CHECK   a5, 15
    CHECK   a6, 16
    CHECK   a7, 17
    CHECK   t3, 18
    CHECK   t4, 19
    CHECK   t5, 20
    CHECK   t6, 21
    li      t2, 0
9:  mv      a0, t2
    lw      s0,  0(sp)
    lw      s1,  4(sp)
    lw      s2,  8(sp)
    lw      s3, 12(sp)
    lw      s4, 16(sp)
    lw      s5, 20(sp)
    lw      s6, 24(sp)
    lw      s7, 28(sp)
    lw      s8, 32(sp)
    lw      s9, 36(sp)
    lw      s10, 40(sp)
    lw      s11, 44(sp)
    lw      ra, 48(sp)
    addi    sp, sp, 64
    ret
    .size   fx1_smoke_int_probe, . - fx1_smoke_int_probe
