/*
 * FreeRTOS on the FX1 dual-core CPU without interrupts and without traps (NEON_FX1_POLLED_IRQ, see
 * neon_freertos_fx1.c): the context switch as a function call, instead of the ecall and mret of portASM.S.
 *
 * Every switch is a call from C, so only the registers a function has to keep are saved. The frame has the layout of
 * portContext.h all the same: a new task's frame comes from pxPortInitialiseStack().
 */
#include "portContext.h"

#if portasmADDITIONAL_CONTEXT_SIZE != 0
#error "NEON_FX1_POLLED_IRQ is for the FPGA targets: no FPU context in the frame"
#endif

    .text
    .align 2

/* void vPortYieldPolled(void) */
    .globl vPortYieldPolled
    .type vPortYieldPolled, @function
vPortYieldPolled:
    addi    sp, sp, -portCONTEXT_SIZE
    store_x x1,  0  * portWORD_SIZE( sp )   /* where the task goes on: after this call */
    store_x x1,  2  * portWORD_SIZE( sp )
    store_x x8,  6  * portWORD_SIZE( sp )   /* s0..s11 */
    store_x x9,  7  * portWORD_SIZE( sp )
    store_x x18, 16 * portWORD_SIZE( sp )
    store_x x19, 17 * portWORD_SIZE( sp )
    store_x x20, 18 * portWORD_SIZE( sp )
    store_x x21, 19 * portWORD_SIZE( sp )
    store_x x22, 20 * portWORD_SIZE( sp )
    store_x x23, 21 * portWORD_SIZE( sp )
    store_x x24, 22 * portWORD_SIZE( sp )
    store_x x25, 23 * portWORD_SIZE( sp )
    store_x x26, 24 * portWORD_SIZE( sp )
    store_x x27, 25 * portWORD_SIZE( sp )
    load_x  t0, xCriticalNesting
    store_x t0, portCRITICAL_NESTING_OFFSET * portWORD_SIZE( sp )

    load_x  t0, pxCurrentTCB
    store_x sp, 0( t0 )
    load_x  sp, xISRStackTop
    call    vTaskSwitchContext
    load_x  t0, pxCurrentTCB
    load_x  sp, 0( t0 )

    load_x  t2, 0  * portWORD_SIZE( sp )    /* the task function, for a task that has not run yet */
    load_x  x1, 2  * portWORD_SIZE( sp )
    load_x  x8, 6  * portWORD_SIZE( sp )
    load_x  x9, 7  * portWORD_SIZE( sp )
    load_x  x10, 8 * portWORD_SIZE( sp )    /* pvParameters of a task that has not run yet */
    load_x  x18, 16 * portWORD_SIZE( sp )
    load_x  x19, 17 * portWORD_SIZE( sp )
    load_x  x20, 18 * portWORD_SIZE( sp )
    load_x  x21, 19 * portWORD_SIZE( sp )
    load_x  x22, 20 * portWORD_SIZE( sp )
    load_x  x23, 21 * portWORD_SIZE( sp )
    load_x  x24, 22 * portWORD_SIZE( sp )
    load_x  x25, 23 * portWORD_SIZE( sp )
    load_x  x26, 24 * portWORD_SIZE( sp )
    load_x  x27, 25 * portWORD_SIZE( sp )
    load_x  t0, portCRITICAL_NESTING_OFFSET * portWORD_SIZE( sp )
    la      t1, xCriticalNesting
    store_x t0, 0( t1 )
    addi    sp, sp, portCONTEXT_SIZE
    jr      t2
    .size vPortYieldPolled, . - vPortYieldPolled

/* BaseType_t vPortCallOnISRStack(BaseType_t (*function)(void)): the handlers run on the interrupt stack, as they do in
 * a trap; the idle task's own stack is too small for them. Not reentrant: the caller guards it. */
    .globl vPortCallOnISRStack
    .type vPortCallOnISRStack, @function
vPortCallOnISRStack:
    mv      t0, sp
    load_x  sp, xISRStackTop
    addi    sp, sp, -16
    store_x ra, 12( sp )
    store_x t0, 8( sp )
    jalr    a0
    load_x  ra, 12( sp )
    load_x  sp, 8( sp )
    ret
    .size vPortCallOnISRStack, . - vPortCallOnISRStack

/* Sources built with -pg call this at the entry of every function: a poll in code that computes for long without a
 * FreeRTOS call. An ordinary call, so the caller-saved registers are free. */
    .globl _mcount
    .type _mcount, @function
_mcount:
    csrr    a0, mip
    li      a1, 0x880                       /* MTIP, MEIP */
    and     a0, a0, a1
    bnez    a0, 1f
    ret
1:  tail    NEON_FX1_IRQ_Poll
    .size _mcount, . - _mcount
