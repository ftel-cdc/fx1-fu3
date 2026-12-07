/* Temporary CPU adapter for the SISLAB 2.1.11 planar input contract.
 * Software image processing; removable with its CMake target. */
#ifndef NEON_CAMERA_YUV_CONVERT_H
#define NEON_CAMERA_YUV_CONVERT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NEON_CAMERA_YUV_CONVERT_OK = 0,
    NEON_CAMERA_YUV_CONVERT_INVALID = -1,
    NEON_CAMERA_YUV_CONVERT_UNSUPPORTED = -2,
    NEON_CAMERA_YUV_CONVERT_CAPACITY = -3,
    NEON_CAMERA_YUV_CONVERT_OVERLAP = -4,
    NEON_CAMERA_YUV_CONVERT_OVERFLOW = -5,
    NEON_CAMERA_YUV_CONVERT_MISMATCH = -6
} neon_camera_yuv_convert_result_t;

typedef struct {
    /* One contiguous CPU mapping covering [shared Y + padded rows][U][V].
     * The ISP must already have written the visible Y rows at this address.
     * frame_bytes is capacity, not a request to overwrite the entire mapping. */
    uint8_t *frame;
    size_t frame_bytes;
    const uint8_t *uv;
    size_t uv_bytes;
    uint32_t width, height;          /* Visible dimensions; no horizontal crop. */
    uint32_t y_stride, uv_stride;    /* Actual ISP output strides in bytes. */
} neon_camera_yuv_convert_config_t;

typedef struct {
    uint8_t *y, *u, *v;
    uint32_t coded_width, coded_height;
    uint32_t y_stride, chroma_stride;
    size_t y_bytes, chroma_bytes, frame_bytes;
} neon_camera_i420_layout_t;

typedef struct {
    neon_camera_i420_layout_t layout;
    uintptr_t source_uv;
    uint32_t width, height, source_uv_stride;
    uint32_t y_hash_before, y_hash_after; /* FNV-1a of visible Y, not padding. */
    uint32_t uv_mismatches, padding_mismatches;
    bool y_shared;
} neon_camera_yuv_convert_report_t;

/* Full preflight, no pixel reads or writes. SISLAB uses one CMB base, implicit
 * U/V offsets and fixed strides: width must be a multiple of 16, y_stride must
 * equal width, height must be positive/even, coded height is ceil(height/16)*16.
 * Maximum coded geometry is 1920x1088. Source UV may have line padding.
 * Insufficient capacity, overflowing address ranges and source/destination
 * overlap are rejected. On failure the output descriptor is unchanged.
 * CPU pointers need not be physical/DMA addresses; translation is caller-owned. */
neon_camera_yuv_convert_result_t neon_camera_i420_layout(
    const neon_camera_yuv_convert_config_t *, neon_camera_i420_layout_t *);

/* Call only after successful ISP retirement/acquire and cache synchronization.
 * Caller retains exclusive write ownership through conversion. Active Y is
 * never copied or rewritten. Bottom Y padding repeats the last visible row;
 * UV is split into U/V, whose bottom padding repeats their last visible row.
 * On preflight failure no pixels or output arguments are modified.
 * layout/report may be NULL. A non-NULL report enables extra full-frame checks;
 * this is diagnostic work, so time a separate report=NULL call for benchmarks.
 * No allocator, MMIO, logging, cache operations, frame release or encoder call.
 * Caller cleans the final planar frame for encoder DMA and retains the ISP
 * output lease until all readers finish. Timeout is not proof of completion.
 * Config, layout and report storage must be separate from all pixel ranges. */
neon_camera_yuv_convert_result_t neon_camera_nv12_to_i420(
    const neon_camera_yuv_convert_config_t *, neon_camera_i420_layout_t *layout,
    neon_camera_yuv_convert_report_t *report);

/* Optional diagnostic emission after conversion, outside ISR/ISP owner polls.
 * Addresses are CPU addresses; log after a batch to avoid UART-induced stalls. */
typedef void (*neon_camera_yuv_convert_log_fn)(void *user, const char *key, uint64_t value);
void neon_camera_yuv_convert_log(const neon_camera_yuv_convert_report_t *,
                            neon_camera_yuv_convert_log_fn, void *user);

#ifdef __cplusplus
}
#endif
#endif
