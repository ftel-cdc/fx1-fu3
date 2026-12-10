/**
 * @file    neon_rtp.h
 * @brief   Neon RTP: uncompressed video (RFC 4175) from frame slots in DRAM over UDP, zero copy.
 * @details A ring of frame slots in DRAM sits between a producer (camera/ISP task) and one streaming
 *          task. The producer takes a free slot (neon_rtp_acquire), fills it (the ISP DMA writes it,
 *          or the CPU), and publishes it (neon_rtp_publish). The streaming task always sends the newest
 *          published frame through its neon_rtp_stream (RFC 4175 packetizer, neon_rtp_stream.h): each
 *          RTP packet is one Ethernet frame whose header comes from a small header ring and whose
 *          payload descriptors point straight into the slot (neon_eth_transmit_ref). A slot returns to the free list once the MAC has read its last packet.
 *          Slot states: FREE -> FILLING (acquire) -> READY (publish) -> SENDING -> FREE. The producer
 *          never waits for the network: without a free slot, acquire takes back the READY frame not
 *          sent yet; a newer publish replaces an older READY frame (both counted as drops). A slot
 *          being sent is never touched.
 *          FreeRTOS only (lwIP tcpip thread of neon_net); all functions from tasks on hart 0, none from
 *          an ISR. One instance.
 * @note    Format: RGB 8 bit (RFC 4175 sampling=RGB, depth=8, pgroup 3 bytes), progressive. A receiver
 *          needs the matching SDP (neon_rtp README, examples/NET_RTP_RAW/tools).
 */
#ifndef __NEON_RTP_H__
#define __NEON_RTP_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_types.h"
#include "neon_net.h"
#include "FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
/** Most frame slots of the ring. */
#define NEON_RTP_SLOTS_MAX 8U
/** Largest width/height: RFC 4175 line number and pixel offset are 15-bit fields. */
#define NEON_RTP_DIMENSION_MAX 32767U
/** Default UDP port of the receiver (and source port). */
#define NEON_RTP_DEFAULT_PORT 5004U
/** Default dynamic RTP payload type (the SDP's a=rtpmap). */
#define NEON_RTP_DEFAULT_PAYLOAD_TYPE 96U
/** RTP clock of video (RFC 4175): 90 kHz. */
#define NEON_RTP_CLOCK_HZ 90000U
/** No slot (neon_rtp_acquire output on failure). */
#define NEON_RTP_NO_SLOT 0xFFFFFFFFUL

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct neon_rtp_handle_s neon_rtp_handle_t;

/** Pixel format of the slots. */
typedef enum {
    NEON_RTP_FORMAT_RGB24 = 0 /**< R, G, B bytes per pixel (RFC 4175 sampling=RGB, depth=8). */
} neon_rtp_format_t;

/** Stream settings (neon_rtp_get_default_config, then the caller's values). */
typedef struct neon_rtp_config_s {
    neon_rtp_format_t format;
    uint32_t width;               /**< Pixels per line, 1..NEON_RTP_DIMENSION_MAX. */
    uint32_t height;              /**< Lines, 1..NEON_RTP_DIMENSION_MAX. */
    uint32_t line_stride_bytes;   /**< Bytes from one line to the next in a slot, >= width * 3. */
    uint8_t *slot_base;           /**< First slot, in memory the MAC reaches (FPGA: DDR4/SYSRAM). */
    uint32_t slot_stride_bytes;   /**< Bytes from one slot to the next, >= line_stride_bytes * height. */
    uint32_t slot_count;          /**< 2..NEON_RTP_SLOTS_MAX (3: one filling, one ready, one sending). */
    uint8_t destination_ip[4];    /**< Receiver (unicast). Off the subnet: sent to the gateway's MAC. */
    uint8_t destination_mac[6];   /**< All zero: resolved by ARP (receiver or gateway); else used as is. */
    uint16_t destination_port;    /**< Receiver's RTP port. */
    uint16_t source_port;
    uint8_t payload_type;         /**< 96..127, as in the receiver's SDP. */
    uint32_t ssrc;                /**< RTP synchronization source. */
    uint32_t max_rate_kbps;       /**< Pacing ceiling of the payload sent (UDP), 0: no pacing. */
    UBaseType_t task_priority;    /**< Streaming task; at most the tcpip thread's priority. */
    uint32_t task_stack_words;    /**< Streaming task stack, >= configMINIMAL_STACK_SIZE. */
} neon_rtp_config_t;

/** Counters (neon_rtp_get_stats). */
typedef struct neon_rtp_stats_s {
    uint32_t frames_published;    /**< neon_rtp_publish calls accepted. */
    uint32_t frames_sent;         /**< Frames whose every packet was queued to the MAC. */
    uint32_t frames_replaced;     /**< READY frames replaced by a newer publish before being sent. */
    uint32_t frames_taken_back;   /**< READY frames taken back by acquire (no free slot). */
    uint32_t frames_unrouted;     /**< Frames dropped: receiver's MAC unknown (ARP pending). */
    uint32_t frames_aborted;      /**< Frames cut short by a driver error (TX halted, link down). */
    uint32_t packets_sent;        /**< RTP packets queued. */
    uint64_t payload_bytes_sent;  /**< Pixel bytes queued. */
    uint32_t tx_ring_waits;       /**< Ticks waited for TX descriptors or header buffers. */
    uint32_t pacing_waits;        /**< Ticks waited by the rate ceiling. */
    uint32_t arp_requests;        /**< ARP requests sent for the receiver (or gateway). */
    uint32_t last_frame_ms;       /**< Time to queue the last frame sent. */
} neon_rtp_stats_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Fill the default settings: RGB24 640 x 480, port 5004 both ways, payload type 96, 80 Mbit/s
 *        ceiling, priority 3, 1024-word stack. The caller sets slots and receiver.
 * @param[out] config Settings.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_get_default_config(neon_rtp_config_t *config);
/**
 * @brief Take the single instance and check the settings; no task yet, every slot FREE.
 * @param[out] handle Receives the handle.
 * @param[in] net Network manager (neon_net_init); started before neon_rtp_start().
 * @param[in] config Settings, copied.
 * @return NEON_OK, NEON_BUSY if already taken, NEON_ERROR (no heap for the queue), or NEON_INVALID_PARAM
 *         (geometry, slots, ports, payload type).
 */
neon_status_t neon_rtp_init(neon_rtp_handle_t **handle, neon_net_handle_t *net, const neon_rtp_config_t *config);
/**
 * @brief Start the streaming task. The receiver's MAC is resolved by ARP in the background.
 * @param[in,out] handle Initialized handle.
 * @return NEON_OK, NEON_BUSY if already started or the network is not running, NEON_ERROR (task).
 */
neon_status_t neon_rtp_start(neon_rtp_handle_t *handle);
/**
 * @brief Take a slot to fill (producer).
 * @param[in,out] handle Initialized handle.
 * @param[in] timeout_ms Wait for a free slot; then the READY frame not sent yet is taken back.
 * @param[out] slot Slot index (NEON_RTP_NO_SLOT on failure).
 * @param[out] buffer First pixel of the slot (line_stride_bytes per line).
 * @return NEON_OK, NEON_TIMEOUT when every slot is filling or being sent, or NEON_INVALID_PARAM.
 * @note A DMA master that fills the slot (ISP) follows the BSP ownership contract around its run:
 *       fx1_dma_prepare(buffer, size, FX1_DMA_FROM_DEVICE) before, fx1_dma_complete() after.
 */
neon_status_t neon_rtp_acquire(neon_rtp_handle_t *handle, uint32_t timeout_ms, uint32_t *slot, uint8_t **buffer);
/**
 * @brief Hand a filled slot to the streaming task (producer). Replaces an older READY frame.
 * @param[in,out] handle Initialized handle.
 * @param[in] slot Index from neon_rtp_acquire, in state FILLING.
 * @param[in] rtp_timestamp 90 kHz capture time (neon_rtp_get_clock()), same for every packet of the frame.
 * @return NEON_OK or NEON_INVALID_PARAM (wrong slot or state).
 * @note The slot's memory is made visible to the MAC here (fx1_dma_prepare, FX1_DMA_TO_DEVICE); the
 *       producer does not touch it again.
 */
neon_status_t neon_rtp_publish(neon_rtp_handle_t *handle, uint32_t slot, uint32_t rtp_timestamp);
/**
 * @brief Give an acquired slot back unsent (capture failed).
 * @param[in,out] handle Initialized handle.
 * @param[in] slot Index in state FILLING.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_cancel(neon_rtp_handle_t *handle, uint32_t slot);
/**
 * @brief 90 kHz clock for RTP timestamps (from the platform time base).
 * @return Current value, wrapping at 2^32.
 */
uint32_t neon_rtp_get_clock(void);
/**
 * @brief Read the counters.
 * @param[in] handle Initialized handle.
 * @param[out] stats Snapshot.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_get_stats(neon_rtp_handle_t *handle, neon_rtp_stats_t *stats);
/**
 * @brief Stop the streaming task after the frame in progress, and wait until the MAC has released
 *        every slot. Slots still READY or FILLING keep their state.
 * @param[in,out] handle Started handle.
 * @param[in] timeout_ms Bound of the wait.
 * @return NEON_OK, NEON_TIMEOUT (task still running or slots still with the MAC), NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_stop(neon_rtp_handle_t *handle, uint32_t timeout_ms);
/**
 * @brief Release the instance (stopped handle).
 * @param[in,out] handle Handle.
 * @return NEON_OK, NEON_BUSY while started, or NEON_INVALID_PARAM.
 */
neon_status_t neon_rtp_deinit(neon_rtp_handle_t *handle);

#ifdef __cplusplus
}
#endif
#endif /* __NEON_RTP_H__ */
