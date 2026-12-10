/**
 * @file    cam_pad.h
 * @brief   NET_CAM_H264: the ISP's 1920x1080 I420 frame to the 1920x1088 coded frame the H.264 encoder reads.
 * @details The SISLAB encoder has one input base: U at base + 1920 * 1088, V at U + 960 * 544. The ISP writes
 *          V right after U (960 x 540), so the chroma moves by a few lines and the 8 (4) lines below the
 *          picture repeat its last line; the encoder's SPS crops them again (1080 shown). One frame is padded
 *          at a time, in slices, so that the work can overlap the encoder's (cam_pad_start, cam_pad_step).
 */
#ifndef __CAM_PAD_H__
#define __CAM_PAD_H__

#include <stdint.h>
#include "cam_isp.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Encoder picture: the ISP's crop (CONFIG_CAM_STREAM_ISP_CROP_1072) is already whole macroblocks; otherwise the
 *  1080 rows are padded to 1088 and the SPS crops the 8 again. */
#if defined(CONFIG_CAM_STREAM_ISP_CROP_1072)
#define CAM_ENC_HEIGHT CAM_OUT_HEIGHT
#else
#define CAM_ENC_HEIGHT CAM_CODED_HEIGHT
#endif
#define CAM_ENC_CROP_BOTTOM (CAM_ENC_HEIGHT - CAM_OUT_HEIGHT)

/** Bytes written per slice of cam_pad() (about 1 ms on the camera image). */
#define CAM_PAD_SLICE_BYTES 8192U

/**
 * @brief Start padding a frame buffer from cam_take() in place to the 1920x1088 coded layout.
 * @param[in] base Frame buffer address.
 */
void cam_pad_start(uint32_t base);
/**
 * @brief Pad a slice of the frame started by cam_pad_start().
 * @param[in] max_bytes About this many bytes are written (a multiple of 32; a repeated line counts whole).
 * @return 1 when the frame is complete (ready for the encoder), 0 while work is left.
 */
int cam_pad_step(uint32_t max_bytes);
/**
 * @brief Pad a frame buffer in one go (cam_pad_start, then slices of CAM_PAD_SLICE_BYTES).
 * @param[in] base Frame buffer address.
 * @param[in] hook Called between slices (keeps the network fed), or NULL.
 */
void cam_pad(uint32_t base, void (*hook)(void));

#ifdef __cplusplus
}
#endif
#endif /* __CAM_PAD_H__ */
