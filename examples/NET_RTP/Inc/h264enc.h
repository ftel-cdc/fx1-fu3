#ifndef NET_RTP_H264ENC_H
#define NET_RTP_H264ENC_H
// ---------------------------------------------------------------------------
// NET_RTP: H.264 encoder (SISLAB 2.4.0)
// Register map and the encode configuration shared by CFG, START and STREAM.
// ---------------------------------------------------------------------------

#include <stdint.h>

#define H264_SCON        0x00u
#define H264_STAT        0x04u
#define H264_FMSIZE      0x08u
#define H264_DFCON       0x0cu
#define H264_SPARA0      0x10u
#define H264_SPARA1      0x14u
#define H264_SPARA2      0x18u
#define H264_REFM        0x1cu
#define H264_NAL         0x20u
#define H264_CMB         0x24u
#define H264_STM_LEN     0x28u
#define H264_PERF_STATUS 0x2cu
#define H264_PERF_CYCLES 0x30u

#define SCON_ECE         0x01u
#define SCON_STOP        0x04u
#define SCON_SRST        0x80u
#define STAT_BUSY        (1u << 16)
#define STAT_ERROR       (1u << 17)
#define STAT_NORMAL      (1u << 18)


typedef struct {
    uint32_t valid;
    uint32_t width, height, frame_bytes, slot_stride, slots;
    uint32_t fps_milli, frames, qp, source, deliver, dfcon, spara2, flags, gop_m, gop_n;
    uint32_t period_cycles;   // 0 = no pacing
} app_cfg_t;

typedef struct {
    uint32_t frames_done, total_bytes, max_cycles, late, store_used;
    uint32_t sum_cycles_lo, sum_cycles_hi;
} app_run_t;

extern app_cfg_t cfg;
extern app_run_t run;
extern uint32_t h264_perf_cycles;
uint32_t slot_addr(uint32_t slot);
uint32_t encoder_init(void);
uint32_t encoder_restart(void);
uint32_t encode_frame(uint32_t index, uint32_t cmb, uint32_t nal, uint32_t final_frame, uint32_t *nal_len, uint32_t *enc_cycles);

#endif
