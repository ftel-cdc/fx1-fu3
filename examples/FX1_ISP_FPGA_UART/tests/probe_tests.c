#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "imx274_probe_iic.h"
enum {NORMAL,NACK_POINTER,NACK_ADDRESS,ARBITRATION,FULL,NO_RX,NO_STOP,STUCK_BUS,ENTRY_BUSY};
typedef struct {
 uint32_t cr,isr,pirq,tick,words[128];
 unsigned writes,tx_count,index,rx_count,rx_reads,stops,mode;
 uint16_t address;bool busy;
 uint8_t memory[65536];
} mock_t;
static uint32_t read_mock(void *u,uint32_t offset)
{
 mock_t *m=u;
 switch(offset) {
 case PROBE_CR:return m->cr;
 case PROBE_ISR:return m->isr;
 case PROBE_RX_PIRQ:return m->pirq;
 case PROBE_SR:return (m->busy?4u:0u)|128u|(m->rx_count?0u:64u)|(m->mode==FULL?16u:0u);
 case PROBE_RX:
  assert(m->rx_count);--m->rx_count;++m->rx_reads;return m->memory[m->address];
 default:assert(!"unexpected read offset");return 0;
 }
}
static void write_mock(void *u,uint32_t offset,uint32_t v)
{
 mock_t *m=u;++m->writes;
 switch(offset) {
 case PROBE_CR:
  if(v&2u)m->index=0; /* TX FIFO reset */
  if((m->cr&4u) && !(v&4u)) {
   ++m->stops;if(m->mode!=STUCK_BUS)m->busy=false;
  }
  m->cr=v;return;
 case PROBE_RX_PIRQ:m->pirq=v;return;
 case PROBE_ISR:assert(!(v&~m->isr));m->isr^=v;return;
 case PROBE_TX:
  assert(m->tx_count<128);m->words[m->tx_count++]=v;
  switch(m->index++) {
  case 0:assert(v==0x134u);m->busy=true;m->cr|=4u;break;
  case 1:assert(v<=255);m->address=(uint16_t)(v<<8);break;
  case 2:assert(v<=255);m->address|=(uint16_t)v;break;
  case 3:assert(v==0x135u);break;
  case 4:
   assert(v==0x201u);
   if(m->mode!=NO_RX && m->mode!=NACK_ADDRESS) {
    m->rx_count=1;m->isr|=2u; /* final receive NACK is normal */
    if(m->mode!=NO_STOP && m->mode!=STUCK_BUS){m->busy=false;m->cr&=~4u;}
   }
   break;
  default:assert(!"sensor data write / extra byte");
  }
  if((m->mode==NACK_POINTER && m->index==2) ||
     (m->mode==NACK_ADDRESS && m->index==4))m->isr|=2u;
  if(m->mode==ARBITRATION && m->index==2){m->isr|=1u;m->cr&=~4u;m->busy=false;}
  return;
 default:assert(!"unexpected write (including soft reset)");
 }
}
static uint32_t clock_mock(void *u) {mock_t *m=u;m->tick+=10000;return m->tick;}
static void setup(mock_t *m,probe_iic_t *bus,unsigned mode)
{
 memset(m,0,sizeof(*m));m->mode=mode;m->cr=1;m->pirq=7;
 m->tick=0xffff0000u;m->busy=mode==ENTRY_BUSY;
 probe_io_t io={m,read_mock,write_mock,clock_mock,100000000u};
 assert(probe_iic_init(bus,&io));
}
int main(void)
{
 static const uint16_t addresses[]={0x30f6,0x30f7,0x30f8,0x30f9,0x30fa,
  0x300e,0x300f,0x300c,0x300d,0x300a,0x300b,0x3012};
 static const uint8_t bytes[]={0x04,0x01,0x0f,0x24,0xfa,0x34,0x12,0x78,0x56,0xab,0xff,2};
 mock_t m;probe_iic_t bus;setup(&m,&bus,NORMAL);
 m.rx_count=2; /* Discard stale RX bytes before requesting a new transfer. */
 m.isr=0x13; /* Toggle clear only observed stale events. */
 for(unsigned i=0;i<12;++i)m.memory[addresses[i]]=bytes[i];
 uint8_t raw[12];
 for(unsigned i=0;i<12;++i) {
  assert(sensor_read_register(&bus,addresses[i],&raw[i])==PROBE_OK);
  assert(raw[i]==bytes[i] && m.index==5 && !m.busy);
 }
 probe_timing_t t;probe_decode_timing(raw,&t);
 assert(t.hmax==260 && t.vmax==0xa240f && t.svr==0x1234 && t.shr==0x5678);
 assert(t.pgc==0x7ab && t.dgain==2 && m.rx_reads==14 && m.tx_count==60);
 assert(probe_iic_close(&bus) && m.cr==1 && m.pirq==7 && !m.isr);
 for(unsigned mode=NACK_POINTER;mode<=ENTRY_BUSY;++mode) {
  setup(&m,&bus,mode);uint8_t value=0xa5;
  probe_result_t result=sensor_read_register(&bus,0x30f6,&value);
  probe_result_t expected=mode==ENTRY_BUSY?PROBE_BUS_BUSY:
   mode==ARBITRATION?PROBE_ARBITRATION:
   (mode==NACK_POINTER || mode==NACK_ADDRESS)?PROBE_NACK:PROBE_TIMEOUT;
  assert(result==expected && value==0xa5);
  if(mode==NACK_POINTER || mode==NACK_ADDRESS) {
   assert(bus.last_isr&2u);assert(m.tx_count==(mode==NACK_POINTER?2u:4u));
  }
  if(mode==ARBITRATION)assert(bus.last_isr&1u);
  if(mode==NO_STOP || mode==STUCK_BUS || mode==ENTRY_BUSY)assert(bus.last_sr&4u);
  if(mode==ENTRY_BUSY)assert(!m.writes && probe_iic_close(&bus));
  else if(mode==STUCK_BUS)assert(bus.recovery_failed && !probe_iic_close(&bus));
  else {
   assert(!bus.recovery_failed && !m.busy && !m.rx_count && !m.isr);
   assert(probe_iic_close(&bus) && m.pirq==7 && m.cr==1);
   m.mode=NORMAL;m.memory[0x30f6]=0x42;
   assert(sensor_read_register(&bus,0x30f6,&value)==PROBE_OK && value==0x42);
   assert(probe_iic_close(&bus));
  }
 }
 puts("PASS read-only probe: exact pointer/repeated-START/STOP sequence, RX FIFO, final NACK completion, stale events/RX, timing masks/assembly, NACK/ARB/TX full/RX/STOP timeout, recovery/retry, stuck/occupied bus, clock wrap");
 return 0;
}
