#ifndef FX1_ISP_BACKEND_H
#define FX1_ISP_BACKEND_H
#include "isp/neon_isp_session.h"
#include "fx1_isp_irq.h"
#include "fx1_isp_profile.h"
#include "fx1_isp_stats.h"
#ifndef FX1_ISP_CH2_RGB_BASE
#define FX1_ISP_CH2_RGB_BASE 0x81000000u
#endif
#define FX1_ISP_CH2_RGB_SLOT_BYTES 0x0012C000u
#ifndef FX1_ISP_CH2_RGB_SLOT_STRIDE
#define FX1_ISP_CH2_RGB_SLOT_STRIDE FX1_ISP_CH2_RGB_SLOT_BYTES
#endif
#define FX1_ISP_CH2_RGB_SLOT_COUNT 4u
#define FX1_ISP_CH2_RGB_END_EXCLUSIVE \
    (FX1_ISP_CH2_RGB_BASE + FX1_ISP_CH2_RGB_SLOT_STRIDE * FX1_ISP_CH2_RGB_SLOT_COUNT)
#define FX1_ISP_CH2_RGB_WIDTH 640u
#define FX1_ISP_CH2_RGB_HEIGHT 640u
#define FX1_ISP_CH2_RGB_STRIDE 1920u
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
/* CH2 beside CH0 (OUTPUT_ENABLE 5; fox_isp hcmut, fx1_isp_csr_ext.h): packed RGB888 next to the session's CH0 output,
 * for a consumer slower than the video. The session does not retire it: the owner of the ISP takes completed slots
 * with fx1_isp_ch2_done()/fx1_isp_ch2_frame() and gives them back with fx1_isp_ch2_free(). While no slot is free the
 * ISP writes CH0 only and counts the frame in CH2_DROP_COUNT, so a held slot never stalls the video. */
typedef struct {
    bool enabled;
    uint16_t crop_x, crop_y, crop_width, crop_height; /* input window in the active frame, even values */
    uint8_t scale;                                    /* CH2_RESIZER_CTRL.SCALE preset (16: 640x640, 8: 640x360) */
    uint16_t out_width, out_height;                   /* size of that preset, checked against CH2_RESIZER_OUT_W/H */
    uint32_t address[FX1_ISP_CH2_RGB_SLOT_COUNT];     /* first pixel of each slot, 16-byte aligned */
} fx1_isp_ch2_stream_t;
typedef struct {
    fx1_isp_backend_port_t port;
    const void *owner;
    neon_isp_session_config_t config;
    neon_isp_session_transaction_t transaction;
    neon_isp_hw_snapshot_t evidence;
    uint32_t version, tune_id, capabilities, published, rgb_published, submitted, recovery_sequence, stop_sequence, setup_sequence;
    uint32_t ch2_rgb_base; /* Target DDR address; defaults to FX1_ISP_CH2_RGB_BASE. */
    uint32_t ch2_rgb_slot_stride; /* Address spacing; payload size remains SLOT_BYTES. */
    neon_isp_session_request_t requests[4];
    /* Select CH1 NV12 instead of default CH0; set before begin. */
    bool ch1_only;
    bool ch2_rgb; /* Native CH1 NV12 + fixed CH2 RGB888 640x640 companion. */
    /* CH0 only, set before begin: FullRes crop to ch0_crop_height rows from row ch0_crop_top, full width
     * (both even; 0 = no crop). A height in whole 16-row macroblocks lets an encoder read the output as is. */
    uint16_t ch0_crop_top, ch0_crop_height;
    /* CH0 only, set before begin, instead of the crop: RESIZER_CTRL.SCALE preset (6: 1280x720; 0: no resizer) and its
     * size, checked against RESIZER_OUT_W/H. The session's y_stride/uv_stride follow the output width. */
    uint8_t ch0_scale;
    uint16_t ch0_out_width, ch0_out_height;
    fx1_isp_ch2_stream_t ch2_stream; /* CH0 only, set before begin. */
    bool ch2_only; /* Derived when output_rgb888_640x640 is set with zero NV12 spans. */
    bool vp_direct_ingress; /* VP_FX1_V3.0 ISP_INGRESS direct stream mode (IDMA_EN=0). */
    uint8_t output_head;
    uint8_t rgb_slot[NEON_ISP_SESSION_SLOTS];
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
/* ch2_stream slots, by the ISP owner only: completed ones (bit mask, not taken back yet), the ingress frame ID of a
 * completed one (same numbering as the CH0 identities), and slots returned to the ISP (DONE cleared before FREE). */
uint32_t fx1_isp_ch2_done(fx1_isp_backend_t *);
uint32_t fx1_isp_ch2_frame(fx1_isp_backend_t *, unsigned slot);
void fx1_isp_ch2_free(fx1_isp_backend_t *, uint32_t slots);
#endif
