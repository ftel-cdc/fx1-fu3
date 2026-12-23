/**
 * @file    acc_bench.c
 * @brief   ETH_ACCEPTANCE: MAC test bench on top of the neon_eth driver.
 * @details Frames are sent without a copy from .eth_dma (memory the MAC reaches on every FPGA image) and each
 *          frame that must come back is compared byte by byte. The registers the driver has no API for (filter,
 *          gap, length limits) are written here within the windows of the CSR workbook: RX_EN / TX_EN off and the
 *          MAC idle.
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
#define BENCH_POOL_BYTES 2560U
/* Header slots: more than the frames that can be on their way (TX ring + RX ring). */
#define BENCH_SLOTS 256U
#define BENCH_MAC_IDLE_TIMEOUT_US 3000U
#define BENCH_LOOP_TIMEOUT_MS 5000U
#define BENCH_LOOP_TRY_US 2000U
#define BENCH_EXCHANGE_TIMEOUT_US 2000U
#define BENCH_MDIO_TIMEOUT_US 200U
/* IEEE 802 local experimental EtherType. */
#define BENCH_ETHERTYPE_HIGH 0x88U
#define BENCH_ETHERTYPE_LOW 0xB5U

#define BENCH_MDIO_FLAGS                                                                                             \
    (NEON_FX1_ETH_MDIO_STAT_DONE_MASK | NEON_FX1_ETH_MDIO_STAT_NO_RESPONSE_MASK |                                    \
     NEON_FX1_ETH_MDIO_STAT_START_WHILE_BUSY_MASK)

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/* Memory read by the MAC's DMA. NOLOAD: filled by bench_prepare(). */
typedef struct {
    uint8_t header[BENCH_SLOTS][16];
    uint8_t pool[BENCH_POOL_BYTES];
    uint8_t block[1600];
} bench_dma_t;

typedef struct {
    const uint8_t *header;
    const uint8_t *payload;
    uint32_t payload_bytes;
} bench_expected_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static bench_dma_t dma __attribute__((section(".eth_dma"), aligned(64)));
static bench_expected_t expected[BENCH_SLOTS];
static uint32_t expected_head;
static uint32_t expected_tail;
static uint32_t slot_next;
static uint32_t pool_ready;
static acc_rx_t received;
static neon_eth_handle_t *eth;
static acc_line_handler_t line_handler;
static uint32_t phy_address;
static uint8_t station[6]; /* address of the running MAC */

const uint8_t acc_mac_board[6] = {0x02U, 0x00U, 0x46U, 0x58U, 0x31U, 0x01U};
const uint8_t acc_mac_other[6] = {0x02U, 0x00U, 0x46U, 0x58U, 0x31U, 0xA5U};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void bench_prepare(void);
static neon_status_t bench_open(const uint8_t mac[6], uint32_t loopback);
static void bench_receive(void *context, const uint8_t *frame, uint32_t size_bytes, uint32_t status);
static int bench_frame_matches(const bench_expected_t *want, const uint8_t *frame, uint32_t size_bytes);
static void bench_header(uint8_t *header, const uint8_t destination[6]);
static int bench_mac_pause(uint32_t config_offset, uint32_t busy_mask);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc acc_csr_read */
uint32_t acc_csr_read(uint32_t offset) {
    return fx1_read32(FX1_ETH_CSR_BASE + offset);
}

/** @copydoc acc_csr_write */
void acc_csr_write(uint32_t offset, uint32_t value) {
    fx1_write32(FX1_ETH_CSR_BASE + offset, value);
}

/** @copydoc acc_delay_us */
void acc_delay_us(uint32_t time_us) {
    const uint64_t end = fx1_mtime() + (uint64_t)time_us * ACC_CYCLES_PER_US;
    while (fx1_mtime() < end) {
    }
}

/** @copydoc acc_poll_us */
void acc_poll_us(uint32_t time_us) {
    const uint64_t end = fx1_mtime() + (uint64_t)time_us * ACC_CYCLES_PER_US;
    uint32_t next_poll_ms;
    do {
        (void)neon_eth_process(eth, &next_poll_ms);
    } while (fx1_mtime() < end);
}

/** @copydoc acc_eth */
neon_eth_handle_t *acc_eth(void) {
    return eth;
}

/** @copydoc acc_bench_open_loopback */
neon_status_t acc_bench_open_loopback(const uint8_t mac[6]) {
    line_handler = NULL;
    neon_status_t status = bench_open(mac, 1U);
    return status == NEON_OK ? acc_bench_sync() : status;
}

/** @copydoc acc_bench_open_line */
neon_status_t acc_bench_open_line(const uint8_t mac[6], acc_line_handler_t handler) {
    line_handler = handler;
    return bench_open(mac, 0U);
}

/** @copydoc acc_bench_close */
neon_status_t acc_bench_close(void) {
    neon_status_t status = neon_eth_stop(eth, 20000U);
    return status == NEON_OK ? neon_eth_deinit(eth) : status;
}

/** @copydoc acc_bench_restore_registers */
void acc_bench_restore_registers(void) {
    acc_csr_write(NEON_FX1_ETH_RX_MAX_FRAME_OFFSET, ACC_WIRE_MAX_BYTES);
    acc_csr_write(NEON_FX1_ETH_RX_MIN_FRAME_OFFSET, ACC_WIRE_MIN_BYTES);
    acc_csr_write(NEON_FX1_ETH_FILT_CTRL_OFFSET, 1U);
    acc_csr_write(NEON_FX1_ETH_HASH_L_OFFSET, 0U);
    acc_csr_write(NEON_FX1_ETH_HASH_H_OFFSET, 0U);
    acc_csr_write(NEON_FX1_ETH_UC_CTRL1_OFFSET, 0U);
    acc_csr_write(NEON_FX1_ETH_UC_CTRL2_OFFSET, 0U);
    acc_csr_write(NEON_FX1_ETH_UC_CTRL3_OFFSET, 0U);
    acc_csr_write(NEON_FX1_ETH_IPG_OFFSET, 12U);
    acc_csr_write(NEON_FX1_ETH_TX_MAX_FRAME_OFFSET, ACC_WIRE_MAX_BYTES);
    acc_csr_write(NEON_FX1_ETH_TX_MIN_FRAME_OFFSET, ACC_WIRE_MIN_BYTES);
}

/** @copydoc acc_bench_sync */
neon_status_t acc_bench_sync(void) {
    const uint64_t end = fx1_mtime() + (uint64_t)BENCH_LOOP_TIMEOUT_MS * 1000U * ACC_CYCLES_PER_US;
    while (fx1_mtime() < end) {
        acc_bench_reset();
        if (acc_bench_send(station, 0U, 100U, 1U, 1) == NEON_OK &&
            acc_bench_wait(1U, BENCH_LOOP_TRY_US) != 0 && received.bad == 0U) {
            acc_poll_us(1000U);
            acc_bench_reset();
            return NEON_OK;
        }
    }
    acc_bench_reset();
    return NEON_TIMEOUT;
}

/** @copydoc acc_bench_reset */
void acc_bench_reset(void) {
    expected_tail = expected_head;
    received.frames = 0U;
    received.bad = 0U;
}

/** @copydoc acc_bench_rx */
acc_rx_t acc_bench_rx(void) {
    return received;
}

/** @copydoc acc_bench_wait */
int acc_bench_wait(uint32_t frames, uint32_t timeout_us) {
    const uint64_t end = fx1_mtime() + (uint64_t)timeout_us * ACC_CYCLES_PER_US;
    uint32_t next_poll_ms;
    while (received.frames < frames) {
        (void)neon_eth_process(eth, &next_poll_ms);
        if (fx1_mtime() >= end) {
            return received.frames >= frames ? 1 : 0;
        }
    }
    return 1;
}

/** @copydoc acc_bench_send */
neon_status_t acc_bench_send(const uint8_t destination[6], uint32_t payload_offset, uint32_t payload_bytes,
                             uint32_t pieces, int expect) {
    uint8_t *header = dma.header[slot_next % BENCH_SLOTS];
    const uint8_t *payload = &dma.pool[payload_offset];
    neon_eth_segment_t segments[NEON_ETH_TX_REF_SEGMENTS_MAX];
    uint32_t count = 0U;
    uint32_t ticket;
    bench_header(header, destination);
    segments[count].data = header;
    segments[count++].size_bytes = ACC_HEADER_BYTES;
    if (payload_bytes >= 64U && pieces > 1U) {
        /* Cuts at odd offsets: every byte lane of the DMA read path. */
        uint32_t at = 0U;
        for (uint32_t piece = 1U; piece < pieces; ++piece) {
            const uint32_t cut = (payload_bytes / pieces) | 1U;
            segments[count].data = &payload[at];
            segments[count++].size_bytes = cut;
            at += cut;
        }
        segments[count].data = &payload[at];
        segments[count++].size_bytes = payload_bytes - at;
    } else if (payload_bytes != 0U) {
        segments[count].data = payload;
        segments[count++].size_bytes = payload_bytes;
    }
    if (expect != 0) {
        /* Before the doorbell: the frame may be back before transmit_ref returns. */
        bench_expected_t *want = &expected[expected_head % BENCH_SLOTS];
        want->header = header;
        want->payload = payload;
        want->payload_bytes = payload_bytes;
        ++expected_head;
    }
    neon_status_t status = neon_eth_transmit_ref(eth, segments, count, &ticket);
    if (status == NEON_OK) {
        ++slot_next;
    } else if (expect != 0) {
        --expected_head;
    }
    return status;
}

/** @copydoc acc_bench_exchange */
int acc_bench_exchange(const uint8_t destination[6], uint32_t wire_bytes) {
    acc_bench_reset();
    if (acc_bench_send(destination, slot_next % 512U, wire_bytes - ACC_FCS_BYTES - ACC_HEADER_BYTES, 1U, 1) !=
        NEON_OK) {
        return -1;
    }
    (void)acc_bench_wait(1U, BENCH_EXCHANGE_TIMEOUT_US);
    const acc_rx_t result = received;
    acc_bench_reset();
    if (result.frames == 0U) {
        return 0;
    }
    return result.bad == 0U ? 1 : -1;
}

/** @copydoc acc_bench_queue_block */
uint32_t acc_bench_queue_block(uint32_t wire_bytes, uint32_t count) {
    const uint32_t frame_bytes = wire_bytes - ACC_FCS_BYTES;
    bench_header(dma.block, station);
    memcpy(&dma.block[ACC_HEADER_BYTES], dma.pool, frame_bytes - ACC_HEADER_BYTES);
    fx1_dma_prepare(dma.block, frame_bytes, FX1_DMA_TO_DEVICE);
    const neon_eth_segment_t segment = {dma.block, frame_bytes};
    uint32_t queued = 0U;
    for (; queued < count; ++queued) {
        uint32_t ticket;
        bench_expected_t *want = &expected[expected_head % BENCH_SLOTS];
        want->header = dma.block;
        want->payload = &dma.block[ACC_HEADER_BYTES];
        want->payload_bytes = frame_bytes - ACC_HEADER_BYTES;
        ++expected_head;
        if (neon_eth_transmit_ref(eth, &segment, 1U, &ticket) != NEON_OK) {
            --expected_head;
            break;
        }
    }
    return queued;
}

/** @copydoc acc_bench_carrier */
uint8_t *acc_bench_carrier(void) {
    bench_header(dma.block, station);
    memcpy(&dma.block[ACC_HEADER_BYTES], dma.pool, NEON_ETH_FRAME_MAX_BYTES - ACC_HEADER_BYTES);
    return dma.block;
}

/** @copydoc acc_bench_send_carrier */
neon_status_t acc_bench_send_carrier(uint32_t inner_at, int expect) {
    const neon_eth_segment_t segment = {dma.block, NEON_ETH_FRAME_MAX_BYTES};
    uint32_t ticket;
    bench_header(&dma.block[inner_at], station);
    if (expect != 0) {
        bench_expected_t *want = &expected[expected_head % BENCH_SLOTS];
        want->header = &dma.block[inner_at];
        want->payload = &dma.block[inner_at + ACC_HEADER_BYTES];
        want->payload_bytes = NEON_ETH_FRAME_MAX_BYTES - inner_at - ACC_HEADER_BYTES;
        ++expected_head;
    }
    fx1_dma_prepare(dma.block, NEON_ETH_FRAME_MAX_BYTES, FX1_DMA_TO_DEVICE);
    return neon_eth_transmit_ref(eth, &segment, 1U, &ticket);
}

/** @copydoc acc_mac_pause_rx */
int acc_mac_pause_rx(void) {
    return bench_mac_pause(NEON_FX1_ETH_RX_MAC_CFG_OFFSET, NEON_FX1_ETH_STATUS_RX_BUSY_MASK);
}

/** @copydoc acc_mac_resume_rx */
void acc_mac_resume_rx(void) {
    acc_csr_write(NEON_FX1_ETH_RX_MAC_CFG_OFFSET, 1U);
    acc_delay_us(5U); /* the configuration crosses into the 50 MHz domain */
}

/** @copydoc acc_mac_pause_tx */
int acc_mac_pause_tx(void) {
    return bench_mac_pause(NEON_FX1_ETH_TX_MAC_CFG_OFFSET, NEON_FX1_ETH_STATUS_TX_BUSY_MASK);
}

/** @copydoc acc_mac_resume_tx */
void acc_mac_resume_tx(void) {
    acc_csr_write(NEON_FX1_ETH_TX_MAC_CFG_OFFSET, 1U);
}

/** @copydoc acc_mdio_start_write */
void acc_mdio_start_write(uint32_t reg, uint16_t value) {
    const uint32_t divider = acc_csr_read(NEON_FX1_ETH_MDIO_CTRL_OFFSET) & NEON_FX1_ETH_MDIO_CTRL_CLK_DIV_MASK;
    acc_csr_write(NEON_FX1_ETH_MDIO_STAT_OFFSET, BENCH_MDIO_FLAGS);
    acc_csr_write(NEON_FX1_ETH_MDIO_DATA_OFFSET, value);
    acc_csr_write(NEON_FX1_ETH_MDIO_CTRL_OFFSET,
                  divider | (phy_address << NEON_FX1_ETH_MDIO_CTRL_PHYAD_SHIFT) |
                      (reg << NEON_FX1_ETH_MDIO_CTRL_REGAD_SHIFT) | NEON_FX1_ETH_MDIO_CTRL_OP_MASK |
                      NEON_FX1_ETH_MDIO_CTRL_START_MASK);
}

/** @copydoc acc_mdio_finish */
void acc_mdio_finish(void) {
    const uint64_t end = fx1_mtime() + (uint64_t)BENCH_MDIO_TIMEOUT_US * ACC_CYCLES_PER_US;
    while ((acc_csr_read(NEON_FX1_ETH_MDIO_STAT_OFFSET) & NEON_FX1_ETH_MDIO_STAT_DONE_MASK) == 0U &&
           fx1_mtime() < end) {
    }
    acc_csr_write(NEON_FX1_ETH_MDIO_STAT_OFFSET, BENCH_MDIO_FLAGS);
}

/** @copydoc acc_phy_address */
uint32_t acc_phy_address(void) {
    return phy_address;
}

/** @copydoc acc_phy_set_address */
void acc_phy_set_address(uint32_t address) {
    phy_address = address;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* xorshift32 payload: no repeating pattern on the 2-bit RMII lanes. */
static void bench_prepare(void) {
    uint32_t state = 0x46583145UL;
    for (uint32_t i = 0U; i < BENCH_POOL_BYTES; ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        dma.pool[i] = (uint8_t)(state >> 11);
    }
    fx1_dma_prepare(dma.pool, BENCH_POOL_BYTES, FX1_DMA_TO_DEVICE);
    pool_ready = 1U;
}

static neon_status_t bench_open(const uint8_t mac[6], uint32_t loopback) {
    neon_eth_config_t config;
    if (pool_ready == 0U) {
        bench_prepare();
    }
    neon_status_t status = neon_eth_init(&eth, NEON_ETH0);
    if (status == NEON_OK) {
        status = neon_eth_get_default_config(&config);
    }
    if (status != NEON_OK) {
        return status;
    }
    memcpy(config.mac_address, mac, sizeof(config.mac_address));
    memcpy(station, mac, sizeof(station));
    config.speed_mbps = 100U;
    config.autonegotiation = loopback != 0U ? 0U : 1U;
    config.phy_loopback = loopback;
    acc_bench_reset();
    status = neon_eth_set_config(eth, &config);
    if (status == NEON_OK) {
        status = neon_eth_register_callback(eth, bench_receive, NULL);
    }
    return status == NEON_OK ? neon_eth_start(eth) : status;
}

static void bench_receive(void *context, const uint8_t *frame, uint32_t size_bytes, uint32_t status) {
    (void)context;
    ++received.frames;
    if ((status & NEON_ETH_RX_STATUS_ERROR_MASK) != 0U) {
        ++received.bad;
        return;
    }
    if (line_handler != NULL) {
        line_handler(frame, size_bytes);
        return;
    }
    if (expected_tail == expected_head) {
        ++received.bad;
        return;
    }
    if (bench_frame_matches(&expected[expected_tail % BENCH_SLOTS], frame, size_bytes) == 0) {
        ++received.bad;
    }
    ++expected_tail;
}

/* DA, SA, EtherType, payload, then zeros up to the 60 bytes the MAC pads to. */
static int bench_frame_matches(const bench_expected_t *want, const uint8_t *frame, uint32_t size_bytes) {
    const uint32_t sent = ACC_HEADER_BYTES + want->payload_bytes;
    const uint32_t minimum = ACC_WIRE_MIN_BYTES - ACC_FCS_BYTES;
    if (size_bytes != (sent < minimum ? minimum : sent) || memcmp(frame, want->header, ACC_HEADER_BYTES) != 0 ||
        memcmp(&frame[ACC_HEADER_BYTES], want->payload, want->payload_bytes) != 0) {
        return 0;
    }
    for (uint32_t i = sent; i < size_bytes; ++i) {
        if (frame[i] != 0U) {
            return 0;
        }
    }
    return 1;
}

static void bench_header(uint8_t *header, const uint8_t destination[6]) {
    memcpy(header, destination, 6U);
    memcpy(&header[6], station, 6U);
    header[12] = BENCH_ETHERTYPE_HIGH;
    header[13] = BENCH_ETHERTYPE_LOW;
    fx1_dma_prepare(header, ACC_HEADER_BYTES, FX1_DMA_TO_DEVICE);
}

static int bench_mac_pause(uint32_t config_offset, uint32_t busy_mask) {
    acc_csr_write(config_offset, 0U);
    acc_delay_us(1U); /* MAS Table 9-7: at least 13 RMII cycles before BUSY is read */
    for (uint32_t waited_us = 0U; waited_us < BENCH_MAC_IDLE_TIMEOUT_US; ++waited_us) {
        if ((acc_csr_read(NEON_FX1_ETH_STATUS_OFFSET) & busy_mask) == 0U) {
            return 1;
        }
        acc_delay_us(1U);
    }
    return 0;
}
