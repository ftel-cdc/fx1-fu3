/**
 * @file    neon_overlay.h
 * @brief   Neon overlay: rectangles and short labels drawn by the CPU into a planar I420 frame (detection boxes on a
 *          camera frame before the H.264 encoder reads it).
 * @details Everything is clipped to the frame. Coordinates are luma pixels and are rounded down to even values, so
 *          that the 2x2-subsampled chroma follows the luma. Spans are written with the widest aligned stores: the frame
 *          may lie in uncached DDR4, where a store costs the same for one byte or four. A box of 400 x 800 pixels with
 *          4-pixel lines is about 4 400 stores when x is a multiple of 4 (more otherwise), its corners with arms of 40
 *          pixels about 530, a label of 10 characters at scale 4 about 3 300 (every pixel is written once). No
 *          allocation, no global state.
 * @note    The caller owns the frame while drawing and orders its writes before starting the device that reads it.
 */
#ifndef __NEON_OVERLAY_H__
#define __NEON_OVERLAY_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Glyph cell at scale 1 (5x7 dots, one dot of space). */
#define NEON_OVERLAY_GLYPH_WIDTH 6U
#define NEON_OVERLAY_GLYPH_HEIGHT 9U

/** Planar I420 frame: chroma planes of width / 2 x height / 2, rows without padding. */
typedef struct {
    uint8_t *y;
    uint8_t *u;
    uint8_t *v;
    uint32_t width;  /**< luma pixels per row, even */
    uint32_t height; /**< luma rows, even */
} neon_overlay_frame_t;

/** Colour in the frame's own YUV range (the FX1 ISP writes full-range BT.601). */
typedef struct {
    uint8_t y;
    uint8_t u;
    uint8_t v;
} neon_overlay_color_t;

/** @brief Frame description of an I420 buffer whose planes follow each other (Y, U, V). */
void neon_overlay_frame_init(neon_overlay_frame_t *frame, void *base, uint32_t width, uint32_t height);
/** @brief Fill a rectangle. (x, y) may lie outside the frame: the visible part is drawn. */
void neon_overlay_fill(const neon_overlay_frame_t *frame, int32_t x, int32_t y, int32_t width, int32_t height,
                       neon_overlay_color_t color);
/**
 * @brief Outline of the box (x1, y1) .. (x2, y2), lines inside the box.
 * @param[in] thickness Line width in pixels (rounded up to an even value, at least 2).
 * @note Nothing is drawn for x2 <= x1 or y2 <= y1.
 */
void neon_overlay_box(const neon_overlay_frame_t *frame, int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                      uint32_t thickness, neon_overlay_color_t color);
/**
 * @brief Only the four corners of that outline: what a box costs then no longer grows with its size.
 * @param[in] arm Length of the lines from each corner (rounded up to an even value, at least the thickness); from half
 *                a side on, that side is a whole line.
 */
void neon_overlay_corners(const neon_overlay_frame_t *frame, int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                          uint32_t thickness, uint32_t arm, neon_overlay_color_t color);
/**
 * @brief A line of text on a filled background.
 * @param[in] text ASCII; lower case is drawn as upper case, characters without a glyph as a space.
 * @param[in] scale Dot size in pixels (rounded up to an even value, at least 2).
 * @return Width drawn, in pixels, before clipping.
 */
uint32_t neon_overlay_text(const neon_overlay_frame_t *frame, int32_t x, int32_t y, const char *text, uint32_t scale,
                           neon_overlay_color_t ink, neon_overlay_color_t paper);

#ifdef __cplusplus
}
#endif
#endif /* __NEON_OVERLAY_H__ */
