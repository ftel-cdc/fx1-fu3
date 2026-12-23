/**
 * @file    acc_errors.c
 * @brief   ETH_ACCEPTANCE: address filter and station address (5.3-5.6), line and DMA errors (5.2, 5.7-5.9).
 * @details Every rejected frame must be counted by the matching RMON counter and must not reach the software;
 *          after each error a normal frame must pass again.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "eth_acceptance.h"
#include <stddef.h>
#include <string.h>

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define FILTER_BROADCAST 1U
#define FILTER_ALL_MULTICAST 2U
#define FILTER_HASH 4U
#define FILTER_UC_STRIDE 0x10U
#define FILTER_UC_ENTRIES 4U
/* Carrier frame of the FCS check: header, 4 tuning bytes, preamble run, SFD, inner frame up to the end. */
#define ERRORS_FCS_ROUNDS 16U
#define ERRORS_FCS_TUNE_AT ACC_HEADER_BYTES
#define ERRORS_FCS_RUN_AT (ERRORS_FCS_TUNE_AT + 4U)
#define ERRORS_FCS_INNER_AT 1002U
#define ERRORS_FCS_BUSY_TIMEOUT_US 200U
#define ERRORS_CRC_POLYNOMIAL 0xEDB88320UL
#define ERRORS_CRC_PRESET 0xFFFFFFFFUL
#define ERRORS_RUNT_LIMIT 128U
#define ERRORS_GIANT_LIMIT 1000U
#define ERRORS_TX_LIMIT 512U
#define ERRORS_OVERLOAD_FRAMES 100U
#define ERRORS_STOP_US 20000U

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static const uint8_t broadcast[6] = {0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU};
static const uint8_t group_mdns[6] = {0x01U, 0x00U, 0x5EU, 0x00U, 0x00U, 0xFBU};
static const uint8_t group_ptp[6] = {0x01U, 0x1BU, 0x19U, 0x00U, 0x00U, 0x00U};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static uint32_t errors_crc(uint32_t state, const uint8_t *data, uint32_t size_bytes);
static uint32_t errors_crc_back(uint32_t state, uint8_t octet);
static uint32_t errors_hash(const uint8_t address[6]);
static void errors_set_filter(uint32_t control, uint32_t hash_low, uint32_t hash_high);
static void errors_set_unicast(uint32_t entry, const uint8_t address[6], uint32_t enable);
static void errors_check_unicast(void);
static void errors_check_broadcast(void);
static void errors_check_multicast(void);
static void errors_check_station_change(void);
static uint32_t errors_fcs_tuning(const uint8_t *carrier);
static int errors_fcs_frame(uint8_t *carrier, uint32_t tuning, int valid);
static void errors_check_fcs(void);
static void errors_check_length(void);
static void errors_check_tx_oversize(void);
static void errors_check_overload(void);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc acc_run_filter */
void acc_run_filter(void) {
    errors_check_unicast();
    errors_check_broadcast();
    errors_check_multicast();
    errors_check_station_change();
}

/** @copydoc acc_run_errors */
void acc_run_errors(void) {
    errors_check_fcs();
    errors_check_length();
    errors_check_overload();
    errors_check_tx_oversize();
    (void)acc_bench_close();
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* CRC-32 register of IEEE 802.3 (reflected), without the final inversion. */
static uint32_t errors_crc(uint32_t state, const uint8_t *data, uint32_t size_bytes) {
    for (uint32_t i = 0U; i < size_bytes; ++i) {
        state ^= data[i];
        for (uint32_t bit = 0U; bit < 8U; ++bit) {
            state = (state >> 1) ^ ((state & 1U) != 0U ? ERRORS_CRC_POLYNOMIAL : 0U);
        }
    }
    return state;
}

/* The register before `octet`, given the register after it. */
static uint32_t errors_crc_back(uint32_t state, uint8_t octet) {
    for (uint32_t bit = 0U; bit < 8U; ++bit) {
        state = (state & 0x80000000UL) != 0U ? ((state ^ ERRORS_CRC_POLYNOMIAL) << 1) | 1U : state << 1;
    }
    return state ^ octet;
}

/* Index of the multicast hash table (CSR workbook, ETH_HASH_L): crc32_le(~0, da, 6) >> 26. */
static uint32_t errors_hash(const uint8_t address[6]) {
    return errors_crc(ERRORS_CRC_PRESET, address, 6U) >> 26;
}

static void errors_set_filter(uint32_t control, uint32_t hash_low, uint32_t hash_high) {
    (void)acc_mac_pause_rx();
    acc_csr_write(NEON_FX1_ETH_FILT_CTRL_OFFSET, control);
    acc_csr_write(NEON_FX1_ETH_HASH_L_OFFSET, hash_low);
    acc_csr_write(NEON_FX1_ETH_HASH_H_OFFSET, hash_high);
    acc_mac_resume_rx();
}

static void errors_set_unicast(uint32_t entry, const uint8_t address[6], uint32_t enable) {
    const uint32_t bank = entry * FILTER_UC_STRIDE;
    (void)acc_mac_pause_rx();
    acc_csr_write(NEON_FX1_ETH_UC_ADDR_L0_OFFSET + bank, (uint32_t)address[0] | (uint32_t)address[1] << 8 |
                                                             (uint32_t)address[2] << 16 | (uint32_t)address[3] << 24);
    acc_csr_write(NEON_FX1_ETH_UC_ADDR_H0_OFFSET + bank, (uint32_t)address[4] | (uint32_t)address[5] << 8);
    acc_csr_write(NEON_FX1_ETH_UC_CTRL0_OFFSET + bank, enable);
    acc_mac_resume_rx();
}

static void errors_check_unicast(void) {
    const uint32_t filtered = ACC_RMON(RX_FILTER_DROP);
    uint32_t accepted = 0U;
    uint32_t dropped = 0U;
    uint8_t address[6] = {0x02U, 0x00U, 0x46U, 0x58U, 0x31U, 0x40U};
    accepted += acc_bench_exchange(acc_mac_board, 200U) == 1 ? 1U : 0U;
    dropped += acc_bench_exchange(acc_mac_other, 200U) == 0 ? 1U : 0U;
    for (uint32_t entry = 1U; entry < FILTER_UC_ENTRIES; ++entry) {
        address[5] = (uint8_t)(0x40U + entry);
        dropped += acc_bench_exchange(address, 200U) == 0 ? 1U : 0U;
        errors_set_unicast(entry, address, 1U);
        accepted += acc_bench_exchange(address, 200U) == 1 ? 1U : 0U;
        errors_set_unicast(entry, address, 0U);
        dropped += acc_bench_exchange(address, 200U) == 0 ? 1U : 0U;
    }
    const uint32_t counted = ACC_RMON(RX_FILTER_DROP) - filtered;
    acc_record("5.3", "Unicast filter, 4 addresses",
               acc_verdict(accepted == FILTER_UC_ENTRIES && dropped == 7U && counted == dropped),
               "%u/%u own addresses pass, %u/7 foreign dropped, counter +%u", accepted, FILTER_UC_ENTRIES, dropped,
               counted);
}

static void errors_check_broadcast(void) {
    errors_set_filter(FILTER_BROADCAST, 0U, 0U);
    const int on = acc_bench_exchange(broadcast, 200U);
    errors_set_filter(0U, 0U, 0U);
    const int off = acc_bench_exchange(broadcast, 200U);
    errors_set_filter(FILTER_BROADCAST, 0U, 0U);
    acc_record("5.4", "Broadcast filter", acc_verdict(on == 1 && off == 0), "enabled: %s, disabled: %s",
               on == 1 ? "received" : "LOST", off == 0 ? "dropped" : "RECEIVED");
}

static void errors_check_multicast(void) {
    const uint32_t index = errors_hash(group_mdns);
    const uint32_t other = errors_hash(group_ptp);
    const uint32_t low = index < 32U ? 1UL << index : 0U;
    const uint32_t high = index < 32U ? 0U : 1UL << (index - 32U);
    errors_set_filter(FILTER_BROADCAST, low, high);
    const int disabled = acc_bench_exchange(group_mdns, 200U);
    errors_set_filter(FILTER_BROADCAST | FILTER_HASH, low, high);
    const int hit = acc_bench_exchange(group_mdns, 200U);
    const int miss = acc_bench_exchange(group_ptp, 200U);
    errors_set_filter(FILTER_BROADCAST | FILTER_ALL_MULTICAST, 0U, 0U);
    const int all = acc_bench_exchange(group_ptp, 200U);
    errors_set_filter(FILTER_BROADCAST, 0U, 0U);
    acc_record("5.5", "Multicast filter, 64-bit hash",
               acc_verdict(index != other && disabled == 0 && hit == 1 && miss == 0 && all == 1),
               "hash bit %u: %s, other group %s, all-multicast %s", index, hit == 1 ? "received" : "LOST",
               miss == 0 ? "dropped" : "RECEIVED", all == 1 ? "received" : "LOST");
}

/* Restart the MAC with another station address: the new one passes, the old one is foreign now. */
static void errors_check_station_change(void) {
    int renewed = -1;
    int former = -1;
    if (acc_bench_close() == NEON_OK && acc_bench_open_loopback(acc_mac_other) == NEON_OK) {
        renewed = acc_bench_exchange(acc_mac_other, 300U);
        former = acc_bench_exchange(acc_mac_board, 300U);
    }
    acc_record("5.6", "Configurable MAC address", acc_verdict(renewed == 1 && former == 0),
               "changed to ..:%02x: new %s, old ..:%02x %s", (uint32_t)acc_mac_other[5],
               renewed == 1 ? "received" : "LOST", (uint32_t)acc_mac_board[5], former == 0 ? "dropped" : "NOT dropped");
    (void)acc_bench_close();
}

/*
 * FCS check. The MAC always appends a correct FCS, so a wrong one is made like this: a 1518-byte carrier frame
 * holds a run of preamble bytes, an SFD and a complete inner frame at its end. RX_EN is cleared and set again
 * while the run is on the line: the receiver drops the carrier, takes the rest of the run for a preamble and
 * receives the inner frame, whose last four bytes are the FCS of the carrier. Four tuning bytes ahead of the run
 * decide whether the CRC register equals its preset at the inner frame: then that FCS is also right for the inner
 * frame, with any other tuning it is wrong. Both cases send the same inner frame; only the FCS differs.
 */
static uint32_t errors_fcs_tuning(const uint8_t *carrier) {
    uint32_t state = ERRORS_CRC_PRESET;
    for (uint32_t i = ERRORS_FCS_INNER_AT; i > ERRORS_FCS_RUN_AT; --i) {
        state = errors_crc_back(state, carrier[i - 1U]);
    }
    for (uint32_t i = 0U; i < 4U; ++i) {
        state = errors_crc_back(state, 0U);
    }
    return state ^ errors_crc(ERRORS_CRC_PRESET, carrier, ERRORS_FCS_TUNE_AT);
}

/* 1: the inner frame was delivered intact, 0: nothing was delivered, -1: anything else. */
static int errors_fcs_frame(uint8_t *carrier, uint32_t tuning, int valid) {
    for (uint32_t i = 0U; i < 4U; ++i) {
        carrier[ERRORS_FCS_TUNE_AT + i] = (uint8_t)(tuning >> (8U * i));
    }
    acc_bench_reset();
    if (acc_bench_send_carrier(ERRORS_FCS_INNER_AT, valid) != NEON_OK) {
        return -1;
    }
    const uint64_t deadline = fx1_mtime() + ERRORS_FCS_BUSY_TIMEOUT_US * ACC_CYCLES_PER_US;
    while ((acc_csr_read(NEON_FX1_ETH_STATUS_OFFSET) & NEON_FX1_ETH_STATUS_RX_BUSY_MASK) == 0U) {
        if (fx1_mtime() >= deadline) {
            return -1;
        }
    }
    acc_delay_us(5U); /* past the header of the carrier, into the preamble run (80 us long) */
    acc_csr_write(NEON_FX1_ETH_RX_MAC_CFG_OFFSET, 0U);
    acc_delay_us(2U);
    acc_csr_write(NEON_FX1_ETH_RX_MAC_CFG_OFFSET, 1U);
    acc_poll_us(300U);
    const acc_rx_t rx = acc_bench_rx();
    if (rx.frames == 0U) {
        return 0;
    }
    return rx.frames == 1U && rx.bad == 0U ? 1 : -1;
}

static void errors_check_fcs(void) {
    uint8_t *carrier = acc_bench_carrier();
    uint32_t accepted = 0U;
    uint32_t dropped = 0U;
    memset(&carrier[ERRORS_FCS_RUN_AT], 0x55, ERRORS_FCS_INNER_AT - 1U - ERRORS_FCS_RUN_AT);
    carrier[ERRORS_FCS_INNER_AT - 1U] = 0xD5U;
    const uint32_t tuning = errors_fcs_tuning(carrier);
    const uint32_t before = ACC_RMON(RX_CRC_ALIGN_ERR);
    for (uint32_t i = 0U; i < ERRORS_FCS_ROUNDS; ++i) {
        accepted += errors_fcs_frame(carrier, tuning, 1) == 1 ? 1U : 0U;
    }
    const uint32_t valid_errors = ACC_RMON(RX_CRC_ALIGN_ERR) - before;
    for (uint32_t i = 0U; i < ERRORS_FCS_ROUNDS; ++i) {
        dropped += errors_fcs_frame(carrier, tuning ^ (1UL << (2U * i)), 0) == 0 ? 1U : 0U;
    }
    const uint32_t errors = ACC_RMON(RX_CRC_ALIGN_ERR) - before - valid_errors;
    const int next = acc_bench_exchange(acc_mac_board, 400U);
    acc_record("5.2", "CRC check: wrong FCS is dropped",
               acc_verdict(accepted == ERRORS_FCS_ROUNDS && valid_errors == 0U && dropped == ERRORS_FCS_ROUNDS &&
                           errors == ERRORS_FCS_ROUNDS && next == 1),
               "right FCS %u/%u received, wrong FCS %u/%u dropped, +%u CRC errors", accepted, ERRORS_FCS_ROUNDS,
               dropped, ERRORS_FCS_ROUNDS, errors);
}

static void errors_check_length(void) {
    const uint32_t undersize = ACC_RMON(RX_UNDERSIZE);
    const uint32_t oversize = ACC_RMON(RX_OVERSIZE);
    (void)acc_mac_pause_rx();
    acc_csr_write(NEON_FX1_ETH_RX_MIN_FRAME_OFFSET, ERRORS_RUNT_LIMIT);
    acc_csr_write(NEON_FX1_ETH_RX_MAX_FRAME_OFFSET, ERRORS_GIANT_LIMIT);
    acc_mac_resume_rx();
    const int runt = acc_bench_exchange(acc_mac_board, ERRORS_RUNT_LIMIT - 1U);
    const int smallest = acc_bench_exchange(acc_mac_board, ERRORS_RUNT_LIMIT);
    const int largest = acc_bench_exchange(acc_mac_board, ERRORS_GIANT_LIMIT);
    const int giant = acc_bench_exchange(acc_mac_board, ERRORS_GIANT_LIMIT + 1U);
    (void)acc_mac_pause_rx();
    acc_csr_write(NEON_FX1_ETH_RX_MIN_FRAME_OFFSET, ACC_WIRE_MIN_BYTES);
    acc_csr_write(NEON_FX1_ETH_RX_MAX_FRAME_OFFSET, ACC_WIRE_MAX_BYTES);
    acc_mac_resume_rx();
    const uint32_t undersize_delta = ACC_RMON(RX_UNDERSIZE) - undersize;
    const uint32_t oversize_delta = ACC_RMON(RX_OVERSIZE) - oversize;
    acc_record("5.7", "Too short / too long frame dropped",
               acc_verdict(runt == 0 && smallest == 1 && largest == 1 && giant == 0 && undersize_delta == 1U &&
                           oversize_delta == 1U),
               "limits %u-%u B: %u and %u B pass, %u and %u B dropped", ERRORS_RUNT_LIMIT, ERRORS_GIANT_LIMIT,
               ERRORS_RUNT_LIMIT, ERRORS_GIANT_LIMIT, ERRORS_RUNT_LIMIT - 1U, ERRORS_GIANT_LIMIT + 1U);
}

/* The DMA abandons a frame longer than ETH_TX_MAX_FRAME; the register opens only while the MAC is stopped. */
static void errors_check_tx_oversize(void) {
    neon_eth_stats_t before = {0};
    neon_eth_stats_t after = {0};
    int refused = -1;
    int next = -1;
    uint32_t counted = 0U;
    if (neon_eth_stop(acc_eth(), ERRORS_STOP_US) == NEON_OK) {
        acc_csr_write(NEON_FX1_ETH_TX_MAX_FRAME_OFFSET, ERRORS_TX_LIMIT);
        if (neon_eth_start(acc_eth()) == NEON_OK) {
            const uint32_t oversize = ACC_RMON(TX_OVERSIZE);
            (void)neon_eth_get_stats(acc_eth(), &before);
            refused = acc_bench_exchange(acc_mac_board, ERRORS_TX_LIMIT + 1U);
            (void)neon_eth_get_stats(acc_eth(), &after);
            counted = ACC_RMON(TX_OVERSIZE) - oversize;
            next = acc_bench_exchange(acc_mac_board, ERRORS_TX_LIMIT);
        }
        if (neon_eth_stop(acc_eth(), ERRORS_STOP_US) == NEON_OK) {
            acc_csr_write(NEON_FX1_ETH_TX_MAX_FRAME_OFFSET, ACC_WIRE_MAX_BYTES);
            (void)neon_eth_start(acc_eth());
        }
    }
    acc_record("5.8", "Oversize TX refused, DMA recovers",
               acc_verdict(refused == 0 && counted == 1U && after.tx_errors - before.tx_errors == 1U && next == 1),
               "limit %u B: %u B not sent, error reported, next frame OK", ERRORS_TX_LIMIT, ERRORS_TX_LIMIT + 1U);
}

/* The software takes nothing from the RX ring during a burst longer than the ring: the rest is dropped and
 * counted, the frames in the ring are intact and reception goes on. */
static void errors_check_overload(void) {
    const uint32_t dropped = ACC_RMON(RX_DROP_EVENTS);
    acc_bench_reset();
    uint32_t queued = 0U;
    const uint64_t deadline = fx1_mtime() + 100000ULL * ACC_CYCLES_PER_US;
    while (queued < ERRORS_OVERLOAD_FRAMES && fx1_mtime() < deadline) {
        queued += acc_bench_queue_block(ACC_WIRE_MIN_BYTES, ERRORS_OVERLOAD_FRAMES - queued);
    }
    acc_delay_us(2000U);
    const uint32_t delta = ACC_RMON(RX_DROP_EVENTS) - dropped;
    acc_poll_us(2000U);
    const acc_rx_t kept = acc_bench_rx();
    const int next = acc_bench_exchange(acc_mac_board, 500U);
    acc_record("5.9", "RX overload: drop, count, recover",
               acc_verdict(queued == ERRORS_OVERLOAD_FRAMES && delta != 0U && kept.bad == 0U &&
                           kept.frames + delta == queued && next == 1),
               "%u frames, ring of %u not served: %u kept, %u dropped", queued, ACC_RING, kept.frames, delta);
}
