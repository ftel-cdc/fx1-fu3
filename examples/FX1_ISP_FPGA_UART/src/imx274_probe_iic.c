#include "imx274_probe_iic.h"
#define BB 4u
#define TX_FULL 16u
#define RX_EMPTY 64u
#define TX_EMPTY 128u
#define ARB 1u
#define TX_ERROR 2u
#define MSMS 4u
static uint32_t rd(probe_iic_t *s,uint32_t r) {return s->io.read(s->io.user,r);}
static void wr(probe_iic_t *s,uint32_t r,uint32_t v) {s->io.write(s->io.user,r,v);}
static bool expired(probe_iic_t *s,uint32_t start)
{return s->io.cycles(s->io.user)-start>=s->io.cpu_hz/200u;}
static void sample(probe_iic_t *s) {s->last_sr=rd(s,PROBE_SR);s->last_isr=rd(s,PROBE_ISR);}
static void clear_events(probe_iic_t *s)
{
 /* PG090 ISR is toggle-on-write: never write unobserved bits. */
 uint32_t flags=rd(s,PROBE_ISR)&255u;if(flags)wr(s,PROBE_ISR,flags);
}
static bool idle(probe_iic_t *s)
{
 uint32_t start=s->io.cycles(s->io.user);
 do {if(!(rd(s,PROBE_SR)&BB))return true;}while(!expired(s,start));
 return false;
}
static void drain(probe_iic_t *s)
{
 /* RX FIFO has 16 entries. Never read an empty RX FIFO. */
 for(unsigned i=0;i<16u && !(rd(s,PROBE_SR)&RX_EMPTY);++i)(void)rd(s,PROBE_RX);
}
static bool recover(probe_iic_t *s)
{
 /* Flush queued commands before requesting STOP. No SOFTR write: that can
  * hide a physically stuck bus. After arbitration loss MSMS is already zero. */
 uint32_t control=rd(s,PROBE_CR);
 wr(s,PROBE_CR,(control&MSMS)|3u);wr(s,PROBE_CR,1u);
 bool clean=idle(s);
 drain(s);clear_events(s);
 s->cleanup_sr=rd(s,PROBE_SR);s->cleanup_isr=rd(s,PROBE_ISR);
 s->recovery_failed=!clean || !(s->cleanup_sr&TX_EMPTY) || !(s->cleanup_sr&RX_EMPTY);
 return !s->recovery_failed;
}
bool probe_iic_init(probe_iic_t *s,const probe_io_t *io)
{
 *s=(probe_iic_t){0};
 if(!io || !io->read || !io->write || !io->cycles || io->cpu_hz<1000u)return false;
 s->io=*io;s->saved_cr=rd(s,PROBE_CR);s->saved_pirq=rd(s,PROBE_RX_PIRQ);
 s->configured=true;return true;
}
probe_result_t sensor_read_register(probe_iic_t *s,uint16_t reg,uint8_t *value)
{
 if(!s->configured || !value)return PROBE_CONFIG;
 /* A busy bus owned on entry is left untouched. */
 if(!idle(s)) {sample(s);return PROBE_BUS_BUSY;}
 s->touched=true;s->recovery_failed=false;
 wr(s,PROBE_CR,3u);wr(s,PROBE_CR,1u);wr(s,PROBE_RX_PIRQ,15u);
 drain(s);clear_events(s);
 const uint32_t words[]={0x134u,reg>>8,reg&255u,0x135u,0x201u};
 uint32_t start=s->io.cycles(s->io.user);probe_result_t result=PROBE_TIMEOUT;
 for(unsigned i=0;i<5;++i) {
  /* Before repeated START, ensure the pointer bytes have left the FIFO.
   * No STOP and no sensor data byte is sent in the pointer-write phase. */
  for(;;) {
   sample(s);
   if(s->last_isr&ARB){result=PROBE_ARBITRATION;goto failed;}
   if(s->last_isr&TX_ERROR){result=PROBE_NACK;goto failed;}
   bool ready=!(s->last_sr&TX_FULL);
   if(i==3u)ready=ready && (s->last_sr&(BB|TX_EMPTY))==(BB|TX_EMPTY);
   if(ready)break;
   if(expired(s,start))goto failed;
  }
  wr(s,PROBE_TX,words[i]);
 }
 for(;;) {
  sample(s);
  if(s->last_isr&ARB){result=PROBE_ARBITRATION;goto failed;}
  /* INT(1) is normal completion/NACK of the final byte as master receiver
   * (PG090 p40), but an address NACK when no byte was received. */
  if(!(s->last_sr&RX_EMPTY))break;
  if(s->last_isr&TX_ERROR){result=PROBE_NACK;goto failed;}
  if(expired(s,start))goto failed;
 }
 uint8_t received=(uint8_t)rd(s,PROBE_RX);
 for(;;) {
  sample(s);
  if(s->last_isr&ARB){result=PROBE_ARBITRATION;goto failed;}
  if((s->last_sr&(BB|TX_EMPTY|RX_EMPTY))==(TX_EMPTY|RX_EMPTY)) {
   clear_events(s);*value=received;return PROBE_OK;
  }
  if(expired(s,start))goto failed;
 }
failed:
 /* Preserve the failing SR/ISR, independent of cleanup diagnostics. */
 (void)recover(s);return result;
}
bool probe_iic_close(probe_iic_t *s)
{
 if(!s->configured || !s->touched)return true;
 if(!idle(s)) {s->recovery_failed=true;return false;}
 drain(s);clear_events(s);
 wr(s,PROBE_RX_PIRQ,s->saved_pirq);
 /* Never restore an old master/START request. Restore only passive policy. */
 wr(s,PROBE_CR,s->saved_cr&0x41u);
 s->touched=false;return true;
}
const char *probe_result_name(probe_result_t r)
{
 switch(r) {
 case PROBE_OK:return "OK";case PROBE_NACK:return "NACK";
 case PROBE_TIMEOUT:return "TIMEOUT";case PROBE_BUS_BUSY:return "BUS_BUSY";
 case PROBE_ARBITRATION:return "ARBITRATION_LOST";default:return "CONFIG";
 }
}
void probe_decode_timing(const uint8_t r[12],probe_timing_t *t)
{
 *t=(probe_timing_t){.hmax=r[0]|((uint32_t)r[1]<<8),
  .vmax=r[2]|((uint32_t)r[3]<<8)|((uint32_t)(r[4]&15u)<<16),
  .svr=r[5]|((uint32_t)r[6]<<8),.shr=r[7]|((uint32_t)r[8]<<8),
  .pgc=r[9]|((uint32_t)(r[10]&7u)<<8),.dgain=r[11]};
}
