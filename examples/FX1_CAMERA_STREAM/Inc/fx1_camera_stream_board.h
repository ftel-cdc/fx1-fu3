#ifndef FX1_CAMERA_STREAM_BOARD_H
#define FX1_CAMERA_STREAM_BOARD_H
#include "neon_camera_freertos.h"
/* Implement from the FPGA's actual CSI/sensor contract. No fabricated capture
 * metadata or review-only vendor register sketch is selected by this app. */
/* IMX274 sensor contract; geometry/depth/CFA are shared by CSI/ISP/3A.
 * Board port remains responsible for verified INCK and link configuration. */
#define FX1_CAMERA_SENSOR_WIDTH 1920u
#define FX1_CAMERA_SENSOR_HEIGHT 1080u
#define FX1_CAMERA_SENSOR_RAW_BITS 10u
#define FX1_CAMERA_SENSOR_CFA 0u
#define FX1_CAMERA_SENSOR_LANES 4u
#define FX1_CAMERA_SENSOR_VC 0u
#define FX1_CAMERA_SENSOR_INCK_HZ 24000000u
#define FX1_CAMERA_SENSOR_LANE_MBPS 1440u
typedef struct {
    neon_isp_session_config_t stream;
    fx1_isp_statistics_config_t statistics; /* Verified AE measurement bounds. */
    neon_camera_feedback_port_t feedback;
    neon_camera_source_config_t source; /* Owner serializes verified sensor transport. */
} fx1_camera_stream_board_t;
neon_camera_result_t fx1_camera_stream_board(fx1_camera_stream_board_t *);
#endif
