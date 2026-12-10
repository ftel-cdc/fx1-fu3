#ifndef FX1_ISP_BACKEND_H
#define FX1_ISP_BACKEND_H
#include "isp/neon_isp_session.h"
#include "fx1_isp_irq.h"
#include "fx1_isp_profile.h"
#include "fx1_isp_stats.h"
typedef struct {
    fx1_isp_io_t io;
    /* Cache hooks required even on coherent/no-cache platforms (explicit no-op).
     * prepare: clean RAW, clean/invalidate output before DMA. complete: invalidate
     * retired output. Called on whole configured spans, never from ISR. */
    void (*prepare)(void *, uint32_t address, uint32_t bytes, bool output);
    void (*complete)(void *, uint32_t address, uint32_t bytes);
    /* attach runs after IP masked with stable context. detach MUST synchronously
     * disable PLIC/remove handler on hart 0 before returning. release invokes it
     * before dropping the shared claim, including UNSUPPORTED rollback. */
    bool (*attach)(void *);
    void (*detach)(void *);
} fx1_isp_backend_port_t;
typedef struct {
    fx1_isp_backend_port_t port;
    const void *owner;
    neon_isp_session_config_t config;
    neon_isp_session_transaction_t transaction;
    neon_isp_hw_snapshot_t evidence;
    uint32_t version, tune_id, capabilities, published, submitted, recovery_sequence, stop_sequence, setup_sequence;
    neon_isp_session_request_t requests[4];
    /* Select CH1 NV12 instead of default CH0; set before begin. */
    bool ch1_only;
    bool ch2_rgb; /* Native CH1 NV12 + fixed CH2 RGB888 640x640 companion. */
    /* CH0 only, set before begin: FullRes crop to ch0_crop_height rows from row ch0_crop_top, full width
     * (both even; 0 = no crop). A height in whole 16-row macroblocks lets an encoder read the output as is. */
    uint16_t ch0_crop_top, ch0_crop_height;
    uint8_t output_head;
    uint32_t stats_discarded[3], stats_frame[3], stats_profile[3];
    uint32_t stream_error, stream_error_seen, stream_drops, lsc_error, ee_status;
    uint32_t admission_origin, retirement_origin;
    bool counter_tracking;
    unsigned phase;
    uint8_t setup_step; /* stopped mode -> abort -> W1C -> verify */
    uint8_t bank, head;
    uint8_t resident;
    unsigned table_stage, table_index;
    uint8_t bank_resident[2];
    bool bank_resident_valid[2];
    bool outputs_armed, attached, stopping, reset_requested, faulted, recovery_valid;
} fx1_isp_backend_t;
neon_camera_result_t fx1_isp_backend_init(fx1_isp_backend_t *, const fx1_isp_backend_port_t *);
/* Optional owner-side payload filter; CANCELLED means a lease was fast-drained. */
neon_camera_result_t fx1_isp_backend_read_stats_selected(fx1_isp_backend_t *,unsigned,
    neon_isp_stats_sample_t *,fx1_isp_stats_select_fn,void *);
const neon_isp_session_backend_t *fx1_isp_backend_ops(void);
#endif
