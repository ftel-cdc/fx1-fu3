/* Bare-metal entry of the CPU-direct replay firmware: stack, .bss, main, then unimp (ends the VP). */
    .section .text.init
    .globl _start
_start:
    la      sp, _stack_top
    la      t0, trap_exit
    csrw    mtvec, t0
    la      t0, __bss_start
    la      t1, __bss_end
1:  bgeu    t0, t1, 2f
    sw      zero, 0(t0)
    addi    t0, t0, 4
    j       1b
2:  call    main
    unimp

/* Trap entry (main returned: unimp): ebreak ends the simulation of the riscv_vp ISS. */
    .align  4
trap_exit:
    ebreak
1:  j       1b
