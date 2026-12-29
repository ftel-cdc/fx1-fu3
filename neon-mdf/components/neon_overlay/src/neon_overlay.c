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
#define TEXT_PIECE_BYTES 256U /* one row of a label is composed in pieces of so many pixels */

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
static void overlay_copy(uint8_t *row, const uint8_t *from, uint32_t count);
static void overlay_text_rows(const neon_overlay_frame_t *frame, int32_t x, int32_t y, const uint8_t *dots, uint32_t columns,
                              uint32_t dot, const neon_overlay_color_t *ink, const neon_overlay_color_t *paper);
static int overlay_text_dot(const char *text, uint32_t column, uint32_t row);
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

void neon_overlay_corners(const neon_overlay_frame_t *frame, int32_t x1, int32_t y1, int32_t x2, int32_t y2,
                          uint32_t thickness, uint32_t arm, neon_overlay_color_t color) {
    if (x2 <= x1 || y2 <= y1) {
        return;
    }
    const int32_t line = (int32_t)overlay_even(thickness);
    const int32_t width = x2 - x1;
    const int32_t height = y2 - y1;
    int32_t across = (int32_t)overlay_even(arm);
    across = across < line ? line : across;
    int32_t down = across;
    if (width <= 2 * line || height <= 2 * line || (2 * across >= width && 2 * down >= height)) {
        neon_overlay_box(frame, x1, y1, x2, y2, thickness, color);
        return;
    }
    across = 2 * across >= width ? width : across;
    down = 2 * down >= height ? height - line : down;
    const int32_t rows[2] = {y1, y2 - line};
    const int32_t columns[2] = {x1, x2 - line};
    for (uint32_t i = 0U; i < 2U; ++i) {
        neon_overlay_fill(frame, x1, rows[i], across, line, color);
        neon_overlay_fill(frame, columns[i], y1 + line, line, down - line, color);
        if (across < width) {
            neon_overlay_fill(frame, x2 - across, rows[i], across, line, color);
        }
        if (down < height - line) {
            neon_overlay_fill(frame, columns[i], y2 - down, line, down - line, color);
        }
    }
}

uint32_t neon_overlay_text(const neon_overlay_frame_t *frame, int32_t x, int32_t y, const char *text, uint32_t scale,
                           neon_overlay_color_t ink, neon_overlay_color_t paper) {
    uint32_t dot = overlay_even(scale);
    dot = dot > TEXT_PIECE_BYTES ? TEXT_PIECE_BYTES : dot;
    uint32_t length = 0U;
    while (text[length] != '\0') {
        ++length;
    }
    if (length == 0U) {
        return 0U;
    }
    x &= ~1;
    y &= ~1;
    /* One dot of paper around the text; the cell's own space column closes it on the right. */
    const uint32_t columns = length * NEON_OVERLAY_GLYPH_WIDTH + 1U;
    const uint32_t piece = TEXT_PIECE_BYTES / dot;
    for (uint32_t row = 0U; row < NEON_OVERLAY_GLYPH_HEIGHT; ++row) {
        for (uint32_t first = 0U; first < columns; first += piece) {
            uint8_t dots[TEXT_PIECE_BYTES / 2U];
            const uint32_t count = columns - first < piece ? columns - first : piece;
            for (uint32_t i = 0U; i < count; ++i) {
                dots[i] = (uint8_t)overlay_text_dot(text, first + i, row);
            }
            overlay_text_rows(frame, x + (int32_t)(first * dot), y + (int32_t)(row * dot), dots, count, dot, &ink, &paper);
        }
    }
    return columns * dot;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* `count` bytes of one row: a byte and a halfword up to a word boundary, words, the rest the same way back. */
static void overlay_span(uint8_t *row, uint32_t first, uint32_t count, uint8_t value) {
    uintptr_t at = (uintptr_t)(row + first);
    const uint32_t pattern = value * 0x01010101U;
    if (count != 0U && (at & 1U) != 0U) {
        *(volatile uint8_t *)at = value;
        at += 1U;
        count -= 1U;
    }
    if (count >= 2U && (at & 2U) != 0U) {
        *(volatile uint16_t *)at = (uint16_t)pattern;
        at += 2U;
        count -= 2U;
    }
    for (; count >= 4U; count -= 4U) {
        *(volatile uint32_t *)at = pattern;
        at += 4U;
    }
    if (count >= 2U) {
        *(volatile uint16_t *)at = (uint16_t)pattern;
        at += 2U;
        count -= 2U;
    }
    if (count != 0U) {
        *(volatile uint8_t *)at = value;
    }
}

/* `count` composed bytes of one row, as overlay_span() writes them. */
static void overlay_copy(uint8_t *row, const uint8_t *from, uint32_t count) {
    uintptr_t at = (uintptr_t)row;
    if (count != 0U && (at & 1U) != 0U) {
        *(volatile uint8_t *)at = *from++;
        at += 1U;
        count -= 1U;
    }
    if (count >= 2U && (at & 2U) != 0U) {
        *(volatile uint16_t *)at = (uint16_t)(from[0] | (from[1] << 8));
        at += 2U;
        from += 2;
        count -= 2U;
    }
    for (; count >= 4U; count -= 4U) {
        *(volatile uint32_t *)at =
            (uint32_t)from[0] | ((uint32_t)from[1] << 8) | ((uint32_t)from[2] << 16) | ((uint32_t)from[3] << 24);
        at += 4U;
        from += 4;
    }
    if (count >= 2U) {
        *(volatile uint16_t *)at = (uint16_t)(from[0] | (from[1] << 8));
        at += 2U;
        from += 2;
        count -= 2U;
    }
    if (count != 0U) {
        *(volatile uint8_t *)at = *from;
    }
}

/* One row of dots, `dot` pixels high: composed once per plane and written row by row, every pixel once. Paper first and
 * ink over it would store most of the label twice. */
static void overlay_text_rows(const neon_overlay_frame_t *frame, int32_t x, int32_t y, const uint8_t *dots, uint32_t columns,
                              uint32_t dot, const neon_overlay_color_t *ink, const neon_overlay_color_t *paper) {
    uint8_t line[3][TEXT_PIECE_BYTES];
    const uint32_t half = dot / 2U;
    const int32_t left = x < 0 ? 0 : x;
    int32_t right = x + (int32_t)(columns * dot);
    int32_t bottom = y + (int32_t)dot;
    right = right > (int32_t)frame->width ? (int32_t)frame->width : right;
    bottom = bottom > (int32_t)frame->height ? (int32_t)frame->height : bottom;
    const int32_t top = y < 0 ? 0 : y;
    if (right <= left || bottom <= top) {
        return;
    }
    for (uint32_t i = 0U; i < columns; ++i) {
        const neon_overlay_color_t *color = dots[i] != 0U ? ink : paper;
        for (uint32_t k = 0U; k < dot; ++k) {
            line[0][i * dot + k] = color->y;
        }
        for (uint32_t k = 0U; k < half; ++k) {
            line[1][i * half + k] = color->u;
            line[2][i * half + k] = color->v;
        }
    }
    const uint32_t skip = (uint32_t)(left - x);
    const uint32_t count = (uint32_t)(right - left);
    for (uint32_t row = (uint32_t)top; row < (uint32_t)bottom; ++row) {
        overlay_copy(frame->y + row * frame->width + (uint32_t)left, line[0] + skip, count);
    }
    const uint32_t chroma_width = frame->width / 2U;
    for (uint32_t row = (uint32_t)top / 2U; row < (uint32_t)bottom / 2U; ++row) {
        overlay_copy(frame->u + row * chroma_width + (uint32_t)left / 2U, line[1] + skip / 2U, count / 2U);
        overlay_copy(frame->v + row * chroma_width + (uint32_t)left / 2U, line[2] + skip / 2U, count / 2U);
    }
}

/* 1: ink at this dot of the label (column 0 and row 0 are the border). */
static int overlay_text_dot(const char *text, uint32_t column, uint32_t row) {
    if (column == 0U || row == 0U || row > GLYPH_ROWS) {
        return 0;
    }
    const uint32_t cell = (column - 1U) % NEON_OVERLAY_GLYPH_WIDTH;
    const uint8_t *glyph = overlay_glyph(text[(column - 1U) / NEON_OVERLAY_GLYPH_WIDTH]);
    return glyph != NULL && cell < GLYPH_COLUMNS && ((glyph[cell] >> (row - 1U)) & 1U) != 0U;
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
