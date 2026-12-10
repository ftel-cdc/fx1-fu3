/**
 * @file    cam_pad.c
 * @brief   NET_CAM_H264: 1920x1080 I420 frame -> 1920x1088 coded frame in place for the H.264 encoder.
 * @details As fx1_v2_fpga camera_bringup/fw/fox_isp_stream_app.c (pad_i420): the chroma planes move to their
 *          coded positions and the last lines repeat. With CONFIG_CAM_STREAM_PAD_ONE_PLANE the ISP's UV base
 *          already puts V in place (cam_isp.c), so only U moves (down by 4 chroma lines). The work is a short
 *          list of moves done a slice at a time (cam_pad_step), so that the main loop can pad the next frame
 *          while the encoder works on the current one. The copy loops run from the ISRAM (.fast): uncached
 *          DDR4 accesses are the cost.
 */
#include "cam_pad.h"
#include "cam_isp.h"
#include "fx1_fw.h"
#include <stddef.h>

#define CAM_CODED_CHROMA_BYTES (CAM_CODED_Y_BYTES / 4U)
#define CAM_CHROMA_BYTES (CAM_Y_BYTES / 4U)
#if defined(CONFIG_CAM_STREAM_PAD_ONE_PLANE)
#define CAM_UV_OFFSET (CAM_CODED_Y_BYTES + CAM_CODED_CHROMA_BYTES - CAM_CHROMA_BYTES)
#endif
#define CAM_PAD_EXTRA_LINES (CAM_CODED_HEIGHT - CAM_HEIGHT)
#define CAM_PAD_MOVES_MAX 5U

typedef enum {
    CAM_MOVE_DOWN,   /**< to a higher, overlapping destination: last word first */
    CAM_MOVE_UP,     /**< to a lower, overlapping destination: first word first */
    CAM_MOVE_REPEAT, /**< repeat the line before destination `bytes / stride` times */
} cam_move_kind_t;

typedef struct {
    cam_move_kind_t kind;
    uint32_t destination;
    uint32_t source;
    uint32_t bytes;  /**< bytes to write */
    uint32_t stride; /**< CAM_MOVE_REPEAT: line length */
} cam_move_t;

static cam_move_t moves[CAM_PAD_MOVES_MAX];
static uint32_t move_count;
static uint32_t move_index;
static uint32_t move_done; /**< bytes of moves[move_index] written */
static uint32_t pad_base;

static void cam_pad_add(cam_move_kind_t kind, uint32_t destination, uint32_t source, uint32_t bytes, uint32_t stride);
static void cam_copy_down(uint32_t destination_end, uint32_t source_end, uint32_t bytes);
static void cam_copy_up(uint32_t destination, uint32_t source, uint32_t bytes);
static void cam_repeat_line(uint32_t destination, uint32_t stride);

void cam_pad_start(uint32_t base) {
    const uint32_t target_u = base + CAM_CODED_Y_BYTES;
    const uint32_t target_v = target_u + CAM_CODED_CHROMA_BYTES;
    pad_base = base;
    move_count = 0U;
    move_index = 0U;
    move_done = 0U;
    fx1_dma_complete((const volatile void *)(uintptr_t)base, CAM_CODED_FRAME_BYTES, FX1_DMA_FROM_DEVICE);
#if defined(CONFIG_CAM_STREAM_ISP_CROP_1072)
    /* The ISP wrote the encoder's planes (1920x1072 crop): nothing to move or repeat. */
    (void)target_u;
    (void)target_v;
    return;
#elif defined(CONFIG_CAM_STREAM_PAD_ONE_PLANE)
    /* V already sits at the coded V plane; U lies 4 chroma lines late: move it down. Y lines 1080..1087 are
     * free memory between Y and U. */
    cam_pad_add(CAM_MOVE_UP, target_u, base + CAM_UV_OFFSET, CAM_CHROMA_BYTES, 0U);
#else
    /* U and V right after the 1080 Y lines: move V, then U, to higher overlapping addresses. */
    cam_pad_add(CAM_MOVE_DOWN, target_v, base + CAM_Y_BYTES + CAM_CHROMA_BYTES, CAM_CHROMA_BYTES, 0U);
    cam_pad_add(CAM_MOVE_DOWN, target_u, base + CAM_Y_BYTES, CAM_CHROMA_BYTES, 0U);
#endif
    cam_pad_add(CAM_MOVE_REPEAT, base + CAM_Y_BYTES, 0U, CAM_WIDTH * CAM_PAD_EXTRA_LINES, CAM_WIDTH);
    cam_pad_add(CAM_MOVE_REPEAT, target_u + CAM_CHROMA_BYTES, 0U, (CAM_WIDTH / 2U) * (CAM_PAD_EXTRA_LINES / 2U),
                CAM_WIDTH / 2U);
    cam_pad_add(CAM_MOVE_REPEAT, target_v + CAM_CHROMA_BYTES, 0U, (CAM_WIDTH / 2U) * (CAM_PAD_EXTRA_LINES / 2U),
                CAM_WIDTH / 2U);
}

int cam_pad_step(uint32_t max_bytes) {
    uint32_t budget = max_bytes;
    while (move_index < move_count) {
        const cam_move_t *move = &moves[move_index];
        uint32_t left = move->bytes - move_done;
        if (budget == 0U) {
            return 0;
        }
        if (move->kind == CAM_MOVE_REPEAT) {
            cam_repeat_line(move->destination + move_done, move->stride); /* whole lines */
            move_done += move->stride;
            budget = budget > move->stride ? budget - move->stride : 0U;
        } else {
            uint32_t n = left < budget ? left : budget;
            n &= ~31U; /* 32-byte steps; bytes and budgets are multiples of 32 */
            if (n == 0U) {
                n = left;
            }
            if (move->kind == CAM_MOVE_DOWN) {
                cam_copy_down(move->destination + left, move->source + left, n);
            } else {
                cam_copy_up(move->destination + move_done, move->source + move_done, n);
            }
            move_done += n;
            budget -= n < budget ? n : budget;
        }
        if (move_done >= move->bytes) {
            ++move_index;
            move_done = 0U;
        }
    }
    fx1_dma_prepare((const volatile void *)(uintptr_t)pad_base, CAM_CODED_FRAME_BYTES, FX1_DMA_TO_DEVICE);
    return 1;
}

void cam_pad(uint32_t base, void (*hook)(void)) {
    cam_pad_start(base);
    while (cam_pad_step(CAM_PAD_SLICE_BYTES) == 0) {
        if (hook != NULL) {
            hook();
        }
    }
}

static void cam_pad_add(cam_move_kind_t kind, uint32_t destination, uint32_t source, uint32_t bytes, uint32_t stride) {
    moves[move_count].kind = kind;
    moves[move_count].destination = destination;
    moves[move_count].source = source;
    moves[move_count].bytes = bytes;
    moves[move_count].stride = stride;
    ++move_count;
}

/* Copy `bytes` (a multiple of 32) ending at source_end to the higher, overlapping range ending at
 * destination_end, last word first, eight words per step; runs from the ISRAM (.fast). */
__attribute__((section(".fast"))) static void cam_copy_down(uint32_t destination_end, uint32_t source_end,
                                                            uint32_t bytes) {
    volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)destination_end;
    const volatile uint32_t *src = (const volatile uint32_t *)(uintptr_t)source_end;
    for (uint32_t left = bytes; left != 0U; left -= 32U) {
        const uint32_t w0 = src[-1];
        const uint32_t w1 = src[-2];
        const uint32_t w2 = src[-3];
        const uint32_t w3 = src[-4];
        const uint32_t w4 = src[-5];
        const uint32_t w5 = src[-6];
        const uint32_t w6 = src[-7];
        const uint32_t w7 = src[-8];
        dst[-1] = w0;
        dst[-2] = w1;
        dst[-3] = w2;
        dst[-4] = w3;
        dst[-5] = w4;
        dst[-6] = w5;
        dst[-7] = w6;
        dst[-8] = w7;
        src -= 8;
        dst -= 8;
    }
}

/* Copy `bytes` (a multiple of 32) from source to the lower, overlapping destination, first word first,
 * eight words per step; runs from the ISRAM (.fast). */
__attribute__((section(".fast"))) static void cam_copy_up(uint32_t destination, uint32_t source, uint32_t bytes) {
    volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)destination;
    const volatile uint32_t *src = (const volatile uint32_t *)(uintptr_t)source;
    for (uint32_t left = bytes; left != 0U; left -= 32U) {
        const uint32_t w0 = src[0];
        const uint32_t w1 = src[1];
        const uint32_t w2 = src[2];
        const uint32_t w3 = src[3];
        const uint32_t w4 = src[4];
        const uint32_t w5 = src[5];
        const uint32_t w6 = src[6];
        const uint32_t w7 = src[7];
        dst[0] = w0;
        dst[1] = w1;
        dst[2] = w2;
        dst[3] = w3;
        dst[4] = w4;
        dst[5] = w5;
        dst[6] = w6;
        dst[7] = w7;
        src += 8;
        dst += 8;
    }
}

/* Copy the `stride`-byte line just above destination onto destination. */
__attribute__((section(".fast"))) static void cam_repeat_line(uint32_t destination, uint32_t stride) {
    volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)destination;
    const volatile uint32_t *last = (const volatile uint32_t *)(uintptr_t)(destination - stride);
    for (uint32_t word = 0U; word < stride / 4U; ++word) {
        dst[word] = last[word];
    }
}

_Static_assert(CAM_CHROMA_BYTES % 32U == 0U, "chroma moves in 32-byte steps");
_Static_assert(CAM_PAD_SLICE_BYTES % 32U == 0U, "pad slices in 32-byte steps");
