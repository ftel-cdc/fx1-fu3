/**
 * @file    cam_isp.c
 * @brief   NET_CAM_STREAM: FOX ISP CH0 I420 capture and H.264 padding (see cam_isp.h).
 * @details Register offsets and sequences: fx1_v2_fpga camera_bringup/fw/camera_live_probe.c
 *          (configure_isp, reset_snapshot_dma, capture_isp_frame with FX1_CAMERA_XILINX_ISP and
 *          FX1_CAMERA_STREAM_SOURCE) and fw/fox_isp_stream_app.c (pad_i420), dev 72817ad.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "cam_isp.h"
#include "fx1_fw.h"
#include <stddef.h>

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define ISP_REG(offset) (*(volatile uint32_t *)(uintptr_t)(FX1_FPGA_ISP_BASE + (offset)))

#define ISP_VERSION 0x0004U
#define ISP_WIDTH 0x0018U
#define ISP_HEIGHT 0x001CU
#define ISP_DMA_CONTROL 0x3000U
#define ISP_Y_STRIDE 0x3080U
#define ISP_UV_STRIDE 0x3084U
#define ISP_BUFFER_FREE 0x3088U
#define ISP_BUFFER_DONE 0x308CU
#define ISP_DMA_FRAMES 0x3090U
#define ISP_BUFFER_Y 0x30A0U  /* + 4: high word */
#define ISP_BUFFER_UV 0x30A8U /* + 4: high word */
#define ISP_INPUT_SOURCE 0x3180U
#define ISP_STREAM_ERROR 0x3188U
#define ISP_INPUT_STREAM_FRAMES 0x318CU
#define ISP_RECOVERY_STATUS 0x8C00U

#define ISP_V107 0x00010007UL
#define ISP_INPUT_ENABLE 0x01U
#define ISP_DMA_RESET 0x04U
#define ISP_RECOVERY_BUSY 0x01U
#define ISP_RECOVERY_DONE 0x02U
#define ISP_SOURCE_STREAM 3U /* live stream input, sunk while the capture is disarmed */
#define ISP_STREAM_ERROR_ALL 0x3FU

#define CAM_TIMEOUT_MS 2000U
/* Pad: hook every this many bytes copied. */
#define CAM_PAD_HOOK_BYTES 8192U

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static cam_stats_t cam_stats;
static uint32_t cam_dma_control; /* DMA control without input enable */
static uint32_t cam_state;       /* 0 idle, 1 admitting one input frame, 2 waiting for CH0 done */
static uint32_t cam_previous_input;
static uint32_t cam_previous_frames;
static uint64_t cam_state_time;
static uint32_t cam_saved_y;
static uint32_t cam_saved_uv;
static uint32_t cam_opened;

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static uint64_t cam_ms_ticks(uint32_t ms);
static int cam_wait_bits(uint32_t offset, uint32_t mask, uint32_t expected);
static void cam_copy_down(uint32_t destination, uint32_t source, uint32_t bytes, void (*hook)(void));
static void cam_repeat_line(uint32_t base, uint32_t stride, uint32_t lines, uint32_t extra, void (*hook)(void));

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
cam_status_t cam_open(void) {
    cam_stats.version = ISP_REG(ISP_VERSION);
    cam_stats.width = ISP_REG(ISP_WIDTH) & 0x1FFFU;
    cam_stats.height = ISP_REG(ISP_HEIGHT) & 0x1FFFU;
    if (cam_stats.version != ISP_V107) {
        return CAM_E_VERSION;
    }
    if (cam_stats.width != CAM_WIDTH || cam_stats.height != CAM_HEIGHT ||
        ISP_REG(ISP_INPUT_SOURCE) != ISP_SOURCE_STREAM || ISP_REG(ISP_Y_STRIDE) != CAM_WIDTH) {
        return CAM_E_GEOMETRY;
    }
    cam_saved_y = ISP_REG(ISP_BUFFER_Y);
    cam_saved_uv = ISP_REG(ISP_BUFFER_UV);
    cam_dma_control = ISP_REG(ISP_DMA_CONTROL) & ~ISP_INPUT_ENABLE;
    cam_state = 0U;
    cam_opened = 1U;
    return CAM_OK;
}

void cam_close(void) {
    if (cam_opened == 0U) {
        return;
    }
    ISP_REG(ISP_DMA_CONTROL) = cam_dma_control;
    (void)cam_wait_bits(ISP_RECOVERY_STATUS, ISP_RECOVERY_BUSY, 0U);
    ISP_REG(ISP_BUFFER_Y) = cam_saved_y;
    ISP_REG(ISP_BUFFER_UV) = cam_saved_uv;
    fx1_mb();
    cam_state = 0U;
    cam_opened = 0U;
}

cam_status_t cam_arm(uint32_t slot) {
    /* Drain earlier transactions and return the DMA descriptor heads to slot 0 (reset_snapshot_dma). */
    ISP_REG(ISP_DMA_CONTROL) = cam_dma_control;
    if (!cam_wait_bits(ISP_RECOVERY_STATUS, ISP_RECOVERY_BUSY, 0U)) {
        ++cam_stats.errors;
        return CAM_E_RECOVERY;
    }
    ISP_REG(ISP_RECOVERY_STATUS) = ISP_RECOVERY_DONE;
    ISP_REG(ISP_DMA_CONTROL) = cam_dma_control | ISP_DMA_RESET;
    if (!cam_wait_bits(ISP_RECOVERY_STATUS, ISP_RECOVERY_BUSY | ISP_RECOVERY_DONE, ISP_RECOVERY_DONE)) {
        ++cam_stats.errors;
        return CAM_E_RECOVERY;
    }
    ISP_REG(ISP_BUFFER_Y) = slot;
    ISP_REG(ISP_BUFFER_Y + 4U) = 0U;
    ISP_REG(ISP_BUFFER_UV) = slot + CAM_Y_BYTES;
    ISP_REG(ISP_BUFFER_UV + 4U) = 0U;
    ISP_REG(ISP_STREAM_ERROR) = ISP_STREAM_ERROR_ALL; /* W1C */
    ISP_REG(ISP_BUFFER_DONE) = 1U;                    /* W1C */
    cam_previous_frames = ISP_REG(ISP_DMA_FRAMES);
    cam_previous_input = ISP_REG(ISP_INPUT_STREAM_FRAMES);
    /* The ISP writes the slot from here on: the CPU leaves it alone until cam_poll() returns 1. */
    fx1_dma_prepare((const volatile void *)(uintptr_t)slot, CAM_FRAME_BYTES, FX1_DMA_FROM_DEVICE);
    ISP_REG(ISP_BUFFER_FREE) = 1U;
    ISP_REG(ISP_DMA_CONTROL) = cam_dma_control | ISP_INPUT_ENABLE;
    cam_state = 1U;
    cam_state_time = fx1_mtime();
    ++cam_stats.armed;
    return CAM_OK;
}

int cam_poll(cam_status_t *error) {
    const uint64_t now = fx1_mtime();
    if (cam_state == 1U) {
        if (ISP_REG(ISP_INPUT_STREAM_FRAMES) != cam_previous_input) {
            ISP_REG(ISP_DMA_CONTROL) = cam_dma_control; /* one input frame admitted, no more */
            cam_state = 2U;
            cam_state_time = now;
        } else if (now - cam_state_time >= cam_ms_ticks(CAM_TIMEOUT_MS)) {
            ISP_REG(ISP_DMA_CONTROL) = cam_dma_control;
            cam_state = 0U;
            ++cam_stats.errors;
            *error = CAM_E_NO_INPUT;
            return -1;
        }
        return 0;
    }
    if (cam_state == 2U) {
        if ((ISP_REG(ISP_BUFFER_DONE) & 1U) != 0U) {
            ISP_REG(ISP_DMA_CONTROL) = cam_dma_control;
            cam_state = 0U;
            cam_stats.dma_frames = ISP_REG(ISP_DMA_FRAMES);
            cam_stats.input_frames = ISP_REG(ISP_INPUT_STREAM_FRAMES);
            cam_stats.last_stream_error = ISP_REG(ISP_STREAM_ERROR);
            if (cam_stats.dma_frames == cam_previous_frames) {
                ++cam_stats.errors;
                *error = CAM_E_COUNT;
                return -1;
            }
            if (cam_stats.last_stream_error != 0U) {
                ++cam_stats.stream_errors;
            }
            ++cam_stats.done;
            fx1_mb();
            return 1;
        }
        if (now - cam_state_time >= cam_ms_ticks(CAM_TIMEOUT_MS)) {
            ISP_REG(ISP_DMA_CONTROL) = cam_dma_control;
            cam_state = 0U;
            ++cam_stats.errors;
            *error = CAM_E_NO_DONE;
            return -1;
        }
        return 0;
    }
    *error = CAM_E_STATE;
    return -1;
}

void cam_pad(uint32_t slot, void (*hook)(void)) {
    const uint32_t source_u = slot + CAM_Y_BYTES;
    const uint32_t source_v = source_u + CAM_Y_BYTES / 4U;
    const uint32_t target_u = slot + CAM_CODED_Y_BYTES;
    const uint32_t target_v = target_u + CAM_CODED_Y_BYTES / 4U;
    fx1_dma_complete((const volatile void *)(uintptr_t)slot, CAM_FRAME_BYTES, FX1_DMA_FROM_DEVICE);
    /* V first: each plane moves to a higher, overlapping address, so copy from the end. */
    cam_copy_down(target_v, source_v, CAM_Y_BYTES / 4U, hook);
    cam_copy_down(target_u, source_u, CAM_Y_BYTES / 4U, hook);
    cam_repeat_line(slot, CAM_WIDTH, CAM_HEIGHT, CAM_CODED_HEIGHT - CAM_HEIGHT, hook);
    cam_repeat_line(target_u, CAM_WIDTH / 2U, CAM_HEIGHT / 2U, (CAM_CODED_HEIGHT - CAM_HEIGHT) / 2U, hook);
    cam_repeat_line(target_v, CAM_WIDTH / 2U, CAM_HEIGHT / 2U, (CAM_CODED_HEIGHT - CAM_HEIGHT) / 2U, hook);
    fx1_dma_prepare((const volatile void *)(uintptr_t)slot, CAM_CODED_FRAME_BYTES, FX1_DMA_TO_DEVICE);
}

void cam_get_stats(cam_stats_t *stats) {
    *stats = cam_stats;
}

const char *cam_status_name(cam_status_t status) {
    switch (status) {
    case CAM_OK:
        return "ok";
    case CAM_E_VERSION:
        return "not FOX ISP v1.07";
    case CAM_E_GEOMETRY:
        return "ISP not 1920x1080 live stream (resident firmware set-up missing)";
    case CAM_E_RECOVERY:
        return "ISP DMA recovery timeout";
    case CAM_E_NO_INPUT:
        return "no ISP input frame in 2 s (sensor/CSI not streaming)";
    case CAM_E_NO_DONE:
        return "no CH0 done in 2 s";
    case CAM_E_COUNT:
        return "CH0 done without a frame count step";
    default:
        return "capture state";
    }
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static uint64_t cam_ms_ticks(uint32_t ms) {
    return (uint64_t)ms * (FX1_MTIME_HZ / 1000U);
}

static int cam_wait_bits(uint32_t offset, uint32_t mask, uint32_t expected) {
    const uint64_t start = fx1_mtime();
    while ((ISP_REG(offset) & mask) != expected) {
        if (fx1_mtime() - start >= cam_ms_ticks(CAM_TIMEOUT_MS)) {
            return 0;
        }
    }
    return 1;
}

/* Copy `bytes` (a multiple of 32) from source to the higher, overlapping destination, last word first,
 * eight words per step; runs from the ISRAM (.fast). */
__attribute__((section(".fast"))) static void cam_copy_down(uint32_t destination, uint32_t source, uint32_t bytes,
                                                           void (*hook)(void)) {
    volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)(destination + bytes);
    const volatile uint32_t *src = (const volatile uint32_t *)(uintptr_t)(source + bytes);
    uint32_t until_hook = CAM_PAD_HOOK_BYTES;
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
        until_hook -= 32U;
        if (until_hook == 0U) {
            until_hook = CAM_PAD_HOOK_BYTES;
            if (hook != NULL) {
                hook();
            }
        }
    }
}

/* Repeat the last of `lines` lines `extra` times below it. */
__attribute__((section(".fast"))) static void cam_repeat_line(uint32_t base, uint32_t stride, uint32_t lines,
                                                             uint32_t extra, void (*hook)(void)) {
    const volatile uint32_t *last = (const volatile uint32_t *)(uintptr_t)(base + (lines - 1U) * stride);
    for (uint32_t line = 0U; line < extra; ++line) {
        volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)(base + (lines + line) * stride);
        for (uint32_t word = 0U; word < stride / 4U; ++word) {
            dst[word] = last[word];
        }
        if (hook != NULL) {
            hook();
        }
    }
}

_Static_assert((CAM_Y_BYTES / 4U) % 32U == 0U, "cam_copy_down moves 32-byte steps");
_Static_assert((CAM_PAD_HOOK_BYTES % 32U) == 0U, "hook period in whole steps");
