/**
 * @file    cam_tx.h
 * @brief   Camera examples (NET_CAM_STREAM, NET_CAM_H264): one RTP/UDP session sent by a FreeRTOS task, zero copy.
 * @details The "cam_tx" task owns one neon_rtp_stream (raw RFC 4175 frames or H.264 RFC 6184 access units). The
 *          application queues jobs (cam_tx_submit); the task starts each one and pumps its packets to the MAC
 *          in batches of CAM_TX_BATCH under LOCK_TCPIP_CORE() (neon_net's driver owner lock), sleeping one tick
 *          when the TX ring, the header ring or the rate ceiling holds it back. A job's memory (frame buffer,
 *          NAL area) stays with the MAC until the ticket of its last packet has retired; the task then calls
 *          the done callback with the job's tag. It also keeps the next hop resolved (ARP, every
 *          CAM_TX_RESOLVE_MS) and aborts a job that made no progress for CAM_TX_STALL_MS (link down).
 *          NET_CAM_STREAM builds this file; NET_CAM_H264 builds it from examples/NET_CAM_STREAM.
 */
#ifndef __CAM_TX_H__
#define __CAM_TX_H__

#include <stdbool.h>
#include <stdint.h>
#include "neon_net.h"
#include "neon_rtp_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Packets queued per core-lock hold: bounds how long the tcpip thread waits for the lock. */
#define CAM_TX_BATCH 32U
#define CAM_TX_RESOLVE_MS 100U
#define CAM_TX_STALL_MS 2000U
/** Most jobs queued behind the running one. */
#define CAM_TX_QUEUE_MAX 2U

/** Job kinds. */
typedef enum {
    CAM_TX_RAW = 0, /**< raw video frame (neon_rtp_stream_send_raw) */
    CAM_TX_H264     /**< H.264 access unit (neon_rtp_stream_send_h264) */
} cam_tx_kind_t;

/** One job. */
typedef struct {
    cam_tx_kind_t kind;
    uint32_t tag;       /**< caller's id, given back to the done callback (frame buffer, NAL area) */
    uint32_t timestamp; /**< 90 kHz RTP timestamp */
    neon_rtp_raw_frame_t raw;
    uint32_t unit_count;
    neon_rtp_nal_t units[NEON_RTP_H264_UNITS_MAX];
} cam_tx_job_t;

/**
 * @brief The MAC has read every packet of the job, or none reached it (dropped, aborted, unrouted).
 * @note Runs in the "cam_tx" task with the lwIP core lock held: no blocking call.
 */
typedef void (*cam_tx_done_fn)(uint32_t tag);

/** cam_tx_open() settings. */
typedef struct {
    neon_rtp_stream_config_t rtp; /**< session (receiver, ports, SSRC, rate ceiling) */
    uint32_t priority;            /**< "cam_tx" task priority (below the tcpip thread) */
    uint32_t queue_jobs;          /**< 1..CAM_TX_QUEUE_MAX */
    cam_tx_done_fn done;
} cam_tx_config_t;

/** Counters (cam_tx_get_stats). */
typedef struct {
    neon_rtp_stream_stats_t rtp;
    uint32_t jobs;         /**< jobs started */
    uint32_t start_errors; /**< jobs refused by the packetizer (geometry, units) */
    uint32_t stalls;       /**< jobs aborted after CAM_TX_STALL_MS without progress */
    uint32_t waits;        /**< one-tick sleeps on a full ring or the rate ceiling */
    uint32_t routed;       /**< next hop MAC known */
    uint64_t pump_ticks;   /**< fx1_mtime ticks in neon_rtp_stream_pump() */
    uint64_t lock_ticks;   /**< fx1_mtime ticks waiting for the lwIP core lock */
} cam_tx_stats_t;

/**
 * @brief Open the session, wait up to arp_wait_ms for the next hop's MAC, start the task.
 * @param[in] net Started network (neon_net_start + neon_net_wait_ready).
 * @param[in] config Settings, copied.
 * @param[in] arp_wait_ms First ARP resolution wait.
 * @return NEON_OK, or the neon_rtp_stream / FreeRTOS failure (NEON_ERROR).
 */
neon_status_t cam_tx_open(neon_net_handle_t *net, const cam_tx_config_t *config, uint32_t arp_wait_ms);
/**
 * @brief Queue a job, waiting at most timeout_ms for room.
 * @return NEON_OK, NEON_BUSY (queue full or closing): the caller keeps its memory.
 */
neon_status_t cam_tx_submit(const cam_tx_job_t *job, uint32_t timeout_ms);
/**
 * @brief Wait until no job runs or waits (the newest frame can be taken now), at most timeout_ms.
 * @return 1 when idle, 0 on timeout.
 */
int cam_tx_wait_idle(uint32_t timeout_ms);
/**
 * @brief Stop taking jobs, let the queued ones go out and every ticket retire (at most drain_ms), stop the task,
 *        close the session. Remaining jobs are aborted and their done callbacks called.
 */
void cam_tx_close(uint32_t drain_ms);
/** @brief Read the counters. */
void cam_tx_get_stats(cam_tx_stats_t *stats);

#ifdef __cplusplus
}
#endif
#endif /* __CAM_TX_H__ */
