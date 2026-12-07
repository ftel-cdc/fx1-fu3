#ifndef ISP_RUNTIME_H
#define ISP_RUNTIME_H

#include "isp_sdk.h"
#include "isp_stream.h"
#include "isp_debug.h"

#define ISP_RUNTIME_MAX_CHANNEL_BUFFERS 8u
#define ISP_RUNTIME_MAX_BUFFERS (ISP_OUTPUT_CHANNELS * ISP_RUNTIME_MAX_CHANNEL_BUFFERS)
#define ISP_RUNTIME_HISTORY 16u
#define ISP_RUNTIME_DEBUG_HISTORY 16u

typedef enum {
    ISP_RUNTIME_CLOSED = 0,
    ISP_RUNTIME_READY,
    ISP_RUNTIME_RUNNING,
    ISP_RUNTIME_DRAINING, /* Stopped, waiting for consumer-held frames. */
    ISP_RUNTIME_FAULT
} isp_runtime_state_t;

typedef enum {
    ISP_BUFFER_FREE = 0,
    ISP_BUFFER_QUEUED,
    ISP_BUFFER_READY,
    ISP_BUFFER_HELD
} isp_buffer_state_t;

typedef enum {
    ISP_REQUEST_EMPTY = 0,
    ISP_REQUEST_PENDING,
    ISP_REQUEST_APPLIED,
    ISP_REQUEST_CANCELLED
} isp_request_state_t;

typedef struct {
    uint32_t channel_id;
    uint32_t width, height;
    const isp_frame_buffer_t *buffers;
    uint32_t buffer_count; /* 2..ISP_RUNTIME_MAX_CHANNEL_BUFFERS */
} isp_runtime_channel_config_t;

/* Legacy configuration: one contiguous NV12 output: Y stride*height, followed by UV stride*height/2.
 * Width/height come from the selected sensor mode; all output strides match.
 * Alignment is the requirement supplied by the chosen DMA/encoder backend.
 * RAW capture buffers remain private to that backend in this first runtime. */
typedef struct {
    const isp_frame_buffer_t *buffers;
    uint32_t buffer_count; /* Legacy CH0: 2..ISP_RUNTIME_MAX_CHANNEL_BUFFERS */
    uint32_t dma_alignment; /* Nonzero power of two; stride is aligned too. */
    uint32_t request_grace_frames; /* Extra SOFs allowed for delayed ACK events. */
    /* Optional explicit output pools; NULL/count=0 selects legacy CH0 config.
     * CH0/1 NV12, CH2 RGB888; no memory overlap across any enabled pool.
     * BSP prepare must configure matching output geometry and enable mask. */
    const isp_runtime_channel_config_t *channels;
    uint32_t channel_count;
} isp_runtime_config_t;

/* A lease is a COPY. Pass the original channel_id/stream_id/buffer_id/token back.
 * A valid release consumes the lease even if subsequent requeue fails and
 * faults the runtime. An invalid lease returns EINVAL without changing ownership. */
typedef struct {
    uint64_t stream_id;
    uint64_t token;
    uint64_t timestamp_us;
    uint32_t buffer_id;
    isp_frame_buffer_t buffer;
    uint32_t width;
    uint32_t height;
    size_t uv_offset;
    size_t bytes_used;
    uint32_t context_id;
    uint8_t controls_valid;
    isp_controls_t controls;
    uint32_t channel_id;
    uint64_t sensor_frame_id;
    uint32_t profile_id;
} isp_runtime_frame_t;

typedef struct {
    uint64_t sofs;
    uint64_t missing_sofs;
    uint64_t stats_processed;
    uint64_t stats_dropped;
    uint64_t requests_queued;
    uint64_t requests_applied;
    uint64_t requests_cancelled;
    uint64_t frames_completed;
    uint64_t frames_discarded;
    uint64_t stale_events;
    uint64_t faults;
} isp_runtime_counters_t;

typedef struct {
    isp_runtime_state_t state;
    isp_status_t last_error;
    uint64_t stream_id;
    uint32_t queued_buffers;
    uint32_t ready_buffers;
    uint32_t held_buffers;
    uint32_t pending_requests;
    isp_runtime_counters_t counters;
} isp_runtime_status_t;

/* Exposed for caller-allocated static storage; fields are runtime-private.
 * Zero initialize once. All APIs, including status/release, belong to ONE
 * serialized worker. ISR/encoder tasks enqueue messages to that worker using
 * BSP queues; none of these APIs are ISR-safe or reentrant. No heap allocation. */
typedef struct {
    isp_sdk_t sdk;
    isp_driver_ops_t device;
    isp_stream_ops_t stream;
    isp_runtime_state_t state;
    isp_status_t last_error;
    isp_runtime_counters_t counters;
    uint32_t buffer_count;
    uint32_t request_grace_frames;
    size_t uv_offset;
    size_t frame_bytes;
    uint64_t stream_id;
    uint64_t next_token;
    uint64_t next_context;
    uint64_t first_sof;
    uint64_t last_sof;
    uint64_t last_stats;
    uint64_t last_frame;
    uint8_t have_sof;
    uint8_t have_stats;
    uint8_t have_frame;
    uint8_t baseline_pending;
    uint8_t quiesced;
    isp_controls_t initial_controls;
    isp_runtime_debug_sink_fn debug_sink;
    void *debug_sink_user;
    uint32_t pipeline_block_mask;
    uint32_t pipeline_block_count;
    uint32_t pipeline_crc32;
    uint32_t next_debug_record;
    uint32_t debug_record_count;
    isp_debug_record_t debug_records[ISP_RUNTIME_DEBUG_HISTORY];
    struct {
        uint32_t offset, count;
        uint64_t last_frame;
        uint8_t enabled, have_frame;
    } channels[ISP_OUTPUT_CHANNELS];
    struct {
        isp_buffer_state_t state;
        isp_runtime_frame_t frame;
    } buffers[ISP_RUNTIME_MAX_BUFFERS];
    struct {
        isp_request_state_t state;
        isp_frame_request_t request;
    } history[ISP_RUNTIME_HISTORY];
} isp_runtime_t;

isp_status_t isp_runtime_init(isp_runtime_t *runtime,
                              const isp_runtime_config_t *config,
                              const isp_driver_ops_t *device,
                              const isp_stream_ops_t *stream,
                              const isp_package_t *package, uint32_t actual_hw_id);
isp_status_t isp_runtime_set_3a(isp_runtime_t *runtime, const isp_3a_ops_t *algorithm);
/* READY only. Optional sink runs synchronously in the camera worker, first
 * after stats processing and again when its target controls are confirmed or
 * cancelled. It must be bounded and must not call runtime APIs. */
isp_status_t isp_runtime_set_debug_sink(isp_runtime_t *runtime,
                                        isp_runtime_debug_sink_fn sink,
                                        void *user);
/* Copy the newest retained record matching stats_frame_id. The bounded history
 * keeps up to ISP_RUNTIME_DEBUG_HISTORY frames and overwrites the oldest. */
isp_status_t isp_runtime_get_debug_record(const isp_runtime_t *runtime,
                                          uint64_t stats_frame_id,
                                          isp_debug_record_t *out);
/* READY only. Set and normalize the baseline applied by the next start.
 * Use a hold-controls 3A callback for manual exposure/WB bring-up. */
isp_status_t isp_runtime_set_initial_controls(isp_runtime_t *runtime,
                                              const isp_controls_t *controls);
isp_status_t isp_runtime_start(isp_runtime_t *runtime);
/* Worker waits on the BSP queue, then dispatches one event. Timeout is a wait
 * result, not an automatic camera fault. Worker owns wall-clock watchdog policy. */
isp_status_t isp_runtime_step(isp_runtime_t *runtime, uint32_t timeout_ms);
isp_status_t isp_runtime_dispatch(isp_runtime_t *runtime, const isp_event_t *event);
isp_status_t isp_runtime_acquire_frame(isp_runtime_t *runtime, isp_runtime_frame_t *out);
isp_status_t isp_runtime_acquire_frame_channel(isp_runtime_t *runtime,
    uint32_t channel_id, isp_runtime_frame_t *out);
isp_status_t isp_runtime_release_frame(isp_runtime_t *runtime, const isp_runtime_frame_t *frame);
isp_status_t isp_runtime_stop(isp_runtime_t *runtime);
/* Close refuses held leases. On FAULT, stop/quiesce first, release consumers,
 * close and init again; reset any caller-owned 3A context before re-registering. */
isp_status_t isp_runtime_close(isp_runtime_t *runtime);
isp_status_t isp_runtime_get_status(const isp_runtime_t *runtime, isp_runtime_status_t *out);

#endif
