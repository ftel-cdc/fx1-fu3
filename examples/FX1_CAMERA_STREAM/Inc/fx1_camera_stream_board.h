#ifndef FX1_CAMERA_STREAM_BOARD_H
#define FX1_CAMERA_STREAM_BOARD_H
#include "neon_camera_feedback.h"
/* Implement from the FPGA's actual CSI/sensor contract. No fabricated capture
 * metadata or review-only vendor register sketch is selected by this app. */
typedef struct {
    neon_isp_session_config_t stream;
    fx1_isp_statistics_config_t statistics; /* Verified AE measurement bounds. */
    neon_camera_feedback_port_t feedback;
    neon_camera_result_t (*start)(void *,const fpt_3a_controls_t *initial);
    neon_camera_result_t (*stop)(void *);
} fx1_camera_stream_board_t;
neon_camera_result_t fx1_camera_stream_board(fx1_camera_stream_board_t *);
#endif
