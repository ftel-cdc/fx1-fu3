/**
 * @file    cam_whip.h
 * @brief   NET_CAM_WEBRTC: the WebRTC (WHIP) publisher of the camera's H.264 access units, sent by a FreeRTOS task.
 * @details cam_whip_open() posts the WHIP offer (neon_webrtc: libpeer, DTLS 1.2 server, SRTP AEAD_AES_128_GCM on the
 *          AES-GCM engine); cam_whip_wait_connected() waits for ICE + DTLS-SRTP. The encoder task then queues one job
 *          per access unit (cam_whip_submit): its NAL units as h264enc_split left them in a NAL area of the DDR4
 *          (restored header bytes in a prefix) plus SPS/PPS copies. The "cam_whip" task copies the units into the
 *          SYSRAM back to back (the encoder's slice with aligned 32-bit loads and stores), gives the NAL area back
 *          at once (done callback), then hands the NAL units to neon_webrtc_send_video_nalus() with the capture
 *          timestamp: libpeer packetizes each one (RFC 6184 FU-A, no start-code scan), every RTP packet is
 *          encrypted by the AES-GCM engine and, with config.net, goes straight to the Ethernet driver (lwIP keeps
 *          the socket, ARP and the fallback). cam_whip_close() drains the queue and deletes the WHIP session.
 */
#ifndef __CAM_WHIP_H__
#define __CAM_WHIP_H__

#include <stdint.h>
#include "neon_net.h"
#include "neon_types.h"
#include "neon_webrtc.h"
#include "h264enc_split.h"

#ifdef __cplusplus
extern "C" {
#endif

/** NAL units of one job: the encoder chunk's units plus SPS and PPS sent again before an IDR picture. */
#define CAM_WHIP_UNITS_MAX (H264ENC_SPLIT_MAX_UNITS + 2U)
/** Jobs waiting behind the one being sent (one per NAL area of the encoder). */
#define CAM_WHIP_QUEUE_MAX 2U
/** Largest access unit (SYSRAM buffer): an I picture 1920x1072 at QP 28 is about 100 KiB. */
#define CAM_WHIP_AU_MAX_BYTES (512U * 1024U)

/** One NAL unit of a job. */
typedef struct {
    uint8_t prefix[3];    /**< NAL bytes that come before `addr` (WA1 restored header) */
    uint8_t prefix_bytes; /**< 0..3 */
    uint32_t addr;        /**< rest of the NAL unit: encoder chunk (DDR4) or a CPU copy (SPS/PPS) */
    uint32_t size_bytes;
} cam_whip_unit_t;

/** One access unit. */
typedef struct {
    uint32_t tag;       /**< caller's id (NAL area), given back to the done callback */
    uint32_t timestamp; /**< RTP timestamp, 90 kHz media clock (capture time) */
    uint32_t unit_count;
    cam_whip_unit_t units[CAM_WHIP_UNITS_MAX];
} cam_whip_job_t;

/**
 * @brief The job's NAL units have been copied (or the job was dropped): its memory may be reused.
 * @note Runs in the "cam_whip" task: no long blocking call.
 */
typedef void (*cam_whip_done_fn)(uint32_t tag);

/** cam_whip_open() settings. */
typedef struct {
    const char *whip_url;     /**< http://host:port/<path>/whip */
    const char *bearer_token; /**< "" or NULL: none */
    uint32_t video_fps;       /**< nominal rate (SDP and the default RTP step; the jobs carry their timestamps) */
    uint32_t priority;        /**< "cam_whip" task priority */
    neon_net_handle_t *net;   /**< UDP straight to this interface's driver (neon_webrtc_config_t.net); NULL: lwIP */
    cam_whip_done_fn done;
} cam_whip_config_t;

/** Counters (cam_whip_get_stats). */
typedef struct {
    neon_webrtc_stats_t webrtc; /**< session counters (state, frames, bytes, SRTP, SRTCP, PLI, connect_ms) */
    uint32_t jobs;              /**< access units taken from the queue */
    uint32_t too_large;         /**< access units larger than CAM_WHIP_AU_MAX_BYTES (not sent) */
    uint32_t send_errors;       /**< neon_webrtc_send_video_at() failures */
    uint32_t keyframe_requests; /**< PLI/FIR taken (I P I P: the next I picture is at most one frame away) */
    uint32_t au_max_bytes;      /**< largest access unit */
    uint64_t copy_ticks;        /**< fx1_mtime ticks copying NAL units into the access unit */
    uint64_t send_ticks;        /**< fx1_mtime ticks in neon_webrtc_send_video_nalus() (RTP, SRTP, UDP) */
} cam_whip_stats_t;

/**
 * @brief WHIP offer/answer (blocking HTTP exchange), then the "cam_whip" task; ICE and DTLS run in neon_webrtc's
 *        session task.
 * @param[in] config Settings (strings copied by neon_webrtc).
 * @return NEON_OK, the neon_webrtc_whip_start() failure (HTTP status in cam_whip_get_stats) or NEON_ERROR (task,
 *         queue).
 */
neon_status_t cam_whip_open(const cam_whip_config_t *config);
/**
 * @brief Wait for ICE + DTLS-SRTP at most timeout_ms.
 * @return NEON_OK (connected), NEON_TIMEOUT or NEON_ERROR (failed or closed).
 */
neon_status_t cam_whip_wait_connected(uint32_t timeout_ms);
/**
 * @brief Queue an access unit, waiting at most timeout_ms for room.
 * @return NEON_OK, NEON_BUSY (queue full, closing or not open): the caller keeps its memory.
 */
neon_status_t cam_whip_submit(const cam_whip_job_t *job, uint32_t timeout_ms);
/**
 * @brief Stop taking jobs, send the queued ones (at most drain_ms), stop the task, delete the WHIP session.
 *        Jobs left are dropped and their done callbacks called.
 */
void cam_whip_close(uint32_t drain_ms);
/** @brief Read the counters (session counters included). */
void cam_whip_get_stats(cam_whip_stats_t *stats);

#ifdef __cplusplus
}
#endif
#endif /* __CAM_WHIP_H__ */
