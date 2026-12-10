/**
 * @file    test_cam_pad.c
 * @brief   Host test of cam_pad.c: a frame laid out as the ISP writes it (Y 1920 x 1080, U then V 960 x 540 at
 *          the UV base of cam_isp.c) must become the coded 1920x1088 frame the encoder reads (Y, U 960 x 544,
 *          V 960 x 544, last lines repeated), byte for byte, whatever the slice size.
 * @details Usage: test_cam_pad <slice bytes>. Build with -DONE_PLANE for CONFIG_CAM_STREAM_PAD_ONE_PLANE. The
 *          frame buffer is mapped below 4 GiB (cam_pad works on 32-bit addresses).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "cam_isp.h"
#include "cam_pad.h"

#define W CAM_WIDTH
#define H CAM_HEIGHT
#define HC CAM_CODED_HEIGHT

static uint8_t sample(uint32_t plane, uint32_t x, uint32_t y) {
    return (uint8_t)(plane * 85U + x * 7U + y * 13U + (x ^ y));
}

int main(int argc, char **argv) {
    const uint32_t slice = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : CAM_PAD_SLICE_BYTES;
    uint8_t *buf = mmap(NULL, CAM_SLOT_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (buf == MAP_FAILED || (uintptr_t)buf > 0xFFFFFFFFU) {
        fprintf(stderr, "no frame buffer below 4 GiB\n");
        return 2;
    }
    memset(buf, 0xEE, CAM_SLOT_BYTES);
#ifdef ONE_PLANE
    const uint32_t uv = W * HC + (W / 2U) * (HC / 2U) - (W / 2U) * (H / 2U);
#else
    const uint32_t uv = W * H;
#endif
    for (uint32_t y = 0U; y < H; ++y) {
        for (uint32_t x = 0U; x < W; ++x) {
            buf[y * W + x] = sample(0U, x, y);
        }
    }
    for (uint32_t y = 0U; y < H / 2U; ++y) {
        for (uint32_t x = 0U; x < W / 2U; ++x) {
            buf[uv + y * (W / 2U) + x] = sample(1U, x, y);
            buf[uv + (W / 2U) * (H / 2U) + y * (W / 2U) + x] = sample(2U, x, y);
        }
    }
    cam_pad_start((uint32_t)(uintptr_t)buf);
    unsigned slices = 1U;
    while (cam_pad_step(slice) == 0) {
        ++slices;
    }
    unsigned bad = 0U;
    for (uint32_t y = 0U; y < HC; ++y) {
        for (uint32_t x = 0U; x < W; ++x) {
            bad += buf[y * W + x] != sample(0U, x, y < H ? y : H - 1U);
        }
    }
    for (uint32_t p = 1U; p <= 2U; ++p) {
        const uint32_t plane = W * HC + (p - 1U) * (W / 2U) * (HC / 2U);
        for (uint32_t y = 0U; y < HC / 2U; ++y) {
            for (uint32_t x = 0U; x < W / 2U; ++x) {
                bad += buf[plane + y * (W / 2U) + x] != sample(p, x, y < H / 2U ? y : H / 2U - 1U);
            }
        }
    }
#ifdef ONE_PLANE
    const char *variant = "one-plane";
#else
    const char *variant = "two-plane";
#endif
    printf("%s %s slice %u: %u slices, %u mismatching bytes\n", bad == 0U ? "PASS" : "FAIL", variant, slice, slices,
           bad);
    return bad != 0U;
}
