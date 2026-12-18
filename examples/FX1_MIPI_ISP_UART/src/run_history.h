#ifndef FPGA_RUN_HISTORY_H
#define FPGA_RUN_HISTORY_H
#include <stdint.h>
#define RUN_HISTORY_CAPACITY 15u
/* Fixed append-only prefix of successful live AEC+AWB evaluations. */
#define RUN_FIELDS(X) \
 X(index,INDEX) \
 X(stats_frame,STATS_FRAME) \
 X(stats_profile,STATS_PROFILE) \
 X(profile_id,PROFILE_ID) \
 X(aec_lux_q16,AEC_LUX_Q16) \
 X(aec_target,AEC_TARGET) \
 X(aec_target_q16,AEC_TARGET_Q16) \
 X(aec_luma,AEC_LUMA) \
 X(aec_input_lines,AEC_INPUT_LINES) \
 X(aec_input_gain_q8,AEC_INPUT_GAIN_Q8) \
 X(aec_proposed_lines,AEC_PROPOSED_LINES) \
 X(aec_proposed_gain_q8,AEC_PROPOSED_GAIN_Q8) \
 X(sensor_applied_lines,SENSOR_APPLIED_LINES) \
 X(sensor_applied_gain_q8,SENSOR_APPLIED_GAIN_Q8) \
 X(sensor_shr,SENSOR_SHR) \
 X(sensor_pgc,SENSOR_PGC) \
 X(sensor_dgain,SENSOR_DGAIN) \
 X(sensor_write_status,SENSOR_WRITE_STATUS) \
 X(awb_measured_cct,AWB_MEASURED_CCT) \
 X(awb_red_q8,AWB_RED_Q8) \
 X(awb_blue_q8,AWB_BLUE_Q8) \
 X(wb_r_over_g_q16,WB_R_OVER_G_Q16) \
 X(wb_b_over_g_q16,WB_B_OVER_G_Q16)
typedef struct {
#define RUN_MEMBER(member,key) uint32_t member;
 RUN_FIELDS(RUN_MEMBER)
#undef RUN_MEMBER
} run_record_t;
static struct {uint32_t count;run_record_t records[RUN_HISTORY_CAPACITY];} run_history
 __attribute__((section(".workspace")));
static inline void run_history_append(const run_record_t *record)
{
 if(run_history.count>=RUN_HISTORY_CAPACITY)return;
 unsigned i=run_history.count;
 run_history.records[i]=*record;run_history.records[i].index=i+1u;
 run_history.count=i+1u;
}
static inline uint32_t run_ratio(uint64_t value,uint64_t green)
{
 if(!green)return 0;
 uint64_t q=(value<<16)/green;
 return q>UINT32_MAX?UINT32_MAX:(uint32_t)q;
}
#endif
