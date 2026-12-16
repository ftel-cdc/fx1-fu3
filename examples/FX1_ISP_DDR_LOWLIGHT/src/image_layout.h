#ifndef LOWLIGHT_LAYOUT_H
#define LOWLIGHT_LAYOUT_H
#include <stdint.h>
#define WIDTH 2688u
#define HEIGHT 1520u
#define DMA_STRIDE WIDTH
#define RAW_STRIDE (WIDTH*2u)
#define RAW_BYTES (RAW_STRIDE*HEIGHT)
#define Y_DMA_BYTES (WIDTH*HEIGHT)
#define UV_DMA_BYTES (Y_DMA_BYTES/2u)
#define FRAME_BYTES (Y_DMA_BYTES+UV_DMA_BYTES)
#define OUTPUT_BASE 0xD4000000u
#define SLOT_BYTES 0x00600000u
#define ARCHIVE_BASE 0xD5800000u
#define INPUT_BASE 0xD6000000u
#define INPUT_SLOT_BYTES 0x00800000u
#define INPUT_ADDR(s) (INPUT_BASE+(s)*INPUT_SLOT_BYTES)
_Static_assert(RAW_BYTES==8171520u && FRAME_BYTES==6128640u,"geometry");
_Static_assert(!(RAW_STRIDE%16u) && !(DMA_STRIDE%16u),"strides");
_Static_assert(FRAME_BYTES<=SLOT_BYTES,"output allocation");
_Static_assert(0xD3E00000u<=OUTPUT_BASE,"above resident/reference archives");
_Static_assert(0xD1100000u<=OUTPUT_BASE,"workspace disjoint");
_Static_assert(OUTPUT_BASE+4*SLOT_BYTES<=ARCHIVE_BASE,"ring/archive disjoint");
_Static_assert(ARCHIVE_BASE+FRAME_BYTES<=INPUT_BASE,"archive/input disjoint");
_Static_assert(RAW_BYTES<=INPUT_SLOT_BYTES,"raw allocation");
_Static_assert(INPUT_BASE+5*INPUT_SLOT_BYTES<=0xE0000000u,"DDR aperture");
#endif
