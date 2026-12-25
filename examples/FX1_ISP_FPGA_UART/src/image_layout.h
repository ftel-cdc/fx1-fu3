#ifndef FPGA_IMAGE_LAYOUT_H
#define FPGA_IMAGE_LAYOUT_H
#include <stdint.h>
#include "isp/platform/fx1/fx1_isp_backend.h"
#define WIDTH 1920u
#define HEIGHT 1080u
#define DMA_STRIDE ((WIDTH+15u)&~15u)
#define Y_DMA_BYTES (DMA_STRIDE*HEIGHT)
#define UV_DMA_BYTES (DMA_STRIDE*(HEIGHT/2u))
#define Y_BYTES (WIDTH*HEIGHT)
#define UV_BYTES (Y_BYTES/2u)
#define FRAME_BYTES (Y_BYTES+UV_BYTES)
#define IMAGE_LABEL "1920x1080"
#define NV12_HEADER "NV12 1920 1080 1920 1920 3110400\r\n"
_Static_assert((WIDTH&3u)==0 && (HEIGHT&1u)==0,"Word-copy needs width multiple of 4 and even height");
_Static_assert(FRAME_BYTES==3110400u,"Update wire header when geometry changes");
_Static_assert(DMA_STRIDE==1920u,"DMA stride must be 16-byte aligned");
/* DMA leaves stride-gap bytes untouched. Copy active bytes only; archive/wire
 * NV12 has packed 1920-byte rows, and UV follows packed Y without DMA padding. */
static inline void copy_active_plane(volatile uint32_t *dst,
 const volatile uint32_t *src,uint32_t rows,void (*service)(void))
{
 for(uint32_t y=0;y<rows;++y) {
  for(uint32_t x=0;x<WIDTH/4u;++x) dst[y*(WIDTH/4u)+x]=src[y*(DMA_STRIDE/4u)+x];
  if(service) service();
 }
}
#define RGB_WIDTH FX1_ISP_CH2_RGB_WIDTH
#define RGB_HEIGHT FX1_ISP_CH2_RGB_HEIGHT
#define RGB_STRIDE FX1_ISP_CH2_RGB_STRIDE
#define RGB_BYTES (RGB_STRIDE*RGB_HEIGHT)
#define RGB_OUTPUT_BASE FX1_ISP_CH2_RGB_BASE
#define RGB_SLOT_BYTES FX1_ISP_CH2_RGB_SLOT_BYTES
#define RGB_SLOT_STRIDE FX1_ISP_CH2_RGB_SLOT_STRIDE
#define RGB_ARCHIVE_BASE 0xD3C00000u
#define RGB_HEADER "RGB 640 640 1920 1228800\r\n"
_Static_assert(RGB_BYTES==1228800u && !(RGB_STRIDE&15u),"RGB wire geometry");
_Static_assert(RGB_BYTES<=RGB_SLOT_BYTES,"RGB slot overflow");
_Static_assert(0xD3000000u+FRAME_BYTES<=RGB_ARCHIVE_BASE,"NV12/RGB archive overlap");
_Static_assert(RGB_OUTPUT_BASE+FX1_ISP_CH2_RGB_SLOT_COUNT*RGB_SLOT_STRIDE==
               FX1_ISP_CH2_RGB_END_EXCLUSIVE,"RGB DMA pool geometry");
static inline void copy_rgb(volatile uint32_t *dst,const volatile uint32_t *src,void (*service)(void))
{
 for(uint32_t y=0;y<RGB_HEIGHT;++y) {
  for(uint32_t x=0;x<RGB_STRIDE/4u;++x)dst[y*(RGB_STRIDE/4u)+x]=src[y*(RGB_STRIDE/4u)+x];
  if(service)service();
 }
}
#endif
