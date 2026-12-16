/* Real AXI IIC register-read implementation with a FIFO/ISR fixture. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "imx274_control.h"
enum { OK, FINAL_NACK, ADDR_NACK, READ_NACK, NO_RX, STOP_BUSY, ARB_LOST,
       BUS_BUSY, TX_FULL, STALE_RX };
static unsigned mode,word_count,rx_reads,resets;
static uint32_t ticks,isr,control;
static bool consumed,stale;
static const uint32_t expected[]={0x134u,0x3Au,0x243u,0x135u,0x201u};
static uint32_t clock_read(void *u) {(void)u;ticks+=1000u;return ticks;}
static uint32_t frame(void *u) {(void)u;return 0;}
static uint32_t read_reg(void *u,uint32_t reg)
{
 (void)u;
 if(reg==0x100u)return control;
 if(reg==0x020u)return isr;
 if(reg==0x104u) {
  if(mode==BUS_BUSY)return 0xC4u;
  if(mode==TX_FULL)return 0xD0u;
  bool data=stale || (word_count==5u && !consumed && mode!=NO_RX && mode!=READ_NACK);
  return 0x80u|(data?0:0x40u)|((mode==STOP_BUSY && word_count==5u)?4u:0u);
 }
 assert(reg==0x10Cu);
 ++rx_reads;
 if(stale) {stale=false;return 0xABu;}
 assert(word_count==5u && !consumed);consumed=true;return 0x5Au;
}
static void write_reg(void *u,uint32_t reg,uint32_t v)
{
 (void)u;
 if(reg==0x020u) {isr^=v;return;} /* Toggle-on-write. */
 if(reg==0x100u) {control=v;return;}
 if(reg==0x040u) {assert(v==0xAu);++resets;isr=0;return;}
 assert(reg==0x108u && word_count<5u && v==expected[word_count]);
 ++word_count;
 if(word_count==3u)isr=mode==ADDR_NACK?2u:16u;
 if(word_count==5u) {
  isr=16u;
  if(mode==FINAL_NACK || mode==READ_NACK)isr|=2u;
  if(mode==ARB_LOST)isr|=1u;
 }
}
int main(void)
{
 sensor_io_t io={.read=read_reg,.write=write_reg,.cycles=clock_read,
  .frame=frame,.cpu_hz=100000000u};
 for(mode=OK;mode<=STALE_RX;++mode) {
  sensor_state_t s;word_count=rx_reads=resets=isr=control=0;
  consumed=false;stale=mode==STALE_RX;ticks=0xFFFF0000u;
  assert(sensor_configure(&s,&io,8640,576000000u));
  uint8_t value=0xCCu;
  sensor_result_t r=sensor_read_register(&s,0x3A43u,&value);
  if(mode==OK || mode==FINAL_NACK || mode==STALE_RX) {
   assert(r==SENSOR_OK && value==0x5Au && word_count==5u && !resets);
   assert(rx_reads==(mode==STALE_RX?2u:1u));
  } else {
   assert(value==0xCCu); /* Never return partial/stale data on failure. */
   if(mode==BUS_BUSY)assert(r==SENSOR_ERR_BUSY && !word_count && !resets);
   else if(mode==NO_RX || mode==STOP_BUSY || mode==TX_FULL)assert(r==SENSOR_ERR_TIMEOUT);
   else assert(r==SENSOR_ERR_NACK);
  }
 }
 sensor_state_t invalid;memset(&invalid,0,sizeof(invalid));uint8_t v;
 assert(sensor_read_register(&invalid,0x3A43,&v)==SENSOR_ERR_CONFIG);
 assert(sensor_read_register(&invalid,0x3A43,NULL)==SENSOR_ERR_CONFIG);
 puts("PASS IIC read: STOP-address/read-one-byte, real RX, final NACK, stale FIFO, address/read NACK, arbitration, busy/TX/RX/STOP timeout and wrap");
 return 0;
}
