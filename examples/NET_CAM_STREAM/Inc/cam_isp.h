/**
 * @file    cam_isp.h
 * @brief   Camera examples (NET_CAM_STREAM raw I420, NET_CAM_H264): FOX ISP v1.07 owner with the ISP team's tuning
 *          and 3A, CH0 planar I420 1920x1080 into a pool of DDR4 frame buffers, on the fx1_v2_fpga camera image
 *          (FX1_FPGA_CAM). NET_CAM_H264 builds this file from examples/NET_CAM_STREAM.
 * @details The resident firmware has started the IMX274 and the Xilinx CSI-2 RX. This module takes the ISP over
 *          exactly as examples/FX1_ISP_FPGA_UART does (feature/isp_fx1, hieudt101): common soft reset with
 *          recovery, sticky errors cleared, then the neon_isp_session FX1 backend with the compiled IQ profile
 *          (BLC, WB, CCM, LSC 17x13, gamma, NR2D, EE, BPC, GTM, CNF, CSC from config/profile.csrw) and the native
 *          AEC/AWB loop (libisp_3a/libisp_iq, IMX274 tuning binaries, exposure/gain written over AXI IIC with
 *          the frame-delay model). The ISP writes continuously through its four CH0 output indices;
 *          cam_service() polls the backend, runs the 3A worker and frees retired indices at once: an index
 *          whose frame the application keeps is pointed at a spare buffer first (CAM_BUFFERS), because the
 *          output DMA claims indices strictly in rotation order and would stall the sensor stream at a held one.
 *          Differences from FX1_ISP_FPGA_UART: CH0 instead of CH1 + CH2 (on this PDI CH1/CH2 end in an AXI
 *          write error, CH0 is the channel the FPGA team made planar I420), slots at FX1_FPGA_FRAME_BUF_BASE,
 *          the newest valid frame is handed to the application (cam_take/cam_release) instead of a UART dump.
 *          A frame buffer holds Y (1920 x 1080) then U and V (960 x 540 each), contiguous, except with
 *          CONFIG_CAM_STREAM_PAD_ONE_PLANE (NET_CAM_H264): the UV base is then placed so that V already sits on
 *          the 1920x1088 coded frame's V plane and NET_CAM_H264's cam_pad() moves only U.
 *          Bare metal, one owner, no interrupt.
 */
#ifndef __CAM_ISP_H__
#define __CAM_ISP_H__

#include <stdbool.h>
#include <stdint.h>
#include "neon_config.h" /* CONFIG_CAM_STREAM_* (sdkconfig) */

#ifdef __cplusplus
extern "C" {
#endif

#define CAM_WIDTH 1920U
#define CAM_HEIGHT 1080U
/** Coded height (H.264 macroblocks of 16 lines); the encoder crops 8 lines. */
#define CAM_CODED_HEIGHT 1088U
#define CAM_Y_BYTES (CAM_WIDTH * CAM_HEIGHT)
#define CAM_FRAME_BYTES (CAM_Y_BYTES * 3U / 2U)
#define CAM_CODED_Y_BYTES (CAM_WIDTH * CAM_CODED_HEIGHT)
#define CAM_CODED_FRAME_BYTES (CAM_CODED_Y_BYTES * 3U / 2U)
/** Picture the ISP writes: CONFIG_CAM_STREAM_ISP_CROP_1072 (NET_CAM_H264) crops 4 rows at the top and 4 at the
 *  bottom, so that Y (1072 rows), U and V (536 rows) are exactly the encoder's planes and nothing is padded. */
#if defined(CONFIG_CAM_STREAM_ISP_CROP_1072)
#define CAM_OUT_HEIGHT 1072U
#define CAM_CROP_TOP ((CAM_HEIGHT - CAM_OUT_HEIGHT) / 2U)
#else
#define CAM_OUT_HEIGHT CAM_HEIGHT
#define CAM_CROP_TOP 0U
#endif
/** ISP output indices (CH0 rotation). */
#define CAM_SLOTS 4U
/** Frame buffers behind them, 4 MiB each from FX1_FPGA_FRAME_BUF_BASE: one per index plus the ready frame
 *  and up to two the application works on (NET_CAM_H264: one being encoded, the next being padded). */
#define CAM_BUFFERS (CAM_SLOTS + 3U)
#define CAM_SLOT_BYTES 0x00400000U
#define CAM_NO_SLOT 0xFFFFFFFFUL

/** cam_open() results. */
typedef enum {
    CAM_OK = 0,
    CAM_E_PROFILE,  /**< IQ profile or 3A package rejected */
    CAM_E_REVISION, /**< not FOX ISP v1.07 / TUNE revision of the profile */
    CAM_E_TAKEOVER, /**< recovery or sticky errors at the handoff from the resident firmware */
    CAM_E_BACKEND,  /**< session backend init, claim or begin failed */
    CAM_E_INGRESS,  /**< no input frame within 2 s (sensor or CSI not streaming) */
    CAM_E_SENSOR    /**< IMX274 timing contract or first exposure write failed */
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
    uint32_t luma;                /**< AEC measured luma */
    uint32_t cct;                 /**< AWB measured colour temperature (K) */
    uint32_t lines;               /**< exposure lines applied to the sensor */
    uint32_t gain_q8;             /**< analog gain applied (Q8) */
    uint32_t framing;             /**< framing events seen by the 3A guard */
    uint32_t short_lines;         /**< polls that saw SHORT_LINE (output DMA without a free buffer) */
    uint32_t damaged;             /**< outputs not handed out: admitted before a SHORT_LINE observation */
    uint32_t pump_gap_max_ms;     /**< longest time between two ISP service calls */
    uint32_t service_ms;          /**< time spent in cam_service() polls (ms, cumulative) */
    uint32_t worker_ms;           /**< part of it in the 3A worker (statistics, AEC/AWB, IQ, sensor writes) */
    uint32_t lsc_sel_at_takeover; /**< LSC_PROFILE_SEL left by the previous owner */
    uint32_t selected;            /**< statistics frames selected for AEC/AWB */
} cam_stats_t;

/**
 * @brief Take the ISP over, load the IQ profile, start the CH0 slot ring and the 3A loop.
 * @return CAM_OK or the failing step.
 */
cam_status_t cam_open(void);
/** @brief Drain the ISP, release the session and give the ISP back to the resident firmware. */
void cam_close(void);
/** @brief Poll the ISP: retired outputs, statistics, 3A worker, index release. Call often. */
void cam_service(void);
/**
 * @brief Take the newest frame not handed out yet; it stays with the caller until cam_release().
 * @param[out] slot Frame buffer number (0 .. CAM_BUFFERS - 1).
 * @param[out] base Frame buffer address (Y plane; chroma per cam_pad()).
 * @return 1 when a frame was taken, 0 otherwise.
 */
int cam_take(uint32_t *slot, uint32_t *base);
/** @brief Give a taken frame buffer back (it becomes a spare for the ISP). */
void cam_release(uint32_t slot);
/**
 * @brief Run the 3A worker only from cam_3a_run() (true) or from every cam_service() poll (false, default).
 * @details One 3A run (statistics, AEC/AWB, IQ profile, sensor write) takes about 120 ms of CPU on the camera
 *          image. NET_CAM_H264 runs it right after it starts an encode, so that it overlaps the encoder's work
 *          instead of delaying the end of an encode.
 */
void cam_3a_gate(bool gated);
/** @brief Run the 3A worker now if a statistics pair is waiting (see cam_3a_gate()). */
void cam_3a_run(void);
/** @brief Print the ISP state registers and the backend observation on the console (diagnostics). */
void cam_dump(void);
/** @brief Read the counters. */
void cam_get_stats(cam_stats_t *stats);
/** @brief Name of a result. */
const char *cam_status_name(cam_status_t status);

#ifdef __cplusplus
}
#endif
#endif /* __CAM_ISP_H__ */
