/**
 * @file    neon_rtp_stream.c
 * @brief   Neon RTP streams: RFC 4175 / RFC 6184 packetizers over neon_eth_transmit_ref (see neon_rtp_stream.h).
 * @details One pump call: read the TX retirement counter once, free the header entries whose packets left
 *          the ring, then per packet: plan it from the job cursor (payload headers + pieces), take the next
 *          header entry, write Ethernet + IPv4 + UDP + RTP + payload headers into it, append small pieces,
 *          queue it; the cursor advances only once the driver took the packet, so a full ring just ends
 *          the call and the same packet is planned again next time.
 *          Header entry: 128 bytes = 54 (Ethernet 14, IPv4 20, UDP 8, RTP 12) + up to 20 payload header
 *          bytes (RFC 4175: extended sequence 2 + 3 line headers of 6; RFC 6184: FU indicator + FU header
 *          + 4 prefix bytes) + up to NEON_RTP_STREAM_COPY_MAX_BYTES copied payload.
 *          Built without lwIP (host tests: NEON_RTP_STREAM_NO_LWIP); neon_rtp_stream_resolve() is the
 *          only function that uses it.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_rtp_stream.h"
#include "fx1_fw.h"
#include <stddef.h>
#include <string.h>
#if !defined(NEON_RTP_STREAM_NO_LWIP)
#include "lwip/etharp.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define STREAM_ETH_HEADER_BYTES 14U
#define STREAM_IPV4_HEADER_BYTES 20U
#define STREAM_UDP_HEADER_BYTES 8U
#define STREAM_RTP_HEADER_BYTES 12U
#define STREAM_FIXED_HEADER_BYTES                                                                                      \
    (STREAM_ETH_HEADER_BYTES + STREAM_IPV4_HEADER_BYTES + STREAM_UDP_HEADER_BYTES + STREAM_RTP_HEADER_BYTES)
#define STREAM_HEADER_STRIDE_BYTES 128U
/* Payload headers after the RTP header: RFC 4175 2 + 3 * 6, RFC 6184 FU 2 + prefix 4. */
#define STREAM_PAYLOAD_HEADER_MAX_BYTES 20U
#define STREAM_PIECES_MAX NEON_ETH_TX_REF_SEGMENTS_MAX
#define STREAM_DATA_PIECES_MAX (STREAM_PIECES_MAX - 1U)
#define STREAM_RAW_EXT_SEQ_BYTES 2U
#define STREAM_RAW_LINE_HEADER_BYTES 6U
#define STREAM_FU_HEADER_BYTES 2U
#define STREAM_NAL_TYPE_FU_A 28U
#define STREAM_PAYLOAD_MIN_BYTES 64U
/* Rate ceiling: bytes that may go out back to back after an idle time (about 5 packets: keeps the bursts a
 * switch port and a USB NIC see short). */
#define STREAM_PACE_BURST_BYTES 8192
#define STREAM_PACE_FRACTION_BITS 24U
/* Longest gap credited at once (100 ms): the product with pace_rate_q24 stays in 64 bits. */
#define STREAM_PACE_GAP_TICKS (FX1_MTIME_HZ / 10U)
#define STREAM_ARP_REFRESH_MS 10000U
#define STREAM_ARP_RETRY_MS 500U

_Static_assert(STREAM_FIXED_HEADER_BYTES + STREAM_PAYLOAD_HEADER_MAX_BYTES + NEON_RTP_STREAM_COPY_MAX_BYTES <=
                   STREAM_HEADER_STRIDE_BYTES,
               "a header entry holds the headers and a copied piece");
_Static_assert(STREAM_RAW_EXT_SEQ_BYTES + STREAM_RAW_LINE_HEADER_BYTES * STREAM_DATA_PIECES_MAX <=
                   STREAM_PAYLOAD_HEADER_MAX_BYTES,
               "RFC 4175 headers of a packet");
_Static_assert(STREAM_FU_HEADER_BYTES + NEON_RTP_NAL_PREFIX_MAX <= STREAM_PAYLOAD_HEADER_MAX_BYTES,
               "RFC 6184 headers of a packet");

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum { STREAM_JOB_NONE = 0, STREAM_JOB_RAW, STREAM_JOB_H264 } stream_job_t;

/** One planned packet: payload headers, then the data pieces in order. */
typedef struct {
    uint8_t head[STREAM_PAYLOAD_HEADER_MAX_BYTES];
    uint32_t head_bytes;
    neon_eth_segment_t pieces[STREAM_DATA_PIECES_MAX];
    uint32_t piece_count;
    uint32_t data_bytes;
    uint32_t marker;
    /* job cursor after this packet */
    uint32_t next_line;
    uint32_t next_pgroup;
    uint32_t next_unit;
    uint32_t next_offset;
} stream_packet_t;

struct neon_rtp_stream_s {
    uint32_t open;
    uint32_t index;
    neon_rtp_stream_config_t config;
    uint8_t source_mac[6];
    uint8_t source_ip[4];
    uint8_t next_hop_mac[6];
    uint32_t routed;
    uint32_t arp_ms;
    /* job */
    stream_job_t job;
    uint32_t timestamp;
    neon_rtp_raw_frame_t raw;
    uint32_t raw_line;
    uint32_t raw_pgroup;
    neon_rtp_nal_t units[NEON_RTP_H264_UNITS_MAX];
    uint32_t unit_count;
    uint32_t unit_index;
    uint32_t unit_offset; /**< NAL bytes of units[unit_index] already sent (header included) */
    /* packets */
    uint32_t sequence;
    uint16_t ip_id;
    uint32_t header_next;
    uint32_t header_busy[NEON_RTP_STREAM_HEADERS];
    uint32_t header_ticket[NEON_RTP_STREAM_HEADERS];
    uint32_t last_ticket;
    /* rate ceiling: token bucket in bytes */
    int64_t pace_tokens;
    uint64_t pace_carry; /**< fraction of a byte, Q24 */
    uint64_t pace_time;
    uint32_t pace_rate_q24; /**< bytes per fx1_mtime() tick, Q24 (no 64-bit division per packet) */
    neon_rtp_stream_stats_t stats;
};

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_rtp_stream_t stream_pool[NEON_RTP_STREAMS_MAX];
/* Packet headers the MAC reads (DMA memory, written before use, never cleared at start-up). */
static uint8_t stream_headers[NEON_RTP_STREAMS_MAX][NEON_RTP_STREAM_HEADERS][STREAM_HEADER_STRIDE_BYTES]
    __attribute__((section(".eth_dma"), aligned(64)));

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static int stream_valid(const neon_rtp_stream_t *stream);
static void stream_read(const uint8_t *source, uint8_t *destination, uint32_t size_bytes);
static uint32_t stream_put16(uint8_t *at, uint32_t value);
static uint32_t stream_put32(uint8_t *at, uint32_t value);
static uint16_t stream_ipv4_checksum(const uint8_t *header);
static void stream_end_job(neon_rtp_stream_t *stream, int aborted);
static int stream_pace_allows(neon_rtp_stream_t *stream);
static void stream_plan_raw(const neon_rtp_stream_t *stream, stream_packet_t *packet);
static void stream_plan_h264(const neon_rtp_stream_t *stream, stream_packet_t *packet);
static uint32_t stream_build(neon_rtp_stream_t *stream, uint8_t *header, const uint8_t *dma_header,
                             const stream_packet_t *packet, neon_eth_segment_t pieces[STREAM_PIECES_MAX],
                             uint32_t *piece_count);
static void stream_copy_header(uint8_t *dma_header, const uint32_t *header, uint32_t size_bytes);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc neon_rtp_stream_get_default_config */
neon_status_t neon_rtp_stream_get_default_config(neon_rtp_stream_config_t *config) {
    if (config == NULL) {
        return NEON_INVALID_PARAM;
    }
    memset(config, 0, sizeof(*config));
    config->destination_port = 5004U;
    config->source_port = 5004U;
    config->payload_type = 96U;
    config->ssrc = 0x46583153UL; /* "FX1S" */
    config->max_rate_kbps = 0U;
    config->payload_max_bytes = NEON_RTP_STREAM_PAYLOAD_MAX_BYTES;
    return NEON_OK;
}

/** @copydoc neon_rtp_stream_open */
neon_status_t neon_rtp_stream_open(neon_rtp_stream_t **stream, const neon_rtp_stream_config_t *config) {
    if (stream == NULL || config == NULL) {
        return NEON_INVALID_PARAM;
    }
    *stream = NULL;
    if ((config->destination_ip[0] | config->destination_ip[1] | config->destination_ip[2] |
         config->destination_ip[3]) == 0U ||
        config->destination_port == 0U || config->source_port == 0U || config->payload_type < 96U ||
        config->payload_type > 127U || config->payload_max_bytes < STREAM_PAYLOAD_MIN_BYTES ||
        config->payload_max_bytes > NEON_RTP_STREAM_PAYLOAD_MAX_BYTES) {
        return NEON_INVALID_PARAM;
    }
    for (uint32_t i = 0U; i < NEON_RTP_STREAMS_MAX; ++i) {
        neon_rtp_stream_t *candidate = &stream_pool[i];
        if (candidate->open == 0U) {
            memset(candidate, 0, sizeof(*candidate));
            candidate->open = 1U;
            candidate->index = i;
            candidate->config = *config;
            candidate->pace_tokens = STREAM_PACE_BURST_BYTES;
            candidate->pace_rate_q24 =
                (uint32_t)((((uint64_t)config->max_rate_kbps * 125U) << STREAM_PACE_FRACTION_BITS) / FX1_MTIME_HZ);
            candidate->pace_time = fx1_mtime();
            *stream = candidate;
            return NEON_OK;
        }
    }
    return NEON_BUSY;
}

/** @copydoc neon_rtp_stream_close */
neon_status_t neon_rtp_stream_close(neon_rtp_stream_t *stream) {
    if (!stream_valid(stream)) {
        return NEON_INVALID_PARAM;
    }
    stream->open = 0U;
    return NEON_OK;
}

/** @copydoc neon_rtp_stream_set_route */
neon_status_t neon_rtp_stream_set_route(neon_rtp_stream_t *stream, const uint8_t source_mac[6],
                                        const uint8_t source_ip[4], const uint8_t next_hop_mac[6]) {
    static const uint8_t no_mac[6] = {0U, 0U, 0U, 0U, 0U, 0U};
    if (!stream_valid(stream) || source_mac == NULL || source_ip == NULL || next_hop_mac == NULL) {
        return NEON_INVALID_PARAM;
    }
    memcpy(stream->source_mac, source_mac, sizeof(stream->source_mac));
    memcpy(stream->source_ip, source_ip, sizeof(stream->source_ip));
    memcpy(stream->next_hop_mac, next_hop_mac, sizeof(stream->next_hop_mac));
    stream->routed = memcmp(next_hop_mac, no_mac, sizeof(no_mac)) != 0 ? 1U : 0U;
    return NEON_OK;
}

#if !defined(NEON_RTP_STREAM_NO_LWIP)
/** @copydoc neon_rtp_stream_resolve */
neon_status_t neon_rtp_stream_resolve(neon_rtp_stream_t *stream, void *netif_handle, uint32_t now_ms) {
    static const uint8_t no_mac[6] = {0U, 0U, 0U, 0U, 0U, 0U};
    struct netif *netif = (struct netif *)netif_handle;
    if (!stream_valid(stream) || netif == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (ip4_addr_isany_val(*netif_ip4_addr(netif))) {
        stream->routed = 0U;
        return NEON_BUSY;
    }
    const uint32_t source = ip4_addr_get_u32(netif_ip4_addr(netif)); /* network order */
    uint8_t source_ip[4];
    memcpy(source_ip, &source, sizeof(source_ip));
    if (memcmp(stream->config.destination_mac, no_mac, sizeof(no_mac)) != 0) {
        return neon_rtp_stream_set_route(stream, netif->hwaddr, source_ip, stream->config.destination_mac);
    }
    ip4_addr_t destination;
    IP4_ADDR(&destination, stream->config.destination_ip[0], stream->config.destination_ip[1],
             stream->config.destination_ip[2], stream->config.destination_ip[3]);
    ip4_addr_t hop = destination;
    if (!ip4_addr_net_eq(&destination, netif_ip4_addr(netif), netif_ip4_netmask(netif))) {
        hop = *netif_ip4_gw(netif);
    }
    struct eth_addr *mac = NULL;
    const ip4_addr_t *found = NULL;
    const uint8_t *hop_mac = no_mac;
    if (etharp_find_addr(netif, &hop, &mac, &found) >= 0 && mac != NULL) {
        hop_mac = mac->addr;
    }
    (void)neon_rtp_stream_set_route(stream, netif->hwaddr, source_ip, hop_mac);
    const uint32_t period_ms = stream->routed != 0U ? STREAM_ARP_REFRESH_MS : STREAM_ARP_RETRY_MS;
    if (stream->stats.arp_requests == 0U || now_ms - stream->arp_ms >= period_ms) {
        stream->arp_ms = now_ms;
        (void)etharp_query(netif, &hop, NULL);
        ++stream->stats.arp_requests;
    }
    return stream->routed != 0U ? NEON_OK : NEON_BUSY;
}
#endif

/** @copydoc neon_rtp_stream_send_raw */
neon_status_t neon_rtp_stream_send_raw(neon_rtp_stream_t *stream, const neon_rtp_raw_frame_t *frame,
                                       uint32_t timestamp) {
    if (!stream_valid(stream) || frame == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (frame->base == NULL || frame->pgroup_bytes == 0U || frame->pgroup_pixels == 0U || frame->width == 0U ||
        frame->height == 0U || frame->width > NEON_RTP_RAW_DIMENSION_MAX ||
        frame->height > NEON_RTP_RAW_DIMENSION_MAX || (frame->width % frame->pgroup_pixels) != 0U ||
        frame->pgroup_bytes + STREAM_RAW_LINE_HEADER_BYTES + STREAM_RAW_EXT_SEQ_BYTES >
            stream->config.payload_max_bytes ||
        frame->line_stride_bytes < (frame->width / frame->pgroup_pixels) * frame->pgroup_bytes) {
        return NEON_INVALID_PARAM;
    }
    if (stream->job != STREAM_JOB_NONE) {
        return NEON_BUSY;
    }
    stream->raw = *frame;
    stream->raw_line = 0U;
    stream->raw_pgroup = 0U;
    stream->timestamp = timestamp;
    stream->job = STREAM_JOB_RAW;
    ++stream->stats.jobs_started;
    return NEON_OK;
}

/** @copydoc neon_rtp_stream_send_h264 */
neon_status_t neon_rtp_stream_send_h264(neon_rtp_stream_t *stream, const neon_rtp_nal_t *units, uint32_t count,
                                        uint32_t timestamp) {
    if (!stream_valid(stream) || units == NULL || count == 0U || count > NEON_RTP_H264_UNITS_MAX) {
        return NEON_INVALID_PARAM;
    }
    for (uint32_t i = 0U; i < count; ++i) {
        if (units[i].prefix_bytes > NEON_RTP_NAL_PREFIX_MAX || units[i].prefix_bytes + units[i].size_bytes == 0U ||
            (units[i].size_bytes != 0U && units[i].data == NULL)) {
            return NEON_INVALID_PARAM;
        }
    }
    if (stream->job != STREAM_JOB_NONE) {
        return NEON_BUSY;
    }
    memcpy(stream->units, units, sizeof(units[0]) * count);
    stream->unit_count = count;
    stream->unit_index = 0U;
    stream->unit_offset = 0U;
    stream->timestamp = timestamp;
    stream->job = STREAM_JOB_H264;
    ++stream->stats.jobs_started;
    return NEON_OK;
}

/** @copydoc neon_rtp_stream_pump */
neon_status_t neon_rtp_stream_pump(neon_rtp_stream_t *stream, neon_eth_handle_t *eth, uint32_t max_packets,
                                   uint32_t *queued) {
    if (queued != NULL) {
        *queued = 0U;
    }
    if (!stream_valid(stream) || eth == NULL || max_packets == 0U) {
        return NEON_INVALID_PARAM;
    }
    if (stream->job == STREAM_JOB_NONE) {
        return NEON_OK;
    }
    if (stream->routed == 0U) {
        ++stream->stats.jobs_unrouted;
        stream->job = STREAM_JOB_NONE;
        return NEON_OK;
    }
    uint32_t retired = 0U;
    neon_status_t status = neon_eth_get_tx_retired(eth, &retired);
    if (status != NEON_OK) {
        stream_end_job(stream, 1);
        return status;
    }
    uint32_t count = 0U;
    while (count < max_packets && stream->job != STREAM_JOB_NONE) {
        if (!stream_pace_allows(stream)) {
            ++stream->stats.pacing_holds;
            break;
        }
        const uint32_t entry = stream->header_next % NEON_RTP_STREAM_HEADERS;
        if (stream->header_busy[entry] != 0U && !neon_eth_tx_ticket_done(retired, stream->header_ticket[entry])) {
            ++stream->stats.header_ring_full;
            break;
        }
        stream_packet_t packet;
        if (stream->job == STREAM_JOB_RAW) {
            stream_plan_raw(stream, &packet);
        } else {
            stream_plan_h264(stream, &packet);
        }
        /* Built in local memory, then copied word by word: the ring is DMA memory (FPGA camera image:
         * uncached DDR4, where every byte store is a bus transaction). */
        uint8_t *dma_header = stream_headers[stream->index][entry];
        uint32_t header[STREAM_HEADER_STRIDE_BYTES / 4U];
        neon_eth_segment_t pieces[STREAM_PIECES_MAX];
        uint32_t piece_count = 0U;
        const uint32_t header_bytes =
            stream_build(stream, (uint8_t *)header, dma_header, &packet, pieces, &piece_count);
        stream_copy_header(dma_header, header, header_bytes);
        uint32_t ticket = 0U;
        status = neon_eth_transmit_ref(eth, pieces, piece_count, &ticket);
        if (status == NEON_BUSY) {
            ++stream->stats.tx_ring_full;
            status = NEON_OK;
            break;
        }
        if (status != NEON_OK) {
            stream_end_job(stream, 1);
            break;
        }
        /* The packet is with the MAC: commit the header entry, the counters and the cursor. */
        stream->header_busy[entry] = 1U;
        stream->header_ticket[entry] = ticket;
        ++stream->header_next;
        ++stream->sequence;
        ++stream->ip_id;
        stream->last_ticket = ticket;
        stream->pace_tokens -= (int64_t)packet.data_bytes;
        ++stream->stats.packets_sent;
        stream->stats.payload_bytes_sent += packet.data_bytes;
        ++count;
        stream->raw_line = packet.next_line;
        stream->raw_pgroup = packet.next_pgroup;
        stream->unit_index = packet.next_unit;
        stream->unit_offset = packet.next_offset;
        if (packet.marker != 0U) {
            stream_end_job(stream, 0);
        }
    }
    if (queued != NULL) {
        *queued = count;
    }
    return status;
}

/** @copydoc neon_rtp_stream_abort */
neon_status_t neon_rtp_stream_abort(neon_rtp_stream_t *stream) {
    if (!stream_valid(stream)) {
        return NEON_INVALID_PARAM;
    }
    if (stream->job != STREAM_JOB_NONE) {
        stream_end_job(stream, 1);
    }
    return NEON_OK;
}

/** @copydoc neon_rtp_stream_get_status */
neon_status_t neon_rtp_stream_get_status(const neon_rtp_stream_t *stream, neon_rtp_stream_status_t *status) {
    if (!stream_valid(stream) || status == NULL) {
        return NEON_INVALID_PARAM;
    }
    status->busy = stream->job != STREAM_JOB_NONE ? 1U : 0U;
    status->routed = stream->routed;
    status->last_ticket = stream->last_ticket;
    status->sequence = stream->sequence;
    return NEON_OK;
}

/** @copydoc neon_rtp_stream_get_stats */
neon_status_t neon_rtp_stream_get_stats(const neon_rtp_stream_t *stream, neon_rtp_stream_stats_t *stats) {
    if (!stream_valid(stream) || stats == NULL) {
        return NEON_INVALID_PARAM;
    }
    *stats = stream->stats;
    return NEON_OK;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static int stream_valid(const neon_rtp_stream_t *stream) {
    return stream != NULL && stream >= &stream_pool[0] && stream < &stream_pool[NEON_RTP_STREAMS_MAX] &&
           stream->open != 0U;
}

/* Bytes of DMA memory (DDR4 on the FPGA) read with aligned 32-bit loads, any source alignment. */
static void stream_read(const uint8_t *source, uint8_t *destination, uint32_t size_bytes) {
    uintptr_t address = (uintptr_t)source;
    while (size_bytes != 0U) {
        const uint32_t word = *(const volatile uint32_t *)(address & ~(uintptr_t)3U);
        for (uint32_t offset = (uint32_t)(address & 3U); offset < 4U && size_bytes != 0U; ++offset) {
            *destination++ = (uint8_t)(word >> (8U * offset));
            ++address;
            --size_bytes;
        }
    }
}

static uint32_t stream_put16(uint8_t *at, uint32_t value) {
    at[0] = (uint8_t)(value >> 8);
    at[1] = (uint8_t)value;
    return 2U;
}

static uint32_t stream_put32(uint8_t *at, uint32_t value) {
    at[0] = (uint8_t)(value >> 24);
    at[1] = (uint8_t)(value >> 16);
    at[2] = (uint8_t)(value >> 8);
    at[3] = (uint8_t)value;
    return 4U;
}

/* One's complement sum of the 20-byte IPv4 header (checksum field 0). */
static uint16_t stream_ipv4_checksum(const uint8_t *header) {
    uint32_t sum = 0U;
    for (uint32_t i = 0U; i < STREAM_IPV4_HEADER_BYTES; i += 2U) {
        sum += ((uint32_t)header[i] << 8) | header[i + 1U];
    }
    while ((sum >> 16) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

static void stream_end_job(neon_rtp_stream_t *stream, int aborted) {
    if (aborted != 0) {
        ++stream->stats.jobs_aborted;
    } else {
        ++stream->stats.jobs_done;
    }
    stream->job = STREAM_JOB_NONE;
}

/* Token bucket: max_rate_kbps * 125 bytes per second, at most STREAM_PACE_BURST_BYTES saved up. Called per
 * packet: one 32 x 32 -> 64-bit multiply, no division (a 64-bit division is a libgcc call on RV32). */
static int stream_pace_allows(neon_rtp_stream_t *stream) {
    if (stream->config.max_rate_kbps == 0U) {
        return 1;
    }
    const uint64_t now = fx1_mtime();
    const uint64_t elapsed = now - stream->pace_time;
    stream->pace_time = now;
    if (stream->pace_tokens < STREAM_PACE_BURST_BYTES) {
        /* elapsed is short (the pump runs often); an idle stream just refills the bucket */
        const uint32_t capped = elapsed < (uint64_t)STREAM_PACE_GAP_TICKS ? (uint32_t)elapsed : STREAM_PACE_GAP_TICKS;
        stream->pace_carry += (uint64_t)capped * stream->pace_rate_q24;
        stream->pace_tokens += (int64_t)(stream->pace_carry >> STREAM_PACE_FRACTION_BITS);
        stream->pace_carry &= (1ULL << STREAM_PACE_FRACTION_BITS) - 1U;
        if (stream->pace_tokens > STREAM_PACE_BURST_BYTES) {
            stream->pace_tokens = STREAM_PACE_BURST_BYTES;
            stream->pace_carry = 0U;
        }
    }
    return stream->pace_tokens > 0;
}

/* RFC 4175: up to STREAM_DATA_PIECES_MAX line segments of whole pgroups from (raw_line, raw_pgroup). */
static void stream_plan_raw(const neon_rtp_stream_t *stream, stream_packet_t *packet) {
    const neon_rtp_raw_frame_t *frame = &stream->raw;
    const uint32_t pgroups_per_line = frame->width / frame->pgroup_pixels;
    uint32_t line = stream->raw_line;
    uint32_t pgroup = stream->raw_pgroup;
    uint32_t budget = stream->config.payload_max_bytes - STREAM_RAW_EXT_SEQ_BYTES;
    uint32_t count = 0U;
    uint8_t *at = packet->head;
    at += stream_put16(at, stream->sequence >> 16);
    uint8_t *line_headers = at;
    packet->data_bytes = 0U;
    while (count < STREAM_DATA_PIECES_MAX && line < frame->height &&
           budget >= STREAM_RAW_LINE_HEADER_BYTES + frame->pgroup_bytes) {
        budget -= STREAM_RAW_LINE_HEADER_BYTES;
        uint32_t take = pgroups_per_line - pgroup;
        if (take > budget / frame->pgroup_bytes) {
            take = budget / frame->pgroup_bytes;
        }
        const uint32_t size_bytes = take * frame->pgroup_bytes;
        packet->pieces[count].data =
            frame->base + (uintptr_t)line * frame->line_stride_bytes + (uintptr_t)pgroup * frame->pgroup_bytes;
        packet->pieces[count].size_bytes = size_bytes;
        at += stream_put16(at, size_bytes);
        at += stream_put16(at, line & 0x7FFFU);
        at += stream_put16(at, (pgroup * frame->pgroup_pixels) & 0x7FFFU);
        ++count;
        budget -= size_bytes;
        packet->data_bytes += size_bytes;
        pgroup += take;
        if (pgroup == pgroups_per_line) {
            pgroup = 0U;
            ++line;
        }
    }
    /* C bit: another line header follows */
    for (uint32_t i = 0U; i + 1U < count; ++i) {
        line_headers[STREAM_RAW_LINE_HEADER_BYTES * i + 4U] |= 0x80U;
    }
    packet->head_bytes = (uint32_t)(at - packet->head);
    packet->piece_count = count;
    packet->marker = line >= frame->height ? 1U : 0U;
    packet->next_line = line;
    packet->next_pgroup = pgroup;
    packet->next_unit = stream->unit_index;
    packet->next_offset = stream->unit_offset;
}

/* RFC 6184: the whole NAL unit when it fits, else the next FU-A fragment of it. */
static void stream_plan_h264(const neon_rtp_stream_t *stream, stream_packet_t *packet) {
    const neon_rtp_nal_t *unit = &stream->units[stream->unit_index];
    const uint32_t total = unit->prefix_bytes + unit->size_bytes;
    const uint32_t payload_max = stream->config.payload_max_bytes;
    uint32_t start = stream->unit_offset; /* NAL byte where this packet's NAL bytes begin */
    uint32_t end;
    uint32_t head = 0U;
    if (start == 0U && total <= payload_max) {
        end = total; /* single NAL unit packet */
    } else {
        uint8_t nal_header = 0U;
        if (unit->prefix_bytes != 0U) {
            nal_header = unit->prefix[0];
        } else {
            stream_read(unit->data, &nal_header, 1U);
        }
        const uint32_t first = start == 0U;
        if (first != 0U) {
            start = 1U; /* the NAL header travels in the FU indicator and FU header */
        }
        end = start + (payload_max - STREAM_FU_HEADER_BYTES);
        if (end > total) {
            end = total;
        }
        packet->head[0] = (uint8_t)((nal_header & 0xE0U) | STREAM_NAL_TYPE_FU_A);
        packet->head[1] = (uint8_t)((first != 0U ? 0x80U : 0U) | (end == total ? 0x40U : 0U) | (nal_header & 0x1FU));
        head = STREAM_FU_HEADER_BYTES;
    }
    /* NAL bytes [start, end): prefix bytes into the head, the rest is one piece of data */
    for (uint32_t i = start; i < end && i < unit->prefix_bytes; ++i) {
        packet->head[head++] = unit->prefix[i];
    }
    const uint32_t data_start = start > unit->prefix_bytes ? start - unit->prefix_bytes : 0U;
    const uint32_t data_end = end > unit->prefix_bytes ? end - unit->prefix_bytes : 0U;
    packet->piece_count = 0U;
    if (data_end > data_start) {
        packet->pieces[0].data = unit->data + data_start;
        packet->pieces[0].size_bytes = data_end - data_start;
        packet->piece_count = 1U;
    }
    packet->head_bytes = head;
    packet->data_bytes = end - start;
    const uint32_t unit_done = end == total;
    packet->next_unit = stream->unit_index + (unit_done != 0U ? 1U : 0U);
    packet->next_offset = unit_done != 0U ? 0U : end;
    packet->marker = unit_done != 0U && packet->next_unit == stream->unit_count ? 1U : 0U;
    packet->next_line = stream->raw_line;
    packet->next_pgroup = stream->raw_pgroup;
}

/* Word copy of a built header into its ring entry (both word aligned), made visible to the MAC. */
static void stream_copy_header(uint8_t *dma_header, const uint32_t *header, uint32_t size_bytes) {
    volatile uint32_t *destination = (volatile uint32_t *)(void *)dma_header;
    for (uint32_t i = 0U; i < (size_bytes + 3U) / 4U; ++i) {
        destination[i] = header[i];
    }
    fx1_dma_prepare(dma_header, size_bytes, FX1_DMA_TO_DEVICE);
}

/* Headers into `header` (local, word aligned), small leading pieces copied after them, the rest as DMA
 * pieces (contiguous ones merged); piece 0 is the ring entry `dma_header` the caller copies the header
 * to. Returns the header piece's size. */
static uint32_t stream_build(neon_rtp_stream_t *stream, uint8_t *header, const uint8_t *dma_header,
                             const stream_packet_t *packet, neon_eth_segment_t pieces[STREAM_PIECES_MAX],
                             uint32_t *piece_count) {
    const neon_rtp_stream_config_t *config = &stream->config;
    uint32_t rtp_payload = packet->head_bytes;
    for (uint32_t i = 0U; i < packet->piece_count; ++i) {
        rtp_payload += packet->pieces[i].size_bytes;
    }
    const uint32_t udp_bytes = STREAM_UDP_HEADER_BYTES + STREAM_RTP_HEADER_BYTES + rtp_payload;
    uint8_t *at = header;
    memcpy(at, stream->next_hop_mac, 6U);
    memcpy(at + 6, stream->source_mac, 6U);
    at += 12;
    at += stream_put16(at, 0x0800U);
    /* IPv4: no options, DF, TTL 64, UDP */
    uint8_t *ip = at;
    *at++ = 0x45U;
    *at++ = 0U;
    at += stream_put16(at, STREAM_IPV4_HEADER_BYTES + udp_bytes);
    at += stream_put16(at, stream->ip_id);
    at += stream_put16(at, 0x4000U);
    *at++ = 64U;
    *at++ = 17U;
    at += stream_put16(at, 0U);
    memcpy(at, stream->source_ip, 4U);
    at += 4;
    memcpy(at, config->destination_ip, 4U);
    at += 4;
    (void)stream_put16(ip + 10, stream_ipv4_checksum(ip));
    /* UDP, checksum 0 (none) */
    at += stream_put16(at, config->source_port);
    at += stream_put16(at, config->destination_port);
    at += stream_put16(at, udp_bytes);
    at += stream_put16(at, 0U);
    /* RTP: V=2, no padding/extension/CSRC */
    *at++ = 0x80U;
    *at++ = (uint8_t)((packet->marker != 0U ? 0x80U : 0U) | config->payload_type);
    at += stream_put16(at, stream->sequence & 0xFFFFU);
    at += stream_put32(at, stream->timestamp);
    at += stream_put32(at, config->ssrc);
    memcpy(at, packet->head, packet->head_bytes);
    at += packet->head_bytes;
    uint32_t first = 0U;
    uint32_t copied = 0U;
    while (first < packet->piece_count && copied + packet->pieces[first].size_bytes <= NEON_RTP_STREAM_COPY_MAX_BYTES) {
        stream_read(packet->pieces[first].data, at, packet->pieces[first].size_bytes);
        at += packet->pieces[first].size_bytes;
        copied += packet->pieces[first].size_bytes;
        ++first;
    }
    const uint32_t header_bytes = (uint32_t)(at - header);
    pieces[0].data = dma_header;
    pieces[0].size_bytes = header_bytes;
    uint32_t count = 1U;
    for (uint32_t i = first; i < packet->piece_count; ++i) {
        neon_eth_segment_t *previous = &pieces[count - 1U];
        if (count > 1U && previous->data + previous->size_bytes == packet->pieces[i].data) {
            previous->size_bytes += packet->pieces[i].size_bytes;
        } else {
            pieces[count++] = packet->pieces[i];
        }
    }
    *piece_count = count;
    return header_bytes;
}
