#ifndef NEON_CAMERA_COMPUTE_FREERTOS_H
#define NEON_CAMERA_COMPUTE_FREERTOS_H
#include "neon_camera_freertos.h"
neon_camera_result_t neon_camera_compute_create(neon_camera_freertos_t *);
void neon_camera_compute_turn(neon_camera_freertos_t *, uint32_t now);
#endif
