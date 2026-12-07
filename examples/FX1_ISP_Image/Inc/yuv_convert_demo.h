#ifndef YUV_CONVERT_DEMO_H
#define YUV_CONVERT_DEMO_H
#include "neon_camera_yuv_convert.h"
bool yuv_convert_demo_process(unsigned index, uint32_t frame, uint8_t slot,
                              const neon_camera_yuv_convert_config_t *);
/* Records contain copied samples, so logging never reads a recycled DMA slot. */
void yuv_convert_demo_print(unsigned count);
#endif
