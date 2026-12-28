#ifndef VP1902_ISP_BRIDGE_H
#define VP1902_ISP_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>
#include "isp/platform/fx1/fx1_isp_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t (*vp1902_cycles_fn)(void *user);
typedef void (*vp1902_isp_obs_fn)(void *user, const neon_isp_session_observation_t *obs);

typedef struct {
    fx1_isp_io_t io;
    vp1902_cycles_fn cycles;
    void *cycles_user;
    uint32_t cpu_hz;
    uint32_t ch2_rgb_base;
    uint32_t ch2_rgb_stride;
    const fx1_isp_profile_t *initial_profile; /* Optional tuned startup profile (NULL = baseline) */
    vp1902_isp_obs_fn on_observation;         /* Optional 3A observation hook */
    void *obs_user;
} Vp1902IspPort;

typedef struct {
    uint8_t  slot;
    uint32_t frame_id;          /* Hardware CSR TUNE_CH2_BUF0_FRAME + 4*slot */
    uint32_t profile_id;        /* Hardware CSR TUNE_CH2_BUF0_PROFILE + 4*slot */
    uint32_t rgb_addr;          /* PL DDR4 address: ch2_rgb_base + slot * ch2_rgb_stride */
    uint32_t rgb_bytes;         /* 640 * 640 * 3 = 1,228,800 B */
    uint32_t sof_ts;
    uint32_t eof_ts;
    uint32_t stream_errors;
    uint32_t done_csr_locked;   /* Snapshot of CH2_ODMA_BUF_DONE while slot is locked */
    uint32_t free_csr_locked;   /* Snapshot of CH2_ODMA_BUF_FREE while slot is locked */
    uint32_t done_csr_released; /* Snapshot of CH2_ODMA_BUF_DONE after release */
    uint32_t free_csr_released; /* Snapshot of CH2_ODMA_BUF_FREE after release */
    uint32_t recycled_stale;    /* Older published slots auto-returned before locking latest */
} Vp1902IspFrame;

typedef struct {
    uint32_t common_ver_id;
    uint32_t tune_id;
    uint32_t tune_rev;
    uint32_t output_enable;
    uint32_t common_status;
    uint32_t dma_ctrl;
    uint32_t dma_stat;
    uint32_t input_stream_frames;
    uint32_t ch1_frame_count;
    uint32_t ch1_buf_done;
    uint32_t ch1_buf_free;
    uint32_t ch2_frame_count;
    uint32_t ch2_buf_done;
    uint32_t ch2_buf_free;
    uint32_t ch2_slot_frame[4];
    uint32_t ch2_geom_status;
    uint32_t ch2_out_w;
    uint32_t ch2_out_h;
    uint32_t tune_error;
    uint32_t dma_err;
    uint32_t lsc_error;
    uint32_t total_frames;
    uint32_t last_frame_id;
    uint32_t last_profile_id;
    uint32_t stream_error_seen;
    uint32_t stream_drops;
    uint32_t stale_recycled_total;
    uint32_t fault;
    bool     started;
} Vp1902IspStatus;

typedef struct {
    fx1_isp_backend_t backend;
    fx1_isp_profile_t profile;
    neon_isp_session_config_t config;
    neon_isp_session_observation_t observation;
    const neon_isp_session_backend_t *ops;
    Vp1902IspPort port;

    bool started;
    bool returning;
    bool capture_armed;
    bool keep_latest;
    bool captured_valid;
    uint32_t held_mask;
    uint32_t fault;
    uint32_t return_sequence;
    uint32_t total_frames;
    uint32_t last_frame_id;
    uint32_t last_profile_id;
    uint32_t stream_error_seen;
    uint32_t stream_drops;
    uint32_t stale_recycled_total;
    Vp1902IspFrame captured;
} Vp1902IspBridge;

/* Fills a default bare-metal FX1_VP1902 port pointing at 0x08210000 and PL DDR4 CH2 slots. */
void vp1902_isp_default_port(Vp1902IspPort *port);

/* Populates the board-proven 1920x1080 RAW10 RGGB -> CH2 640x640 RGB888 baseline profile. */
void vp1902_isp_fill_baseline_profile(fx1_isp_profile_t *p);

/* Probes ISP IDs, runs MAS 9.9.8 takeover recovery, initializes CH2-only RGB888 stream mode,
 * arms all 4 CH2 slots (CH2_ODMA_BUF_FREE = 0xF), and waits for ingress_ready.
 * Returns 0 on success, negative error code on failure. */
int vp1902_isp_init(Vp1902IspBridge *br, const Vp1902IspPort *port);

/* Non-blocking ISP polling service: retires completed CH2 slots, tracks newest frame ID from
 * TUNE_CH2_BUF0_FRAME+4*slot, and immediately returns non-held slots via CH2_ODMA_BUF_DONE W1C
 * + CH2_ODMA_BUF_FREE W1S so ISP ODMA never stalls. Safe to call during NPU inference or UART TX. */
void vp1902_isp_pump(Vp1902IspBridge *br);

/* Ultra-low-overhead NPU-safe pump: checks CH2_ODMA_BUF_DONE (1 CSR read) and skips full poll()
 * when no non-held CH2 slot completed, keeping DDR3 contention near zero during NPU/postproc. */
void vp1902_isp_pump_fast(Vp1902IspBridge *br);

/* Zero-wait keep-latest mode: while enabled, vp1902_isp_pump() keeps at most 1 single
 * newest completed CH2 slot locked (leaving 3/4 slots rotating freely for ISP at any FPS) and
 * swaps atomically whenever a newer frame_id arrives, so vp1902_isp_acquire_latest() hits in <5 us. */
void vp1902_isp_set_keep_latest(Vp1902IspBridge *br, bool enable);

/* Acquires and LOCKS the newest completed CH2 RGB888 slot (CH2_ODMA_BUF_DONE bit=1,
 * CH2_ODMA_BUF_FREE bit=0), auto-recycling any older published slots first.
 * Caller MUST call vp1902_isp_release_frame() immediately after copying/preprocessing.
 * Returns 0 on success, -1 on timeout or fault. */
int vp1902_isp_acquire_latest(Vp1902IspBridge *br, uint32_t timeout_cycles, Vp1902IspFrame *out);

/* Unlocks a previously acquired CH2 RGB888 slot via CH2_ODMA_BUF_DONE (W1C) -> barrier ->
 * readback verify -> CH2_ODMA_BUF_FREE (W1S). Returns 0 on success, -1 on error. */
int vp1902_isp_release_frame(Vp1902IspBridge *br, Vp1902IspFrame *frame);

/* Cleanly stops streaming, drains all CH2 slots, issues COMMON_CTRL.SOFT_RST recovery, and
 * releases ISP ownership so the resident CAMERA READY monitor can safely resume. */
bool vp1902_isp_stop(Vp1902IspBridge *br);

/* Snapshots all key ISP CSRs and counters atomically before printing UART text. */
void vp1902_isp_get_status(const Vp1902IspBridge *br, Vp1902IspStatus *st);

#ifdef __cplusplus
}
#endif

#endif /* VP1902_ISP_BRIDGE_H */
