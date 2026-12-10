/**
 * @file    cam_isp.h
 * @brief   NET_CAM_STREAM: FOX ISP v1.07 output channel 0 (planar I420 1920x1080) one frame at a time, on the
 *          fx1_v2_fpga camera image (FX1_FPGA_CAM).
 * @details The resident firmware of the image (camera_bringup fw/camera_live_probe.c) has already reset the
 *          IMX274, configured the Xilinx CSI-2 RX (4 lanes RAW10) and the sensor, set up the FOX ISP (stream
 *          input sunk while disarmed, CH0 planar I420 with Y/UV strides 1920) and started streaming; this
 *          module only takes frames, with that firmware's board-tested snapshot sequence, into slots the
 *          caller chooses:
 *            arm:  DMA control without input enable, wait for DMA recovery idle, W1C recovery done,
 *                  DMA soft reset, wait for recovery done; CH0 buffer Y/UV = slot; W1C stream errors and
 *                  CH0 done; CH0 free = 1; input enable;
 *            poll: input frame counter moved -> input disable (one frame admitted); CH0 done and the CH0
 *                  frame counter moved -> the slot holds the frame (every DMA write completed).
 *          The pad step turns the 1920x1080 I420 frame into the 1920x1088 coded frame the H.264 encoder reads
 *          (moves the U and V planes up, repeats the last lines), in place, as the image's stream app does.
 *          Temporary, image-specific code: it moves to an ISP driver when the SoC's camera path is final.
 *          Bare metal, one owner, no interrupt.
 */
#ifndef __CAM_ISP_H__
#define __CAM_ISP_H__

#include <stdint.h>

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

/** cam_* results. */
typedef enum {
    CAM_OK = 0,
    CAM_E_VERSION,  /**< not FOX ISP v1.07 */
    CAM_E_GEOMETRY, /**< active size is not 1920x1080 or the input is not the live stream */
    CAM_E_RECOVERY, /**< DMA recovery did not finish */
    CAM_E_NO_INPUT, /**< no input frame admitted within 2 s (sensor or CSI RX not streaming) */
    CAM_E_NO_DONE,  /**< no CH0 done within 2 s of the input frame */
    CAM_E_COUNT,    /**< done without a CH0 frame count step */
    CAM_E_STATE     /**< poll without arm */
} cam_status_t;

/** Counters and the last ISP state seen. */
typedef struct {
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t armed;
    uint32_t done;
    uint32_t errors;            /**< arm or poll failures */
    uint32_t stream_errors;     /**< frames done with ISP_STREAM_ERROR set (still delivered) */
    uint32_t last_stream_error; /**< ISP_STREAM_ERROR of the last frame */
    uint32_t input_frames;      /**< ISP_INPUT_STREAM_FRAMES at the last done */
    uint32_t dma_frames;        /**< CH0 frame counter at the last done */
} cam_stats_t;

/**
 * @brief Check the ISP left by the resident firmware (version, 1920x1080, stream input) and remember its CH0
 *        buffer addresses for cam_close().
 * @return CAM_OK, CAM_E_VERSION or CAM_E_GEOMETRY.
 */
cam_status_t cam_open(void);
/** @brief Disarm the input and give CH0 back its resident buffers (the monitor's snap/thumb still work). */
void cam_close(void);
/**
 * @brief Start capturing the next frame into `slot` (at least CAM_CODED_FRAME_BYTES, 64-byte aligned).
 * @return CAM_OK or CAM_E_RECOVERY.
 */
cam_status_t cam_arm(uint32_t slot);
/**
 * @brief Advance the capture.
 * @param[out] error The failure when the result is -1.
 * @return 0 still capturing, 1 the slot holds a complete frame, -1 failed (arm again).
 */
int cam_poll(cam_status_t *error);
/**
 * @brief Pad a captured 1920x1080 I420 frame in place to the 1920x1088 coded layout (Y, U, V contiguous).
 * @param[in] slot Frame start.
 * @param[in] hook Called every few lines (keeps the network fed), or NULL.
 */
void cam_pad(uint32_t slot, void (*hook)(void));
/** @brief Read the counters. */
void cam_get_stats(cam_stats_t *stats);
/** @brief Name of a result. */
const char *cam_status_name(cam_status_t status);

#ifdef __cplusplus
}
#endif
#endif /* __CAM_ISP_H__ */
