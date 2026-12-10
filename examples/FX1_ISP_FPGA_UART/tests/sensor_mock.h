#ifndef SENSOR_MOCK_H
#define SENSOR_MOCK_H
#include <assert.h>
#include <string.h>
#include "imx274_control.h"
typedef struct {
 uint32_t cr,sr,isr,ticks,frame,fail_at,fail_count,failure,transactions,words,reset_count,cr_writes,services;
 uint32_t fifo[4096];uint16_t regs[1024];uint8_t values[1024];
 uint32_t packet[4],packet_used;
 bool busy,full;
 void (*hook)(void *);void *hook_user;
} sensor_mock_t;
static void sensor_mock_init(sensor_mock_t *m) {memset(m,0,sizeof(*m));m->sr=128;}
static uint32_t mock_read(void *u,uint32_t o)
{
 sensor_mock_t *m=u;
 if(o==0x104u)return m->busy?4u:(m->full?16u:m->sr);
 if(o==0x020u)return m->isr;
 if(o==0x100u)return m->cr;
 assert(0);return 0;
}
static void mock_write(void *u,uint32_t o,uint32_t v)
{
 sensor_mock_t *m=u;
 if(o==0x020u) {m->isr^=v;return;}
 if(o==0x040u) {assert(v==10 && !m->busy && !(m->sr&4u));++m->reset_count;m->sr=128;m->isr=0;m->cr=0;m->packet_used=0;m->full=false;return;}
 if(o==0x100u) {assert(v==1 && !m->busy);m->cr=v;m->sr&=~4u;++m->cr_writes;return;}
 assert(o==0x108u && (m->cr&1u) && m->words<4096);
 if(v==0x134u)m->cr|=4u; /* Dynamic START owns MSMS until STOP. */
 m->fifo[m->words++]=v;assert(m->packet_used<4);m->packet[m->packet_used++]=v;
 if(v&0x200u) {
  assert(m->packet_used==4 && m->packet[0]==0x134u && m->transactions<1024);
  unsigned i=m->transactions++;m->regs[i]=(uint16_t)((m->packet[1]<<8)|m->packet[2]);m->values[i]=(uint8_t)v;
  m->packet_used=0;m->sr=128;
  bool failed=m->fail_at && m->transactions>=m->fail_at &&
   m->transactions-m->fail_at<(m->fail_count?m->fail_count:1u);
  m->isr=failed?m->failure:16u;
  if(failed && m->failure==0) {m->sr=4u;m->cr|=4u;} /* timed-out owned transfer */
  else if(!(failed && m->failure==1))m->cr&=~4u;
 }
}
static uint32_t mock_cycles(void *u) {sensor_mock_t *m=u;m->ticks+=100;return m->ticks;}
static uint32_t mock_frame(void *u) {return ((sensor_mock_t *)u)->frame;}
static void mock_service(void *u) {sensor_mock_t *m=u;++m->services;if(m->hook)m->hook(m->hook_user);}
static sensor_io_t sensor_mock_io(sensor_mock_t *m)
{return (sensor_io_t){.user=m,.read=mock_read,.write=mock_write,.cycles=mock_cycles,.frame=mock_frame,.service=mock_service,.cpu_hz=1000000u};}
#endif
