#ifndef IMX274_CONTROL_H
#define IMX274_CONTROL_H
#include <stdint.h>
#include <stdbool.h>
#ifndef IMX274_TIMING_MODE
#define IMX274_TIMING_MODE 0
#endif
#if IMX274_TIMING_MODE == 0
#define IMX274_HMAX 1080u
#define IMX274_VMAX 2220u
#elif IMX274_TIMING_MODE == 1
#define IMX274_HMAX 260u
#define IMX274_VMAX 9231u
#elif IMX274_TIMING_MODE == 2
/* Mode 0 with lines twice as long: 15 frames/s, half the pixel rate into the ISP and half its DDR traffic. */
#define IMX274_HMAX 2160u
#define IMX274_VMAX 2220u
#else
#error Unsupported IMX274_TIMING_MODE
#endif
#define IMX274_SVR 0u
#define IMX274_SHR_MIN 8u
#define IMX274_MIN_LINES 4u
#define IMX274_MAX_LINES (IMX274_VMAX*(IMX274_SVR+1u)-IMX274_SHR_MIN)
#define IMX274_HMAX_CLK_HZ 72000000u
#define IMX274_APPLY_DELAY 2u
#define IMX274_IIC_BASE 0x08101000u
typedef enum {SENSOR_OK=0,SENSOR_SKIPPED_UNCHANGED=1,SENSOR_ERR_NACK=2,
 SENSOR_ERR_TIMEOUT=3,SENSOR_ERR_BUSY=4,SENSOR_ERR_CONFIG=5,SENSOR_NOT_ATTEMPTED=6} sensor_result_t;
typedef struct {
 void *user;
 uint32_t (*read)(void *,uint32_t);
 void (*write)(void *,uint32_t,uint32_t);
 uint32_t (*cycles)(void *);
 uint32_t (*frame)(void *); /* ISP NEXT_FRAME after last ACK/REGHOLD release. */
 void (*service)(void *);
 uint32_t cpu_hz;
} sensor_io_t;
typedef struct {
 /* analog_gain_q8 is the total applied sensor gain for the SDK feedback API. */
 uint32_t exposure_lines,analog_gain_q8;
 uint32_t exp_lines_hw,shr,pgc,digital_code;
} sensor_controls_t;
typedef struct {
 sensor_io_t io;
 uint64_t numerator,denominator;
 sensor_controls_t requested,committed;
 uint32_t eligible_frame,writes_ok,writes_skipped,writes_err;
 uint32_t last_sr,last_isr;
 sensor_result_t status,release_status;
 bool configured,enabled,have_commit,uncertain,need_reset;
} sensor_state_t;
bool sensor_configure(sensor_state_t *,const sensor_io_t *,uint32_t line_length,uint64_t pixel_clock);
bool sensor_quantize(const sensor_state_t *,uint32_t lines,uint32_t gain,sensor_controls_t *);
sensor_result_t sensor_write_register(sensor_state_t *,uint16_t reg,uint8_t value);
sensor_result_t sensor_read_register(sensor_state_t *,uint16_t reg,uint8_t *value);
sensor_result_t sensor_apply(sensor_state_t *,uint32_t lines,uint32_t gain);
bool sensor_feedback(const sensor_state_t *,uint32_t stats_frame,sensor_controls_t *);
const char *sensor_status_name(sensor_result_t);
#endif
