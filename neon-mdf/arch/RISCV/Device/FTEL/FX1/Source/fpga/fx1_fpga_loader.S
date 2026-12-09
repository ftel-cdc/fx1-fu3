/*
 * FX1 FPGA stage-2 loader: entry and hand-over (see fx1_fpga_loader.c).
 *
 * The fx1_v2_fpga UART monitor calls the loader at FX1_FPGA_APP_BASE like any
 * application; fx1_loader_stub moves it to FX1_FPGA_LOADER_BASE. _start keeps the monitor's callee-saved registers and trap
 * CSRs, so that fx1_loader_start_image() can give them back before it jumps to
 * the loaded image: the image then runs exactly as if the monitor had called
 * it, and returns to the monitor itself. fx1_loader_return() returns an error
 * verdict to the monitor instead. fx1_loader_try_call() calls a routine and
 * turns a trap (instruction access fault of a non-executable memory) into the
 * return value 0xDEADBEEF, the cause in fx1_loader_trap_cause.
 */
#include "fx1/fx1_memory_map.h"

#define CTX_RA      0
#define CTX_SP      4
#define CTX_GP      8
#define CTX_TP      12
#define CTX_S0      16 /* s0..s11: 16..60 */
#define CTX_MTVEC   64
#define CTX_MSTATUS 68
#define CTX_MIE     72
#define CTX_BYTES   76

    /* Runs at FX1_FPGA_APP_BASE, where the monitor put the loader: copy the
     * loader's code and data to FX1_FPGA_LOADER_BASE (ISRAM) and continue
     * there. Only t0..t3: ra/sp/s0..s11 still belong to the monitor. */
    .section .text.stub, "ax"
    .globl  fx1_loader_stub
fx1_loader_stub:
    la      t0, __loader_lma
    la      t1, __loader_vma
    la      t2, __loader_vma_end
1:  bgeu    t1, t2, 2f
    lw      t3, 0(t0)
    sw      t3, 0(t1)
    addi    t0, t0, 4
    addi    t1, t1, 4
    j       1b
2:  fence   iorw, iorw
    fence.i
    la      t0, _start
    jr      t0

    .section .text.init, "ax"
    .globl  _start
_start:
    la      t0, fx1_loader_monitor_ctx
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
    csrw    mie, zero
    la      sp, __stack_end
    la      t0, __bss_start
    la      t1, __bss_end
1:  bgeu    t0, t1, 2f
    sw      zero, 0(t0)
    addi    t0, t0, 4
    j       1b
2:  call    fx1_loader_main
    /* fall through: the verdict in a0 goes back to the monitor */

    .globl  fx1_loader_return
fx1_loader_return:
    mv      t2, a0
    li      t3, 0
    j       restore

    /* void fx1_loader_start_image(uint32_t entry): never returns here. */
    .globl  fx1_loader_start_image
fx1_loader_start_image:
    mv      t2, a0
    li      t3, 1
restore:
    la      t0, fx1_loader_monitor_ctx
    lw      t1,  CTX_MIE(t0)
    csrw    mie, t1
    lw      t1,  CTX_MTVEC(t0)
    csrw    mtvec, t1
    lw      t1,  CTX_MSTATUS(t0)
    csrw    mstatus, t1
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
    fence   iorw, iorw
    fence.i
    beqz    t3, 3f
    jr      t2              /* the image's _start, called with the monitor's ra */
3:  mv      a0, t2
    ret

    /* uint32_t fx1_loader_try_call(uint32_t address) */
    .globl  fx1_loader_try_call
fx1_loader_try_call:
    mv      t2, ra
    csrr    t3, mtvec
    la      t0, try_trap
    csrw    mtvec, t0
    jalr    a0
try_done:
    csrw    mtvec, t3
    mv      ra, t2
    ret

    .p2align 2
try_trap:
    csrr    t0, mcause
    la      t1, fx1_loader_trap_cause
    sw      t0, 0(t1)
    la      t0, try_done
    csrw    mepc, t0
    li      a0, 0xDEADBEEF
    mret

    .section .data, "aw"
    .p2align 2
    .globl  fx1_loader_monitor_ctx
fx1_loader_monitor_ctx:
    .space  CTX_BYTES
    .globl  fx1_loader_trap_cause
fx1_loader_trap_cause:
    .word   0
