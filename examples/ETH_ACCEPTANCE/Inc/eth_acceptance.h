/**
 * @file    eth_acceptance.h
 * @brief   ETH_ACCEPTANCE: shared interface of the report, the MAC test bench and the check groups.
 * @details Check IDs are "<item>.<n>", where <item> (1..5) is the row of the specification table. Everything
 *          runs in the main context, polled, except the interrupt check (4.4).
 */
#ifndef __ETH_ACCEPTANCE_H__
#define __ETH_ACCEPTANCE_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stdint.h>
#include "neon.h"
#include "fx1_fw.h"
#include "fx1_registers.h"

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define ACC_ITEMS 5U
/** Bytes of DA, SA and EtherType. */
#define ACC_HEADER_BYTES 14U
/** Frame sizes on the line, FCS included. */
#define ACC_WIRE_MIN_BYTES 64U
#define ACC_WIRE_MAX_BYTES 1518U
#define ACC_FCS_BYTES 4U
/** RX (and TX) descriptors of the driver on the FPGA images. */
#define ACC_RING FX1_ETH_RING
/** System clock cycles (fx1_mtime) per microsecond. */
#define ACC_CYCLES_PER_US (FX1_MTIME_HZ / 1000000U)

/** RMON counter by its name in the CSR workbook. */
#define ACC_RMON(name) acc_csr_read(NEON_FX1_ETH_RMON_##name##_OFFSET)

/* Clause 22 registers used by the checks. */
#define ACC_PHY_BMCR 0U
#define ACC_PHY_BMSR 1U
#define ACC_PHY_ID1 2U
#define ACC_PHY_ID2 3U
#define ACC_PHY_ANAR 4U
#define ACC_PHY_ANLPAR 5U
#define ACC_BMCR_100FD 0x2100U
#define ACC_BMCR_AN_RESTART 0x1200U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum {
    ACC_PASS = 0,
    ACC_FAIL,
    ACC_DEVIATION, /**< Works, but the IP differs from the specification text: needs sign-off. */
    ACC_NOT_RUN    /**< Not verified in this run (no link partner). */
} acc_result_t;

/** Frames delivered to software since acc_bench_reset(). */
typedef struct {
    uint32_t frames;
    uint32_t bad; /**< Payload, size or status differs, or no frame was expected. */
} acc_rx_t;

/** Handler of received frames in line mode. */
typedef void (*acc_line_handler_t)(const uint8_t *frame, uint32_t size_bytes);

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/* ---- acc_report.c ------------------------------------------------------------------------------ */
/**
 * @brief Format text: %s, %u, %x with an optional zero-padded width (%03u, %08x).
 * @param[out] text Zero-terminated, cut to size_bytes.
 */
void acc_format(char *text, uint32_t size_bytes, const char *format, ...);
/** @brief Announce a test phase on the console. */
void acc_phase(const char *text);
/**
 * @brief Store a check and show it at once.
 * @param[in] id "<item>.<n>"; kept by reference.
 * @param[in] name What the check verifies; kept by reference.
 * @param[in] format Measured values (acc_format()).
 */
void acc_record(const char *id, const char *name, acc_result_t result, const char *format, ...);
/** @brief ACC_PASS when ok is true, else ACC_FAIL. */
static inline acc_result_t acc_verdict(int ok) {
    return ok ? ACC_PASS : ACC_FAIL;
}
/**
 * @brief Print every check by item and the table of the specification.
 * @return Checks that failed plus checks not run: 0 means accepted (deviations are listed).
 */
uint32_t acc_report_print(void);

/* ---- acc_bench.c ------------------------------------------------------------------------------- */
uint32_t acc_csr_read(uint32_t offset);
void acc_csr_write(uint32_t offset, uint32_t value);
/** @brief Service the MAC for a time (also the only delay of the tests). */
void acc_poll_us(uint32_t time_us);
/** @brief Wait without servicing the MAC. */
void acc_delay_us(uint32_t time_us);

extern const uint8_t acc_mac_board[6];
extern const uint8_t acc_mac_other[6];
neon_eth_handle_t *acc_eth(void);

/** @brief Start the MAC in PHY loopback at 100 Mbps with this station address; waits until the loop carries. */
neon_status_t acc_bench_open_loopback(const uint8_t mac[6]);
/** @brief Start the MAC on the line with auto-negotiation; received frames go to the handler. */
neon_status_t acc_bench_open_line(const uint8_t mac[6], acc_line_handler_t handler);
neon_status_t acc_bench_close(void);
/** @brief Write the reset values of the MAC, filter and length registers. Call with the bench closed. */
void acc_bench_restore_registers(void);
/** @brief Repeat a test frame until it comes back (after a change of the PHY). */
neon_status_t acc_bench_sync(void);
/** @brief Forget expected frames and counts. */
void acc_bench_reset(void);
acc_rx_t acc_bench_rx(void);
/** @brief Wait until `frames` were delivered since the reset. */
int acc_bench_wait(uint32_t frames, uint32_t timeout_us);

/**
 * @brief Queue one frame (zero copy) with a payload taken from the random pool.
 * @param[in] destination DA.
 * @param[in] payload_offset 0..1023 in the pool.
 * @param[in] payload_bytes 0..1500.
 * @param[in] pieces Payload descriptors, 1..3 (cut at odd offsets).
 * @param[in] expected 1: the frame must be delivered and is compared; 0: it must not.
 * @return NEON_OK, NEON_BUSY when the TX ring is full.
 */
neon_status_t acc_bench_send(const uint8_t destination[6], uint32_t payload_offset, uint32_t payload_bytes,
                             uint32_t pieces, int expected);
/** @brief Send one frame and tell whether it was delivered intact (1), not delivered (0) or damaged (-1). */
int acc_bench_exchange(const uint8_t destination[6], uint32_t wire_bytes);
/**
 * @brief Queue `count` copies of one frame, one descriptor each, all expected.
 * @return Frames queued.
 */
uint32_t acc_bench_queue_block(uint32_t wire_bytes, uint32_t count);

/** @brief Buffer of a 1514-byte frame to the station itself, filled with random data; the caller changes it. */
uint8_t *acc_bench_carrier(void);
/**
 * @brief Send the carrier frame with an inner frame to the station from inner_at to its end.
 * @param[in] expect 1: the inner frame (not the carrier) must be delivered; 0: nothing must.
 */
neon_status_t acc_bench_send_carrier(uint32_t inner_at, int expect);

/** @brief Disable the RX (TX) MAC and wait until it is idle: opens its register write window. */
int acc_mac_pause_rx(void);
void acc_mac_resume_rx(void);
int acc_mac_pause_tx(void);
void acc_mac_resume_tx(void);

/** @brief Start one MDIO write without waiting (faults on purpose, also while the MAC runs). */
void acc_mdio_start_write(uint32_t reg, uint16_t value);
/** @brief Wait for the end of the MDIO transaction and clear its flags. */
void acc_mdio_finish(void);
uint32_t acc_phy_address(void);
void acc_phy_set_address(uint32_t address);

/* ---- traps (main.c) ----------------------------------------------------------------------------- */
/** @brief Read a CSR that may answer with a bus error. @return 0, or the mcause of the exception. */
uint32_t acc_csr_try_read(uint32_t offset, uint32_t *value);
/** @brief Enable (1) or disable (0) the MAC interrupt on PLIC source 6. */
void acc_irq_enable(int enable);
uint32_t acc_irq_count(void);

/* ---- check groups ------------------------------------------------------------------------------- */
/** @brief MDIO, PHY identity, register access (items 3 and 4). Bench closed. @return 0 when no PHY answers. */
int acc_run_registers(void);
/** @brief Frames, FCS, gap, line rate, DMA, interrupt (items 1, 2, 4). Bench open in loopback. */
void acc_run_loopback(void);
/** @brief Address filter, station address, line and DMA errors (item 5). Bench open in loopback; closes it. */
void acc_run_filter(void);
void acc_run_errors(void);
/** @brief Auto-negotiation, link, traffic with a real partner (items 3 and 5). Bench closed. */
void acc_run_line(void);

#endif /* __ETH_ACCEPTANCE_H__ */
