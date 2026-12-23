/**
 * @file    main.c
 * @brief   ETH_ACCEPTANCE: acceptance test of the FTEL Ethernet MAC on the FPGA board.
 * @details Checks the five rows of the "Target Specification 2026" table on the hardware:
 *            1 Ethernet MAC standard   2 PHY interface   3 PHY management
 *            4 Host / packet interface 5 Operation mode
 *          Order: registers and MDIO, PHY loopback (no cable needed), then auto-negotiation and pings with a
 *          real partner on port 1. A requirement the IP implements differently is reported as DEVIATION with
 *          what was verified instead, never as PASS; what could not be verified is NOT RUN. The verdict goes to
 *          the monitor ("FX1 APP EXIT", 0x5555 only when nothing failed and nothing was left out).
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "eth_acceptance.h"
#include "sdk_irq.h"
#include <stddef.h>

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define ACC_IRQ_PRIORITY 2U
#define ACC_EXIT_OPEN 0xE010U
#define ACC_EXIT_REPORT 0xE100U

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static volatile uint32_t irq_count;
static volatile uint32_t fault_resume; /* nonzero: a bus error is expected, continue here */
static volatile uint32_t fault_cause;

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static uint32_t acc_trap(uint32_t cause, uint32_t pc, uint32_t value);
static void acc_require(neon_status_t status, const char *what);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/**
 * @brief Run every check and print the report.
 * @return Never: the verdict goes back to the UART monitor.
 */
int main(void) {
    fx1_puts("\nETH_ACCEPTANCE start: " FX1_PLATFORM_NAME "\n");
    fx1_set_trap_handler(acc_trap);
    const uint64_t start = fx1_mtime();

    acc_phase("MAC registers and MDIO");
    if (acc_run_registers() != 0) {
        acc_phase("PHY loopback, 100 Mbps full duplex (the cable is not used)");
        acc_require(acc_bench_open_loopback(acc_mac_board), "loopback did not start");
        acc_run_loopback();
        acc_run_filter();
        acc_require(acc_bench_open_loopback(acc_mac_board), "loopback did not restart");
        acc_run_errors();
        acc_bench_restore_registers();
        acc_phase("Line: auto-negotiation and traffic with the partner on port 1");
        acc_run_line();
    }
    const uint32_t open = acc_report_print();
    char text[48];
    acc_format(text, sizeof(text), "run time %u ms\n", (uint32_t)((fx1_mtime() - start) / (FX1_MTIME_HZ / 1000U)));
    fx1_puts(text);
    if (open != 0U) {
        fx1_fail(ACC_EXIT_REPORT + open);
    }
    fx1_pass();
}

/** @copydoc acc_csr_try_read */
uint32_t acc_csr_try_read(uint32_t offset, uint32_t *value) {
    uint32_t data = 0U;
    uint32_t resume;
    fault_cause = 0U;
    /* The trap handler continues at 1f; the fence and the use of the loaded value keep the bus error inside. */
    __asm__ volatile("la %[resume], 1f\n"
                     "sw %[resume], 0(%[slot])\n"
                     "lw %[data], 0(%[address])\n"
                     "fence iorw, iorw\n"
                     "add zero, zero, %[data]\n"
                     "1: sw zero, 0(%[slot])\n"
                     : [resume] "=&r"(resume), [data] "+&r"(data)
                     : [slot] "r"(&fault_resume), [address] "r"(FX1_ETH_CSR_BASE + offset)
                     : "memory");
    *value = data;
    return fault_cause;
}

/** @copydoc acc_irq_enable */
void acc_irq_enable(int enable) {
    if (enable != 0) {
        fx1_plic_set_threshold(FX1_PLIC_CONTEXT_HART_M(0U), 0U);
        SDK_IRQ_SetPriority((int32_t)FX1_IRQ_ETH, ACC_IRQ_PRIORITY);
        SDK_IRQ_Enable((int32_t)FX1_IRQ_ETH);
        fx1_irq_enable(FX1_MIE_MEIE);
        fx1_global_irq_enable();
    } else {
        fx1_global_irq_disable();
        fx1_irq_disable(FX1_MIE_MEIE);
        SDK_IRQ_Disable((int32_t)FX1_IRQ_ETH);
    }
}

/** @copydoc acc_irq_count */
uint32_t acc_irq_count(void) {
    return irq_count;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static uint32_t acc_trap(uint32_t cause, uint32_t pc, uint32_t value) {
    if (cause == (FX1_MCAUSE_INTERRUPT | FX1_IRQ_M_EXT)) {
        const uint32_t source = fx1_plic_claim(FX1_PLIC_CONTEXT_HART_M(0U));
        if (source == FX1_IRQ_ETH) {
            (void)neon_eth_irq_handler(acc_eth());
            ++irq_count;
        }
        fx1_plic_complete(FX1_PLIC_CONTEXT_HART_M(0U), source);
        return pc;
    }
    if (fault_resume != 0U && (cause & FX1_MCAUSE_INTERRUPT) == 0U) {
        fault_cause = cause;
        return fault_resume;
    }
    fx1_log_hex("unexpected trap, mcause", cause);
    fx1_log_hex("mepc", pc);
    fx1_log_hex("mtval", value);
    fx1_fail(0xE200U);
}

/* The bench itself does not start: nothing after this point would mean anything. */
static void acc_require(neon_status_t status, const char *what) {
    if (status != NEON_OK) {
        fx1_log_hex(what, (uint32_t)status);
        fx1_fail(ACC_EXIT_OPEN);
    }
}
