/**
 * @file    acc_line.c
 * @brief   ETH_ACCEPTANCE: auto-negotiation and link status (3.5, 3.6), traffic with a real partner (5.1).
 * @details The partner is any host that answers ARP and ping: its own network card checks the FCS this MAC
 *          generates, and this MAC checks the FCS of that card, which the loopback cannot show. Without a cable
 *          or an answer the checks are recorded as NOT RUN.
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
#define LINE_BMSR_LINK 0x0004U
#define LINE_BMSR_AN_COMPLETE 0x0020U
#define LINE_LINK_DROP_TIMEOUT_MS 2000U
#define LINE_ARP_PERIOD_US 250000U
#define LINE_REPLY_TIMEOUT_US 100000U
#define LINE_NETWORKS 2U
#define LINE_ARP_FRAME_BYTES 42U
#define LINE_IP_HEADER_BYTES 20U
#define LINE_ICMP_HEADER_BYTES 8U
#define LINE_ICMP_OFFSET (ACC_HEADER_BYTES + LINE_IP_HEADER_BYTES)
#define LINE_DATA_OFFSET (LINE_ICMP_OFFSET + LINE_ICMP_HEADER_BYTES)
#define LINE_ICMP_ID 0xFE01U
#define LINE_CYCLES_PER_MS (FX1_MTIME_HZ / 1000U)

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct {
    const char *own_text;
    const char *peer_text;
    uint8_t own[4];
    uint8_t peer[4];
} line_network_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static line_network_t networks[LINE_NETWORKS] = {
    {CONFIG_ETH_ACC_OWN_IP_A, CONFIG_ETH_ACC_PEER_IP_A, {0U}, {0U}},
    {CONFIG_ETH_ACC_OWN_IP_B, CONFIG_ETH_ACC_PEER_IP_B, {0U}, {0U}},
};
static const uint8_t broadcast[6] = {0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU};
static uint8_t frame_tx[NEON_ETH_FRAME_MAX_BYTES];
static uint8_t frame_arp[LINE_ARP_FRAME_BYTES];
static const line_network_t *active; /* network whose peer answered */
static uint8_t peer_mac[6];
static uint32_t arp_reply_due;
static uint32_t echo_size;
static uint32_t echo_good;
static uint32_t echo_bad;
static uint64_t echo_time;

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void line_parse_ip(const char *text, uint8_t address[4]);
static void line_put16(uint8_t *at, uint32_t value);
static uint32_t line_checksum(const uint8_t *data, uint32_t size_bytes);
static void line_receive(const uint8_t *frame, uint32_t size_bytes);
static void line_receive_arp(const uint8_t *frame);
static void line_receive_echo(const uint8_t *frame, uint32_t size_bytes);
static void line_build_arp(const line_network_t *network, const uint8_t target_mac[6], uint32_t operation);
static int line_wait_link(uint32_t timeout_ms, neon_eth_link_t *link, uint32_t *elapsed_ms);
static void line_check_link(void);
static int line_find_peer(void);
static int line_ping(uint32_t wire_bytes, uint32_t sequence, uint32_t *round_trip_us);
static void line_check_traffic(void);
static void line_not_run(const char *id, const char *name, const char *reason);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc acc_run_line */
void acc_run_line(void) {
    static const char *const no_cable = "no link on port 1: connect the cable to a PC or switch";
    neon_eth_link_t link = {0};
    uint32_t elapsed_ms = 0U;
    uint16_t partner = 0U;
    uint16_t bmsr = 0U;
    if (acc_bench_open_line(acc_mac_board, line_receive) != NEON_OK) {
        acc_record("3.5", "Auto-negotiation", ACC_FAIL, "the MAC does not start on the line");
        return;
    }
    if (line_wait_link(CONFIG_ETH_ACC_LINK_TIMEOUT_MS, &link, &elapsed_ms) == 0) {
        line_not_run("3.5", "Auto-negotiation", no_cable);
        line_not_run("3.6", "Link status", no_cable);
        line_not_run("5.1", "TX/RX with a real partner", no_cable);
        (void)acc_bench_close();
        return;
    }
    (void)neon_eth_mdio_read(acc_eth(), acc_phy_address(), ACC_PHY_ANLPAR, &partner);
    (void)neon_eth_mdio_read(acc_eth(), acc_phy_address(), ACC_PHY_BMSR, &bmsr);
    acc_record("3.5", "Auto-negotiation",
               acc_verdict((bmsr & LINE_BMSR_AN_COMPLETE) != 0U && link.speed_mbps == 100U && link.full_duplex == 1U),
               "complete in %u ms: %u Mbps %s duplex, partner ability 0x%04x", elapsed_ms, link.speed_mbps,
               link.full_duplex != 0U ? "full" : "half", (uint32_t)partner);
    line_check_link();
    (void)neon_eth_set_speed(acc_eth(), link.speed_mbps);
    line_check_traffic();
    (void)acc_bench_close();
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static void line_parse_ip(const char *text, uint8_t address[4]) {
    for (uint32_t i = 0U; i < 4U; ++i) {
        uint32_t value = 0U;
        while (*text >= '0' && *text <= '9') {
            value = value * 10U + (uint32_t)(*text++ - '0');
        }
        address[i] = (uint8_t)value;
        if (*text == '.') {
            ++text;
        }
    }
}

static void line_put16(uint8_t *at, uint32_t value) {
    at[0] = (uint8_t)(value >> 8);
    at[1] = (uint8_t)value;
}

/* Internet checksum (RFC 1071); 0 over data that holds a correct one. */
static uint32_t line_checksum(const uint8_t *data, uint32_t size_bytes) {
    uint32_t sum = 0U;
    for (uint32_t i = 0U; i < size_bytes; ++i) {
        sum += (i & 1U) != 0U ? data[i] : (uint32_t)data[i] << 8;
    }
    while ((sum >> 16) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return ~sum & 0xFFFFU;
}

/* Runs inside neon_eth_process(): notes what arrived, never sends. */
static void line_receive(const uint8_t *frame, uint32_t size_bytes) {
    if (size_bytes >= LINE_ARP_FRAME_BYTES && frame[12] == 0x08U && frame[13] == 0x06U) {
        line_receive_arp(frame);
    } else if (size_bytes >= LINE_DATA_OFFSET && frame[12] == 0x08U && frame[13] == 0x00U) {
        line_receive_echo(frame, size_bytes);
    }
}

static void line_receive_arp(const uint8_t *frame) {
    const uint8_t *arp = &frame[ACC_HEADER_BYTES];
    for (uint32_t i = 0U; i < LINE_NETWORKS; ++i) {
        const line_network_t *network = &networks[i];
        if (memcmp(&arp[24], network->own, 4U) != 0 || memcmp(&arp[14], network->peer, 4U) != 0) {
            continue;
        }
        if (arp[7] == 2U && active == NULL) {
            memcpy(peer_mac, &arp[8], sizeof(peer_mac));
            active = network;
        } else if (arp[7] == 1U && active == network) {
            arp_reply_due = 1U;
        }
    }
}

static void line_receive_echo(const uint8_t *frame, uint32_t size_bytes) {
    const uint8_t *ip = &frame[ACC_HEADER_BYTES];
    const uint8_t *icmp = &frame[LINE_ICMP_OFFSET];
    if (active == NULL || ip[0] != 0x45U || ip[9] != 1U || memcmp(&ip[12], active->peer, 4U) != 0 || icmp[0] != 0U ||
        memcmp(&icmp[4], &frame_tx[LINE_ICMP_OFFSET + 4U], 4U) != 0) {
        return;
    }
    echo_time = fx1_mtime();
    if (size_bytes == echo_size && line_checksum(ip, LINE_IP_HEADER_BYTES) == 0U &&
        memcmp(&frame[LINE_DATA_OFFSET], &frame_tx[LINE_DATA_OFFSET], size_bytes - LINE_DATA_OFFSET) == 0) {
        ++echo_good;
    } else {
        ++echo_bad;
    }
}

static void line_build_arp(const line_network_t *network, const uint8_t target_mac[6], uint32_t operation) {
    static const uint8_t type[8] = {0x00U, 0x01U, 0x08U, 0x00U, 0x06U, 0x04U, 0x00U, 0x00U};
    uint8_t *arp = &frame_arp[ACC_HEADER_BYTES];
    memcpy(frame_arp, target_mac, 6U);
    memcpy(&frame_arp[6], acc_mac_board, 6U);
    line_put16(&frame_arp[12], 0x0806U);
    memcpy(arp, type, sizeof(type));
    line_put16(&arp[6], operation);
    memcpy(&arp[8], acc_mac_board, 6U);
    memcpy(&arp[14], network->own, 4U);
    memset(&arp[18], 0, 6U);
    if (operation == 2U) {
        memcpy(&arp[18], target_mac, 6U);
    }
    memcpy(&arp[24], network->peer, 4U);
}

static int line_wait_link(uint32_t timeout_ms, neon_eth_link_t *link, uint32_t *elapsed_ms) {
    const uint64_t start = fx1_mtime();
    do {
        acc_poll_us(5000U);
        *elapsed_ms = (uint32_t)((fx1_mtime() - start) / LINE_CYCLES_PER_MS);
        if (neon_eth_get_link(acc_eth(), link) == NEON_OK && link->up != 0U) {
            return 1;
        }
    } while (*elapsed_ms < timeout_ms);
    return 0;
}

/* Restart auto-negotiation: BMSR must show the link go down and come back. */
static void line_check_link(void) {
    neon_eth_link_t link = {0};
    uint32_t down_ms = 0U;
    uint32_t up_ms = 0U;
    uint16_t bmsr = LINE_BMSR_LINK;
    const uint64_t start = fx1_mtime();
    acc_mdio_start_write(ACC_PHY_BMCR, ACC_BMCR_AN_RESTART); /* the driver refuses BMCR while it runs */
    acc_mdio_finish();
    while ((bmsr & LINE_BMSR_LINK) != 0U && down_ms < LINE_LINK_DROP_TIMEOUT_MS) {
        acc_poll_us(500U);
        if (neon_eth_mdio_read(acc_eth(), acc_phy_address(), ACC_PHY_BMSR, &bmsr) != NEON_OK) {
            bmsr = LINE_BMSR_LINK;
        }
        down_ms = (uint32_t)((fx1_mtime() - start) / LINE_CYCLES_PER_MS);
    }
    const int up = line_wait_link(CONFIG_ETH_ACC_LINK_TIMEOUT_MS, &link, &up_ms);
    acc_record("3.6", "Link status", acc_verdict((bmsr & LINE_BMSR_LINK) == 0U && up != 0 && link.speed_mbps == 100U),
               "negotiation restarted: link loss %s, up again after %u ms",
               (bmsr & LINE_BMSR_LINK) == 0U ? "seen" : "NOT seen", down_ms + up_ms);
}

static int line_find_peer(void) {
    const uint64_t end = fx1_mtime() + (uint64_t)CONFIG_ETH_ACC_PEER_TIMEOUT_MS * LINE_CYCLES_PER_MS;
    for (uint32_t i = 0U; i < LINE_NETWORKS; ++i) {
        line_parse_ip(networks[i].own_text, networks[i].own);
        line_parse_ip(networks[i].peer_text, networks[i].peer);
    }
    active = NULL;
    for (uint32_t turn = 0U; active == NULL && fx1_mtime() < end; ++turn) {
        line_build_arp(&networks[turn % LINE_NETWORKS], broadcast, 1U);
        (void)neon_eth_transmit(acc_eth(), frame_arp, LINE_ARP_FRAME_BYTES);
        acc_poll_us(LINE_ARP_PERIOD_US);
    }
    return active != NULL ? 1 : 0;
}

/* One ICMP echo that fills a frame of wire_bytes; 1 when the same data came back. */
static int line_ping(uint32_t wire_bytes, uint32_t sequence, uint32_t *round_trip_us) {
    const uint32_t frame_bytes = wire_bytes - ACC_FCS_BYTES;
    uint8_t *ip = &frame_tx[ACC_HEADER_BYTES];
    uint8_t *icmp = &frame_tx[LINE_ICMP_OFFSET];
    memcpy(frame_tx, peer_mac, 6U);
    memcpy(&frame_tx[6], acc_mac_board, 6U);
    line_put16(&frame_tx[12], 0x0800U);
    memset(ip, 0, LINE_IP_HEADER_BYTES + LINE_ICMP_HEADER_BYTES);
    ip[0] = 0x45U;
    line_put16(&ip[2], frame_bytes - ACC_HEADER_BYTES);
    line_put16(&ip[4], sequence);
    ip[8] = 64U;
    ip[9] = 1U;
    memcpy(&ip[12], active->own, 4U);
    memcpy(&ip[16], active->peer, 4U);
    line_put16(&ip[10], line_checksum(ip, LINE_IP_HEADER_BYTES));
    icmp[0] = 8U;
    line_put16(&icmp[4], LINE_ICMP_ID);
    line_put16(&icmp[6], sequence);
    for (uint32_t i = LINE_DATA_OFFSET; i < frame_bytes; ++i) {
        frame_tx[i] = (uint8_t)(i * 37U + sequence * 11U);
    }
    line_put16(&icmp[2], line_checksum(icmp, frame_bytes - LINE_ICMP_OFFSET));
    echo_size = frame_bytes;
    const uint32_t good = echo_good;
    const uint32_t bad = echo_bad;
    const uint64_t start = fx1_mtime();
    if (neon_eth_transmit(acc_eth(), frame_tx, frame_bytes) != NEON_OK) {
        return 0;
    }
    while (echo_good == good && echo_bad == bad &&
           fx1_mtime() - start < (uint64_t)LINE_REPLY_TIMEOUT_US * ACC_CYCLES_PER_US) {
        acc_poll_us(1U);
        if (arp_reply_due != 0U) {
            arp_reply_due = 0U;
            line_build_arp(active, peer_mac, 2U);
            (void)neon_eth_transmit(acc_eth(), frame_arp, LINE_ARP_FRAME_BYTES);
        }
    }
    *round_trip_us = (uint32_t)((echo_time - start) / ACC_CYCLES_PER_US);
    return echo_good != good ? 1 : 0;
}

static void line_check_traffic(void) {
    static const uint32_t sizes[] = {ACC_WIRE_MIN_BYTES, 512U, ACC_WIRE_MAX_BYTES};
    const uint32_t size_count = sizeof(sizes) / sizeof(sizes[0]);
    const uint32_t crc_errors = ACC_RMON(RX_CRC_ALIGN_ERR);
    uint32_t sent = 0U;
    uint32_t good = 0U;
    uint32_t total_us = 0U;
    if (line_find_peer() == 0) {
        line_not_run("5.1", "TX/RX with a real partner", "link up, but no configured peer answers ARP");
        return;
    }
    for (uint32_t size = 0U; size < size_count; ++size) {
        for (uint32_t i = 0U; i < CONFIG_ETH_ACC_PINGS; ++i) {
            uint32_t round_trip_us = 0U;
            ++sent;
            if (line_ping(sizes[size], sent, &round_trip_us) != 0) {
                ++good;
                total_us += round_trip_us;
            }
        }
    }
    const uint32_t crc_delta = ACC_RMON(RX_CRC_ALIGN_ERR) - crc_errors;
    acc_record("5.1", "TX/RX with a real partner", acc_verdict(good == sent && crc_delta == 0U),
               "ping %s: %u/%u, 64-1518 B, avg %u us, %u CRC errors", active->peer_text, good, sent,
               good != 0U ? total_us / good : 0U, crc_delta);
}

static void line_not_run(const char *id, const char *name, const char *reason) {
    acc_record(id, name, ACC_NOT_RUN, "%s", reason);
}
