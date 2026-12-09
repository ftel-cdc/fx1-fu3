#include <stdio.h>
#include <limits.h>
#include "sensor_mock.h"
static sensor_mock_t bus;
int main(void)
{
 sensor_mock_init(&bus);sensor_io_t io=sensor_mock_io(&bus);sensor_state_t s;
 assert(sensor_configure(&s,&io,2080,576000000u));
 sensor_controls_t q;
 assert(sensor_quantize(&s,1026,256,&q));
 uint32_t expected=(uint32_t)(((uint64_t)1026*2080*72000000u+(uint64_t)576000000u*IMX274_HMAX/2u)/((uint64_t)576000000u*IMX274_HMAX));
 assert(q.exp_lines_hw==expected && q.shr==IMX274_VMAX-expected && q.pgc==0 && q.analog_gain_q8==256);
 assert(q.exposure_lines==1026);
 assert(sensor_quantize(&s,0,0,&q) && q.exp_lines_hw==4 && q.pgc==0);
 assert(sensor_quantize(&s,UINT32_MAX,UINT32_MAX,&q));
 assert(q.exp_lines_hw==IMX274_VMAX-IMX274_SHR_MIN && q.shr==IMX274_SHR_MIN && q.pgc==1957 && q.digital_code==2 && q.analog_gain_q8==(2097152u+90u)/91u);
 assert(sensor_quantize(&s,1026,512,&q) && q.pgc==1024 && q.analog_gain_q8==512);
 bus.frame=123;
 assert(sensor_apply(&s,1026,512)==SENSOR_OK);
 assert(bus.transactions==7);
 const uint16_t regs[]={0x302d,0x300c,0x300d,0x300a,0x300b,0x3012,0x302d};
 const uint8_t values[]={1,(uint8_t)q.shr,(uint8_t)(q.shr>>8),0,4,0,0};
 for(unsigned i=0;i<7;++i)assert(bus.regs[i]==regs[i] && bus.values[i]==values[i]);
 assert(s.eligible_frame==125 && !sensor_feedback(&s,124,0) && sensor_feedback(&s,125,0));
 assert(bus.services==7 && s.writes_ok==1);
 assert(sensor_apply(&s,1026,512)==SENSOR_SKIPPED_UNCHANGED && bus.transactions==7 && s.writes_skipped==1 && s.eligible_frame==125);
 sensor_controls_t old=s.committed;
 bus.fail_at=bus.transactions+3;bus.failure=2; /* NACK in middle of shutter group */
 assert(sensor_apply(&s,2000,1024)==SENSOR_ERR_NACK);
 assert(!memcmp(&s.committed,&old,sizeof(old)) && s.uncertain && !sensor_feedback(&s,200,0));
 assert(bus.regs[bus.transactions-1]==0x302d && bus.values[bus.transactions-1]==0 && bus.reset_count==1);
 assert(s.release_status==SENSOR_OK && s.writes_err==1);
 /* Returning to old controls still rewrites the full group after a partial error. */
 unsigned before=bus.transactions;bus.frame=200;
 assert(sensor_apply(&s,1026,512)==SENSOR_OK && bus.transactions==before+7);
 assert(!s.uncertain && !sensor_feedback(&s,201,0) && sensor_feedback(&s,202,0));
 bus.fail_at=bus.transactions+2;bus.failure=0;before=bus.ticks;
 assert(sensor_apply(&s,2000,1024)==SENSOR_ERR_TIMEOUT);
 assert(bus.ticks-before<15000 && s.writes_err==2 && s.uncertain);
 assert(!memcmp(&s.committed,&old,sizeof(old)) && bus.regs[bus.transactions-1]==0x302d && bus.values[bus.transactions-1]==0);
 unsigned resets=bus.reset_count;bus.busy=true;before=bus.ticks;
 assert(sensor_apply(&s,2000,1024)==SENSOR_ERR_BUSY);
 assert(bus.ticks-before<15000 && bus.reset_count==resets && s.writes_err==3);
 bus.busy=false;bus.fail_at=bus.transactions+1;bus.failure=1;
 assert(sensor_apply(&s,2000,1024)==SENSOR_ERR_NACK); /* arbitration lost */
 bus.fail_at=0;bus.frame=UINT32_MAX-1u;
 assert(sensor_apply(&s,2000,1024)==SENSOR_OK && s.eligible_frame==0);
 assert(!sensor_feedback(&s,UINT32_MAX,0) && sensor_feedback(&s,0,&q));
 assert(q.analog_gain_q8==1024);
 /* TX FIFO full and a failed hold release remain bounded/retryable. */
 bus.full=true;before=bus.ticks;
 assert(sensor_apply(&s,500,256)==SENSOR_ERR_TIMEOUT && bus.ticks-before<15000);
 assert(s.uncertain && s.release_status==SENSOR_OK);
 bus.fail_at=bus.transactions+3;bus.fail_count=2;bus.failure=2;
 assert(sensor_apply(&s,500,256)==SENSOR_ERR_NACK && s.release_status==SENSOR_ERR_NACK);
 assert(s.uncertain && !sensor_feedback(&s,10,0));
 bus.fail_at=0;bus.fail_count=0;
 assert(sensor_apply(&s,500,256)==SENSOR_OK && !s.uncertain);
 /* Exact rational thresholds, truncation, and monotonic applied gain. */
 uint32_t previous=0;
 for(uint32_t gain=256;gain<=24000;++gain) {
  assert(sensor_quantize(&s,1026,gain,&q));
  unsigned code=gain<=524288u/91u?0:gain<=1048576u/91u?1:2;
  assert(q.digital_code==code && q.pgc<=1957 && q.analog_gain_q8>=previous);
  assert(q.pgc==(uint32_t)(2048.0-(524288.0*(1u<<code))/gain) || q.pgc==1957);
  uint32_t divisor=2048u-q.pgc;
  assert(q.analog_gain_q8==((524288u<<code)+divisor-1u)/divisor);
  sensor_controls_t again;
  assert(sensor_quantize(&s,q.exposure_lines,q.analog_gain_q8,&again));
  assert(again.shr==q.shr && again.pgc==q.pgc && again.digital_code==q.digital_code);
  assert(again.analog_gain_q8==q.analog_gain_q8);
  previous=q.analog_gain_q8;
 }
 /* Equal analog PGC still requires writes when digital step changes. */
 static const uint32_t gains[]={4096,8192,16384,8192,4096};
 static const uint32_t codes[]={0,1,2,1,0};
 for(unsigned i=0;i<5;++i) {
  unsigned first=bus.transactions;
  assert(sensor_apply(&s,1026,gains[i])==SENSOR_OK);
  assert(s.committed.digital_code==codes[i] && s.committed.pgc==1920);
  assert(bus.transactions==first+7 && bus.regs[first]==0x302d && bus.values[first]==1);
  assert(bus.regs[first+5]==0x3012 && bus.values[first+5]==codes[i]);
  assert(bus.regs[first+6]==0x302d && bus.values[first+6]==0);
  assert(sensor_apply(&s,1026,gains[i])==SENSOR_SKIPPED_UNCHANGED);
 }
 /* NACK specifically on DGAIN must release hold and suppress feedback. */
 bus.fail_at=bus.transactions+6;bus.failure=2;
 assert(sensor_apply(&s,1026,16384)==SENSOR_ERR_NACK && s.uncertain);
 assert(bus.regs[bus.transactions-1]==0x302d && bus.values[bus.transactions-1]==0);
 assert(!sensor_feedback(&s,1000,0));bus.fail_at=0;
 assert(sensor_apply(&s,1026,16384)==SENSOR_OK && !s.uncertain);
 /* Regression inputs from the gain-feedback drift, including DGAIN edges. */
 static const uint32_t stable_gains[]={0,256,0x576,0x5a8,0x613,4096,5761,5762,
  8192,11522,11523,16384,23045,23046,24000,UINT32_MAX};
 for(unsigned i=0;i<sizeof(stable_gains)/sizeof(stable_gains[0]);++i) {
  sensor_mock_init(&bus);assert(sensor_configure(&s,&io,2080,576000000u));
  assert(sensor_apply(&s,1026,stable_gains[i])==SENSOR_OK);
  sensor_controls_t applied=s.committed;
  unsigned transactions=bus.transactions;uint32_t eligible=s.eligible_frame;
  assert(sensor_apply(&s,applied.exposure_lines,applied.analog_gain_q8)==SENSOR_SKIPPED_UNCHANGED);
  assert(bus.transactions==transactions && s.eligible_frame==eligible);
  assert(!memcmp(&s.committed,&applied,sizeof(applied)));
 }
 sensor_state_t busy;assert(sensor_configure(&busy,&io,260,72000000));
 bus.busy=true;unsigned cr=bus.cr_writes;resets=bus.reset_count;
 assert(sensor_apply(&busy,1000,256)==SENSOR_ERR_BUSY && bus.cr_writes==cr && bus.reset_count==resets);
 assert(!sensor_configure(&busy,&io,1,UINT64_MAX));
 printf("PASS sensor MODE=%u HMAX=%u VMAX=%u: idempotent gain feedback sweep + IIC skip, DGAIN 0/1/2 boundaries/saturation/transitions/NACK, timing conversion/clamps/inverse, dynamic FIFO, REGHOLD sequence, unchanged skip, delay/wrap, NACK/ARB/timeout/busy, soft reset and uncertain retry\n",IMX274_TIMING_MODE,IMX274_HMAX,IMX274_VMAX);
 return 0;
}
