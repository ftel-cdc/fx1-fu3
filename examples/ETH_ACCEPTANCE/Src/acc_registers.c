/**
 * @file    acc_registers.c
 * @brief   ETH_ACCEPTANCE: MDIO management (3.1-3.4), RMII mode of the PHY (2.1), register access (4.1, 4.2).
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "eth_acceptance.h"
#include <stddef.h>

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define REG_PHY_ADDRESSES 32U
/* Clause 22 frame: 32 preamble bits + 32 bits, plus the idle bit of the IP (MAS 6.12). */
#define REG_MDIO_FRAME_BITS 65U
#define REG_MDIO_READS 256U
#define REG_MDIO_TIMEOUT_CYCLES 20000U
#define REG_MDC_DIVIDER 40U /* reset value */
#define REG_MDC_KHZ 2500U
#define REG_MDC_ERROR_KHZ 20U
/* VSC8531 (datasheet VMDS-10514): register 23 bits 12:11 = 01 is RMII; register 31 selects the page. */
#define REG_VSC8531_ID1 0x0007U
#define REG_VSC8531_ID2 0x0570U
#define REG_VSC8531_EXT_CTRL1 23U
#define REG_VSC8531_PAGE 31U
/* First hole of the register map after ETH_FIFO_STAT (CSR workbook row 15). */
#define REG_UNMAPPED_OFFSET 0x0024U

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static uint32_t reg_mdio_sample(uint32_t control, uint32_t wait);
static uint32_t reg_mdio_time(uint32_t divider, uint32_t id);
static void reg_check_mdc(neon_eth_handle_t *eth);
static void reg_check_phy_write(neon_eth_handle_t *eth);
static void reg_check_scan(neon_eth_handle_t *eth);
static void reg_check_rmii_mode(neon_eth_handle_t *eth, const neon_eth_info_t *info);
static void reg_check_csr(void);
static void reg_check_error_response(void);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc acc_run_registers */
int acc_run_registers(void) {
    neon_eth_handle_t *eth = NULL;
    neon_eth_info_t info = {0};
    if (neon_eth_init(&eth, NEON_ETH0) != NEON_OK || neon_eth_probe(eth, &info) != NEON_OK) {
        acc_record("3.1", "PHY found over MDIO", ACC_FAIL, "ETH_ID 0x%08x, no PHY answers", info.mac_id);
        return 0;
    }
    acc_phy_set_address(info.phy_address);
    acc_record("3.1", "PHY found over MDIO", ACC_PASS, "address %u, ID 0x%04x/0x%04x", info.phy_address,
               (uint32_t)info.phy_id1, (uint32_t)info.phy_id2);
    reg_check_mdc(eth);
    reg_check_phy_write(eth);
    reg_check_scan(eth);
    reg_check_rmii_mode(eth, &info);
    (void)neon_eth_deinit(eth);

    /* A start and a stop take over an IP that the monitor or an earlier application left running. */
    if (acc_bench_open_loopback(acc_mac_board) != NEON_OK || acc_bench_close() != NEON_OK) {
        acc_record("4.1", "Register read/write", ACC_FAIL, "the MAC does not start in PHY loopback");
        return 0;
    }
    acc_bench_restore_registers();
    reg_check_csr();
    reg_check_error_response();
    acc_bench_restore_registers();
    return 1;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* Cycles from START to DONE of one MDIO read, polled from the fast memory. Polling starts after `wait` cycles:
 * with a different wait each time the poll period averages out instead of adding the same error to every read. */
static uint32_t __attribute__((noinline, section(".fast"))) reg_mdio_sample(uint32_t control, uint32_t wait) {
    uint32_t start;
    uint32_t now;
    uint32_t status;
    __asm__ volatile("csrr %0, mcycle" : "=r"(start));
    fx1_write32(FX1_ETH_CSR_BASE + NEON_FX1_ETH_MDIO_CTRL_OFFSET, control);
    do {
        __asm__ volatile("csrr %0, mcycle" : "=r"(now));
    } while (now - start < wait);
    do {
        status = fx1_read32(FX1_ETH_CSR_BASE + NEON_FX1_ETH_MDIO_STAT_OFFSET);
        __asm__ volatile("csrr %0, mcycle" : "=r"(now));
    } while ((status & NEON_FX1_ETH_MDIO_STAT_DONE_MASK) == 0U && now - start < REG_MDIO_TIMEOUT_CYCLES);
    return now - start;
}

/* Mean time of a read with this divider, 1/16 system clock cycle; 0 when the data is wrong. */
static uint32_t reg_mdio_time(uint32_t divider, uint32_t id) {
    const uint32_t control = (divider << NEON_FX1_ETH_MDIO_CTRL_CLK_DIV_SHIFT) |
                             (acc_phy_address() << NEON_FX1_ETH_MDIO_CTRL_PHYAD_SHIFT) |
                             (ACC_PHY_ID1 << NEON_FX1_ETH_MDIO_CTRL_REGAD_SHIFT) | NEON_FX1_ETH_MDIO_CTRL_START_MASK;
    uint32_t total = 0U;
    uint32_t random = 0x3C6EF35FUL;
    for (uint32_t i = 0U; i < REG_MDIO_READS; ++i) {
        random = random * 1664525UL + 1013904223UL;
        acc_csr_write(NEON_FX1_ETH_MDIO_STAT_OFFSET, NEON_FX1_ETH_MDIO_STAT_DONE_MASK);
        total += reg_mdio_sample(control, 1000U + (random >> 24) * 2U);
        if (acc_csr_read(NEON_FX1_ETH_MDIO_DATA_OFFSET) != id) {
            return 0U;
        }
    }
    acc_mdio_finish();
    return total / (REG_MDIO_READS / 16U);
}

/* A read takes 65 MDC periods plus the time of the software. The difference between two dividers holds only MDC
 * periods; equal steps from 40 to 80 and from 80 to 120 show that the period follows the divider down to 40. */
static void reg_check_mdc(neon_eth_handle_t *eth) {
    uint16_t id = 0U;
    (void)neon_eth_mdio_read(eth, acc_phy_address(), ACC_PHY_ID1, &id);
    const uint32_t divider = (acc_csr_read(NEON_FX1_ETH_MDIO_CTRL_OFFSET) & NEON_FX1_ETH_MDIO_CTRL_CLK_DIV_MASK) >>
                             NEON_FX1_ETH_MDIO_CTRL_CLK_DIV_SHIFT;
    const uint32_t base = reg_mdio_time(REG_MDC_DIVIDER, id);
    const uint32_t twice = reg_mdio_time(2U * REG_MDC_DIVIDER, id);
    const uint32_t triple = reg_mdio_time(3U * REG_MDC_DIVIDER, id);
    acc_csr_write(NEON_FX1_ETH_MDIO_CTRL_OFFSET, REG_MDC_DIVIDER << NEON_FX1_ETH_MDIO_CTRL_CLK_DIV_SHIFT);
    uint32_t mdc_khz = 0U;
    uint32_t check_khz = 0U;
    if (base != 0U && twice > base && triple > twice) {
        const uint64_t periods = 16ULL * REG_MDIO_FRAME_BITS * (FX1_MTIME_HZ / 1000U);
        mdc_khz = (uint32_t)(periods / (twice - base));
        check_khz = (uint32_t)(periods / (triple - twice));
    }
    acc_record("3.2", "MDC clock <= 2.5 MHz",
               acc_verdict(divider == REG_MDC_DIVIDER && mdc_khz >= REG_MDC_KHZ - REG_MDC_ERROR_KHZ &&
                           mdc_khz <= REG_MDC_KHZ + REG_MDC_ERROR_KHZ && check_khz >= REG_MDC_KHZ - REG_MDC_ERROR_KHZ &&
                           check_khz <= REG_MDC_KHZ + REG_MDC_ERROR_KHZ),
               "divider %u of 100 MHz: measured %u.%03u and %u.%03u MHz (+-0.02)", divider, mdc_khz / 1000U,
               mdc_khz % 1000U, check_khz / 1000U, check_khz % 1000U);
}

/* Auto-negotiation advertisement: technology bits [8:5] are plain read/write storage until a restart. */
static void reg_check_phy_write(neon_eth_handle_t *eth) {
    static const uint16_t patterns[] = {0x0101U, 0x0141U, 0x01E1U, 0x00A1U};
    const uint32_t count = sizeof(patterns) / sizeof(patterns[0]);
    uint16_t saved = 0U;
    uint32_t good = 0U;
    int ok = neon_eth_mdio_read(eth, acc_phy_address(), ACC_PHY_ANAR, &saved) == NEON_OK;
    for (uint32_t i = 0U; i < count; ++i) {
        uint16_t value = 0U;
        if (neon_eth_mdio_write(eth, acc_phy_address(), ACC_PHY_ANAR, patterns[i]) == NEON_OK &&
            neon_eth_mdio_read(eth, acc_phy_address(), ACC_PHY_ANAR, &value) == NEON_OK && value == patterns[i]) {
            ++good;
        }
    }
    ok = ok && neon_eth_mdio_write(eth, acc_phy_address(), ACC_PHY_ANAR, saved) == NEON_OK;
    acc_record("3.3", "PHY register write / read back", acc_verdict(ok && good == count),
               "ANAR (reg 4): %u/%u patterns read back, 0x%04x restored", good, count, (uint32_t)saved);
}

static void reg_check_scan(neon_eth_handle_t *eth) {
    uint32_t answered = 0U;
    uint32_t silent = 0U;
    for (uint32_t address = 0U; address < REG_PHY_ADDRESSES; ++address) {
        uint16_t id = 0U;
        const neon_status_t status = neon_eth_mdio_read(eth, address, ACC_PHY_ID1, &id);
        if (status == NEON_OK) {
            ++answered;
        } else if (status == NEON_ERROR) {
            ++silent;
        }
    }
    acc_record("3.4", "Absent PHY address detected", acc_verdict(answered == 1U && silent == REG_PHY_ADDRESSES - 1U),
               "32 addresses: %u answers, %u report NO_RESPONSE", answered, silent);
}

static void reg_check_rmii_mode(neon_eth_handle_t *eth, const neon_eth_info_t *info) {
    uint16_t control = 0U;
    if (info->phy_id1 != REG_VSC8531_ID1 || (info->phy_id2 & 0xFFF0U) != REG_VSC8531_ID2) {
        acc_record("2.1", "PHY MAC interface is RMII", ACC_NOT_RUN, "unknown PHY: its mode register is not known here");
        return;
    }
    const int ok = neon_eth_mdio_write(eth, acc_phy_address(), REG_VSC8531_PAGE, 0U) == NEON_OK &&
                   neon_eth_mdio_read(eth, acc_phy_address(), REG_VSC8531_EXT_CTRL1, &control) == NEON_OK;
    const uint32_t mode = ((uint32_t)control >> 11) & 3U;
    acc_record("2.1", "PHY MAC interface is RMII", acc_verdict(ok && mode == 1U),
               "VSC8531 reg 23 = 0x%04x, bits 12:11 = %u (1 = RMII)", (uint32_t)control, mode);
}

/* Storage registers of the filter: every data bit both ways, neighbours unchanged (all written, then all read). */
static void reg_check_csr(void) {
    static const struct {
        uint32_t offset;
        uint32_t mask;
    } registers[] = {
        {NEON_FX1_ETH_HASH_L_OFFSET, 0xFFFFFFFFUL},     {NEON_FX1_ETH_HASH_H_OFFSET, 0xFFFFFFFFUL},
        {NEON_FX1_ETH_UC_ADDR_L1_OFFSET, 0xFFFFFFFFUL}, {NEON_FX1_ETH_UC_ADDR_H1_OFFSET, 0x0000FFFFUL},
        {NEON_FX1_ETH_UC_ADDR_L2_OFFSET, 0xFFFFFFFFUL}, {NEON_FX1_ETH_UC_ADDR_H2_OFFSET, 0x0000FFFFUL},
        {NEON_FX1_ETH_UC_ADDR_L3_OFFSET, 0xFFFFFFFFUL}, {NEON_FX1_ETH_UC_ADDR_H3_OFFSET, 0x0000FFFFUL},
    };
    const uint32_t count = sizeof(registers) / sizeof(registers[0]);
    uint32_t accesses = 0U;
    uint32_t errors = 0U;
    for (uint32_t round = 0U; round < 36U; ++round) {
        const uint32_t base = round < 32U ? 1UL << round : (round & 1U) != 0U ? 0xAAAAAAAAUL : 0x55555555UL;
        for (uint32_t i = 0U; i < count; ++i) {
            acc_csr_write(registers[i].offset, (i & 1U) != 0U ? ~base : base);
        }
        for (uint32_t i = 0U; i < count; ++i) {
            const uint32_t want = ((i & 1U) != 0U ? ~base : base) & registers[i].mask;
            if (acc_csr_read(registers[i].offset) != want) {
                ++errors;
            }
            accesses += 2U;
        }
    }
    const uint32_t id = acc_csr_read(NEON_FX1_ETH_ID_OFFSET);
    acc_record("4.1", "Control/status register access", acc_verdict(errors == 0U && id == 0x45544801UL),
               "ETH_ID 0x%08x, %u accesses to 8 registers, %u errors", id, accesses, errors);
}

static void reg_check_error_response(void) {
    uint32_t value = 0U;
    const uint32_t cause = acc_csr_try_read(REG_UNMAPPED_OFFSET, &value);
    uint32_t after = 0U;
    const uint32_t cause_after = acc_csr_try_read(NEON_FX1_ETH_ID_OFFSET, &after);
    acc_record("4.2", "Bus error on an unmapped address",
               acc_verdict(cause != 0U && cause_after == 0U && after == 0x45544801UL),
               "offset 0x0024: mcause 0x%x, next access OK", cause);
}
