/* Host test of neon_overlay.c: every pixel of the frame against a reference drawn dot by dot, guard bytes around the
 * planes, boxes and labels at and over every edge, sizes down to zero. Optional argument: write the last picture as a
 * PPM for a look. */
#include "neon_overlay.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WIDTH 1920U
#define HEIGHT 1072U
#define FRAME_BYTES (WIDTH * HEIGHT * 3U / 2U)
#define GUARD 4096U

static uint8_t memory[FRAME_BYTES + 2U * GUARD] __attribute__((aligned(16)));
static uint8_t reference[FRAME_BYTES];
static neon_overlay_frame_t frame;
static unsigned failures;

static void reset(void) {
    memset(memory, 0xA5, sizeof(memory));
    for (size_t i = 0; i < FRAME_BYTES; ++i) {
        memory[GUARD + i] = reference[i] = (uint8_t)(i * 7U + (i >> 9));
    }
}

static void check(const char *name) {
    for (size_t i = 0; i < GUARD; ++i) {
        if (memory[i] != 0xA5 || memory[GUARD + FRAME_BYTES + i] != 0xA5) {
            printf("FAIL %s: wrote outside the frame\n", name);
            ++failures;
            return;
        }
    }
    if (memcmp(memory + GUARD, reference, FRAME_BYTES) != 0) {
        size_t i = 0;
        while (memory[GUARD + i] == reference[i]) {
            ++i;
        }
        printf("FAIL %s: byte %zu is %u, expected %u\n", name, i, memory[GUARD + i], reference[i]);
        ++failures;
    }
}

static void dot(int32_t x, int32_t y, neon_overlay_color_t c) {
    if (x < 0 || y < 0 || x >= (int32_t)WIDTH || y >= (int32_t)HEIGHT) {
        return;
    }
    const size_t chroma = (size_t)(y / 2) * (WIDTH / 2U) + (size_t)(x / 2);
    reference[(size_t)y * WIDTH + (size_t)x] = c.y;
    reference[WIDTH * HEIGHT + chroma] = c.u;
    reference[WIDTH * HEIGHT * 5U / 4U + chroma] = c.v;
}

/* Outline with even corners, as documented. */
static void reference_box(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t line, neon_overlay_color_t c) {
    for (int32_t y = y1; y < y2; ++y) {
        for (int32_t x = x1; x < x2; ++x) {
            if (x < x1 + line || x >= x2 - line || y < y1 + line || y >= y2 - line) {
                dot(x, y, c);
            }
        }
    }
}

/* The outline within `arm` pixels of a corner, a side of at most two arms whole. */
static void reference_corners(const int32_t *box, int32_t line, int32_t arm, neon_overlay_color_t c) {
    const int32_t x1 = box[0], y1 = box[1], x2 = box[2], y2 = box[3];
    for (int32_t y = y1; y < y2; ++y) {
        for (int32_t x = x1; x < x2; ++x) {
            const int row_line = y < y1 + line || y >= y2 - line;
            const int column_line = x < x1 + line || x >= x2 - line;
            const int near_x = x < x1 + arm || x >= x2 - arm || 2 * arm >= x2 - x1;
            const int near_y = y < y1 + arm || y >= y2 - arm || 2 * arm >= y2 - y1;
            if ((row_line && near_x) || (column_line && near_y)) {
                dot(x, y, c);
            }
        }
    }
}

int main(int argc, char **argv) {
    const neon_overlay_color_t green = {150, 44, 21};
    const neon_overlay_color_t black = {16, 128, 128};
    static const int32_t boxes[][4] = {
        {100, 200, 500, 900},     {0, 0, 1920, 1072},   {-50, -40, 60, 70},  {1900, 1060, 2400, 2000},
        {-100, -100, 3000, 3000}, {640, 300, 646, 306}, {640, 300, 652, 312}, {2, 2, 4, 4},
        {1914, 0, 1920, 1072},    {0, 1066, 1920, 1072}};
    neon_overlay_frame_init(&frame, memory + GUARD, WIDTH, HEIGHT);
    for (size_t i = 0; i < sizeof(boxes) / sizeof(boxes[0]); ++i) {
        char name[64];
        snprintf(name, sizeof(name), "box %zu", i);
        reset();
        neon_overlay_box(&frame, boxes[i][0], boxes[i][1], boxes[i][2], boxes[i][3], 6U, green);
        reference_box(boxes[i][0], boxes[i][1], boxes[i][2], boxes[i][3], 6, green);
        check(name);
    }
    for (size_t i = 0; i < sizeof(boxes) / sizeof(boxes[0]); ++i) {
        static const int32_t arms[] = {2, 6, 24, 40, 200, 2000};
        for (size_t a = 0; a < sizeof(arms) / sizeof(arms[0]); ++a) {
            char name[64];
            snprintf(name, sizeof(name), "corners %zu arm %d", i, (int)arms[a]);
            reset();
            neon_overlay_corners(&frame, boxes[i][0], boxes[i][1], boxes[i][2], boxes[i][3], 6U, (uint32_t)arms[a], green);
            if (boxes[i][2] - boxes[i][0] <= 12 || boxes[i][3] - boxes[i][1] <= 12) {
                reference_box(boxes[i][0], boxes[i][1], boxes[i][2], boxes[i][3], 6, green);
            } else {
                reference_corners(boxes[i], 6, arms[a] < 6 ? 6 : arms[a], green);
            }
            check(name);
        }
    }
    reset(); /* nothing to draw */
    neon_overlay_corners(&frame, 200, 100, 100, 200, 6U, 20U, green);
    neon_overlay_box(&frame, 100, 100, 100, 200, 6U, green);
    neon_overlay_box(&frame, 200, 100, 100, 200, 6U, green);
    neon_overlay_box(&frame, 2000, 100, 2100, 200, 6U, green);
    neon_overlay_fill(&frame, 10, 10, 0, 5, green);
    neon_overlay_fill(&frame, 10, -20, 50, 20, green);
    if (neon_overlay_text(&frame, 10, 10, "", 4U, black, green) != 0U) {
        printf("FAIL empty text width\n");
        ++failures;
    }
    check("empty");

    reset(); /* odd corners are rounded down on both planes together */
    neon_overlay_fill(&frame, 101, 201, 9, 9, green);
    for (int32_t y = 200; y < 210; ++y) {
        for (int32_t x = 100; x < 110; ++x) {
            dot(x, y, green);
        }
    }
    check("odd corners");

    reset(); /* text: paper everywhere in the cell row, ink only on dots; '1' has a known shape */
    const uint32_t width = neon_overlay_text(&frame, 300, 400, "1", 4U, black, green);
    if (width != 28U) {
        printf("FAIL text width %u\n", width);
        ++failures;
    }
    static const char *const one[7] = {"..#..", ".##..", "..#..", "..#..", "..#..", "..#..", ".###."};
    for (int32_t y = 0; y < 36; ++y) {
        for (int32_t x = 0; x < 28; ++x) {
            const int32_t row = y / 4 - 1;
            const int32_t column = x / 4 - 1;
            const int ink = row >= 0 && row < 7 && column >= 0 && column < 5 && one[row][column] == '#';
            dot(300 + x, 400 + y, ink ? black : green);
        }
    }
    check("text");

    for (uint32_t scale = 2U; scale <= 8U; scale += 2U) { /* a long label is the row of its characters */
        static const char label[] = "PERSON 87% HEAD 9% abcxyz-0123456789 .";
        reset();
        for (uint32_t i = 0; label[i] != '\0'; ++i) {
            const char one_character[2] = {label[i], '\0'};
            neon_overlay_text(&frame, 98 + (int32_t)(i * NEON_OVERLAY_GLYPH_WIDTH * scale), 300, one_character, scale, black, green);
        }
        memcpy(reference, memory + GUARD, FRAME_BYTES);
        for (size_t i = 0; i < FRAME_BYTES; ++i) {
            memory[GUARD + i] = (uint8_t)(i * 7U + (i >> 9));
        }
        neon_overlay_text(&frame, 98, 300, label, scale, black, green);
        check("long label");
    }

    reset(); /* labels over the edges stay inside the frame (guard bytes; the reference takes what was drawn) */
    neon_overlay_text(&frame, 1850, 1060, "PERSON 87%", 4U, black, green);
    neon_overlay_text(&frame, -30, -10, "HEAD 9%", 4U, black, green);
    memcpy(reference, memory + GUARD, FRAME_BYTES);
    check("text at the edges");

    if (argc > 1) {
        memset(memory + GUARD, 90, WIDTH * HEIGHT);
        memset(memory + GUARD + WIDTH * HEIGHT, 128, WIDTH * HEIGHT / 2U);
        const neon_overlay_color_t orange = {173, 30, 186};
        neon_overlay_box(&frame, 300, 180, 760, 1000, 6U, green);
        neon_overlay_text(&frame, 300, 144, "PERSON 87%", 4U, black, green);
        neon_overlay_corners(&frame, 440, 200, 600, 400, 6U, 40U, orange);
        neon_overlay_text(&frame, 440, 164, "HEAD 62%", 4U, black, orange);
        neon_overlay_text(&frame, 40, 40, "ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789 %-.", 4U, black, green);
        FILE *out = fopen(argv[1], "wb");
        fprintf(out, "P6\n%u %u\n255\n", WIDTH, HEIGHT);
        for (uint32_t y = 0; y < HEIGHT; ++y) {
            for (uint32_t x = 0; x < WIDTH; ++x) {
                const double luma = frame.y[y * WIDTH + x];
                const double u = frame.u[y / 2U * (WIDTH / 2U) + x / 2U] - 128.0;
                const double v = frame.v[y / 2U * (WIDTH / 2U) + x / 2U] - 128.0;
                const double rgb[3] = {luma + 1.402 * v, luma - 0.344 * u - 0.714 * v, luma + 1.772 * u};
                for (int k = 0; k < 3; ++k) {
                    fputc(rgb[k] < 0 ? 0 : rgb[k] > 255 ? 255 : (int)rgb[k], out);
                }
            }
        }
        fclose(out);
    }
    printf("%s neon_overlay\n", failures == 0U ? "PASS" : "FAIL");
    return failures != 0U;
}
