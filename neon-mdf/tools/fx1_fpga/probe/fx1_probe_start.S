/*
 * FX1 FPGA probe: entry, trap entry and guarded accesses (see fx1_probe.c).
 *
 * The fx1_v2_fpga UART monitor calls the image at its first byte like a C
 * function (`run app`) and prints the returned word. The probe runs on the
 * monitor's stack; _start saves the monitor's callee-saved registers and trap
 * CSRs, probe_exit() (or the return of probe_main) gives them back.
 *
 * probe_try_load(address, &value) and probe_try_call(address) return 0, or
 * the mcause of the exception they caused: the trap entry sees
 * probe_recover != 0 and resumes there with a0 = mcause.
 */
    .section .text.init, "ax"
    .globl  _start
_start:
    la      t0, probe_monitor_ctx
    sw      ra,  0(t0)
    sw      sp,  4(t0)
    sw      gp,  8(t0)
    sw      tp, 12(t0)
    sw      s0, 16(t0)
    sw      s1, 20(t0)
    sw      s2, 24(t0)
    sw      s3, 28(t0)
    sw      s4, 32(t0)
    sw      s5, 36(t0)
    sw      s6, 40(t0)
    sw      s7, 44(t0)
    sw      s8, 48(t0)
    sw      s9, 52(t0)
    sw      s10, 56(t0)
    sw      s11, 60(t0)
    csrr    t1, mtvec
    sw      t1, 64(t0)
    csrr    t1, mstatus
    sw      t1, 68(t0)
    csrr    t1, mie
    sw      t1, 72(t0)
    csrci   mstatus, 8
    csrw    mie, zero
    la      t1, probe_trap_entry
    csrw    mtvec, t1
    call    probe_main
    /* fall through with the verdict in a0 */

    /* void probe_exit(uint32_t verdict): back to the monitor from anywhere. */
    .globl  probe_exit
probe_exit:
    csrci   mstatus, 8
    la      t0, probe_monitor_ctx
    lw      t1, 72(t0)
    csrw    mie, t1
    lw      t1, 64(t0)
    csrw    mtvec, t1
    lw      ra,  0(t0)
    lw      sp,  4(t0)
    lw      gp,  8(t0)
    lw      tp, 12(t0)
    lw      s0, 16(t0)
    lw      s1, 20(t0)
    lw      s2, 24(t0)
    lw      s3, 28(t0)
    lw      s4, 32(t0)
    lw      s5, 36(t0)
    lw      s6, 40(t0)
    lw      s7, 44(t0)
    lw      s8, 48(t0)
    lw      s9, 52(t0)
    lw      s10, 56(t0)
    lw      s11, 60(t0)
    lw      t1, 68(t0)
    csrw    mstatus, t1
    ret

    .text
    .p2align 2
    .globl  probe_trap_entry
probe_trap_entry:
    addi    sp, sp, -64
    sw      ra,  0(sp)
    sw      t0,  4(sp)
    sw      t1,  8(sp)
    sw      t2, 12(sp)
    sw      a0, 16(sp)
    sw      a1, 20(sp)
    sw      a2, 24(sp)
    sw      a3, 28(sp)
    sw      a4, 32(sp)
    sw      a5, 36(sp)
    sw      a6, 40(sp)
    sw      a7, 44(sp)
    sw      t3, 48(sp)
    sw      t4, 52(sp)
    sw      t5, 56(sp)
    sw      t6, 60(sp)
    csrr    a0, mcause
    bltz    a0, 1f
    /* exception: resume at the recovery point with a0 = mcause */
    la      t0, probe_recover
    lw      t1, 0(t0)
    beqz    t1, 1f
    sw      zero, 0(t0)
    csrw    mepc, t1
    sw      a0, 16(sp)
    j       2f
1:  csrr    a1, mepc
    csrr    a2, mtval
    call    probe_trap
2:  lw      ra,  0(sp)
    lw      t0,  4(sp)
    lw      t1,  8(sp)
    lw      t2, 12(sp)
    lw      a0, 16(sp)
    lw      a1, 20(sp)
    lw      a2, 24(sp)
    lw      a3, 28(sp)
    lw      a4, 32(sp)
    lw      a5, 36(sp)
    lw      a6, 40(sp)
    lw      a7, 44(sp)
    lw      t3, 48(sp)
    lw      t4, 52(sp)
    lw      t5, 56(sp)
    lw      t6, 60(sp)
    addi    sp, sp, 64
    mret

    /* uint32_t probe_try_load(uint32_t address, uint32_t *value) */
    .globl  probe_try_load
probe_try_load:
    la      t0, 1f
    la      t1, probe_recover
    sw      t0, 0(t1)
    lw      t2, 0(a0)
    sw      zero, 0(t1)
    sw      t2, 0(a1)
    li      a0, 0
1:  ret

    /* uint32_t probe_try_store(uint32_t address, uint32_t value) */
    .globl  probe_try_store
probe_try_store:
    la      t0, 1f
    la      t1, probe_recover
    sw      t0, 0(t1)
    sw      a1, 0(a0)
    fence   iorw, iorw
    sw      zero, 0(t1)
    li      a0, 0
1:  ret

    /* uint32_t probe_try_call(uint32_t address): 0 = returned (its a0 in
     * probe_call_result), else the mcause of the fault. */
    .globl  probe_try_call
probe_try_call:
    addi    sp, sp, -16
    sw      ra, 0(sp)
    la      t0, 1f
    la      t1, probe_recover
    sw      t0, 0(t1)
    fence.i
    jalr    a0
    la      t1, probe_recover
    sw      zero, 0(t1)
    la      t1, probe_call_result
    sw      a0, 0(t1)
    li      a0, 0
1:  lw      ra, 0(sp)
    addi    sp, sp, 16
    ret

    .data
    .p2align 2
probe_monitor_ctx:
    .space  76
    .globl  probe_recover
probe_recover:
    .word   0
    .globl  probe_call_result
probe_call_result:
    .word   0
