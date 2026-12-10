// NET_RTP, PLATFORM=cam: entry from the resident firmware's run_app()
// (camera_bringup, fw/npu/uart_app_loader.h). Saves ra and the resident stack
// pointer on the app stack, copies .data, clears .bss, calls main() and
// returns its value to the resident firmware ("FX1 APP EXIT <code>").
// Same as examples/RTP_RAW_STREAM/boot/startup.S.
    .section .text.init, "ax"
    .option norelax
    .globl _start
    .type _start, @function
_start:
    mv      t4, sp
    la      sp, __stack_top
    addi    sp, sp, -16
    sw      ra, 0(sp)
    sw      t4, 4(sp)

    la      t0, __data_load_start
    la      t1, __data_start
    la      t2, __data_end
1:
    bgeu    t1, t2, 2f
    lw      t3, 0(t0)
    sw      t3, 0(t1)
    addi    t0, t0, 4
    addi    t1, t1, 4
    j       1b
2:
    la      t0, __bss_start
    la      t1, __bss_end
3:
    bgeu    t0, t1, 4f
    sw      zero, 0(t0)
    addi    t0, t0, 4
    j       3b
4:
    call    main
    lw      ra, 0(sp)
    lw      sp, 4(sp)
    ret
    .size _start, . - _start
    .section .note.GNU-stack,"",@progbits
