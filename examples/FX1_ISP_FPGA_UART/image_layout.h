#ifndef FPGA_IMAGE_LAYOUT_H
#define FPGA_IMAGE_LAYOUT_H
#include <stdint.h>
#define WIDTH 1932u
#define HEIGHT 1094u
#define DMA_STRIDE ((WIDTH+15u)&~15u)
#define Y_DMA_BYTES (DMA_STRIDE*HEIGHT)
#define UV_DMA_BYTES (DMA_STRIDE*(HEIGHT/2u))
#define Y_BYTES (WIDTH*HEIGHT)
#define UV_BYTES (Y_BYTES/2u)
#define FRAME_BYTES (Y_BYTES+UV_BYTES)
#define IMAGE_LABEL "1932x1094"
#define NV12_HEADER "NV12 1932 1094 1932 1932 3170412\r\n"
_Static_assert((WIDTH&3u)==0 && (HEIGHT&1u)==0,"Word-copy needs width multiple of 4 and even height");
_Static_assert(FRAME_BYTES==3170412u,"Update wire header when geometry changes");
_Static_assert(DMA_STRIDE==1936u,"DMA stride must be 16-byte aligned");
/* DMA leaves stride-gap bytes untouched. Copy active bytes only; archive/wire
 * NV12 has packed 1932-byte rows, and UV follows packed Y without DMA padding. */
static inline void copy_active_plane(volatile uint32_t *dst,
 const volatile uint32_t *src,uint32_t rows,void (*service)(void))
{
 for(uint32_t y=0;y<rows;++y) {
  for(uint32_t x=0;x<WIDTH/4u;++x) dst[y*(WIDTH/4u)+x]=src[y*(DMA_STRIDE/4u)+x];
  if(service) service();
 }
}
static inline uint32_t thumbnail_offset(uint32_t i)
{
 return ((i/320u)*HEIGHT/180u)*WIDTH+((i%320u)*WIDTH/320u);
}
#endif
