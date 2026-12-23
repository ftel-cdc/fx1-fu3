/**
 * @file    acc_loopback.c
 * @brief   ETH_ACCEPTANCE: frame format, FCS, gap, line rate (1.x), RMII (2.2-2.4), packet DMA (4.3-4.6).
 * @details The PHY returns every frame (Clause 22 loopback), so TX and RX of the MAC, the RMII pins and the PHY
 *          interface are all in the path. Rates come from the RMON transmit counter and the 100 MHz system clock:
 *          the frames are queued while TX_EN is 0, the CPU takes no part in the measured burst.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "eth_acceptance.h"
#include <stddef.h>

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define LOOP_IN_FLIGHT 32U
#define LOOP_STALL_US 50000U
#define LOOP_BURST 60U
#define LOOP_BURST_FIRST 4U
#define LOOP_BURST_LAST 56U
/* Bursts averaged: the RMON counter is polled, one time stamp is late by up to one poll. */
#define LOOP_REPEAT_LONG 8U
#define LOOP_REPEAT_SHORT 64U
#define LOOP_PREAMBLE_BYTES 8U /* preamble + SFD */
#define LOOP_GAP_DEFAULT 12U
#define LOOP_GAP_LONG 32U
#define LOOP_GAP_ERROR 10U /* 1/100 byte */
#define LOOP_IRQ_FRAMES 16U
#define LOOP_SIZES (ACC_WIRE_MAX_BYTES - ACC_WIRE_MIN_BYTES + 1U)

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct {
    uint32_t slot;        /* time per frame, 1/1000 system clock cycle */
    uint32_t transmitted; /* frames between the time stamps, all bursts */
    uint32_t cycles;      /* time between the time stamps, all bursts */
    uint32_t received;    /* fewest frames the MAC had received by the last time stamp of a burst */
    int ok;               /* every frame of every burst delivered intact */
} loop_burst_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static uint32_t random_state = 0x2026ACCEUL;

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static uint32_t loop_random(uint32_t limit);
static int loop_stream(uint32_t frames, int sweep, uint32_t pieces, uint32_t *octets);
static uint32_t loop_wait_sent(uint32_t base, uint32_t frames, uint32_t *cycles);
static loop_burst_t loop_burst(uint32_t wire_bytes, uint32_t gap, uint32_t repeats);
static void loop_check_mode(void);
static void loop_check_frames(void);
static void loop_check_padding(void);
static void loop_check_address(void);
static void loop_check_rate(void);
static void loop_check_stress(void);
static void loop_check_interrupt(void);
static void loop_note_deviations(void);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc acc_run_loopback */
void acc_run_loopback(void) {
    loop_check_mode();
    loop_check_frames();
    loop_check_padding();
    loop_check_address();
    loop_check_rate();
    loop_check_stress();
    loop_check_interrupt();
    loop_note_deviations();
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static uint32_t loop_random(uint32_t limit) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return (random_state >> 4) % limit;
}

/* Send frames back to back while the earlier ones return; `octets` counts line bytes, FCS included. */
static int loop_stream(uint32_t frames, int sweep, uint32_t pieces, uint32_t *octets) {
    uint32_t sent = 0U;
    uint32_t seen = 0U;
    uint32_t next_poll_ms;
    uint32_t wire_bytes = ACC_WIRE_MIN_BYTES;
    uint32_t offset = 0U;
    uint64_t progress = fx1_mtime();
    *octets = 0U;
    acc_bench_reset();
    while (acc_bench_rx().frames < frames) {
        if (sent < frames && sent - acc_bench_rx().frames < LOOP_IN_FLIGHT &&
            acc_bench_send(acc_mac_board, offset, wire_bytes - ACC_FCS_BYTES - ACC_HEADER_BYTES, pieces, 1) ==
                NEON_OK) {
            *octets += wire_bytes;
            ++sent;
            wire_bytes = ACC_WIRE_MIN_BYTES + (sweep != 0 ? sent % LOOP_SIZES : loop_random(LOOP_SIZES));
            offset = loop_random(1024U);
        }
        (void)neon_eth_process(acc_eth(), &next_poll_ms);
        if (acc_bench_rx().frames != seen) {
            seen = acc_bench_rx().frames;
            progress = fx1_mtime();
        } else if (fx1_mtime() - progress > (uint64_t)LOOP_STALL_US * ACC_CYCLES_PER_US) {
            return 0;
        }
    }
    acc_poll_us(100U);
    return acc_bench_rx().frames == frames && acc_bench_rx().bad == 0U;
}

/* Poll the transmit counter up to `frames`, from the fast memory: the poll period is the error of a time stamp.
 * Returns the count seen and the cycle counter right after it. */
static uint32_t __attribute__((noinline, section(".fast"))) loop_wait_sent(uint32_t base, uint32_t frames,
                                                                           uint32_t *cycles) {
    const uint32_t timeout = LOOP_STALL_US * ACC_CYCLES_PER_US;
    uint32_t start;
    uint32_t now;
    uint32_t sent;
    __asm__ volatile("csrr %0, mcycle" : "=r"(start));
    do {
        sent = fx1_read32(FX1_ETH_CSR_BASE + NEON_FX1_ETH_RMON_TX_PKTS_OFFSET) - base;
        __asm__ volatile("csrr %0, mcycle" : "=r"(now));
    } while (sent < frames && now - start < timeout);
    *cycles = now;
    return sent;
}

static loop_burst_t loop_burst(uint32_t wire_bytes, uint32_t gap, uint32_t repeats) {
    loop_burst_t total = {0};
    total.received = LOOP_BURST;
    total.ok = 1;
    for (uint32_t i = 0U; i < repeats && total.ok != 0; ++i) {
        uint32_t first_time;
        uint32_t last_time;
        acc_bench_reset();
        if (acc_mac_pause_tx() == 0) {
            total.ok = 0;
            break;
        }
        acc_csr_write(NEON_FX1_ETH_IPG_OFFSET, gap);
        const uint32_t queued = acc_bench_queue_block(wire_bytes, LOOP_BURST);
        acc_delay_us(200U); /* the DMA fills the TX FIFO */
        const uint32_t tx_base = ACC_RMON(TX_PKTS);
        const uint32_t rx_base = ACC_RMON(RX_PKTS);
        acc_mac_resume_tx();
        const uint32_t first = loop_wait_sent(tx_base, LOOP_BURST_FIRST, &first_time);
        const uint32_t last = loop_wait_sent(tx_base, LOOP_BURST_LAST, &last_time);
        const uint32_t received = ACC_RMON(RX_PKTS) - rx_base;
        total.received = received < total.received ? received : total.received;
        total.transmitted += last - first;
        total.cycles += last_time - first_time;
        total.ok = queued == LOOP_BURST && last >= LOOP_BURST_LAST &&
                   acc_bench_wait(LOOP_BURST, LOOP_STALL_US) != 0 && acc_bench_rx().bad == 0U;
    }
    if (total.transmitted != 0U) {
        total.slot = (uint32_t)((uint64_t)total.cycles * 1000U / total.transmitted);
    }
    return total;
}

static void loop_check_mode(void) {
    uint16_t bmcr = 0U;
    const uint32_t capability = acc_csr_read(NEON_FX1_ETH_CAP_OFFSET);
    const uint32_t rmii = acc_csr_read(NEON_FX1_ETH_RMII_CFG_OFFSET);
    const neon_status_t status = neon_eth_mdio_read(acc_eth(), acc_phy_address(), ACC_PHY_BMCR, &bmcr);
    acc_record("1.1", "100BASE, full-duplex mode",
               acc_verdict(status == NEON_OK && (capability & 1U) != 0U && (rmii & 1U) != 0U &&
                           (bmcr & ACC_BMCR_100FD) == ACC_BMCR_100FD),
               "ETH_CAP.FULL_DUPLEX=%u, RMII_CFG.SPEED=%u (100M), PHY BMCR 0x%04x", capability & 1U, rmii & 1U,
               (uint32_t)bmcr);
}

/* One frame of every legal size. The octet counters include the FCS, which the software never supplies. */
static void loop_check_frames(void) {
    uint32_t octets;
    const uint32_t tx_octets = ACC_RMON(TX_OCTETS);
    const uint32_t rx_octets = ACC_RMON(RX_OCTETS);
    const uint32_t crc_errors = ACC_RMON(RX_CRC_ALIGN_ERR);
    const int ok = loop_stream(LOOP_SIZES, 1, 1U, &octets);
    const uint32_t tx_delta = ACC_RMON(TX_OCTETS) - tx_octets;
    const uint32_t rx_delta = ACC_RMON(RX_OCTETS) - rx_octets;
    const uint32_t crc_delta = ACC_RMON(RX_CRC_ALIGN_ERR) - crc_errors;
    acc_record("1.2", "Ethernet frame, every size 64-1518 B", acc_verdict(ok),
               "%u/%u frames back, DA/SA/type/payload equal, %u bad", acc_bench_rx().frames, LOOP_SIZES,
               acc_bench_rx().bad);
    acc_record("1.4", "CRC-32 FCS generated and checked",
               acc_verdict(ok && tx_delta == octets && rx_delta == octets && crc_delta == 0U),
               "+4 B FCS on each frame (%u B sent = counted), %u CRC errors", octets, crc_delta);
}

static void loop_check_padding(void) {
    uint32_t good = 0U;
    uint32_t frames = 0U;
    const uint32_t minimum = ACC_RMON(TX_PKTS_64);
    for (uint32_t payload = 0U; ACC_HEADER_BYTES + payload < ACC_WIRE_MIN_BYTES - ACC_FCS_BYTES; ++payload, ++frames) {
        acc_bench_reset();
        if (acc_bench_send(acc_mac_board, payload, payload, 1U, 1) == NEON_OK && acc_bench_wait(1U, 2000U) != 0 &&
            acc_bench_rx().bad == 0U) {
            ++good;
        }
    }
    acc_poll_us(50U);
    const uint32_t delta = ACC_RMON(TX_PKTS_64) - minimum;
    acc_record("1.3", "Short frames padded to 64 bytes", acc_verdict(good == frames && delta == frames),
               "%u/%u frames of 14-59 B sent as 64 B, pad bytes = 0", good, frames);
}

static void loop_check_address(void) {
    const uint32_t low = acc_csr_read(NEON_FX1_ETH_UC_ADDR_L0_OFFSET);
    const uint32_t high = acc_csr_read(NEON_FX1_ETH_UC_ADDR_H0_OFFSET);
    const uint32_t enabled = acc_csr_read(NEON_FX1_ETH_UC_CTRL0_OFFSET);
    uint32_t match = 1U;
    for (uint32_t i = 0U; i < 6U; ++i) {
        const uint32_t octet = i < 4U ? low >> (8U * i) : high >> (8U * (i - 4U));
        match &= (octet & 0xFFU) == acc_mac_board[i] ? 1U : 0U;
    }
    const int delivered = acc_bench_exchange(acc_mac_board, 256U);
    acc_record("1.6", "MAC address", acc_verdict(match != 0U && (enabled & 1U) != 0U && delivered == 1),
               "station %02x:%02x:%02x:%02x:%02x:%02x, frame to it received", (uint32_t)acc_mac_board[0],
               (uint32_t)acc_mac_board[1], (uint32_t)acc_mac_board[2], (uint32_t)acc_mac_board[3],
               (uint32_t)acc_mac_board[4], (uint32_t)acc_mac_board[5]);
}

/* A frame of L bytes takes 8 + L + gap byte times. Two sizes give the byte time (bit rate, RMII clock) apart
 * from the gap; a second gap setting shows that the gap is really what is measured. */
static void loop_check_rate(void) {
    const loop_burst_t full = loop_burst(ACC_WIRE_MAX_BYTES, LOOP_GAP_DEFAULT, LOOP_REPEAT_LONG);
    const loop_burst_t small = loop_burst(ACC_WIRE_MIN_BYTES, LOOP_GAP_DEFAULT, LOOP_REPEAT_SHORT);
    const loop_burst_t wide = loop_burst(ACC_WIRE_MIN_BYTES, LOOP_GAP_LONG, LOOP_REPEAT_SHORT);
    uint32_t floor = 0U;
    if (acc_mac_pause_tx() != 0) {
        acc_csr_write(NEON_FX1_ETH_IPG_OFFSET, 8U); /* below the standard's minimum: the register must keep 12 */
        floor = acc_csr_read(NEON_FX1_ETH_IPG_OFFSET);
        acc_csr_write(NEON_FX1_ETH_IPG_OFFSET, LOOP_GAP_DEFAULT);
        acc_mac_resume_tx();
    }
    if (full.ok == 0 || small.ok == 0 || wide.ok == 0 || full.slot <= small.slot) {
        acc_record("1.5", "Inter-packet gap", ACC_FAIL, "burst incomplete");
        acc_record("1.7", "Full duplex at line rate", ACC_FAIL, "burst incomplete");
        acc_record("2.2", "RMII bit rate and clock", ACC_FAIL, "burst incomplete");
        return;
    }
    const uint32_t span = full.slot - small.slot;
    const uint32_t bytes = ACC_WIRE_MAX_BYTES - ACC_WIRE_MIN_BYTES;
    const uint32_t rate_kbps = (uint32_t)((uint64_t)bytes * 8U * FX1_MTIME_HZ / span);
    /* Gap in 1/100 byte. */
    const uint32_t overhead = 100U * (LOOP_PREAMBLE_BYTES + ACC_WIRE_MIN_BYTES);
    const uint32_t gap = (uint32_t)(((uint64_t)small.slot * 100U * bytes + span / 2U) / span) - overhead;
    const uint32_t gap_long = (uint32_t)(((uint64_t)wide.slot * 100U * bytes + span / 2U) / span) - overhead;
    acc_record("1.5", "Inter-packet gap (96 bit times)",
               acc_verdict(gap + LOOP_GAP_ERROR >= 1200U && gap <= 1200U + LOOP_GAP_ERROR &&
                           gap_long + LOOP_GAP_ERROR >= 3200U && gap_long <= 3200U + LOOP_GAP_ERROR && floor == 12U),
               "measured %u.%02u B (setting 12), %u.%02u B (32), +-0.1; 8 is refused", gap / 100U, gap % 100U,
               gap_long / 100U, gap_long % 100U);
    /* Line bits of the frames (without preamble and gap) that crossed in each direction at the same time. */
    const uint32_t throughput = (uint32_t)((uint64_t)full.transmitted * ACC_WIRE_MAX_BYTES * 8U *
                                           (FX1_MTIME_HZ / 1000U) / full.cycles);
    acc_record("1.7", "Full duplex at line rate",
               acc_verdict(full.received + 3U >= LOOP_BURST_LAST && throughput >= 98000U),
               "TX %u.%02u Mbit/s while RX takes %u of %u frames, 0 lost", throughput / 1000U,
               (throughput % 1000U) / 10U, full.received, LOOP_BURST_LAST);
    acc_record("2.2", "RMII 100 Mbit/s, 50 MHz clock", acc_verdict(rate_kbps >= 99980U && rate_kbps <= 100020U),
               "bit rate %u.%03u Mbit/s -> REF_CLK %u.%03u MHz", rate_kbps / 1000U, rate_kbps % 1000U,
               rate_kbps / 2000U, (rate_kbps / 2U) % 1000U);
}

/* Random sizes and buffer offsets, four descriptors per frame. */
static void loop_check_stress(void) {
    uint32_t octets;
    neon_eth_stats_t before;
    neon_eth_stats_t after;
    const uint32_t crc_errors = ACC_RMON(RX_CRC_ALIGN_ERR);
    (void)neon_eth_get_stats(acc_eth(), &before);
    const int ok = loop_stream(CONFIG_ETH_ACC_STRESS_FRAMES, 0, 3U, &octets);
    (void)neon_eth_get_stats(acc_eth(), &after);
    const uint32_t crc_delta = ACC_RMON(RX_CRC_ALIGN_ERR) - crc_errors;
    const uint32_t dma_errors = after.tx_errors - before.tx_errors + after.rx_errors - before.rx_errors;
    acc_record("2.3", "RMII TXD/RXD data integrity", acc_verdict(ok && crc_delta == 0U),
               "%u random frames, %u Mbit each way, %u bad, %u CRC errors", acc_bench_rx().frames,
               octets / 125000U, acc_bench_rx().bad, crc_delta);
    acc_record("4.3", "TX/RX packets by DMA (AXI4)", acc_verdict(ok && dma_errors == 0U),
               "%u frames in 2-4 buffers, odd offsets, %u ring turns, %u errors", acc_bench_rx().frames,
               acc_bench_rx().frames / ACC_RING, dma_errors);
}

static void loop_check_interrupt(void) {
    uint32_t good = 0U;
    const uint32_t polled = acc_irq_count();
    acc_irq_enable(1);
    acc_poll_us(100U);
    for (uint32_t i = 0U; i < LOOP_IRQ_FRAMES; ++i) {
        acc_bench_reset();
        const uint32_t before = acc_irq_count();
        if (acc_bench_send(acc_mac_board, 0U, 200U, 1U, 1) != NEON_OK) {
            break;
        }
        acc_delay_us(200U); /* nothing but the interrupt handler touches the MAC here */
        if (acc_irq_count() != before && acc_bench_wait(1U, 2000U) != 0 && acc_bench_rx().bad == 0U) {
            ++good;
        }
    }
    const uint32_t taken = acc_irq_count() - polled;
    acc_irq_enable(0);
    acc_record("4.4", "TX/RX interrupt", acc_verdict(polled == 0U && good == LOOP_IRQ_FRAMES),
               "PLIC source 6: %u interrupts for %u frames", taken, LOOP_IRQ_FRAMES);
}

/* Differences between the delivered IP (RTL v1.0.7, MAS/HAS V1.0) and the wording of the specification. */
static void loop_note_deviations(void) {
    acc_record("2.4", "MII", ACC_DEVIATION, "RTL v1.0.7 has RMII only; MII needs an external adapter");
    acc_record("4.5", "APB for control/status registers", ACC_DEVIATION,
               "RTL v1.0.7 has AXI4-Lite, no APB port (MAS 7.6)");
    acc_record("4.6", "AXI4-Stream for TX/RX packets", ACC_DEVIATION,
               "host port is AXI4 DMA; streams are internal (MAS d1)");
}
