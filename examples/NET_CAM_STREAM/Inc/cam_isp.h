/**
 * @file    cam_isp.h
 * @brief   Camera examples (NET_CAM_STREAM raw I420, NET_CAM_H264): FOX ISP owner with the ISP team's tuning
 *          and 3A, CH0 planar I420 1920x1080 into a pool of DDR4 frame buffers, on the fx1_v2_fpga camera image
 *          Profile 1 (FX1_FPGA_CAM), FreeRTOS. NET_CAM_H264 builds this file from examples/NET_CAM_STREAM.
 * @details Start-up as examples/FX1_MIPI_ISP_UART (feature/isp_fx1, hieudt101, live path): IMX274 reset (XCLR) and
 *          Sony Mode 3 tables (imx274_init.c), FOX CSI-2 receiver (cam_mipi.c), sensor streams first with the
 *          non-continuous, then with the continuous clock, D-PHY, HS clock and four lanes confirmed each time. The ISP is taken over exactly as examples/FX1_ISP_FPGA_UART does: common soft
 *          reset with recovery, sticky errors cleared, then the neon_isp_session FX1 backend with the compiled IQ
 *          profile (BLC, WB, CCM, LSC 17x13, gamma, NR2D, EE, BPC, GTM, CNF, CSC from config/profile.csrw) and the
 *          native AEC/AWB loop (libisp_3a/libisp_iq, IMX274 tuning binaries, exposure/gain written over AXI IIC with
 *          the frame-delay model). The ISP writes continuously through its four CH0 output indices; an index
 *          whose frame the application keeps is pointed at a spare buffer first (CAM_BUFFERS), because the
 *          output DMA claims indices strictly in rotation order and would stall the sensor stream at a held one.
 *          Differences from FX1_ISP_FPGA_UART: CH0 instead of CH1 + CH2 (CH0 is the channel the FPGA team made
 *          planar I420), slots at FX1_FPGA_FRAME_BUF_BASE, the newest valid frame is handed to the application
 *          (cam_wait_frame/cam_release) instead of a UART dump.
 *          A frame buffer holds Y (1920 x CAM_OUT_HEIGHT) then U and V (960 x CAM_OUT_HEIGHT / 2 each),
 *          contiguous.
 *          Tasks (created by cam_open(), stopped by cam_close()):
 *          - "cam_isp": the owner's poll (backend observation, statistics, index release, frame hand-off),
 *            woken by the ISP interrupt (PLIC FX1_FPGA_IRQ_ISP: CH0 output done, errors) with a CAM_POLL_BACKSTOP_MS
 *            backstop and at most every CAM_POLL_MIN_MS; with CONFIG_CAM_STREAM_ISP_IRQ=n every CAM_POLL_MS.
 *          - "cam_3a": the 3A worker (statistics pair -> AEC/AWB -> IQ profile transaction, sensor exposure
 *            write: about 120 ms of CPU per run), at a low priority so that it fills the CPU the stream leaves.
 *          Both serialize on one recursive mutex (priority inheritance: a poll waiting for the worker raises the
 *          worker to the poll's priority). The frame hand-off (cam_wait_frame, cam_take, cam_release) uses
 *          short critical sections only and never waits for the 3A worker.
 *          With CONFIG_CAM_STREAM_RGB (FPGA camera Profile 3: an NPU next to the encoder) the ISP also writes CH2: packed
 *          RGB888, at most 640x640, into four slots of the application (cam_config_t.rgb). The newest one is handed
 *          out with cam_rgb_take()/cam_rgb_give(); a slow consumer only makes the ISP skip RGB frames, never CH0.
 */
#ifndef __CAM_ISP_H__
#define __CAM_ISP_H__

#include <stdbool.h>
#include <stdint.h>
#include "neon_config.h" /* CONFIG_CAM_STREAM_* (sdkconfig) */

#ifdef __cplusplus
extern "C" {
#endif

/** Sensor picture: what the ISP receives, the 3A sees and an RGB window refers to. */
#define CAM_SENSOR_WIDTH 1920U
#define CAM_HEIGHT 1080U
/** Picture the ISP writes: CONFIG_CAM_STREAM_ISP_CROP_1072 (NET_CAM_H264) crops 4 rows at the top and 4 at the
 *  bottom, so that Y (1072 rows), U and V (536 rows) are exactly the encoder's planes (16-row macroblocks). */
#if defined(CONFIG_CAM_STREAM_ISP_720P)
/** CONFIG_CAM_STREAM_ISP_720P: the whole picture through the ISP's CH0 resizer (45 macroblock rows, 2.2 times fewer
 *  macroblocks for the encoder than 1920x1072). */
#define CAM_WIDTH 1280U
#define CAM_OUT_HEIGHT 720U
#define CAM_CROP_TOP 0U
#define CAM_RESIZER_SCALE 6U
#elif defined(CONFIG_CAM_STREAM_ISP_CROP_1072)
#define CAM_WIDTH 1920U
#define CAM_OUT_HEIGHT 1072U
#define CAM_CROP_TOP ((CAM_HEIGHT - CAM_OUT_HEIGHT) / 2U)
#else
#define CAM_WIDTH 1920U
#define CAM_OUT_HEIGHT CAM_HEIGHT
#define CAM_CROP_TOP 0U
#endif
#define CAM_Y_BYTES (CAM_WIDTH * CAM_OUT_HEIGHT)
#define CAM_FRAME_BYTES (CAM_Y_BYTES * 3U / 2U)
/** ISP output indices (CH0 rotation). */
#define CAM_SLOTS 4U
/** Frame buffers behind them, 4 MiB each from FX1_FPGA_FRAME_BUF_BASE: one per index plus the ready frame
 *  and up to two the application holds (one leaving through the MAC or the encoder, the next one). */
#define CAM_BUFFERS (CAM_SLOTS + 3U)
#define CAM_SLOT_BYTES 0x00400000U
#define CAM_NO_SLOT 0xFFFFFFFFUL
/** Poll period without interrupt. */
#define CAM_POLL_MS 20U
/** Longest wait for the interrupt: one poll per frame at 30 frames/s, a poll anyway when nothing came. */
#define CAM_POLL_BACKSTOP_MS 50U
/** Shortest time between two polls: a poll reads tens of ISP registers (about 2 ms on this image). */
#define CAM_POLL_MIN_MS 8U

#if defined(CONFIG_CAM_STREAM_RGB)
#define CAM_RGB_SLOTS 4U
/** Bytes from one RGB row to the next (640 pixels). */
#define CAM_RGB_STRIDE 1920U
/** CH2 output: a window of the 1920x1080 picture (before the CH0 crop) scaled to one of the ISP's fixed sizes. */
typedef struct {
    uint16_t crop_x, crop_y, crop_width, crop_height; /**< window, even values */
    uint8_t scale;                                    /**< CH2_RESIZER_CTRL.SCALE preset (16: 640x640, 8: 640x360) */
    uint16_t out_width, out_height;                   /**< size of that preset */
    uint32_t address[CAM_RGB_SLOTS];                  /**< first pixel of each slot, 16-byte aligned, uncached DDR4 */
} cam_rgb_config_t;
#endif

/** Task settings of cam_open(). */
typedef struct {
    uint32_t isp_priority; /**< "cam_isp": above every streaming task (it only polls, a few ms per frame) */
    uint32_t aaa_priority; /**< "cam_3a": at or below the streaming tasks */
#if defined(CONFIG_CAM_STREAM_RGB)
    const cam_rgb_config_t *rgb; /**< CH2 beside CH0, NULL: CH0 only */
#endif
} cam_config_t;

/** cam_open() results. */
typedef enum {
    CAM_OK = 0,
    CAM_E_PROFILE,  /**< IQ profile or 3A package rejected */
    CAM_E_REVISION, /**< not the FOX ISP / TUNE revision of the register map (v1.08) */
    CAM_E_TAKEOVER, /**< recovery or sticky errors at the handoff from the resident firmware */
    CAM_E_BACKEND,  /**< session backend init, claim or begin failed */
    CAM_E_INGRESS,  /**< no input frame within 2 s (sensor or CSI not streaming) */
    CAM_E_SENSOR,   /**< IMX274 reset/tables, stream on, timing contract or first exposure write failed */
    CAM_E_MIPI,     /**< CSI-2 receiver: IP version, reset in progress, or no HS clock / 4 lanes in 2 s */
    CAM_E_RTOS      /**< mutex, semaphore, task or interrupt registration failed */
} cam_status_t;

/** Counters and the last 3A state. */
typedef struct {
    uint32_t version;
    uint32_t frames;        /**< outputs retired by the ISP */
    uint32_t taken;         /**< handed to the application */
    uint32_t dropped;       /**< newer frame replaced one not taken yet */
    uint32_t fault;         /**< first fault code (0xF1xx..0xF9xx as in FX1_ISP_FPGA_UART), 0: none */
    uint32_t stream_errors; /**< ISP framing errors seen */
    uint32_t stream_drops;  /**< input frames dropped by the ISP (no free slot) */
    uint32_t aec_results;
    uint32_t awb_results;
    uint32_t profiles_applied;
    uint32_t luma;            /**< AEC measured luma */
    uint32_t cct;             /**< AWB measured colour temperature (K) */
    uint32_t lines;           /**< exposure lines applied to the sensor */
    uint32_t gain_q8;         /**< analog gain applied (Q8) */
    uint32_t framing;         /**< framing events seen by the 3A guard */
    uint32_t short_lines;     /**< polls that saw SHORT_LINE (output DMA without a free buffer) */
    uint32_t damaged;         /**< outputs not handed out: admitted before a SHORT_LINE observation */
    uint32_t pump_gap_max_ms; /**< longest time between two polls since the first hand-off */
    uint32_t polls;           /**< polls run */
    uint32_t irqs;            /**< ISP interrupts taken */
    uint32_t service_ms;      /**< time in polls (ms, cumulative) */
    uint32_t worker_ms;       /**< time in 3A worker runs, preemption included (ms, cumulative) */
    uint32_t worker_runs;     /**< 3A worker calls that found a statistics pair */
    uint32_t csi_frames;      /**< CSI-2 receiver: frames (cumulative, hardware) */
    uint32_t csi_drops;       /**< frames dropped by the receiver */
    uint32_t csi_crc_errors;
    uint32_t csi_ecc_errors;
    uint32_t csi_lane_aborts;
    uint32_t link_restarts;       /**< start-ups repeated because the receiver dropped every frame */
    uint32_t lsc_sel_at_takeover; /**< LSC_PROFILE_SEL left by the previous owner */
    uint32_t selected;            /**< statistics frames selected for AEC/AWB */
#if defined(CONFIG_CAM_STREAM_RGB)
    uint32_t rgb_frames; /**< CH2 frames seen complete */
    uint32_t rgb_taken;  /**< handed to the application */
    uint32_t rgb_skips;  /**< frames the ISP wrote without CH2 (no free slot; hardware counter) */
#endif
} cam_stats_t;

/**
 * @brief Start the sensor and the receiver, take the ISP over, load the IQ profile, start the CH0 slot ring and
 *        the 3A loop, start the tasks.
 * @param[in] config Task priorities.
 * @return CAM_OK or the failing step (the ISP is then still owned: call cam_close()).
 * @note Task context, scheduler running.
 */
cam_status_t cam_open(const cam_config_t *config);
/** @brief Stop the tasks, the sensor stream and the receiver, drain the ISP, release the session and give the ISP
 *         back to the resident firmware. */
void cam_close(void);
/**
 * @brief Take the newest frame not handed out yet, waiting for one at most timeout_ms; it stays with the
 *        caller until cam_release().
 * @param[in] timeout_ms Longest wait (0: do not wait).
 * @param[out] slot Frame buffer number (0 .. CAM_BUFFERS - 1).
 * @param[out] base Frame buffer address (Y plane, then U and V).
 * @return 1 when a frame was taken, 0 otherwise.
 * @note One consumer task.
 */
int cam_wait_frame(uint32_t timeout_ms, uint32_t *slot, uint32_t *base);
/** @brief Give a taken frame buffer back (it becomes a spare for the ISP). Any task. */
void cam_release(uint32_t slot);
#if defined(CONFIG_CAM_STREAM_RGB)
/**
 * @brief Take the newest complete RGB frame not handed out yet (does not wait); it stays with the caller until
 *        cam_rgb_give().
 * @param[out] slot Slot number, the index into cam_rgb_config_t.address.
 * @param[out] frame ISP frame number (counts the camera's frames).
 * @return 1 when a frame was taken, 0 otherwise.
 * @note One consumer task, one frame at a time.
 */
int cam_rgb_take(uint32_t *slot, uint32_t *frame);
/** @brief Give a taken RGB slot back to the ISP. */
void cam_rgb_give(uint32_t slot);
#endif
/** @brief Print the ISP state registers and the backend observation on the console (diagnostics). */
void cam_dump(void);
/** @brief Read the counters (any task, not atomic as a whole). */
void cam_get_stats(cam_stats_t *stats);
/** @brief Name of a result. */
const char *cam_status_name(cam_status_t status);

#ifdef __cplusplus
}
#endif
#endif /* __CAM_ISP_H__ */
