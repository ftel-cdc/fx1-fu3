#ifndef NEON_ISP_SESSION_H
#define NEON_ISP_SESSION_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Single-owner MAS profile/streaming contract; no legacy orchestration adapter. */
#define NEON_ISP_SESSION_ABI 5u
#define NEON_ISP_SESSION_SLOTS 4u
#define NEON_ISP_CAP_PROFILE (1u << 0)
#define NEON_ISP_CAP_OUTPUT_IDENTITY (1u << 1)
#define NEON_ISP_CAP_SAFE_DRAIN (1u << 2)
#define NEON_ISP_SESSION_REQUIRED_CAPS (NEON_ISP_CAP_PROFILE | NEON_ISP_CAP_OUTPUT_IDENTITY | NEON_ISP_CAP_SAFE_DRAIN)
typedef enum {
    NEON_CAMERA_OK, NEON_CAMERA_PENDING, NEON_CAMERA_NO_DATA,
    NEON_CAMERA_BUSY, NEON_CAMERA_INVALID, NEON_CAMERA_UNSUPPORTED,
    NEON_CAMERA_TIMEOUT, NEON_CAMERA_HW_ERROR, NEON_CAMERA_STALE, NEON_CAMERA_CANCELLED
} neon_camera_result_t;

typedef struct { uint32_t address, bytes; } neon_isp_session_span_t;
typedef enum { NEON_ISP_SOURCE_DDR, NEON_ISP_SOURCE_STREAM } neon_isp_source_t;
typedef enum { NEON_ISP_INPUT_PAD, NEON_ISP_INPUT_CROP } neon_isp_input_policy_t;
#define NEON_ISP_NO_INPUT_SLOT UINT8_MAX
typedef struct {
    neon_isp_session_span_t y, uv;
} neon_isp_session_buffer_t;
typedef struct {
    uint32_t width, height, raw_stride, y_stride, uv_stride; /* External W/H; output spans cover derived active W/H. */
    uint32_t dma_alignment; /* Backend must also validate against its actual caps. */
    uint8_t raw_depth, bayer_pattern; /* Linear native RAW10/RAW12; Bayer 0..3; unpacked LE16. */
    neon_isp_source_t source;
    neon_isp_input_policy_t input_policy;
    bool stream_drop; /* Explicit live-source admission policy; does not eliminate post-admission stalls. */
    bool output_rgb888_640x640; /* Request packed RGB888 companion output on the FX1 CH2 route. */
    uint32_t stats_capture_mask; /* AEC/AWB/AF bits 0..2; owner must drain with read_stats. */
    neon_isp_session_span_t inputs[NEON_ISP_SESSION_SLOTS];
    neon_isp_session_buffer_t outputs[NEON_ISP_SESSION_SLOTS];
} neon_isp_session_config_t;
/* Input selection and provenance belong to the source. No submit-time capture
 * timestamp synthesis. Fixed configured allocation/stride is validated at init.
 * Ownership transfers only on OK/PENDING. Reusable after retirement/recovery. */
#define NEON_ISP_TIMEBASE_CORE_COUNTER 1u
#define NEON_ISP_TIMEBASE_ISP_FRAME_COUNTER 2u /* ISP FRAME_COUNTER at admission, not hart mcycle. */
typedef struct {
    uint8_t slot;
    uint32_t tag, capture_timestamp, timebase;
    bool capture_time_valid;
} neon_isp_session_input_t;
typedef struct {
    uint64_t serial;
    neon_isp_session_input_t input;
} neon_isp_session_request_t;
typedef struct {
    const void *data; size_t bytes;
    uint32_t id;
} neon_isp_session_profile_t;
typedef enum { NEON_ISP_APPLY_NEXT, NEON_ISP_APPLY_EXACT } neon_isp_apply_mode_t;
typedef struct {
    neon_isp_session_profile_t profile;
    neon_isp_apply_mode_t mode;
    uint32_t target_frame;
} neon_isp_session_transaction_t;

/* Validity is explicit. Zero is a valid wrapped ingress ID/timestamp. */
#define NEON_ISP_ID_FRAME (1u << 0)
#define NEON_ISP_ID_CONTEXT (1u << 1)
#define NEON_ISP_ID_PROFILE (1u << 2)
#define NEON_ISP_ID_OUTPUT_TIME (1u << 3)
#define NEON_ISP_ID_CAPTURE_TIME (1u << 4)
#define NEON_ISP_ID_STREAM_SEQUENCE (1u << 5)
#define NEON_ISP_ID_ADMISSION_TIME (1u << 6)
typedef struct {
    uint32_t valid, ingress_frame, context_id, profile_id, tag;
    uint32_t output_sof, output_eof, capture_timestamp, timebase;
    uint32_t admission_timestamp, admission_timebase;
    /* Conservative epoch diagnostic, not a per-frame CSI error attribution.
     * Zero does not certify capture integrity or sensor effective controls. */
    uint32_t stream_errors;
} neon_isp_frame_identity_t;

/* Optional packed RGB output associated with a retired frame. The descriptor
 * is valid only while the frame lease is held by the consumer. */
#define NEON_ISP_RGB_FORMAT_NONE 0u
#define NEON_ISP_RGB_FORMAT_RGB888 1u
typedef struct {
    bool valid;
    uint32_t address, bytes;
    uint16_t width, height;
    uint32_t stride, format;
} neon_isp_rgb_output_t;

#define NEON_ISP_DIAG_COMMON (1u << 0)
#define NEON_ISP_DIAG_DMA (1u << 1)
#define NEON_ISP_DIAG_OUTPUT (1u << 2)
#define NEON_ISP_DIAG_TUNE (1u << 3)
#define NEON_ISP_DIAG_STATS (1u << 4)
#define NEON_ISP_DIAG_RECOVERY (1u << 5) /* Stable copied records, not live BUSY. */
#define NEON_ISP_DIAG_AUX (1u << 6)
#define NEON_ISP_DIAG_RECOVERY_LIVE (1u << 7)
#define NEON_ISP_DIAG_STREAM (1u << 8)
typedef struct {
    uint32_t valid;
    uint32_t common_status, common_irq;
    uint32_t dma_status, dma_error, dma_irq;
    uint32_t output_status[3], output_geometry[3], output_irq;
    uint32_t tune_status, tune_error, active_id, active_frame, next_frame;
    uint32_t pipeline_admitted, pipeline_retired, pipeline_peak;
    bool ingress_ready; /* Output ownership armed; STREAM gate actually enabled. */
    uint32_t stats_status[3], stats_drop[3];
    uint32_t lsc_error, ee_status, stream_error, stream_error_seen, stream_drops;
    /* AUX, fox_isp hcmut counters (0 on older RTL): frames admitted without CH2 because every RGB slot was held
     * (CH2 with a YUV channel), CH1-primary input frames dropped for want of a CH1 slot (live stream with DROP). */
    uint32_t ch2_drops, ch1_no_buf_drops;
    uint32_t lsc_profile_status,lsc_load_status,profile_load_stage,tune_mode;
    uint32_t recovery_live_status, recovery_live_sequence;
    uint32_t recovery_status, recovery_sequence, recovery_count;
    struct { uint32_t ingress_frame, outcome; } recovery_records[4];
} neon_isp_hw_snapshot_t;

#define NEON_ISP_OBS_APPLIED (1u << 0)
#define NEON_ISP_OBS_OUTPUT (1u << 1)
#define NEON_ISP_OBS_DRAINED (1u << 2)
#define NEON_ISP_OBS_FAULT (1u << 3)
/* Owner observed hardware acceptance, distinct from API queue acceptance. */
#define NEON_ISP_OBS_APPLY_ARMED (1u << 4)
typedef struct {
    uint32_t flags, applied_id, applied_frame;
    uint32_t output_count;
    struct {
        uint8_t slot, input_slot;
        uint64_t request_serial;
        neon_isp_frame_identity_t identity;
        neon_isp_rgb_output_t rgb;
    } outputs[NEON_ISP_SESSION_SLOTS];
    neon_isp_hw_snapshot_t hardware;
} neon_isp_session_observation_t;

/* All calls are nonblocking and serialized by a single runtime owner.
 * claim/release use the single device claim.
 * begin: stopped setup + INIT/load/confirm/SEAL/baseline APPLY, arms output
 * before ingress. A fresh begin starts the four-slot rotation at slot zero.
 * OK/PENDING only mean accepted, APPLIED must be observed.
 * UNSUPPORTED from begin guarantees no HW mutation. Other errors can retain
 * ownership; caller must drain. Never fall back to legacy profile writes.
 * poll: authoritative status drain, not IRQ-count consumption. OUTPUT is only
 * successful atomic retirement (MAS 9.9.8), including real ingress/profile IDs.
 * A NO_DATA/PENDING observation may still contain an updated hardware snapshot.
 * Backend copies diagnostic/recovery records before W1C or another recovery;
 * handles stats leases/cache synchronization; never fabricates missing metadata.
 * DRAINED proves all AXI, contexts, builders, stats leases, pending APPLY and
 * recovery reconciled; it does not invalidate a consumer-held output.
 * release_outputs: relinquish exactly the retired slot mask; DONE W1C before
 * cache preparation and FREE W1S. When CH2 RGB is enabled, its DONE/FREE pair
 * is retired/re-armed with the companion output, so a held frame stays locked.
 * Direct stream: inputs/raw_stride are zero, SUBMIT returns UNSUPPORTED. Output
 * input_slot=NO_INPUT_SLOT and request_serial=0; tag is stream admission sequence.
 * ADMISSION_TIME identifies the ISP clock at admission, not sensor capture time.
 * read_stats is an optional owner-only payload drain when stats_capture_mask is set.
 * submit: accepts the whole ordered DDR input batch or transfers none on BUSY;
 * at most four requests per call, one W1S VALID after metadata/cache prepare.
 * apply: accepted transaction is immutable; payload stays alive until observed
 * APPLIED or authoritative drain. Busy must leave existing transaction intact.
 * poll emits APPLY_ARMED after CSR acceptance, then APPLIED with actual ID/frame.
 * SOF may be needed between these events; STREAM continues using frame tokens.
 * stop: block ingress, resolve pending APPLY and begin safe drain. Timeout never
 * constitutes drain. No reset escalation is inferred by this interface.
 * release: called only after DRAINED and all consumer/ready outputs returned
 * (or UNSUPPORTED begin). It synchronously masks/detaches any ISR context BEFORE
 * releasing the device claim. Returning from release ends hardware/ISR lifetime.
 */
struct neon_isp_stats_sample;
typedef struct {
    uint32_t abi, capabilities;
    neon_camera_result_t (*claim)(void *device, const void *owner);
    void (*release)(void *device, const void *owner);
    neon_camera_result_t (*begin)(void *device, const neon_isp_session_config_t *, const neon_isp_session_profile_t *);
    neon_camera_result_t (*poll)(void *device, neon_isp_session_observation_t *);
    neon_camera_result_t (*submit)(void *device, const neon_isp_session_request_t *, size_t count);
    neon_camera_result_t (*release_outputs)(void *device, uint32_t slots);
    neon_camera_result_t (*apply)(void *device, const neon_isp_session_transaction_t *);
    neon_camera_result_t (*stop)(void *device);
    /* One completed bank copied/released to caller RAM, never runs algorithms.
     * Serialized owner only. NO_DATA leaves no device lease behind. */
    neon_camera_result_t (*read_stats)(void *, unsigned engine, struct neon_isp_stats_sample *);
} neon_isp_session_backend_t;
#endif
