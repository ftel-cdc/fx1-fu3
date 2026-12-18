#include "imx274_control.h"
#include <string.h>
#include <limits.h>
#define ISR 0x020u
#define SOFTR 0x040u
#define CR 0x100u
#define SR 0x104u
#define TX 0x108u
#define BUS_BUSY 4u
#define TX_FULL 16u
#define TX_EMPTY 128u
#define ERRORS 3u
#define BUS_NOT_BUSY 16u
#define FRAME_LINES (IMX274_VMAX*(IMX274_SVR+1u))
_Static_assert(FRAME_LINES>IMX274_SHR_MIN+4u && FRAME_LINES-4u<=65535u,"SHR register bounds");
static uint64_t gcd(uint64_t a,uint64_t b) {while(b) {uint64_t t=a%b;a=b;b=t;}return a;}
/* Reduced timing factors are bounded at configure time, so all RV32 uint64
 * products fit. Round without overflowing product + denominator/2. */
static uint32_t scale(uint32_t value,uint64_t numerator,uint64_t denominator,uint32_t limit)
{
 uint64_t product=(uint64_t)value*numerator;
 uint64_t q=product/denominator,r=product%denominator;
 if(r>=denominator/2u+(denominator&1u))++q;
 return q>limit?limit:(uint32_t)q;
}
bool sensor_configure(sensor_state_t *s,const sensor_io_t *io,uint32_t line_length,uint64_t pixel_clock)
{
 memset(s,0,sizeof(*s));s->status=SENSOR_ERR_CONFIG;
 if(!io || !io->read || !io->write || !io->cycles || !io->frame || io->cpu_hz<1000u ||
    !line_length || !pixel_clock || pixel_clock>UINT64_MAX/IMX274_HMAX)return false;
 uint64_t a=(uint64_t)line_length*IMX274_HMAX_CLK_HZ,b=pixel_clock*IMX274_HMAX,g=gcd(a,b);
 a/=g;b/=g;
 if(a>UINT64_MAX/UINT32_MAX || b>UINT64_MAX/UINT32_MAX)return false;
 s->io=*io;s->numerator=a;s->denominator=b;s->configured=true;s->status=SENSOR_ERR_CONFIG;
 return true;
}
bool sensor_quantize(const sensor_state_t *s,uint32_t lines,uint32_t gain,sensor_controls_t *out)
{
 if(!s->configured || !out)return false;
 uint32_t hw=scale(lines,s->numerator,s->denominator,IMX274_MAX_LINES);
 if(hw<IMX274_MIN_LINES)hw=IMX274_MIN_LINES;
 if(gain<256u)gain=256u;
 /* Compare exact rational thresholds before division; no float or overflow. */
 uint32_t digital_code=0;
 while(digital_code<2u && (uint64_t)gain*91u>(524288u<<digital_code))++digital_code;
 uint32_t numerator=524288u<<digital_code;
 /* Truncate 2048 - numerator/gain, as in the CamX driver. */
 uint32_t pgc=2048u-(numerator/gain+(numerator%gain!=0u));if(pgc>1957u)pgc=1957u;
 uint32_t actual=scale(hw,s->denominator,s->numerator,UINT32_MAX);
 /* Round feedback upward to the first Q8 input in this PGC bin. Using
  * floor here loses a register step on the next closed-loop quantization. */
 uint32_t divisor=2048u-pgc;
 uint32_t applied_gain_q8=numerator/divisor+(numerator%divisor!=0u);
 *out=(sensor_controls_t){.exposure_lines=actual?actual:1u,.analog_gain_q8=applied_gain_q8,
  .exp_lines_hw=hw,.shr=FRAME_LINES-hw,.pgc=pgc,.digital_code=digital_code};return true;
}
static uint32_t rd(sensor_state_t *s,uint32_t off) {return s->io.read(s->io.user,off);}
static void wr(sensor_state_t *s,uint32_t off,uint32_t v) {s->io.write(s->io.user,off,v);}
static bool expired(sensor_state_t *s,uint32_t start)
{return s->io.cycles(s->io.user)-start>=s->io.cpu_hz/200u;} /* 5 ms, wrap-safe */
static sensor_result_t idle(sensor_state_t *s)
{
 uint32_t start=s->io.cycles(s->io.user);
 do {s->last_sr=rd(s,SR);if(!(s->last_sr&BUS_BUSY))return SENSOR_OK;}while(!expired(s,start));
 return SENSOR_ERR_BUSY;
}
static sensor_result_t enable(sensor_state_t *s)
{
 sensor_result_t r=idle(s);if(r!=SENSOR_OK)return r;
 if(s->need_reset) {wr(s,SOFTR,0x0au);s->enabled=false;s->need_reset=false;}
 if(!s->enabled) {wr(s,CR,1u);s->enabled=true;}
 return SENSOR_OK;
}
sensor_result_t sensor_write_register(sensor_state_t *s,uint16_t reg,uint8_t value)
{
 if(!s->configured)return SENSOR_ERR_CONFIG;
 sensor_result_t r=enable(s);if(r!=SENSOR_OK)return r;
 /* ISR is toggle-on-write, not ordinary W1C: clear observed bits only. */
 wr(s,ISR,rd(s,ISR)&(ERRORS|BUS_NOT_BUSY));
 const uint32_t words[4]={0x134u,reg>>8,reg&255u,0x200u|value};
 uint32_t start=s->io.cycles(s->io.user);
 for(unsigned i=0;i<4;++i) {
  do {
   s->last_isr=rd(s,ISR);s->last_sr=rd(s,SR);
   if(s->last_isr&ERRORS) {r=SENSOR_ERR_NACK;goto failed;}
   if(!(s->last_sr&TX_FULL))break;
   if(expired(s,start)) {r=SENSOR_ERR_TIMEOUT;goto failed;}
  }while(true);
  wr(s,TX,words[i]);
 }
 do {
  s->last_isr=rd(s,ISR);s->last_sr=rd(s,SR);
  if(s->last_isr&ERRORS) {r=SENSOR_ERR_NACK;goto failed;}
  if((s->last_isr&BUS_NOT_BUSY) && (s->last_sr&(BUS_BUSY|TX_EMPTY))==TX_EMPTY)return SENSOR_OK;
 }while(!expired(s,start));
 r=SENSOR_ERR_TIMEOUT;
failed:
 /* PG090: clear MSMS after arbitration loss; clearing it while we still own
  * a timed-out transfer requests STOP. Do not soft-reset an occupied bus. */
 if((s->last_isr&1u) || (rd(s,CR)&4u))wr(s,CR,rd(s,CR)&~4u);
 s->need_reset=true; /* Recovery never resets a busy bus, including arbitration loss. */
 if(!(rd(s,SR)&BUS_BUSY)) (void)enable(s);
 return r;
}
/* Resident-style register read: STOP after the 16-bit register address, then
 * a dynamic START/read of one byte. Use real RX data, never a cached write. */
sensor_result_t sensor_read_register(sensor_state_t *s,uint16_t reg,uint8_t *value)
{
 if(!s->configured || !value)return SENSOR_ERR_CONFIG;
 sensor_result_t r=enable(s);if(r!=SENSOR_OK)return r;
 /* Discard any stale FIFO bytes from an earlier failed read (FIFO depth 16). */
 for(unsigned i=0;i<16u && !(rd(s,SR)&0x40u);++i)(void)rd(s,0x10Cu);
 if(!(rd(s,SR)&0x40u))return SENSOR_ERR_TIMEOUT;
 const uint32_t address_words[]={0x134u,reg>>8,0x200u|(reg&255u)};
 const uint32_t read_words[]={0x135u,0x201u};
 uint8_t received=0;
 for(unsigned phase=0;phase<2u;++phase) {
  wr(s,ISR,rd(s,ISR)&(ERRORS|BUS_NOT_BUSY));
  uint32_t start=s->io.cycles(s->io.user);
  unsigned count=phase?2u:3u;
  const uint32_t *words=phase?read_words:address_words;
  for(unsigned i=0;i<count;++i) {
   do {
    s->last_isr=rd(s,ISR);s->last_sr=rd(s,SR);
    if(s->last_isr&ERRORS) {r=SENSOR_ERR_NACK;goto failed;}
    if(!(s->last_sr&TX_FULL))break;
    if(expired(s,start)) {r=SENSOR_ERR_TIMEOUT;goto failed;}
   }while(true);
   wr(s,TX,words[i]);
  }
  bool have_byte=false;
  do {
   s->last_isr=rd(s,ISR);s->last_sr=rd(s,SR);
   if(phase && !have_byte && !(s->last_sr&0x40u)) {
    received=(uint8_t)rd(s,0x10Cu);have_byte=true;
   }
   /* The final receiver NACK may set TX_ERROR (bit 1). Accept it only
    * with an actual received byte; arbitration loss always fails. */
   if((s->last_isr&1u) || ((s->last_isr&2u) && !have_byte)) {r=SENSOR_ERR_NACK;goto failed;}
   if((!phase || have_byte) && (s->last_isr&BUS_NOT_BUSY) &&
      (s->last_sr&(BUS_BUSY|TX_EMPTY))==TX_EMPTY)break;
   if(expired(s,start)) {r=SENSOR_ERR_TIMEOUT;goto failed;}
  }while(true);
 }
 *value=received;return SENSOR_OK;
failed:
 if((s->last_isr&1u) || (rd(s,CR)&4u))wr(s,CR,rd(s,CR)&~4u);
 s->need_reset=true;
 if(!(rd(s,SR)&BUS_BUSY))(void)enable(s);
 return r;
}
static sensor_result_t write_serviced(sensor_state_t *s,uint16_t reg,uint8_t value)
{
 sensor_result_t r=sensor_write_register(s,reg,value);
 if(s->io.service)s->io.service(s->io.user); /* serialized owner; caller guards re-entry */
 return r;
}
sensor_result_t sensor_apply(sensor_state_t *s,uint32_t lines,uint32_t gain)
{
 sensor_controls_t next;
 if(!sensor_quantize(s,lines,gain,&next)) {s->status=SENSOR_ERR_CONFIG;++s->writes_err;return s->status;}
 s->requested=next;s->release_status=SENSOR_OK;
 if(s->have_commit && !s->uncertain && next.shr==s->committed.shr && next.pgc==s->committed.pgc && next.digital_code==s->committed.digital_code) {
  s->status=SENSOR_SKIPPED_UNCHANGED;++s->writes_skipped;return s->status;
 }
 sensor_result_t r=SENSOR_OK;
 const uint16_t regs[7]={0x302d,0x300c,0x300d,0x300a,0x300b,0x3012,0x302d};
 const uint8_t values[7]={1,(uint8_t)next.shr,(uint8_t)(next.shr>>8),(uint8_t)next.pgc,(uint8_t)((next.pgc>>8)&7u),(uint8_t)next.digital_code,0};
 for(unsigned i=0;i<7;++i) {
  r=write_serviced(s,regs[i],values[i]);
  if(r!=SENSOR_OK) {
   s->release_status=write_serviced(s,0x302du,0); /* best effort, even if HOLD ON failed */
   goto failed;
  }
 }
 s->committed=next;s->have_commit=true;s->uncertain=false;
 s->eligible_frame=s->io.frame(s->io.user)+IMX274_APPLY_DELAY;
 s->status=SENSOR_OK;++s->writes_ok;return s->status;
failed:
 /* Some staged bytes may have taken effect after hold release. Retain the
  * previous commit for diagnostics, but suppress feedback until a full retry. */
 s->uncertain=true;s->status=r;++s->writes_err;return r;
}
bool sensor_feedback(const sensor_state_t *s,uint32_t frame,sensor_controls_t *out)
{
 if(!s->have_commit || s->uncertain || frame-s->eligible_frame>=0x80000000u)return false;
 if(out)*out=s->committed;
 return true;
}
const char *sensor_status_name(sensor_result_t r)
{
 switch(r) {
 case SENSOR_OK:return "OK";case SENSOR_SKIPPED_UNCHANGED:return "SKIPPED_UNCHANGED";
 case SENSOR_ERR_NACK:return "ERR_NACK";case SENSOR_ERR_TIMEOUT:return "ERR_TIMEOUT";
 case SENSOR_ERR_BUSY:return "ERR_BUSY";case SENSOR_NOT_ATTEMPTED:return "NOT_ATTEMPTED";default:return "ERR_CONFIG";
 }
}
