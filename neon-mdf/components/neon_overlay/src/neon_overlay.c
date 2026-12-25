/**
 * @file    neon_overlay.c
 * @brief   Rectangles and labels in an I420 frame (see neon_overlay.h).
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_overlay.h"
#include <stddef.h>

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define GLYPH_COLUMNS 5U
#define GLYPH_ROWS 7U

/*==================================================================================================
*                                        LOCAL CONSTANTS
==================================================================================================*/
/* 5x7 dots, one byte per column, bit 0 = top row: '%', '-', '.', '0'..'9', 'A'..'Z'. */
static const uint8_t glyph_percent[GLYPH_COLUMNS] = {0x23U, 0x13U, 0x08U, 0x64U, 0x62U};
static const uint8_t glyph_minus[GLYPH_COLUMNS] = {0x08U, 0x08U, 0x08U, 0x08U, 0x08U};
static const uint8_t glyph_point[GLYPH_COLUMNS] = {0x00U, 0x60U, 0x60U, 0x00U, 0x00U};
static const uint8_t glyph_digits[10][GLYPH_COLUMNS] = {
    {0x3EU, 0x51U, 0x49U, 0x45U, 0x3EU}, {0x00U, 0x42U, 0x7FU, 0x40U, 0x00U}, {0x42U, 0x61U, 0x51U, 0x49U, 0x46U},
    {0x21U, 0x41U, 0x45U, 0x4BU, 0x31U}, {0x18U, 0x14U, 0x12U, 0x7FU, 0x10U}, {0x27U, 0x45U, 0x45U, 0x45U, 0x39U},
    {0x3CU, 0x4AU, 0x49U, 0x49U, 0x30U}, {0x01U, 0x71U, 0x09U, 0x05U, 0x03U}, {0x36U, 0x49U, 0x49U, 0x49U, 0x36U},
    {0x06U, 0x49U, 0x49U, 0x29U, 0x1EU}};
static const uint8_t glyph_letters[26][GLYPH_COLUMNS] = {
    {0x7EU, 0x11U, 0x11U, 0x11U, 0x7EU}, {0x7FU, 0x49U, 0x49U, 0x49U, 0x36U}, {0x3EU, 0x41U, 0x41U, 0x41U, 0x22U},
    {0x7FU, 0x41U, 0x41U, 0x22U, 0x1CU}, {0x7FU, 0x49U, 0x49U, 0x49U, 0x41U}, {0x7FU, 0x09U, 0x09U, 0x09U, 0x01U},
    {0x3EU, 0x41U, 0x49U, 0x49U, 0x7AU}, {0x7FU, 0x08U, 0x08U, 0x08U, 0x7FU}, {0x00U, 0x41U, 0x7FU, 0x41U, 0x00U},
    {0x20U, 0x40U, 0x41U, 0x3FU, 0x01U}, {0x7FU, 0x08U, 0x14U, 0x22U, 0x41U}, {0x7FU, 0x40U, 0x40U, 0x40U, 0x40U},
    {0x7FU, 0x02U, 0x0CU, 0x02U, 0x7FU}, {0x7FU, 0x04U, 0x08U, 0x10U, 0x7FU}, {0x3EU, 0x41U, 0x41U, 0x41U, 0x3EU},
    {0x7FU, 0x09U, 0x09U, 0x09U, 0x06U}, {0x3EU, 0x41U, 0x51U, 0x21U, 0x5EU}, {0x7FU, 0x09U, 0x19U, 0x29U, 0x46U},
    {0x46U, 0x49U, 0x49U, 0x49U, 0x31U}, {0x01U, 0x01U, 0x7FU, 0x01U, 0x01U}, {0x3FU, 0x40U, 0x40U, 0x40U, 0x3FU},
    {0x1FU, 0x20U, 0x40U, 0x20U, 0x1FU}, {0x3FU, 0x40U, 0x38U, 0x40U, 0x3FU}, {0x63U, 0x14U, 0x08U, 0x14U, 0x63U},
    {0x07U, 0x08U, 0x70U, 0x08U, 0x07U}, {0x61U, 0x51U, 0x49U, 0x45U, 0x43U}};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void overlay_span(uint8_t *row, uint32_t first, uint32_t count, uint8_t value);
static const uint8_t *overlay_glyph(char c);
static uint32_t overlay_even(uint32_t value);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
void neon_overlay_frame_init(neon_overlay_frame_t *frame, void *base, uint32_t width, uint32_t height) {
    frame->width = width;
    frame->height = height;
    frame->y = (uint8_t *)base;
    frame->u = frame->y + width * height;
    frame->v = frame->u + (width / 2U) * (height / 2U);
}

void neon_overlay_fill(const neon_overlay_frame_t *frame, int32_t x, int32_t y, int32_t width, int32_t height,
                       neon_overlay_color_t color) {
    int32_t right = x + width;
    int32_t bottom = y + height;
    x = x < 0 ? 0 : x;
    y = y < 0 ? 0 : y;
    right = right > (int32_t)frame->width ? (int32_t)frame->width : right;
    bottom = bottom > (int32_t)frame->height ? (int32_t)frame->height : bottom;
    x &= ~1;
    y &= ~1;
    right &= ~1;
    bottom &= ~1;
    if (right <= x || bottom <= y) {
        return;
    }
    const uint32_t count = (uint32_t)(right - x);
    const uint32_t chroma_width = frame->width / 2U;
    for (uint32_t row = (uint32_t)y; row < (uint32_t)bottom; ++row) {
        overlay_span(frame->y + row * frame->width, (uint32_t)x, count, color.y);
    }
    for (uint32_t row = (uint32_t)y / 2U; row < (uint32_t)bottom / 2U; ++row) {
        overlay_span(frame->u + row * chroma_width, (uint32_t)x / 2U, count / 2U, color.u);
        overlay_span(frame->v + row * chroma_width, (uint32_t)x / 2U, count / 2U, color.v);
    }
}

void neon_overlay_box(const neon_overlay_frame_t *frame, int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                      uint32_t thickness, neon_overlay_color_t color) {
    if (x2 <= x1 || y2 <= y1) {
        return;
    }
    const int32_t line = (int32_t)overlay_even(thickness);
    const int32_t width = x2 - x1;
    const int32_t height = y2 - y1;
    if (width <= 2 * line || height <= 2 * line) {
        neon_overlay_fill(frame, x1, y1, width, height, color); /* nothing left inside */
        return;
    }
    neon_overlay_fill(frame, x1, y1, width, line, color);
    neon_overlay_fill(frame, x1, y2 - line, width, line, color);
    neon_overlay_fill(frame, x1, y1 + line, line, height - 2 * line, color);
    neon_overlay_fill(frame, x2 - line, y1 + line, line, height - 2 * line, color);
}

uint32_t neon_overlay_text(const neon_overlay_frame_t *frame, int32_t x, int32_t y, const char *text, uint32_t scale,
                           neon_overlay_color_t ink, neon_overlay_color_t paper) {
    const int32_t dot = (int32_t)overlay_even(scale);
    uint32_t length = 0U;
    while (text[length] != '\0') {
        ++length;
    }
    if (length == 0U) {
        return 0U;
    }
    /* One dot of paper around the text; the cell's own space column closes it on the right. */
    const uint32_t width = (length * NEON_OVERLAY_GLYPH_WIDTH + 1U) * (uint32_t)dot;
    neon_overlay_fill(frame, x, y, (int32_t)width, (int32_t)NEON_OVERLAY_GLYPH_HEIGHT * dot, paper);
    for (uint32_t i = 0U; i < length; ++i) {
        const uint8_t *glyph = overlay_glyph(text[i]);
        if (glyph == NULL) {
            continue;
        }
        const int32_t left = x + (int32_t)(i * NEON_OVERLAY_GLYPH_WIDTH + 1U) * dot;
        for (uint32_t row = 0U; row < GLYPH_ROWS; ++row) {
            for (uint32_t column = 0U; column < GLYPH_COLUMNS;) {
                uint32_t run = 0U;
                while (column + run < GLYPH_COLUMNS && ((glyph[column + run] >> row) & 1U) != 0U) {
                    ++run;
                }
                if (run != 0U) {
                    neon_overlay_fill(frame, left + (int32_t)column * dot, y + (int32_t)(row + 1U) * dot,
                                      (int32_t)run * dot, dot, ink);
                }
                column += run + 1U;
            }
        }
    }
    return width;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* `count` bytes of one row: bytes up to a word boundary, words, the remaining bytes. */
static void overlay_span(uint8_t *row, uint32_t first, uint32_t count, uint8_t value) {
    volatile uint8_t *byte = row + first;
    while (count != 0U && ((uintptr_t)byte & 3U) != 0U) {
        *byte++ = value;
        --count;
    }
    volatile uint32_t *word = (volatile uint32_t *)(uintptr_t)byte;
    const uint32_t pattern = value * 0x01010101U;
    for (; count >= 4U; count -= 4U) {
        *word++ = pattern;
    }
    byte = (volatile uint8_t *)word;
    while (count-- != 0U) {
        *byte++ = value;
    }
}

static const uint8_t *overlay_glyph(char c) {
    if (c >= '0' && c <= '9') {
        return glyph_digits[c - '0'];
    }
    if (c >= 'A' && c <= 'Z') {
        return glyph_letters[c - 'A'];
    }
    if (c >= 'a' && c <= 'z') {
        return glyph_letters[c - 'a'];
    }
    switch (c) {
        case '%':
            return glyph_percent;
        case '-':
            return glyph_minus;
        case '.':
            return glyph_point;
        default:
            return NULL;
    }
}

static uint32_t overlay_even(uint32_t value) {
    return value < 2U ? 2U : (value + 1U) & ~1U;
}
