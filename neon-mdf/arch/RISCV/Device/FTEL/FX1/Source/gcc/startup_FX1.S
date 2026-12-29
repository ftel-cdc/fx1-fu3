/*
 * FX1 SoC start-up for every hart (one ELF, D5 boot flow).
 *
 * All harts reset at _start. Hart 0 zeroes .bss and runs main(); its return
 * value goes to fx1_exit(). Every other hart parks in WFI with only MSIE
 * enabled until hart 0 sets fx1_secondary_release (forced into .data, so it is
 * 0 in the loaded image and is never touched by the .bss clear) and raises its
 * MSIP (fx1_release_secondaries). The hart then fences (acquire), clears its
 * own MSIP and calls secondary_main(hartid). Each hart gets its own 64 KiB
 * stack.
 */
#include "fx1/fx1_memory_map.h"

#define MIE_MSIE   (1 << 3)
#define MSTATUS_FS_INITIAL (1 << 13)

#if defined(FX1_PLATFORM_FPGA)
/*
 * FPGA (fx1_v2_fpga UART monitor). The monitor's `run app` calls the image at
 * FX1_FPGA_APP_BASE as a function (fw/npu/uart_app_loader.h): one hart, the
 * monitor's sp/ra, its mtvec. The entry saves the monitor's callee-saved
 * registers and trap CSRs, runs main() on the image's own stack and
 * fx1_fpga_return(code) (fx1_fw.c: fx1_pass/fx1_fail/default trap) restores
 * them and returns the code to the monitor, which prints "FX1 APP EXIT".
 * .text/.rodata/.data are loaded in place (SYSRAM window, no copy); .fast is
 * copied into the ISRAM, .bss is cleared. Target FX1_FPGA_CAM_DDR
 * (FX1_FPGA_IMAGE_DDR, fx1_fpga_ddr.ld.S): the image lies in the DDR4 and the
 * entry runs there; the warm .text is first copied into the SYSRAM window and
 * .rodata/.data into the SYSRAM.
 */
#define CTX_RA      0
#define CTX_SP      4
#define CTX_GP      8
#define CTX_TP      12
#define CTX_S0      16 /* s0..s11: 16..60 */
#define CTX_MTVEC   64
#define CTX_MSTATUS 68
#define CTX_MIE     72
#define CTX_BYTES   76

    .section .text.init, "ax"
    .globl  _start
_start:
#if defined(FX1_FPGA_IMAGE_DDR)
    /* Warm code into the SYSRAM window, constants and data into the SYSRAM, first: .data holds
     * fx1_fpga_monitor_ctx, and the copy uses only a0-a2/t1 (not the monitor's callee-saved registers). */
    la      a0, __warm_lma
    la      a1, __warm_start
    la      a2, __warm_end
5:  bgeu    a1, a2, 6f
    lw      t1, 0(a0)
    sw      t1, 0(a1)
    addi    a0, a0, 4
    addi    a1, a1, 4
    j       5b
6:  la      a0, __sysdata_lma
    la      a1, __sysdata_start
    la      a2, __sysdata_end
7:  bgeu    a1, a2, 8f
    lw      t1, 0(a0)
    sw      t1, 0(a1)
    addi    a0, a0, 4
    addi    a1, a1, 4
    j       7b
8:
#endif
    la      t0, fx1_fpga_monitor_ctx
    sw      ra,  CTX_RA(t0)
    sw      sp,  CTX_SP(t0)
    sw      gp,  CTX_GP(t0)
    sw      tp,  CTX_TP(t0)
    sw      s0,  CTX_S0 + 0(t0)
    sw      s1,  CTX_S0 + 4(t0)
    sw      s2,  CTX_S0 + 8(t0)
    sw      s3,  CTX_S0 + 12(t0)
    sw      s4,  CTX_S0 + 16(t0)
    sw      s5,  CTX_S0 + 20(t0)
    sw      s6,  CTX_S0 + 24(t0)
    sw      s7,  CTX_S0 + 28(t0)
    sw      s8,  CTX_S0 + 32(t0)
    sw      s9,  CTX_S0 + 36(t0)
    sw      s10, CTX_S0 + 40(t0)
    sw      s11, CTX_S0 + 44(t0)
    csrr    t1, mtvec
    sw      t1,  CTX_MTVEC(t0)
    csrr    t1, mstatus
    sw      t1,  CTX_MSTATUS(t0)
    csrr    t1, mie
    sw      t1,  CTX_MIE(t0)
    csrci   mstatus, 8
    csrw    mie, zero
    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop
    la      sp, __stack_end
    la      t1, fx1_trap_entry
    csrw    mtvec, t1
    /* Hot code (.fast) from the image into the ISRAM (fx1_fpga_fast.ld.inc). */
    la      a0, __fast_lma
    la      a1, __fast_start
    la      a2, __fast_end
3:  bgeu    a1, a2, 4f
    lw      t1, 0(a0)
    sw      t1, 0(a1)
    addi    a0, a0, 4
    addi    a1, a1, 4
    j       3b
4:  fence   iorw, iorw
    fence.i
    la      a0, __bss_start
    la      a1, __bss_end
1:  bgeu    a0, a1, 2f
    sw      zero, 0(a0)
    addi    a0, a0, 4
    j       1b
2:  call    fx1_fpga_check_clock
    call    main
    call    fx1_exit

/* void fx1_fpga_return(uint32_t code): back to the monitor, never returns. */
    .text
    .globl  fx1_fpga_return
    .type   fx1_fpga_return, @function
fx1_fpga_return:
    csrci   mstatus, 8
    fence   iorw, iorw
    la      t0, fx1_fpga_monitor_ctx
    lw      t1,  CTX_MIE(t0)
    csrw    mie, t1
    lw      t1,  CTX_MTVEC(t0)
    csrw    mtvec, t1
    lw      ra,  CTX_RA(t0)
    lw      sp,  CTX_SP(t0)
    lw      gp,  CTX_GP(t0)
    lw      tp,  CTX_TP(t0)
    lw      s0,  CTX_S0 + 0(t0)
    lw      s1,  CTX_S0 + 4(t0)
    lw      s2,  CTX_S0 + 8(t0)
    lw      s3,  CTX_S0 + 12(t0)
    lw      s4,  CTX_S0 + 16(t0)
    lw      s5,  CTX_S0 + 20(t0)
    lw      s6,  CTX_S0 + 24(t0)
    lw      s7,  CTX_S0 + 28(t0)
    lw      s8,  CTX_S0 + 32(t0)
    lw      s9,  CTX_S0 + 36(t0)
    lw      s10, CTX_S0 + 40(t0)
    lw      s11, CTX_S0 + 44(t0)
    /* mstatus last: MPP/MPIE and the monitor's MIE (0 there) as they were. */
    lw      t1,  CTX_MSTATUS(t0)
    csrw    mstatus, t1
    ret
    .size   fx1_fpga_return, . - fx1_fpga_return

    .section .data
    .balign 4
fx1_fpga_monitor_ctx:
    .space  CTX_BYTES

#else /* VP */
    .section .text.init, "ax"
    .globl  _start
_start:
    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop
    csrw    mie, zero
    csrr    t0, mhartid
    li      t1, FX1_NUM_HARTS
    bgeu    t0, t1, .Lpark

    /* sp = __stack_base + (hartid + 1) * FX1_FW_STACK_SIZE */
    la      sp, __stack_base
    addi    t2, t0, 1
    li      t1, FX1_FW_STACK_SIZE
    mul     t2, t2, t1
    add     sp, sp, t2

    la      t1, fx1_trap_entry
    csrw    mtvec, t1
    li      t1, MSTATUS_FS_INITIAL
    csrs    mstatus, t1
    csrw    fcsr, zero
    bnez    t0, .Lsecondary

    la      a0, __bss_start
    la      a1, __bss_end
1:  bgeu    a0, a1, 2f
    sw      zero, 0(a0)
    addi    a0, a0, 4
    j       1b
2:  call    main
    call    fx1_exit

.Lsecondary:
    li      t1, MIE_MSIE
    csrs    mie, t1
3:  wfi
    la      t2, fx1_secondary_release
    lw      t1, 0(t2)
    beqz    t1, 3b
    /* acquire: nothing hart 0 published, and no device access, moves above
     * the flag read (WFI is a wait, not a barrier) */
    fence   iorw, iorw
    /* acknowledge the release IPI: msip[hartid] = 0 */
    li      t1, FX1_CLINT_BASE + FX1_CLINT_MSIP_OFF
    slli    t2, t0, 2
    add     t1, t1, t2
    sw      zero, 0(t1)
    li      t1, MIE_MSIE
    csrc    mie, t1
    mv      a0, t0
    call    secondary_main
.Lpark:
    wfi
    j       .Lpark
#endif /* FX1_PLATFORM_FPGA */

/*
 * Machine trap entry. Saves the caller-saved integer registers, calls
 * fx1_trap_dispatch(mcause, mepc, mtval) and resumes at the mepc it returns.
 * Floating-point registers are not saved: handlers must not use FP.
 */
    .text
    .align  2
    .globl  fx1_trap_entry
fx1_trap_entry:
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
    csrr    a1, mepc
    csrr    a2, mtval
    call    fx1_trap_dispatch
    csrw    mepc, a0
    lw      ra,  0(sp)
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
