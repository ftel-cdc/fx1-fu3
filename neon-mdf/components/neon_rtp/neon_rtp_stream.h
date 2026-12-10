/**
 * @file    neon_rtp_stream.h
 * @brief   Neon RTP streams: RTP/UDP packetizers that queue video to the MAC straight from DRAM, polled,
 *          without an OS.
 * @details A stream is one RTP session towards one receiver: addresses, ports, payload type, SSRC,
 *          sequence numbers, an optional rate ceiling and a ring of packet headers in DMA memory. The
 *          owner hands it one job at a time and calls neon_rtp_stream_pump() from its loop; each call
 *          queues as many packets as the TX ring, the header ring and the rate allow, then returns:
 *          - raw video frame, RFC 4175: lines of pixel groups (pgroups), cut into packets of up to three
 *            line segments;
 *          - H.264 access unit, RFC 6184 packetization-mode 1: single NAL unit packets, FU-A fragments for
 *            NAL units larger than a packet; marker on the last packet of the access unit.
 *          Zero copy: a packet is one Ethernet frame whose first piece is its header (Ethernet, IPv4,
 *          UDP, RTP and the payload headers) from the ring, followed by pieces that point into the job's
 *          memory (neon_eth_transmit_ref). A payload piece of at most NEON_RTP_STREAM_COPY_MAX_BYTES is
 *          copied into the header instead (cached SPS/PPS, tails). The job's memory must stay unchanged
 *          until its ticket has retired (neon_rtp_stream_get_status: last_ticket,
 *          neon_eth_tx_ticket_done). The IPv4 header checksum is computed here, the UDP checksum is left
 *          0 (allowed over IPv4; the MAC may fill it): nothing depends on the transmit offload.
 *          Context: one owner per stream, the owner of the Ethernet driver (bare-metal main loop, or a
 *          task holding neon_net's core lock). Not ISR-safe. Up to NEON_RTP_STREAMS_MAX streams.
 * @note    The receiver's MAC: set it in the configuration, or let neon_rtp_stream_resolve() find the next
 *          hop (receiver or gateway) in lwIP's ARP cache and refresh it.
 */
#ifndef __NEON_RTP_STREAM_H__
#define __NEON_RTP_STREAM_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_types.h"
#include "eth/neon_eth.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
/** Streams open at the same time. */
#define NEON_RTP_STREAMS_MAX 4U
/** Packet headers per stream (DMA memory): more than the packets the TX ring holds at once. */
#define NEON_RTP_STREAM_HEADERS 32U
/** Payload pieces up to this size are copied into the packet header (need not be DMA-reachable). */
#define NEON_RTP_STREAM_COPY_MAX_BYTES 48U
/** RTP payload of one packet in a 1500-byte MTU (IPv4 20 + UDP 8 + RTP 12, no fragment). */
#define NEON_RTP_STREAM_PAYLOAD_MAX_BYTES 1460U
/** NAL units per access unit (neon_rtp_stream_send_h264). */
#define NEON_RTP_H264_UNITS_MAX 8U
/** NAL bytes kept before a unit's data (neon_rtp_nal_t.prefix): restored header bytes. */
#define NEON_RTP_NAL_PREFIX_MAX 4U
/** Largest width/height of a raw frame: RFC 4175 line number and offset are 15-bit fields. */
#define NEON_RTP_RAW_DIMENSION_MAX 32767U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct neon_rtp_stream_s neon_rtp_stream_t;

/** Session settings (neon_rtp_stream_get_default_config, then the caller's values). */
typedef struct neon_rtp_stream_config_s {
    uint8_t destination_ip[4];   /**< Receiver (unicast). */
    uint8_t destination_mac[6];  /**< All zero: next hop resolved by neon_rtp_stream_resolve(). */
    uint16_t destination_port;
    uint16_t source_port;
    uint8_t payload_type;        /**< 96..127, as in the receiver's SDP. */
    uint32_t ssrc;
    uint32_t max_rate_kbps;      /**< Ceiling of the RTP payload rate, 0: as fast as the TX ring drains. */
    uint32_t payload_max_bytes;  /**< RTP payload per packet, 64..NEON_RTP_STREAM_PAYLOAD_MAX_BYTES. */
} neon_rtp_stream_config_t;

/** Raw video frame (RFC 4175): `height` lines of `width` pixels, `pgroup_pixels` per pgroup. */
typedef struct neon_rtp_raw_frame_s {
    const uint8_t *base;         /**< First line, DMA-reachable. */
    uint32_t width;              /**< Pixels per line, a multiple of pgroup_pixels. */
    uint32_t height;             /**< Lines. */
    uint32_t line_stride_bytes;  /**< From one line to the next, >= (width / pgroup_pixels) * pgroup_bytes. */
    uint32_t pgroup_bytes;       /**< Bytes per pgroup: RGB/BGR 8 bit 3, YCbCr-4:2:2 8 bit 4, linear 1. */
    uint32_t pgroup_pixels;      /**< Pixels per pgroup: RGB 1, YCbCr-4:2:2 2, linear 1. */
} neon_rtp_raw_frame_t;

/** One NAL unit of an access unit: prefix[0..prefix_bytes) then size_bytes at data. */
typedef struct neon_rtp_nal_s {
    uint8_t prefix[NEON_RTP_NAL_PREFIX_MAX]; /**< NAL bytes before data (copied); the NAL header if any. */
    uint32_t prefix_bytes;                   /**< 0..NEON_RTP_NAL_PREFIX_MAX. */
    const uint8_t *data;                     /**< Rest of the NAL unit (no start code): DMA-reachable, or at
                                              *   most NEON_RTP_STREAM_COPY_MAX_BYTES. */
    uint32_t size_bytes;
} neon_rtp_nal_t;

/** State of a stream (neon_rtp_stream_get_status). */
typedef struct neon_rtp_stream_status_s {
    uint32_t busy;         /**< 1: a job still has packets to queue. */
    uint32_t routed;       /**< 1: the next hop's MAC is known. */
    uint32_t last_ticket;  /**< TX ticket of the last packet queued: once retired, every job memory is free. */
    uint32_t sequence;     /**< Next RTP sequence number (32-bit extended). */
} neon_rtp_stream_status_t;

/** Counters (neon_rtp_stream_get_stats). */
typedef struct neon_rtp_stream_stats_s {
    uint32_t jobs_started;
    uint32_t jobs_done;          /**< Every packet queued to the MAC. */
    uint32_t jobs_aborted;       /**< Cut short by a driver error or neon_rtp_stream_abort(). */
    uint32_t jobs_unrouted;      /**< Dropped: next hop MAC unknown. */
    uint32_t packets_sent;
    uint64_t payload_bytes_sent; /**< Pixel or NAL bytes queued (RTP payload without its headers). */
    uint32_t tx_ring_full;       /**< Pump calls stopped by a full TX ring. */
    uint32_t header_ring_full;   /**< Pump calls stopped by headers still with the MAC. */
    uint32_t pacing_holds;       /**< Pump calls stopped by the rate ceiling. */
    uint32_t arp_requests;       /**< ARP requests sent by neon_rtp_stream_resolve(). */
} neon_rtp_stream_stats_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Fill the default settings: port 5004 both ways, payload type 96, SSRC "FX1S", no rate ceiling,
 *        1460-byte payload. The caller sets the receiver.
 * @param[out] config Settings.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_stream_get_default_config(neon_rtp_stream_config_t *config);
/**
 * @brief Take a free stream and its header ring.
 * @param[out] stream Receives the handle.
 * @param[in] config Settings, copied.
 * @return NEON_OK, NEON_BUSY when NEON_RTP_STREAMS_MAX streams are open, or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_stream_open(neon_rtp_stream_t **stream, const neon_rtp_stream_config_t *config);
/**
 * @brief Release a stream. The caller first waits until its last ticket has retired.
 * @param[in,out] stream Handle.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_stream_close(neon_rtp_stream_t *stream);
/**
 * @brief Set the source addresses and the next hop's MAC (all zero: unknown, jobs are dropped).
 * @param[in,out] stream Handle.
 * @param[in] source_mac Interface MAC.
 * @param[in] source_ip Interface IPv4 address.
 * @param[in] next_hop_mac Receiver's MAC, or the gateway's when the receiver is off the subnet.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_stream_set_route(neon_rtp_stream_t *stream, const uint8_t source_mac[6],
                                        const uint8_t source_ip[4], const uint8_t next_hop_mac[6]);
/**
 * @brief Route from lwIP: interface addresses, next hop (receiver, or gateway off the subnet), its MAC from
 *        the ARP cache; an ARP request when unknown (every 500 ms) and every 10 s to refresh. A configured
 *        destination_mac is used as is.
 * @param[in,out] stream Handle.
 * @param[in] netif lwIP interface (struct netif *, neon_net_get_netif()).
 * @param[in] now_ms Millisecond clock (sys_now()).
 * @return NEON_OK (route known), NEON_BUSY (no address or MAC yet: ARP pending), or NEON_INVALID_PARAM.
 * @note lwIP context: bare-metal main loop, or under LOCK_TCPIP_CORE().
 */
neon_status_t neon_rtp_stream_resolve(neon_rtp_stream_t *stream, void *netif, uint32_t now_ms);
/**
 * @brief Start a raw video frame job.
 * @param[in,out] stream Handle without a job (status.busy == 0).
 * @param[in] frame Frame description, copied; its pixels stay in place until the job's ticket retired.
 * @param[in] timestamp 90 kHz RTP timestamp, same for every packet of the frame.
 * @return NEON_OK, NEON_BUSY while a job runs, or NEON_INVALID_PARAM (geometry).
 * @note The caller makes the pixels visible to the MAC first (fx1_dma_prepare, FX1_DMA_TO_DEVICE).
 */
neon_status_t neon_rtp_stream_send_raw(neon_rtp_stream_t *stream, const neon_rtp_raw_frame_t *frame,
                                       uint32_t timestamp);
/**
 * @brief Start an H.264 access unit job (RFC 6184, packetization-mode 1).
 * @param[in,out] stream Handle without a job.
 * @param[in] units 1..NEON_RTP_H264_UNITS_MAX NAL units in decoding order, copied; their data stays in
 *            place until the job's ticket retired.
 * @param[in] count Number of units.
 * @param[in] timestamp 90 kHz RTP timestamp of the picture.
 * @return NEON_OK, NEON_BUSY while a job runs, or NEON_INVALID_PARAM (empty unit, prefix too long).
 */
neon_status_t neon_rtp_stream_send_h264(neon_rtp_stream_t *stream, const neon_rtp_nal_t *units, uint32_t count,
                                        uint32_t timestamp);
/**
 * @brief Queue the job's next packets: until the job is done, the TX ring or the header ring is full, the
 *        rate ceiling holds, or max_packets were queued. Without a route the job is dropped.
 * @param[in,out] stream Handle.
 * @param[in] eth Ethernet driver (neon_net_get_eth()), owned by the caller's context.
 * @param[in] max_packets Bound of this call (latency of the caller's loop), >= 1.
 * @param[out] queued Packets queued by this call; may be NULL.
 * @return NEON_OK (also when nothing could be queued), or the driver's error after which the job was
 *         aborted (NEON_INVALID_PARAM: a payload piece the MAC cannot reach).
 */
neon_status_t neon_rtp_stream_pump(neon_rtp_stream_t *stream, neon_eth_handle_t *eth, uint32_t max_packets,
                                   uint32_t *queued);
/**
 * @brief Drop the rest of the running job (packets already queued still go out).
 * @param[in,out] stream Handle.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_stream_abort(neon_rtp_stream_t *stream);
/**
 * @brief Read the stream state.
 * @param[in] stream Handle.
 * @param[out] status Snapshot.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_stream_get_status(const neon_rtp_stream_t *stream, neon_rtp_stream_status_t *status);
/**
 * @brief Read the counters.
 * @param[in] stream Handle.
 * @param[out] stats Snapshot.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_stream_get_stats(const neon_rtp_stream_t *stream, neon_rtp_stream_stats_t *stats);

#ifdef __cplusplus
}
#endif
#endif /* __NEON_RTP_STREAM_H__ */
