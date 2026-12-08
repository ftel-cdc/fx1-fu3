#ifndef ISP_STREAM_H
#define ISP_STREAM_H

#include <stddef.h>
#include <stdint.h>
#include "isp_types.h"
#include "isp_iq_interpolation.h"

typedef enum {
    ISP_PIXEL_RAW_BAYER = 1,
    ISP_PIXEL_NV12 = 2,
    ISP_PIXEL_RGB888 = 3
} isp_pixel_format_t;

typedef enum {
    ISP_CH_PREVIEW = 0,
    ISP_CH_VIDEO = 1,
    ISP_CH_AI = 2
} isp_channel_t;
#define ISP_OUTPUT_CHANNELS 3u

/* Buffer memory and DMA address are supplied by BSP, not allocated by SDK. */
typedef struct {
    void *cpu_address;
    uintptr_t dma_address;
    size_t capacity;
    uint32_t stride;
    isp_pixel_format_t format;
    uint64_t frame_id;
} isp_frame_buffer_t;

typedef enum {
    ISP_EVENT_SOF,
    ISP_EVENT_EOF,
    ISP_EVENT_STATS_READY,
    ISP_EVENT_FRAME_READY,
    ISP_EVENT_CSI_ERROR,
    ISP_EVENT_DMA_ERROR,
    ISP_EVENT_CONTROLS_APPLIED
} isp_event_type_t;

typedef struct {
    isp_event_type_t type;
    uint64_t frame_id;
    uint64_t timestamp_us;
    uint32_t detail;
    /* Backend attaches the generation supplied to prepare(), including errors. */
    uint64_t stream_id;
    uint32_t context_id;
    uint32_t buffer_id;
    uint64_t buffer_token;
    size_t bytes_used;
    uint32_t channel_id;
    uint64_t sensor_frame_id;
    uint32_t profile_id;
} isp_event_t;

/* Camera-service boundary between runtime and board/backend (the narrow RTOS
 * equivalent of the relevant CSL services). Implement with the board driver,
 * RTOS queue and DMA stack; no Android UMD/KMD or generic fence ABI is implied.
 * Implement in the RTL backend and call from an RTOS worker after IRQ enqueue.
 * collect_stats may snapshot frame-latched CSR registers (current FTEL CSR) or
 * normalize a DMA-backed stats packet (if a later RTL revision adds that path). */
typedef struct {
    void *user;
    /* queue_buffer accepts ownership only on ISP_OK; no synchronous callback
     * into runtime. Return id/token unchanged with FRAME_READY. */
    isp_status_t (*queue_buffer)(void *user, uint32_t buffer_id, uint64_t token,
                                  const isp_frame_buffer_t *buffer);
    /* Return EAGAIN for nonblocking empty, ETIMEDOUT for a timed wait.
     * An ISR queue overflow must surface as EIO, never silently drop events. */
    isp_status_t (*next_event)(void *user, isp_event_t *event, uint32_t timeout_ms);
    /* Return EAGAIN if the snapshot aged out. Backend owns/recycles raw stats
     * storage, including frames which runtime drops without collecting. Zone and
     * histogram pointers in normalized must remain valid through the synchronous
     * 3A callback made before the worker handles another event. */
    isp_status_t (*collect_stats)(void *user, uint64_t frame_id,
                                  isp_stats_t *normalized);
    /* Called while stopped, before buffers/start. Clear previous events, set
     * the stream generation and stage initial controls/IQ with context_id=0.
     * Report CONTROLS_APPLIED for that baseline at its first effective frame.
     * Input parameters are consumed/copied before returning. */
    isp_status_t (*prepare)(void *user, uint64_t stream_id,
                             const isp_sensor_mode_t *mode,
                             const isp_controls_t *initial_controls,
                             const isp_static_cfg_t *initial_iq);
    /* Synchronous ownership barrier, also valid after partial start/fault.
     * ISP_OK guarantees no DMA access to queued buffers and no future pending
     * controls; discard queued backend events. Failure retains ownership. */
    isp_status_t (*quiesce)(void *user);
    /* Release board/device resources, including after partial driver init.
     * Called only with capture quiesced. Restore driver context for next init. */
    isp_status_t (*shutdown)(void *user);
    /* Required for multi-channel runtime. IDs are slots local to channel.
     * Return channel/id/token unchanged in FRAME_READY. */
    isp_status_t (*queue_buffer_channel)(void *user, uint32_t channel_id,
        uint32_t buffer_id, uint64_t token, const isp_frame_buffer_t *buffer);
    /* Optional replacement for prepare, with first-frame gain/CCT IQ context.
     * Initial CCT has source frame/context IDs zero because no stats exist yet.
     * Consume the context before starting capture; fallback prepare still gets
     * initial WB controls but does not receive CCT-dependent IQ selection. */
    isp_status_t (*prepare_with_triggers)(void *user, uint64_t stream_id,
                             const isp_sensor_mode_t *mode,
                             const isp_controls_t *initial_controls,
                             const isp_static_cfg_t *initial_iq,
                             const isp_iq_trigger_context_t *initial_triggers);
} isp_stream_ops_t;

#endif
